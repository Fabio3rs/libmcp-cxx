#include <mcp/http.hpp>

#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>

namespace {

void test_finite_event_stream() {
    using namespace std::chrono_literals;
    httplib::Server http;
    std::atomic_bool acknowledged = false;
    http.Post("/mcp", [&](const httplib::Request& request, httplib::Response& response) {
        const auto message = mcp::parse_message(request.body);
        const auto method = message.value("method", "");
        if (message.contains("result")) {
            acknowledged = message.value("id", "") == "server-ping" && message["result"].is_object();
        }
        if (method == "notifications/initialized" || message.contains("result")) {
            response.status = 202;
            return;
        }
        mcp::Json result = mcp::Json::object();
        std::string stream;
        const auto event = [&](const mcp::Json& payload) { stream += "data: " + payload.dump() + "\r\n\r\n"; };
        const mcp::Json notification{{"jsonrpc", "2.0"}, {"method", "notifications/message"}};
        event(notification);
        if (method == "initialize") {
            event({{"jsonrpc", "2.0"}, {"id", "server-ping"}, {"method", "ping"}});
            result = {{"protocolVersion", mcp::protocol_version}, {"capabilities", mcp::Json::object()},
                      {"serverInfo", {{"name", "sse-test"}, {"version", "1"}}}};
        }
        const mcp::Json final{{"jsonrpc", "2.0"}, {"id", message["id"]}, {"result", std::move(result)}};
        if (message["id"] == 3) {
            stream += "data: " + final.dump(); // EOF before the final event terminator.
        } else {
            event(final);
            event(notification);
            if (message["id"] == 4) stream += "data: {\r\n\r\n";
        }
        response.set_content(std::move(stream), "text/event-stream");
    });
    const auto port = http.bind_to_any_port("127.0.0.1");
    if (port <= 0) throw std::runtime_error("Could not bind the SSE test listener");
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback stop_listener(stop, [&] { http.stop(); });
        http.listen_after_bind();
    });
    httplib::Client connection("127.0.0.1", port);
    connection.set_connection_timeout(3s);
    connection.set_read_timeout(5s);
    mcp::HttpClientTransport remote(connection);
    mcp::Client client(remote.transport());
    (void)client.initialize("sse-client", "1");
    if (!acknowledged) throw std::runtime_error("Client did not answer the server ping");
    client.ping();
    bool incomplete_rejected = false;
    try {
        client.ping();
    } catch (const mcp::CallError& error) {
        incomplete_rejected = error.kind() == mcp::CallError::Kind::transport &&
                              std::string_view(error.what()) == "MCP server closed the transport";
    }
    if (!incomplete_rejected) throw std::runtime_error("Client accepted an incomplete final SSE event");
    auto wire = remote.transport();
    const auto ping = [](int id) {
        return mcp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"method", "ping"}};
    };
    bool malformed_rejected = false;
    try {
        wire.send(ping(4), std::nullopt);
    } catch (const mcp::ParseError&) {
        malformed_rejected = true;
    }
    if (!malformed_rejected) throw std::runtime_error("Client accepted a malformed SSE event");
    if (wire.receive()) throw std::runtime_error("Malformed SSE response left events queued");
    wire.send(ping(5), std::nullopt);
    (void)wire.receive(); // Notification before the result.
    const auto reply = wire.receive();
    if (!reply || reply->value("id", 0) != 5)
        throw std::runtime_error("HTTP transport did not deliver the next SSE response");
}

} // namespace

int main(int argc, char** argv) {
    using namespace std::chrono_literals;
    try {
        if (argc == 2 && std::string_view(argv[1]) == "sse") {
            test_finite_event_stream();
            return 0;
        }
        auto server = std::make_shared<mcp::Server>("session-ttl", "1");
        server->tool("bad_text", mcp::args(), [] {
            return mcp::ToolResult::text(std::string(1, char(0xff)));
        });
        server->tool("slow", mcp::args(), [] {
            std::this_thread::sleep_for(1100ms);
            return 42;
        });
        httplib::Server http;
        mcp::HttpTransport transport(server, {.session_ttl = 1s});
        transport.mount(http);
        std::atomic_bool generated_session = false;
        auto invalid_server = std::make_shared<mcp::Server>(std::string(1, char(0xff)), "1");
        mcp::HttpTransport invalid_transport(invalid_server, {.session_id_generator = [&] {
            generated_session = true;
            return std::string("invalid-server-session");
        }});
        invalid_transport.mount(http, "/invalid");
        const auto port = http.bind_to_any_port("127.0.0.1");
        if (port <= 0) throw std::runtime_error("Could not bind the HTTP test listener");
        std::jthread listener([&](std::stop_token stop) {
            std::stop_callback stop_listener(stop, [&] { http.stop(); });
            http.listen_after_bind();
        });

        httplib::Client connection("127.0.0.1", port);
        connection.set_connection_timeout(3s);
        connection.set_read_timeout(5s);
        mcp::HttpClientTransport invalid_remote(connection, {.path = "/invalid"});
        mcp::Client invalid_client(invalid_remote.transport());
        bool invalid_initialize = false;
        try {
            (void)invalid_client.initialize("session-test", "1");
        } catch (const mcp::CallError& error) {
            invalid_initialize = error.kind() == mcp::CallError::Kind::rpc && error.code() == -32603;
        }
        if (!invalid_initialize || generated_session)
            throw std::runtime_error("HTTP allocated a session or lost the initialize serialization error");
        mcp::HttpClientTransport remote(connection);
        mcp::Client client(remote.transport());
        (void)client.initialize("session-test", "1");
        bool bad_output_rejected = false;
        try {
            (void)client.call_dynamic("bad_text");
        } catch (const mcp::CallError& error) {
            bad_output_rejected = error.kind() == mcp::CallError::Kind::rpc && error.code() == -32603;
        }
        if (!bad_output_rejected) throw std::runtime_error("HTTP did not return a JSON-RPC serialization error");
        client.ping();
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
