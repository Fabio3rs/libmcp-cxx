#include "../examples/client_tools.hpp"

#include <mcp/server.hpp>

#include <charconv>
#include <chrono>
#include <fstream>
#include <sstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
using Clock = std::chrono::steady_clock;
using Microseconds = std::chrono::duration<double, std::micro>;

std::optional<std::size_t> resident_kib() {
#ifdef __linux__
    std::ifstream status("/proc/self/status");
    for (std::string line; std::getline(status, line);) {
        if (line.starts_with("VmRSS:")) {
            std::istringstream value(line.substr(6));
            std::size_t kib;
            if (value >> kib) {
                return kib;
            }
        }
    }
#endif
    return std::nullopt;
}

mcp::Json make_schema(std::size_t properties, std::size_t depth) {
    mcp::Json fields = mcp::Json::object();
    for (std::size_t i = 0; i < properties; ++i) {
        auto field = mcp::Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 1000}};
        for (std::size_t level = 0; level < depth; ++level) {
            field = {{"type", "object"}, {"properties", {{"value", std::move(field)}}}};
        }
        fields["property_" + std::to_string(i)] = std::move(field);
    }
    return {{"type", "object"}, {"properties", std::move(fields)}};
}

void run(std::size_t tools, bool complex, bool dynamic, bool scoped) {
    const auto schema = make_schema(complex ? 12 : 2, complex ? 3 : 0);
    mcp::Server server("catalog-benchmark", "1",
                       dynamic ? mcp::ToolRegistration::while_serving
                               : mcp::ToolRegistration::before_serving);
    server.set_catalog_limits(mcp::catalog_args::MaxItemsPerPage{100},
                              mcp::catalog_args::MaxBytesPerPage{256 * 1024});
    const auto initial_rss = resident_kib();
    const auto registration = Clock::now();
    for (std::size_t i = 1; i < tools; ++i) {
        mcp::ToolDefinition tool("operation_" + std::to_string(i), schema,
                                 [](const mcp::Json &) {
                                     return mcp::ToolResult::structured({{"value", 42}});
                                 });
        if (scoped && i % 2 == 0) {
            tool.require_scope("catalog:restricted");
        }
        server.add_tool(std::move(tool));
    }
    server.add_tool<SumTool>([](SumInput input) {
        return SumOutput{static_cast<std::int64_t>(input.a) + input.b};
    });
    if (!dynamic) {
        server.seal();
    }
    const auto registration_us = Microseconds(Clock::now() - registration).count();

    const auto registered_rss = resident_kib();

    mcp::AuthContext identity{.subject = "catalog-reader", .issuer = "benchmark",
                              .scopes = {"catalog:read"}};
    mcp::Session session;
    std::optional<mcp::Json> reply;
    Microseconds dispatch_time{};
    Microseconds serialization_time{};
    std::size_t serialized_bytes = 0;
    std::size_t list_requests = 0;
    bool measure_listing = false;
    mcp::Client client({
        .send = [&](const mcp::Json &request, auto) {
            const auto dispatch_start = Clock::now();
            reply = server.dispatch(session, request, {}, scoped ? &identity : nullptr);
            if (request.at("method") == "tools/list" && reply) {
                ++list_requests;
                if (measure_listing) {
                    const auto serialization_start = Clock::now();
                    dispatch_time += serialization_start - dispatch_start;
                    serialized_bytes += reply->dump().size();
                    serialization_time += Clock::now() - serialization_start;
                }
            }
        },
        .receive = [&] { return std::exchange(reply, std::nullopt); },
    });
    const auto discovery = Clock::now();
    (void)client.connect(mcp::ProtocolVersion::v2026_07_28, "catalog-benchmark", "1");
    const auto discovery_us = Microseconds(Clock::now() - discovery).count();

    std::size_t visible = 0;
    std::size_t pages = 0;
    std::optional<std::string> cursor;
    measure_listing = true;
    const auto listing = Clock::now();
    do {
        auto page = client.list_tools(std::move(cursor));
        visible += page.tools.size();
        cursor = std::move(page.next_cursor);
        ++pages;
    } while (cursor && pages <= tools);
    const auto listing_us = Microseconds(Clock::now() - listing).count();
    measure_listing = false;
    if (cursor || visible != (scoped ? tools - (tools - 1) / 2 : tools)) {
        throw std::runtime_error("Unexpected catalog listing");
    }

    const auto requests_before_binding = list_requests;
    const auto binding = Clock::now();
    auto bound = client.bind<SumInput, SumOutput>("sum");
    const auto binding_us = Microseconds(Clock::now() - binding).count();
    const auto binding_requests = list_requests - requests_before_binding;
    const auto lookup = Clock::now();
    constexpr std::size_t calls = 1000;
    for (std::size_t i = 0; i < calls; ++i) {
        if (bound({.a = 20, .b = 22}).value.value != 42) {
            throw std::runtime_error("Unexpected typed result");
        }
    }
    const auto call_us = Microseconds(Clock::now() - lookup).count() / calls;
    std::cout << tools << ',' << (complex ? "nested" : "flat") << ','
              << (dynamic ? "dynamic" : "immutable") << ',' << (scoped ? "scoped" : "anonymous")
              << ',' << visible << ',' << pages << ',' << serialized_bytes << ','
              << registration_us << ',' << discovery_us << ',' << listing_us << ','
              << dispatch_time.count() << ',' << serialization_time.count() << ','
              << binding_us << ',' << binding_requests << ',' << call_us << ',';
    if (initial_rss && registered_rss) {
        std::cout << *initial_rss << ',' << *registered_rss;
    } else {
        std::cout << ',';
    }
    std::cout << '\n';
}
} // namespace

int main(int argc, char **argv) {
    try {
        if (argc != 5) {
            throw std::invalid_argument("Usage: mcp_catalog_bench count flat|nested immutable|dynamic anonymous|scoped");
        }
        const std::string_view count = argv[1];
        const auto end = count.data() + count.size();
        std::size_t tools = 0;
        const auto parsed = std::from_chars(count.data(), end, tools);
        const std::string_view shape = argv[2], registry = argv[3], identity = argv[4];
        if (parsed.ec != std::errc{} || parsed.ptr != end || tools == 0 || tools > 10000 ||
            (shape != "flat" && shape != "nested") ||
            (registry != "immutable" && registry != "dynamic") ||
            (identity != "anonymous" && identity != "scoped")) {
            throw std::invalid_argument("Invalid catalog benchmark configuration");
        }
        std::cout << "tools,schema,registry,identity,visible,pages,wire_bytes,"
                     "register_us,discover_us,list_us,list_dispatch_us,list_serialize_us,"
                     "bind_us,bind_list_requests,bound_call_us,initial_rss_kib,registered_rss_kib\n";
        run(tools, shape == "nested", registry == "dynamic", identity == "scoped");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
