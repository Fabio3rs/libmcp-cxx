#if defined(MCP_BENCH_HTTP)
#include <mcp/http.hpp>
#else
#include <mcp/stdio.hpp>
#endif

#include <cstddef>
#include <iostream>
#include <memory>
#include <vector>

namespace {
#if defined(MCP_BENCH_HTTP)
int serve(std::shared_ptr<mcp::Server> server) {
    httplib::Server listener;
    listener.new_task_queue = [] { return new httplib::ThreadPool(8); };
    listener.set_tcp_nodelay(true);
    listener.set_keep_alive_max_count(10000);

    mcp::HttpOptions options;
#if defined(MCP_BENCH_AUTH)
    options.authenticate = [](const httplib::Request &request)
        -> std::optional<mcp::AuthContext> {
        if (request.get_header_value("Authorization") != "Bearer loopback-profile") {
            return std::nullopt;
        }
        return mcp::AuthContext{.subject = "benchmark", .issuer = "local-fixture"};
    };
#else
    options.access = mcp::HttpOptions::Access::InsecureLocalDevelopment;
#endif
    mcp::HttpTransport(server, std::move(options)).mount(listener);
    const auto port = listener.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        return 1;
    }
    std::cout << port << std::endl;
    return listener.listen_after_bind() ? 0 : 1;
}
#endif
} // namespace

int main() {
    auto server = std::make_shared<mcp::Server>("profile benchmark", "1");
#if defined(MCP_BENCH_RAW)
    for (const auto *name : {"probe", "other"}) {
        server->add_raw_tool(name, "", mcp::arguments().schema(),
            [](const mcp::Json &) {
                return mcp::ToolResult::structured(42, mcp::ProtocolVersion::v2026_07_28);
            }, mcp::Json{{"type", "integer"}});
    }
#else
    server->tool("other", mcp::args(), [] { return 42; });
#if defined(MCP_BENCH_TASKS)
    server->enable_tasks(std::make_shared<mcp::TaskStore>());
    server->add_task_tool("probe", "", mcp::arguments().schema(),
        [](mcp::TaskHandle task, const mcp::RequestContext &, const mcp::Json &) {
            if (!task.complete(mcp::ToolResult::structured(
                    42, mcp::ProtocolVersion::v2026_07_28))) {
                throw std::runtime_error("benchmark task completion failed");
            }
        });
#elif defined(MCP_BENCH_MULTIMODAL)
    server->tool("probe", mcp::args(), [] {
        // Synthetic bytes model the transport cost of a screenshot.
        std::vector<std::byte> bytes(64 * 1024, std::byte{42});
        return mcp::multimodal_result(42).image(bytes, "image/png");
    });
#else
    server->tool("probe", mcp::args(), [] { return 42; });
#endif
#endif

#if defined(MCP_BENCH_SUBSCRIPTIONS)
    server->enable_subscriptions();
#endif
#if defined(MCP_BENCH_HTTP)
    return serve(std::move(server));
#else
    return mcp::run_stdio(*server, std::cin, std::cout);
#endif
}
