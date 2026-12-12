#include <mcp/server.hpp>
#include <mcp/stdio.hpp>
#include <mcp/tasks.hpp>
#include <mcp/tool.hpp>

#include <charconv>
#include <chrono>
#include <cstddef>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <vector>

#ifdef MCP_BENCH_ALLOCATIONS
namespace benchmark_allocations {
void begin() noexcept;
void end(std::size_t &calls, std::size_t &bytes) noexcept;
}
#endif

namespace {
using Clock = std::chrono::steady_clock;

template <class Work>
double elapsed_us(Work work) {
    const auto start = Clock::now();
    work();
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}

void run(std::size_t bytes, bool deferred) {
    const std::vector<std::byte> binary(bytes, std::byte{0x5a});
#ifdef MCP_BENCH_ALLOCATIONS
    benchmark_allocations::begin();
#endif
    mcp::ImageContent image;
    const auto encode = elapsed_us([&] {
        image = mcp::ImageContent::from_bytes(binary, "image/png");
    });
    std::vector<std::byte> decoded;
    const auto decode = elapsed_us([&] { decoded = image.decode_bytes(bytes); });
    if (decoded != binary) {
        throw std::runtime_error("Binary round trip failed");
    }

    const auto encoded_bytes = image.encoded_size();
    auto result = mcp::ToolResult::structured(mcp::Json::object());
    const auto materialize = elapsed_us([&] {
        std::vector<mcp::Content> contents;
        contents.emplace_back(std::move(image));
        result = mcp::ToolResult::from_content(std::move(contents));
    });
    const auto project = elapsed_us([&] { (void)result.json(); });
    std::string wire;
    const auto serialize = elapsed_us([&] { wire = result.json().dump(); });
    auto parsed = mcp::Json::object();
    const auto parse = elapsed_us([&] { parsed = mcp::Json::parse(wire); });
    if (parsed != result.json()) {
        throw std::runtime_error("Serialized content did not round trip");
    }

    mcp::Server server("multimodal-benchmark", "1");
    mcp::Json request{{"jsonrpc", "2.0"}, {"id", 1}};
    mcp::Json capabilities = mcp::Json::object();
    double store_result = 0;
    double load = 0;
    if (deferred) {
        auto store = std::make_shared<mcp::TaskStore>();
        const auto task = store->create();
        const auto id = task.snapshot().at("taskId").get<std::string>();
        store_result = elapsed_us([&] {
            if (!task.complete(result)) {
                throw std::runtime_error("Could not store multimodal result");
            }
        });
        std::optional<mcp::Json> snapshot;
        load = elapsed_us([&] { snapshot = store->get(id); });
        if (!snapshot || snapshot->at("result").at("content") != parsed.at("content")) {
            throw std::runtime_error("Deferred content did not round trip");
        }
        server.enable_tasks(std::move(store));
        request["method"] = "tasks/get";
        request["params"]["taskId"] = id;
        capabilities["extensions"]["io.modelcontextprotocol/tasks"] = mcp::Json::object();
    } else {
        server.add_raw_tool("capture", "", {{"type", "object"}},
                            [&](const mcp::Json &) { return result; });
        request["method"] = "tools/call";
        request["params"]["name"] = "capture";
    }
    request["params"]["_meta"] = {
        {"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
        {"io.modelcontextprotocol/clientCapabilities", std::move(capabilities)}};
    std::istringstream input(request.dump() + '\n');
    std::ostringstream output;
    const auto stdio = elapsed_us([&] {
        if (mcp::run_stdio(server, input, output,
                           {.max_response_bytes = 8 * 1024 * 1024}) != 0) {
            throw std::runtime_error("Multimodal stdio exchange failed");
        }
    });
    const auto envelope = mcp::Json::parse(output.view());
    const auto &response = envelope.at("result");
    const auto &payload = deferred ? response.at("result") : response;
    if (payload.at("content") != parsed.at("content")) {
        throw std::runtime_error("Transport content did not round trip");
    }
#ifdef MCP_BENCH_ALLOCATIONS
    std::size_t allocations = 0;
    std::size_t allocated_bytes = 0;
    benchmark_allocations::end(allocations, allocated_bytes);
#endif
    std::cout << (deferred ? "deferred" : "immediate") << ',' << bytes << ',' << encoded_bytes << ',' << wire.size() << ','
              << encode << ',' << decode << ',' << materialize << ',' << project << ',' << serialize
              << ',' << parse << ',' << stdio << ',' << store_result << ',' << load;
#ifdef MCP_BENCH_ALLOCATIONS
    std::cout << ',' << allocations << ',' << allocated_bytes;
#endif
    std::cout << '\n';
}
} // namespace

int main(int argc, char **argv) {
    try {
        if (argc != 3) {
            throw std::invalid_argument("Usage: mcp_multimodal_bench binary_bytes immediate|deferred");
        }
        const std::string_view count = argv[1];
        const auto end = count.data() + count.size();
        std::size_t bytes = 0;
        const auto parsed = std::from_chars(count.data(), end, bytes);
        if (parsed.ec != std::errc{} || parsed.ptr != end || bytes == 0 || bytes > 4 * 1024 * 1024) {
            throw std::invalid_argument("Use a binary payload between 1 byte and 4 MiB");
        }
        const std::string_view mode = argv[2];
        if (mode != "immediate" && mode != "deferred") {
            throw std::invalid_argument("Unknown multimodal mode");
        }
        std::cout << "mode,binary_bytes,base64_bytes,wire_bytes,encode_us,decode_us,"
                     "materialize_us,project_us,serialize_us,parse_us,stdio_us,task_store_us,task_load_us";
#ifdef MCP_BENCH_ALLOCATIONS
        std::cout << ",cpp_allocations,cpp_allocated_bytes";
#endif
        std::cout << '\n';
        run(bytes, mode == "deferred");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
