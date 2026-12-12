#include "client_tools.hpp"

#include <mcp/http.hpp>

#include <charconv>
#include <chrono>
#include <string_view>

int main(int argc, char **argv) {
    const bool bind_async = argc == 3 && std::string_view(argv[2]) == "--bind-async";
    const bool async = bind_async ||
                       (argc == 3 && std::string_view(argv[2]) == "--async");
    const bool listen = argc == 3 && std::string_view(argv[2]) == "--listen";
    if (argc != 2 && !async && !listen) {
        std::cerr << "Usage: mcp_http_client_demo PORT [--async|--bind-async|--listen]\n";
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
            if (bind_async) {
                (void)client.bind<SumInput, SumOutput>(
                    "sum", mcp::call_args::Timeout{5s});
            }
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
        if (listen) {
            mcp::Client client(transport.transport());
            (void)client.connect_auto("subscription-demo", "1");
            std::stop_source stop;
            const auto end = client.listen(
                {.tools_list_changed = true},
                [&](const mcp::SubscriptionEvent &event) {
                    if (const auto *ack =
                            std::get_if<mcp::SubscriptionAcknowledged>(&event)) {
                        if (!ack->honored.tools_list_changed) {
                            throw std::runtime_error("Server declined tools-list notifications");
                        }
                        std::cout << "Listening for tool changes" << std::endl;
                    }
                    if (std::holds_alternative<mcp::ToolsListChanged>(event)) {
                        std::cout << "Tools list changed\n";
                        stop.request_stop();
                    }
                },
                {.timeout = 10s, .stop_token = stop.get_token()});
            return end == mcp::SubscriptionEnd::stopped ? 0 : 1;
        }
        run_sum_client(transport.transport());
        transport.close();
        transport.close();
        return 0;
    } catch (const std::exception &failure) {
        std::cerr << failure.what() << '\n';
        return 1;
    }
}
