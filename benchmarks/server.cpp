#include <mcp/json_text.hpp>
#include <mcp/stdio.hpp>

#include "../src/bounded_json.hpp"
#include "sax_reader.hpp"

#ifdef MCP_BENCH_HTTP
#include <mcp/http.hpp>
#endif

#include <algorithm>
#include <array>
#include <barrier>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef MCP_BENCH_ALLOCATIONS
namespace benchmark_allocations {
void begin() noexcept;
void end(std::size_t &calls, std::size_t &bytes) noexcept;
} // namespace benchmark_allocations
#endif

namespace {

struct Item {
    std::string name;
    std::vector<int> readings;
};

struct Batch {
    std::string source;
    std::vector<Item> items;
};

} // namespace

template <> struct mcp::reflect<Item> {
    inline static const auto fields = std::tuple{
        mcp::field<&Item::name>("name"),
        mcp::field<&Item::readings>("readings"),
    };
};

template <> struct mcp::reflect<Batch> {
    inline static const auto fields = std::tuple{
        mcp::field<&Batch::source>("source"),
        mcp::field<&Batch::items>("items"),
    };
};

namespace {

using Clock = std::chrono::steady_clock;
volatile std::uint64_t sink = 0;

#ifndef MCP_BENCH_ALLOCATIONS
void context_timings(std::vector<double> &times, double throughput) {
    std::ranges::sort(times);
    const auto n = times.size();
    std::cout << times[(n - 1) / 2] << ',' << times[n - n / 20 - 1] << ','
              << times[n - n / 100 - 1] << ',' << throughput << '\n';
}
#endif

template <class Run>
void measure(std::string_view workload, std::string_view operation,
             std::size_t bytes, std::size_t iterations, std::size_t samples,
             Run run) {
    const auto warmup = std::min<std::size_t>(iterations, 100);
    const auto execute = [&](std::size_t count) {
        std::uint64_t checksum = 0;
        for (std::size_t i = 0; i < count; ++i) {
            checksum += run(i);
        }
        sink = checksum;
    };
    execute(warmup);
#ifdef MCP_BENCH_ALLOCATIONS
    std::size_t calls = 0;
    std::size_t allocated_bytes = 0;
    benchmark_allocations::begin();
    for (std::size_t sample = 0; sample < samples; ++sample) {
        execute(iterations);
    }
    benchmark_allocations::end(calls, allocated_bytes);
    const auto operations = static_cast<double>(samples) * iterations;
    std::cout << workload << ',' << operation << ',' << bytes << ',' << warmup
              << ',' << iterations << ',' << samples << ','
              << calls / operations << ',' << allocated_bytes / operations
              << '\n';
#else
    std::vector<double> elapsed;
    elapsed.reserve(samples);
    for (std::size_t sample = 0; sample < samples; ++sample) {
        const auto start = Clock::now();
        execute(iterations);
        elapsed.push_back(
            std::chrono::duration<double, std::nano>(Clock::now() - start)
                .count() /
            static_cast<double>(iterations));
    }
    if (workload == "context") {
        std::cout << workload << ',' << operation << ',' << bytes << ','
                  << warmup << ',' << iterations << ',' << samples << ',';
        context_timings(
            elapsed, 1e9 * samples /
                         std::accumulate(elapsed.begin(), elapsed.end(), 0.0));
        return;
    }
    std::ranges::sort(elapsed);
    const auto p95 = samples - samples / 20 - 1;
    std::cout << workload << ',' << operation << ',' << bytes << ',' << warmup
              << ',' << iterations << ',' << samples << ','
              << elapsed[(samples - 1) / 2] << ',' << elapsed[p95] << '\n';
#endif
}

mcp::Json request(std::string_view method, mcp::Json params) {
    return {{"jsonrpc", "2.0"},
            {"method", method},
            {"id", 1},
            {"params", std::move(params)}};
}

// Four callers share one initialized client. Allocate sample storage and
// warm up before the barrier so startup is outside the measured interval.
void concurrent_context(const mcp::Server &server, const mcp::Session &session,
                        const mcp::Json &call, std::size_t bytes,
                        std::size_t samples) {
    constexpr std::size_t workers = 4, iterations = 500, warmup = 100;
    const auto count = iterations * samples;
    const auto run = [&] {
        auto copy = session;
        auto reply = server.dispatch(copy, call);
        return reply && reply->contains("result");
    };
    std::array<std::size_t, workers> successes{};
#ifdef MCP_BENCH_ALLOCATIONS
    std::array<std::size_t, workers> calls{}, allocated{};
#else
    std::vector<double> times(workers * count);
#endif
    Clock::time_point start, end;
    std::barrier ready(workers, [&]() noexcept { start = Clock::now(); });
    std::barrier finished(workers, [&]() noexcept { end = Clock::now(); });
    std::vector<std::jthread> threads;
    for (std::size_t worker = 0; worker < workers; ++worker) {
        threads.emplace_back([&, worker] {
            for (std::size_t i = 0; i < warmup; ++i) {
                run();
            }
            ready.arrive_and_wait();
#ifdef MCP_BENCH_ALLOCATIONS
            benchmark_allocations::begin();
#endif
            std::size_t completed = 0;
            for (std::size_t i = 0; i < count; ++i) {
#ifndef MCP_BENCH_ALLOCATIONS
                const auto before = Clock::now();
#endif
                completed += run();
#ifndef MCP_BENCH_ALLOCATIONS
                times[worker * count + i] =
                    std::chrono::duration<double, std::nano>(Clock::now() -
                                                             before)
                        .count();
#endif
            }
#ifdef MCP_BENCH_ALLOCATIONS
            benchmark_allocations::end(calls[worker], allocated[worker]);
#endif
            finished.arrive_and_wait();
            successes[worker] = completed;
        });
    }
    threads.clear();
    if (std::accumulate(successes.begin(), successes.end(), std::size_t{}) !=
        workers * count) {
        throw std::runtime_error("concurrent context dispatch failed");
    }
    std::cout << "context,concurrent_client_context," << bytes << ',' << warmup
              << ',' << iterations << ',' << samples << ',';
    const double operations = workers * count;
#ifdef MCP_BENCH_ALLOCATIONS
    std::cout << std::accumulate(calls.begin(), calls.end(), 0.0) / operations
              << ','
              << std::accumulate(allocated.begin(), allocated.end(), 0.0) /
                     operations
              << '\n';
#else
    context_timings(
        times, operations / std::chrono::duration<double>(end - start).count());
#endif
}

void benchmark_context(std::size_t samples) {
    using mcp::Json;
    mcp::Server server{"context", "1"};
    server.add_tool(
        mcp::make_tool("client", mcp::arguments(),
                       [](const mcp::RequestContext &ctx) {
                           return ctx.client().name().value_or("").size();
                       })
            .execution(mcp::ToolExecution::Concurrent));
    const auto call = request("tools/call", {{"name", "client"}});
    const Json minimal{{"name", "codex-mcp-client"}, {"version", "0.172.0"}};
    for (const std::size_t bytes : {0, 128, 1024, 16384, 65536}) {
        Json info = minimal;
        Json caps{{"roots", Json::object()}};
        if (bytes) {
            info["extra"] = std::string(bytes, 'x');
            caps["extensions"]["example.test/view"]["data"] =
                std::string(bytes, 'y');
        }
        const auto init =
            request("initialize", {{"protocolVersion", mcp::protocol_version},
                                   {"capabilities", caps},
                                   {"clientInfo", info}});
        auto modern = call;
        auto &meta = modern["params"]["_meta"];
        meta["io.modelcontextprotocol/protocolVersion"] = "2026-07-28";
        meta["io.modelcontextprotocol/clientCapabilities"] = caps;
        meta["io.modelcontextprotocol/clientInfo"] = info;
        mcp::Session session, fresh;
        if (!server.dispatch(session, init)->contains("result")) {
            throw std::runtime_error("context initialize failed");
        }
        (void)server.dispatch(
            session,
            {{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
        const auto length =
            minimal.at("name").get_ref<const std::string &>().size();
        if (server.dispatch(session, call)
                    ->at("result")
                    .at("structuredContent")
                    .at("value") != length ||
            server.dispatch(fresh, modern)
                    ->at("result")
                    .at("structuredContent") != length) {
            throw std::runtime_error("clientInfo was not visible");
        }
        const auto run = [&](std::string_view name, auto operation,
                             std::size_t n = 1000) {
            measure("context", name, bytes, n, samples, operation);
        };
        concurrent_context(server, session, call, bytes, samples);
        run("initialize_legacy", [&](auto) {
            mcp::Session copy;
            return server.dispatch(copy, init)->size();
        });
        // Model the two alternatives with an otherwise identical session.
        auto base = session;
        base.legacy_client.reset();
        const auto shared_info = std::make_shared<const Json>(info);
        run("legacy_copy_direct", [&](auto) {
            auto copy = base;
            Json copied_info = info;
            Json copied_caps = caps;
            return copied_info.size() + copied_caps.size() + copy.can_listen;
        });
        run("legacy_copy_shared_info", [&](auto) {
            auto copy = base;
            auto copied_info = shared_info;
            Json copied_caps = caps;
            return copied_info->size() + copied_caps.size() + copy.can_listen;
        });
        run(
            "legacy_session_copy",
            [&](auto) {
                auto copy = session;
                return copy.legacy_client->info.size();
            },
            10000);
        run(bytes ? "legacy_client_info_large" : "legacy_client_info_small",
            [&](auto) { return server.dispatch(session, call)->size(); });
        run("modern_client_info",
            [&](auto) { return server.dispatch(fresh, modern)->size(); });
        meta.erase("io.modelcontextprotocol/clientInfo");
        run("modern_without_info",
            [&](auto) { return server.dispatch(fresh, modern)->size(); });
        std::stop_source stop;
        const mcp::RequestContext ctx{
            .id = 1,
            .version = session.version,
            .stop_token = stop.get_token(),
            .client_capabilities = &session.legacy_client->capabilities,
            .client_info = &session.legacy_client->info};
        run(
            "client_info_name",
            [&](auto) { return ctx.client().name()->size(); }, 10000);
        run(
            "client_info_version",
            [&](auto) { return ctx.client().version()->size(); }, 10000);
        run("client_info_snapshot",
            [&](auto) { return ctx.client().snapshot()->name.size(); });
        run(
            "capabilities_lookup",
            [&](auto) {
                return ctx.capabilities().supports_extension(
                    "example.test/view");
            },
            10000);
        run(
            "context_views",
            [&](auto) {
                return (ctx.client().raw() != nullptr) +
                       (ctx.capabilities().raw() != nullptr) +
                       ctx.stop_requested();
            },
            10000);
    }
}

// Cost of optional server metadata. Instructions belong to initialize and
// discovery only; serverInfo is repeated in every modern response.
void benchmark_metadata(std::size_t samples) {
    using mcp::Json;
    using namespace mcp::server_args;
    struct Scenario {
        std::string_view name;
        std::function<void(mcp::Server &)> configure;
    };
    const auto url_icons = Icons{{
        mcp::Icon{.src = "https://example.test/icon-48.png",
                  .mime_type = "image/png",
                  .sizes = std::vector<std::string>{"48x48"}},
        mcp::Icon{.src = "https://example.test/icon.svg",
                  .mime_type = "image/svg+xml",
                  .sizes = std::vector<std::string>{"any"},
                  .theme = mcp::IconTheme::dark},
    }};
    const std::string data_uri =
        "data:image/png;base64," + std::string(100 * 1024, 'A');
    const std::vector<Scenario> scenarios{
        {"none", [](mcp::Server &) {}},
        {"instructions_1k",
         [](mcp::Server &server) {
             server.set_instructions(std::string(1024, 'i'));
         }},
        {"instructions_16k",
         [](mcp::Server &server) {
             server.set_instructions(std::string(16 * 1024, 'i'));
         }},
        {"server_info_url_icons",
         [&](mcp::Server &server) {
             server.configure(
                 Title{"Example CAD"}, Description{"Parametric CAD editor"},
                 WebsiteUrl{"https://example.test/cad"}, url_icons);
         }},
        {"server_info_data_uri_100k",
         [&](mcp::Server &server) {
             server.configure(
                 Title{"Example CAD"},
                 Icons{{mcp::Icon{.src = data_uri, .mime_type = "image/png"}}});
         }},
        {"server_info_data_uri_100k_discovery_only",
         [&](mcp::Server &server) {
             server.configure(
                 Title{"Example CAD"},
                 Icons{{mcp::Icon{.src = data_uri, .mime_type = "image/png"}}},
                 PublishServerInfo{mcp::ServerInfoPublication::discovery_only});
         }},
    };
    const auto modern = [](std::string_view method,
                           Json params = Json::object()) {
        auto message = request(method, std::move(params));
        message["params"]["_meta"] = {
            {"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
            {"io.modelcontextprotocol/clientCapabilities", Json::object()}};
        return message;
    };
    const auto init = request(
        "initialize", {{"protocolVersion", mcp::protocol_version},
                       {"capabilities", Json::object()},
                       {"clientInfo", {{"name", "bench"}, {"version", "1"}}}});
    const auto discover = modern("server/discover");
    const auto call = modern("tools/call", {{"name", "noop"}});
    for (const auto &scenario : scenarios) {
        mcp::Server server{"metadata", "1"};
        server.add_tool(mcp::make_tool("noop", mcp::arguments(), [] {
                            return 1;
                        }).execution(mcp::ToolExecution::Concurrent));
        scenario.configure(server);
        mcp::Session session;
        const auto size = [&](const Json &message) {
            mcp::Session copy;
            const auto reply = server.dispatch(copy, message);
            if (!reply || !reply->contains("result")) {
                throw std::runtime_error("metadata benchmark dispatch failed");
            }
            return reply->dump().size();
        };
        const auto run = [&](std::string_view operation, const Json &message,
                             bool serialize) {
            const auto bytes = size(message);
            std::string name{scenario.name};
            name += ':';
            name += operation;
            measure("metadata", name, bytes, 500, samples, [&](auto) {
                mcp::Session copy;
                auto reply = server.dispatch(copy, message);
                return serialize ? reply->dump().size() : reply->size();
            });
        };
        run("initialize_legacy", init, false);
        run("discover_modern", discover, false);
        run("tools_call_modern", call, false);
        run("tools_call_modern_serialized", call, true);
    }
}

void ready(const mcp::Server &server, mcp::Session &session) {
    const auto response = server.dispatch(
        session,
        request("initialize",
                {
                    {"protocolVersion", mcp::protocol_version},
                    {"capabilities", mcp::Json::object()},
                    {"clientInfo", {{"name", "benchmark"}, {"version", "1"}}},
                }));
    if (!response || !response->contains("result")) {
        throw std::runtime_error("initialize failed");
    }
    (void)server.dispatch(
        session, {{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
}

std::size_t batch_count(const Batch &batch) {
    std::size_t count = batch.source.size();
    for (const auto &item : batch.items) {
        count += item.name.size() + item.readings.size();
    }
    return count;
}

template <class Input> void add_echo(mcp::Server &server, std::string name) {
    server.add_tool<Input>(std::move(name), "Return the supplied value",
                           [](Input value) { return value; });
}

template <class Input, class Observe>
void benchmark(std::string_view label, Input input, std::size_t iterations,
               std::size_t samples, Observe observe) {
    const auto encoded = mcp::encode(input);
    if (mcp::parse_message(mcp::encode_json_text(input)) != encoded) {
        throw std::runtime_error(
            "text writer fixture did not match the reference encoder");
    }
    const auto input_bytes = encoded.dump();
    if (mcp::encode(benchmark_sax::decode<Input>(input_bytes)) != encoded) {
        throw std::runtime_error(
            "SAX reader fixture did not match the reference decoder");
    }
    const auto wire =
        request("tools/call", {{"name", "echo"}, {"arguments", encoded}});
    const auto bytes = wire.dump();
    const auto add_tool = [](mcp::Server &server) {
        add_echo<Input>(server, "echo");
    };
    mcp::Server server{"benchmark", "1"};
    add_tool(server);
    mcp::Session session;
    ready(server, session);
    const auto response = server.dispatch(session, wire);
    if (!response ||
        response->at("result").at("structuredContent") != encoded) {
        throw std::runtime_error("benchmark fixture did not round-trip");
    }
    const auto listing = request("tools/list", mcp::Json::object());
    const auto run = [&](std::string_view name, auto operation) {
        measure(label, name, bytes.size(), iterations, samples, operation);
    };

    run("schema_model",
        [](auto) { return mcp::schema_model<Input>().root.node.index(); });
    run("schema_json", [](auto) { return mcp::schema<Input>().size(); });
    run("register_tool", [&](auto) {
        mcp::Server fresh{"benchmark", "1"};
        add_tool(fresh);
        return std::size_t{1};
    });
    run("parse", [&](auto) { return mcp::parse_message(bytes).size(); });
    run("decode", [&](auto) { return observe(mcp::decode<Input>(encoded)); });
    measure(label, "decode_json_dom", input_bytes.size(), iterations, samples,
            [&](auto) {
                return observe(
                    mcp::decode<Input>(mcp::parse_message(input_bytes)));
            });
    measure(label, "decode_json_sax", input_bytes.size(), iterations, samples,
            [&](auto) {
                return observe(benchmark_sax::decode<Input>(input_bytes));
            });
    run("encode", [&](auto) { return mcp::encode(input).size(); });
    run("encode_and_dump",
        [&](auto) { return mcp::encode(input).dump().size(); });
    run("encode_json_text",
        [&](auto) { return mcp::encode_json_text(input).size(); });
    // A structured result needs both the DOM and its text projection. Each
    // candidate invokes the application codec exactly once.
    run("result_dom_and_text", [&](auto) {
        const auto value = mcp::encode(input);
        return value.size() + value.dump().size();
    });
    run("result_text_and_dom", [&](auto) {
        const auto text = mcp::encode_json_text(input);
        return mcp::parse_message(text).size() + text.size();
    });
    run("dispatch_call", [&](auto) {
        return server.dispatch(session, wire)
            ->at("result")
            .at("structuredContent")
            .size();
    });
    run("round_trip", [&](auto) {
        return server.dispatch(session, mcp::parse_message(bytes))
            ->dump()
            .size();
    });
    run("serialize_result", [&](auto) {
        return mcp::ToolResult::structured(encoded).json().dump().size();
    });
    const auto serialized = response->dump();
    const auto response_budget = serialized.size();
    if (mcp::detail::protocol::bounded_json(*response, response_budget) != serialized) {
        throw std::runtime_error("bounded serialization differs from the DOM serializer");
    }
    run("dump_response_dom", [&](auto) { return response->dump().size(); });
    run("dump_response_bounded", [&](auto) {
        return mcp::detail::protocol::bounded_json(*response, response_budget).size();
    });
    run("measure_response_bounded", [&](auto) {
        return mcp::detail::protocol::bounded_json_size(*response, response_budget);
    });
    run("dispatch_list", [&](auto) {
        return server.dispatch(session, listing)
            ->at("result")
            .at("tools")
            .size();
    });
}

struct Number {
    int value;
};

Batch make_batch(std::size_t count) {
    Batch batch{"sensor-array", {}};
    batch.items.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        batch.items.push_back(
            {"sensor-" + std::to_string(i), {-1, 0, 1, 1000}});
    }
    return batch;
}

std::size_t sample_count(const char *value) {
    const std::string_view text(value);
    std::size_t result = 0;
    const auto [end, error] =
        std::from_chars(text.data(), text.data() + text.size(), result);
    if (error != std::errc{} || end != text.data() + text.size() ||
        result == 0 || result > 1000) {
        throw std::invalid_argument("samples must be between 1 and 1000");
    }
    return result;
}

} // namespace

template <> struct mcp::reflect<Number> {
    inline static const auto fields =
        std::tuple{mcp::field<&Number::value>("value")};
};

namespace {

void verify_sax_reader() {
    const std::array<std::string_view, 6> inputs{
        R"({"value":2.0})",  R"({"value":2147483648})",
        R"({"value":true})", R"({"value":0,"v\u0061lue":1})",
        R"({"value":0} {})", "{\"value\":\"\xff\"}",
    };
    const auto try_decode = [](auto &&decode) -> std::optional<int> {
        try {
            return decode().value;
        } catch (const mcp::ParseError &) {
            return std::nullopt;
        } catch (const mcp::ValidationError &) {
            return std::nullopt;
        }
    };
    for (const auto bytes : inputs) {
        const auto reference = try_decode(
            [&] { return mcp::decode<Number>(mcp::parse_message(bytes)); });
        const auto direct =
            try_decode([&] { return benchmark_sax::decode<Number>(bytes); });
        if (direct != reference) {
            throw std::runtime_error(
                "SAX reader disagreed with the reference decoder");
        }
    }
    const auto nested = std::string(70, '[') + "0" + std::string(70, ']');
    const auto rejects_depth = [&](auto &&parse) {
        try {
            parse(nested);
        } catch (const mcp::ParseError &) {
            return true;
        }
        return false;
    };
    if (!rejects_depth([](auto input) { (void)mcp::parse_message(input); }) ||
        !rejects_depth(
            [](auto input) { (void)benchmark_sax::decode<Number>(input); })) {
        throw std::runtime_error(
            "SAX reader depth limit disagreed with the reference decoder");
    }
}

int serve(std::string_view transport) {
    auto server = std::make_shared<mcp::Server>("benchmark", "1");
    add_echo<Number>(*server, "echo_number");
    add_echo<Batch>(*server, "echo_batch");

    if (transport == "--stdio") {
        return mcp::run_stdio(*server);
    }
#ifdef MCP_BENCH_HTTP
    if (transport == "--http") {
        httplib::Server http;
        http.set_tcp_nodelay(true);
        http.set_keep_alive_max_count(1000000);
        mcp::HttpTransport(server, mcp::http_args::InsecureLocalDevelopment{})
            .mount(http);
        const auto port = http.bind_to_any_port("127.0.0.1");
        if (port <= 0) {
            throw std::runtime_error("could not bind a loopback port");
        }
        std::cerr << "MCP_HTTP_PORT=" << port << '\n' << std::flush;
        return http.listen_after_bind() ? EXIT_SUCCESS : EXIT_FAILURE;
    }
#endif
    throw std::invalid_argument("HTTP support requires MCP_ENABLE_HTTP=ON");
}

} // namespace

int main(int argc, char **argv) {
    try {
        if (argc == 2 && (std::string_view(argv[1]) == "--stdio" ||
                          std::string_view(argv[1]) == "--http")) {
            return serve(argv[1]);
        }
        if ((argc == 2 || argc == 3) &&
            std::string_view(argv[1]) == "--context") {
            const auto samples = argc == 3 ? sample_count(argv[2]) : 25;
            std::cout << "workload,operation,padding_per_object,warmup,"
                         "iterations,samples,"
#ifdef MCP_BENCH_ALLOCATIONS
                      << "cpp_allocations_per_op,cpp_allocated_bytes_per_op\n"
#else
                      << "p50_ns_per_op,p95_ns_per_op,p99_ns_per_op,ops_per_"
                         "second\n"
#endif
                      << std::fixed << std::setprecision(2);
            benchmark_context(samples);
            return EXIT_SUCCESS;
        }
        if ((argc == 2 || argc == 3) &&
            std::string_view(argv[1]) == "--metadata") {
            const auto samples = argc == 3 ? sample_count(argv[2]) : 25;
            std::cout << "workload,operation,response_bytes,warmup,iterations,"
                         "samples,"
#ifdef MCP_BENCH_ALLOCATIONS
                      << "cpp_allocations_per_op,cpp_allocated_bytes_per_op\n"
#else
                      << "p50_ns_per_op,p95_ns_per_op\n"
#endif
                      << std::fixed << std::setprecision(2);
            benchmark_metadata(samples);
            return EXIT_SUCCESS;
        }
        if (argc > 2) {
            throw std::invalid_argument(
                "usage: mcp_server_bench [samples | --context [samples] | "
                "--metadata [samples] | --stdio | --http]");
        }
        const auto samples = argc == 2 ? sample_count(argv[1]) : 25;
        verify_sax_reader();
        std::cout
            << "workload,operation,request_bytes,warmup,iterations,samples,"
#ifdef MCP_BENCH_ALLOCATIONS
            << "cpp_allocations_per_op,cpp_allocated_bytes_per_op\n"
#else
            << "p50_ns_per_op,p95_ns_per_op\n"
#endif
            << std::fixed << std::setprecision(2);
        std::move_only_function<unsigned(unsigned)> callback =
            [](unsigned value) { return value + 1; };
        measure("trivial", "callback", 0, 100000, samples, [&](std::size_t i) {
            return callback(static_cast<unsigned>(i));
        });
        benchmark("trivial", Number{42}, 4000, samples,
                  [](Number value) { return value.value; });
        benchmark("small", make_batch(1), 2000, samples, batch_count);
        benchmark("medium", make_batch(32), 500, samples, batch_count);
        benchmark("large", make_batch(512), 40, samples, batch_count);
        return EXIT_SUCCESS;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
