#include "tools.hpp"

#include <httplib.h>
#include <mcp/http.hpp>

#include <charconv>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

int main(int argc, char **argv) {
    int port = 8080;
    if (argc > 3) {
        std::cerr << "Usage: mcp_http_server [port, 0 selects a free port] "
                     "[MCP path]\n";
        return 2;
    }
    if (argc >= 2) {
        const std::string_view argument(argv[1]);
        const auto [end, error] = std::from_chars(
            argument.data(), argument.data() + argument.size(), port);
        if (error != std::errc{} || end != argument.data() + argument.size() ||
            port < 0 || port > 65535) {
            std::cerr << "Invalid TCP port\n";
            return 2;
        }
    }
    try {
        auto rpc = std::make_shared<mcp::Server>(
            "typed-http-prototype", "0.1.0",
            mcp::server_args::Title{"Typed HTTP prototype"},
            mcp::server_args::Instructions{demo::instructions});
        demo::register_tools(*rpc);
        httplib::Server http;
        http.set_read_timeout(5, 0);
        http.set_write_timeout(5, 0);
        http.Get("/health", [](const httplib::Request &,
                               httplib::Response &response) {
            response.set_content(R"({"status":"ok"})", "application/json");
        });
        if (port == 0) {
            port = http.bind_to_any_port("127.0.0.1");
            if (port <= 0) {
                std::cerr << "Could not bind a loopback port\n";
                return 1;
            }
        } else if (!http.bind_to_port("127.0.0.1", port)) {
            std::cerr << "Could not bind requested loopback port\n";
            return 1;
        }
        const auto authority = ":" + std::to_string(port);
        mcp::HttpTransport transport(
            rpc, {.access = mcp::HttpOptions::Access::InsecureLocalDevelopment,
                  .allowed_origins = {"http://127.0.0.1" + authority,
                                      "http://localhost" + authority}});
        transport.mount(http, argc == 3 ? std::string{argv[2]} : "/mcp");
        std::cerr << "MCP_HTTP_PORT=" << port << '\n' << std::flush;
        return http.listen_after_bind() ? 0 : 1;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
