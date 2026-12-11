#include "client_tools.hpp"

#include <mcp/http.hpp>

#include <charconv>
#include <chrono>
#include <string_view>

int main(int argc, char **argv) {
    const bool async = argc == 3 && std::string_view(argv[2]) == "--async";
    if (argc != 2 && !async) {
        std::cerr << "Usage: mcp_http_client_demo PORT [--async]\n";
        return 2;
    }
    const std::string_view argument(argv[1]);
    int port = 0;
    const auto [end, error] = std::from_chars(
        argument.data(), argument.data() + argument.size(), port);
    if (error != std::errc{} || end != argument.data() + argument.size() ||
        port <= 0 || port > 65535) {
        std::cerr << "Invalid TCP port\n";
        return 2;
    }
    try {
        using namespace std::chrono_literals;
        if (async) {
            mcp::HttpClientTransport transport([port] {
                auto connection =
                    std::make_unique<httplib::Client>("127.0.0.1", port);
                connection->set_connection_timeout(5s);
                connection->set_read_timeout(5s);
                return connection;
            });
            mcp::Client client(transport.transport());
            (void)client.connect_auto("parallel-demo", "1");
            auto first = client.call_async("sum", {{"a", 20}, {"b", 22}},
                                           {.timeout = 5s});
            auto second =
                client.call_async("sum", {{"a", 7}, {"b", 8}}, {.timeout = 5s});
            const auto value = [](std::future<mcp::Json> &call) {
                const auto content = call.get().at("structuredContent");
                return (content.is_object() ? content.at("value") : content)
                    .get<int>();
            };
            if (value(second) != 15 || value(first) != 42) {
                throw std::runtime_error(
                    "Asynchronous MCP results did not match");
            }
            if (!client.close()) {
                throw std::runtime_error("MCP HTTP shutdown timed out");
            }
            return 0;
        }
        httplib::Client http("127.0.0.1", port);
        http.set_connection_timeout(5s);
        http.set_read_timeout(5s);
        http.set_write_timeout(5s);
        http.set_keep_alive(true);
        mcp::HttpClientTransport transport(http);
        run_sum_client(transport.transport());
        transport.close();
        transport.close();
        return 0;
    } catch (const std::exception &failure) {
        std::cerr << failure.what() << '\n';
        return 1;
    }
}
