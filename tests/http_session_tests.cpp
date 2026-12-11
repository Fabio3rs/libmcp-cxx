#include <mcp/http.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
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
    http.Post("/mcp", [&](const httplib::Request &request,
                          httplib::Response &response) {
        const auto message = mcp::parse_message(request.body);
        const auto method = message.value("method", "");
        if (message.contains("result")) {
            acknowledged = message.value("id", "") == "server-ping" &&
                           message["result"].is_object();
        }
        if (method == "notifications/initialized" ||
            message.contains("result")) {
            response.status = 202;
            return;
        }
        mcp::Json result = mcp::Json::object();
        std::string stream;
        const auto event = [&](const mcp::Json &payload) {
            stream += "data: " + payload.dump() + "\r\n\r\n";
        };
        const mcp::Json notification{{"jsonrpc", "2.0"},
                                     {"method", "notifications/message"}};
        event(notification);
        if (method == "initialize") {
            event({{"jsonrpc", "2.0"},
                   {"id", "server-ping"},
                   {"method", "ping"}});
            result = {{"protocolVersion", mcp::protocol_version},
                      {"capabilities", mcp::Json::object()},
                      {"serverInfo", {{"name", "sse-test"}, {"version", "1"}}}};
        }
        const mcp::Json final{{"jsonrpc", "2.0"},
                              {"id", message["id"]},
                              {"result", std::move(result)}};
        if (message["id"] == 3) {
            stream += "data: " +
                      final.dump(); // EOF before the final event terminator.
        } else {
            event(final);
            event(notification);
            if (message["id"] == 4) {
                stream += "data: {\r\n\r\n";
            }
        }
        response.set_content(std::move(stream), "text/event-stream");
    });
    const auto port = http.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        throw std::runtime_error("Could not bind the SSE test listener");
    }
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
    if (!acknowledged) {
        throw std::runtime_error("Client did not answer the server ping");
    }
    client.ping();
    bool incomplete_rejected = false;
    try {
        client.ping();
    } catch (const mcp::CallError &error) {
        incomplete_rejected =
            error.kind() == mcp::CallError::Kind::transport &&
            std::string_view(error.what()) == "MCP server closed the transport";
    }
    if (!incomplete_rejected) {
        throw std::runtime_error(
            "Client accepted an incomplete final SSE event");
    }
    auto wire = remote.transport();
    const auto ping = [](int id) {
        return mcp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"method", "ping"}};
    };
    bool malformed_rejected = false;
    try {
        wire.send(ping(4), std::nullopt);
    } catch (const mcp::ParseError &) {
        malformed_rejected = true;
    }
    if (!malformed_rejected) {
        throw std::runtime_error("Client accepted a malformed SSE event");
    }
    if (wire.receive()) {
        throw std::runtime_error("Malformed SSE response left events queued");
    }
    wire.send(ping(5), std::nullopt);
    (void)wire.receive(); // Notification before the result.
    const auto reply = wire.receive();
    if (!reply || reply->value("id", 0) != 5) {
        throw std::runtime_error(
            "HTTP transport did not deliver the next SSE response");
    }
}

} // namespace

