#include <mcp/http.hpp>

#include <chrono>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <stop_token>
#include <string_view>
#include <thread>

int main() {
    using namespace std::chrono_literals;
    try {
        auto server = std::make_shared<mcp::Server>("session-ttl", "1");
        server->tool("slow", mcp::args(), [] {
            std::this_thread::sleep_for(1100ms);
            return 42;
        });
        httplib::Server http;
        mcp::HttpTransport transport(server, {.session_ttl = 1s});
        transport.mount(http);
        const auto port = http.bind_to_any_port("127.0.0.1");
        if (port <= 0) throw std::runtime_error("Could not bind the HTTP test listener");
        std::jthread listener([&](std::stop_token stop) {
            std::stop_callback stop_listener(stop, [&] { http.stop(); });
            http.listen_after_bind();
        });

        httplib::Client connection("127.0.0.1", port);
        connection.set_connection_timeout(3s);
        connection.set_read_timeout(5s);
        mcp::HttpClientTransport remote(connection);
        mcp::Client client(remote.transport());
        (void)client.initialize("session-test", "1");
        const auto result = client.call_dynamic("slow");
        if (result.at("structuredContent").at("value") != 42)
            throw std::runtime_error("Slow tool did not return its result");
        client.ping();
        std::this_thread::sleep_for(1100ms);
        bool expired = false;
        try {
            client.ping();
        } catch (const mcp::CallError& error) {
            expired = error.kind() == mcp::CallError::Kind::transport &&
                      std::string_view(error.what()) == "MCP HTTP session has ended";
        }
        if (!expired) throw std::runtime_error("Session did not expire after the idle timeout");
        remote.close();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