int main(int argc, char **argv) {
    using namespace std::chrono_literals;
    try {
        if (argc == 2 && std::string_view(argv[1]) == "sse") {
            test_finite_event_stream();
            return 0;
        }
        auto server = std::make_shared<mcp::Server>("session-ttl", "1");
        const auto routed_schema = mcp::Json::parse(R"({
            "type":"object","properties":{
                "context":{"type":"object","properties":{"region":{"type":"string","x-mcp-header":"Region"}}},
                "enabled":{"type":"boolean","x-mcp-header":"Enabled"},
                "index":{"type":"integer","x-mcp-header":"Index"}
            }})");
        std::atomic<int> routed_calls = 0;
        server->add_raw_tool("routed", "", routed_schema,
                             [&](const mcp::Json &) {
                                 ++routed_calls;
                                 return mcp::ToolResult::text("ok");
                             });
        auto duplicate_header = routed_schema;
        duplicate_header["properties"]["index"]["x-mcp-header"] = "REGION";
        server->add_raw_tool(
            "duplicate_header", "", duplicate_header,
            [](const mcp::Json &) { return mcp::ToolResult::text("invalid"); });
        auto ambiguous_header = routed_schema;
        ambiguous_header["allOf"] = mcp::Json::array({routed_schema});
        server->add_raw_tool(
            "ambiguous_header", "", ambiguous_header,
            [](const mcp::Json &) { return mcp::ToolResult::text("invalid"); });
        server->tool("bad_text", mcp::args(), [] {
            return mcp::ToolResult::text(std::string(1, char(0xff)));
        });
        server->tool("slow", mcp::args(), [] {
            std::this_thread::sleep_for(1100ms);
            return 42;
        });
        std::promise<void> started;
        std::promise<bool> stopped;
        server->add_tool("await_disconnect", "", mcp::arguments(),
                         [&](const mcp::RequestContext &context) {
                             started.set_value();
                             std::condition_variable_any changed;
                             std::mutex mutex;
                             std::unique_lock lock(mutex);
                             changed.wait_for(lock, context.stop_token, 4s,
                                              [] { return false; });
                             stopped.set_value(
                                 context.stop_token.stop_requested());
                             return 0;
                         });
        server->add_resource(
            {.uri = "memory://résumé", .name = "document"},
            [](const mcp::RequestContext &) {
                return std::vector<mcp::ResourceContents>{
                    mcp::BlobResourceContents{"memory://résumé", "YQ=="}};
            });
        server->enable_tasks(std::make_shared<mcp::TaskStore>());
        server->add_task_tool(
            "job", "", mcp::arguments().schema(),
            [](mcp::TaskHandle job, const mcp::RequestContext &,
               const mcp::Json &) {
                (void)job.complete(mcp::ToolResult::text("finished"));
            });
        httplib::Server http;
        mcp::HttpTransport transport(server, {.session_ttl = 1s});
        transport.mount(http);
        std::atomic_bool generated_session = false;
        auto invalid_server =
            std::make_shared<mcp::Server>(std::string(1, char(0xff)), "1");
        mcp::HttpTransport invalid_transport(
            invalid_server, {.session_id_generator = [&] {
                generated_session = true;
                return std::string("invalid-server-session");
            }});
        invalid_transport.mount(http, "/invalid");
        const auto port = http.bind_to_any_port("127.0.0.1");
        if (port <= 0) {
            throw std::runtime_error("Could not bind the HTTP test listener");
        }
        std::jthread listener([&](std::stop_token stop) {
            std::stop_callback stop_listener(stop, [&] { http.stop(); });
            http.listen_after_bind();
        });

        httplib::Client connection("127.0.0.1", port);
        connection.set_connection_timeout(3s);
        connection.set_read_timeout(5s);
        mcp::HttpClientTransport modern_remote(connection);
        mcp::Client modern(modern_remote.transport());
        const auto discovery = modern.connect_auto("http-client", "1");
        if (!discovery.at("capabilities").contains("resources") ||
            modern.read_resource("memory://résumé")
                    .at("contents")
                    .at(0)
                    .at("blob") != "YQ==") {
            throw std::runtime_error("Modern HTTP resource read failed");
        }
        const mcp::Json args{{"context", {{"region", " São Paulo "}}},
                             {"index", 42},
                             {"enabled", true}};
        (void)modern.call_dynamic("routed", args);
        (void)modern.call_dynamic("routed", {{"enabled", nullptr}});
        (void)modern.call_dynamic(
            "routed", {{"context", {{"region", "=?base64?literal?="}}}});
        const auto listing = modern.list_tools();
        for (const auto &descriptor : listing.response.at("tools")) {
            if (descriptor.at("name") == "duplicate_header" ||
                descriptor.at("name") == "ambiguous_header") {
                throw std::runtime_error(
                    "HTTP client exposed an invalid annotated tool");
            }
        }
        try {
            (void)modern.call_dynamic("routed",
                                      {{"index", 9007199254740992LL}});
            throw std::runtime_error(
                "HTTP client sent an unsafe integer header");
        } catch (const mcp::CallError &error) {
            if (error.kind() != mcp::CallError::Kind::binding) {
                throw;
            }
        }
        httplib::Headers headers{
            {"Accept", "application/json, text/event-stream"},
            {"MCP-Protocol-Version", "2026-07-28"},
            {"Mcp-Method", "tools/call"},
            {"Mcp-Name", "routed"},
            {"Mcp-Param-Enabled", "true"},
            {"Mcp-Param-Index", "42"}};
        const mcp::Json metadata{
            {"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
            {"io.modelcontextprotocol/clientCapabilities",
             mcp::Json::object()}};
        const mcp::Json call{
            {"jsonrpc", "2.0"},
            {"id", 1},
            {"method", "tools/call"},
            {"params",
             {{"name", "routed"}, {"_meta", metadata}, {"arguments", args}}}};
        for (const auto &region : {"", "wrong", "=?base64?broken?="}) {
            auto mismatched = headers;
            if (*region) {
                mismatched.emplace("mcp-param-region", region);
            }
            const auto response = connection.Post(
                "/mcp", mismatched, call.dump(), "application/json");
            if (!response || response->status != 400 ||
                mcp::parse_message(response->body).at("error").at("code") !=
                    -32020) {
                throw std::runtime_error(
                    "HTTP server accepted an inconsistent parameter header");
            }
        }
        auto duplicate_version = headers;
        duplicate_version.emplace("Mcp-Param-Region",
                                  "=?base64?IFPDo28gUGF1bG8g?=");
        duplicate_version.emplace("MCP-Protocol-Version", "2026-07-28");
        const auto duplicate = connection.Post("/mcp", duplicate_version,
                                               call.dump(), "application/json");
        if (!duplicate || duplicate->status != 400 ||
            mcp::parse_message(duplicate->body).at("error").at("code") !=
                -32020) {
            throw std::runtime_error("Duplicate modern protocol version did "
                                     "not produce a header mismatch");
        }
        if (routed_calls != 3) {
            throw std::runtime_error(
                "Unexpected number of annotated tool executions");
        }
        const auto job = modern.call_with_tasks("job");
        if (modern.get_task(job.at("taskId").get<std::string>()).at("status") !=
            "completed") {
            throw std::runtime_error("Modern HTTP task polling failed");
        }
        auto active = std::async(std::launch::async, [&] {
            try {
                (void)modern.call_dynamic("await_disconnect");
            } catch (const mcp::CallError &failure) {
                return failure.kind() == mcp::CallError::Kind::transport;
            }
            return false;
        });
        if (started.get_future().wait_for(3s) != std::future_status::ready) {
            throw std::runtime_error(
                "Modern HTTP call never reached the callback");
        }
        modern_remote.cancel_in_flight();
        if (!active.get() || !stopped.get_future().get()) {
            throw std::runtime_error(
                "HTTP disconnect did not cancel the in-flight request");
        }
        mcp::HttpClientTransport invalid_remote(connection,
                                                {.path = "/invalid"});
        mcp::Client invalid_client(invalid_remote.transport());
        bool invalid_initialize = false;
        try {
            (void)invalid_client.initialize("session-test", "1");
        } catch (const mcp::CallError &error) {
            invalid_initialize = error.kind() == mcp::CallError::Kind::rpc &&
                                 error.code() == -32603;
        }
        if (!invalid_initialize || generated_session) {
            throw std::runtime_error("HTTP allocated a session or lost the "
                                     "initialize serialization error");
        }
        mcp::HttpClientTransport remote(connection);
        mcp::Client client(remote.transport());
        (void)client.initialize("session-test", "1");
        bool bad_output_rejected = false;
        try {
            (void)client.call_dynamic("bad_text");
        } catch (const mcp::CallError &error) {
            bad_output_rejected = error.kind() == mcp::CallError::Kind::rpc &&
                                  error.code() == -32603;
        }
        if (!bad_output_rejected) {
            throw std::runtime_error(
                "HTTP did not return a JSON-RPC serialization error");
        }
        client.ping();
        const auto result = client.call_dynamic("slow");
        if (result.at("structuredContent").at("value") != 42) {
            throw std::runtime_error("Slow tool did not return its result");
        }
        client.ping();
        std::this_thread::sleep_for(1100ms);
        bool expired = false;
        try {
            client.ping();
        } catch (const mcp::CallError &error) {
            expired =
                error.kind() == mcp::CallError::Kind::transport &&
                std::string_view(error.what()) == "MCP HTTP session has ended";
        }
        if (!expired) {
            throw std::runtime_error(
                "Session did not expire after the idle timeout");
        }
        remote.close();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
