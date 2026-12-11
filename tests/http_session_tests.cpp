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
        std::promise<void> parallel_started;
        server->add_tool("await_parallel", "", mcp::arguments(),
                         [&](const mcp::RequestContext &context) {
                             parallel_started.set_value();
                             std::condition_variable_any changed;
                             std::mutex mutex;
                             std::unique_lock lock(mutex);
                             changed.wait_for(lock, context.stop_token, 4s,
                                              [] { return false; });
                             return 0;
                         });
        std::promise<void> shutdown_started;
        server->add_tool("await_shutdown", "", mcp::arguments(),
                         [&](const mcp::RequestContext &context) {
                             shutdown_started.set_value();
                             std::condition_variable_any changed;
                             std::mutex mutex;
                             std::unique_lock lock(mutex);
                             changed.wait_for(lock, context.stop_token, 4s,
                                              [] { return false; });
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
        server->prompt("restricted", "Restricted prompt", mcp::args(),
                       [] { return mcp::PromptResult{}; }, {"catalog:read"});
        server->add_resource(
            {.uri = "memory://restricted", .name = "Restricted resource"},
            [](const mcp::RequestContext &) {
                return std::vector<mcp::ResourceContents>{};
            },
            {"catalog:read"});
        httplib::Server http;
        mcp::HttpTransport transport(
            server,
            {.access = mcp::HttpOptions::Access::InsecureLocalDevelopment,
             .session_ttl = 1s});
        transport.mount(http);
        std::atomic_bool generated_session = false;
        auto invalid_server =
            std::make_shared<mcp::Server>(std::string(1, char(0xff)), "1");
        mcp::HttpTransport invalid_transport(
            invalid_server,
            {.access = mcp::HttpOptions::Access::InsecureLocalDevelopment,
             .session_id_generator = [&] {
                 generated_session = true;
                 return std::string("invalid-server-session");
             }});
        invalid_transport.mount(http, "/invalid");
        mcp::HttpOptions protected_options;
        protected_options.authenticate = [](const httplib::Request &request)
            -> std::optional<mcp::AuthContext> {
            const auto token = request.get_header_value("Authorization");
            if (token == "Bearer expired") {
                return mcp::AuthContext{
                    .subject = "expired",
                    .issuer = "fixture",
                    .scopes = {},
                    .expires_at = std::chrono::system_clock::now() - 1s};
            }
            if (token == "Bearer alice" || token == "Bearer bob") {
                return mcp::AuthContext{
                    .subject = token.substr(7),
                    .issuer = "fixture",
                    .scopes = token == "Bearer alice"
                                  ? std::vector<std::string>{"catalog:read"}
                                  : std::vector<std::string>{}};
            }
            return std::nullopt;
        };
        auto proxy_options = protected_options;
        proxy_options.access = mcp::HttpOptions::Access::Remote;
        proxy_options.tls = mcp::HttpOptions::TlsDeployment::trusted_proxy;
        proxy_options.allowed_hosts = {"mcp.example.test"};
        proxy_options.trusted_proxy_peers = {"127.0.0.1"};
        mcp::HttpTransport proxy_transport(server, proxy_options);
        proxy_transport.mount(http, "/proxy");
        proxy_options.trusted_proxy_peers = {"::1"};
        mcp::HttpTransport untrusted_proxy_transport(server, proxy_options);
        untrusted_proxy_transport.mount(http, "/untrusted-proxy");
        mcp::HttpTransport protected_transport(server,
                                               std::move(protected_options));
        protected_transport.mount(http, "/protected");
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
        const auto denied = connection.Get("/protected");
        const auto bad_origin = connection.Get(
            "/protected",
            httplib::Headers{{"Authorization", "Bearer alice"},
                             {"Origin", "https://invalid.example"}});
        const auto bad_host = connection.Get(
            "/protected", httplib::Headers{{"Authorization", "Bearer alice"},
                                           {"Host", "invalid.example"}});
        if (!denied || denied->status != 401 || !bad_origin ||
            bad_origin->status != 403 || !bad_host || bad_host->status != 403) {
            throw std::runtime_error("HTTP authentication policy failed");
        }
        const auto expired_credential = connection.Get(
            "/protected",
            httplib::Headers{{"Authorization", "Bearer expired"}});
        const auto invalid = connection.Get(
            "/protected",
            httplib::Headers{{"Authorization", "Bearer invalid"}});
        const httplib::Headers proxy_headers{{"Authorization", "Bearer alice"},
                                             {"Host", "mcp.example.test"}};
        const auto via_proxy = connection.Options("/proxy", proxy_headers);
        const auto untrusted =
            connection.Options("/untrusted-proxy", proxy_headers);
        auto forwarded_headers = proxy_headers;
        forwarded_headers.emplace("X-Forwarded-For", "127.0.0.1");
        const auto rewritten = connection.Options("/proxy", forwarded_headers);
        if (!expired_credential || expired_credential->status != 401 ||
            !invalid || invalid->status != 401 || !via_proxy ||
            via_proxy->status != 405 || !untrusted ||
            untrusted->status != 403 || !rewritten ||
            rewritten->status != 403) {
            throw std::runtime_error("HTTP credential or proxy policy failed");
        }

        const auto catalog = [&](std::string token, std::string method) {
            httplib::Headers headers{
                {"Authorization", "Bearer " + token},
                {"Accept", "application/json, text/event-stream"},
                {"MCP-Protocol-Version", "2026-07-28"},
                {"Mcp-Method", method}};
            const auto reply = connection.Post(
                "/protected", headers,
                mcp::Json{{"jsonrpc", "2.0"},
                          {"id", 1},
                          {"method", method},
                          {"params",
                           {{"_meta",
                             {{"io.modelcontextprotocol/protocolVersion",
                               "2026-07-28"},
                              {"io.modelcontextprotocol/clientInfo",
                               {{"name", "test"}, {"version", "1"}}},
                              {"io.modelcontextprotocol/clientCapabilities",
                               mcp::Json::object()}}}}}}
                    .dump(),
                "application/json");
            if (!reply || reply->status != 200) {
                throw std::runtime_error("Authenticated catalog failed");
            }
            return mcp::Json::parse(reply->body).at("result");
        };
        if (catalog("alice", "prompts/list").at("prompts").size() != 1 ||
            !catalog("bob", "prompts/list").at("prompts").empty() ||
            catalog("alice", "resources/list").at("resources").size() !=
                catalog("bob", "resources/list").at("resources").size() + 1) {
            throw std::runtime_error(
                "Scoped catalogs exposed restricted entries");
        }
        const auto opened = connection.Post(
            "/protected",
            httplib::Headers{{"Authorization", "Bearer alice"},
                             {"Accept", "application/json, text/event-stream"}},
            R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"test","version":"1"}}})",
            "application/json");
        if (!opened || opened->status != 200 ||
            !opened->has_header("Mcp-Session-Id")) {
            throw std::runtime_error("Authenticated initialize failed");
        }
        const auto session = opened->get_header_value("Mcp-Session-Id");
        const auto cross_identity = connection.Delete(
            "/protected", httplib::Headers{{"Authorization", "Bearer bob"},
                                           {"Mcp-Session-Id", session}});
        const auto owner = connection.Delete(
            "/protected", httplib::Headers{{"Authorization", "Bearer alice"},
                                           {"Mcp-Session-Id", session}});
        if (!cross_identity || cross_identity->status != 404 || !owner ||
            owner->status != 204) {
            throw std::runtime_error("HTTP session identity isolation failed");
        }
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
        const auto controlled_call = [&](const mcp::CallOptions &options,
                                         mcp::CallError::Kind expected) {
            try {
                (void)modern.call_dynamic("slow", mcp::Json::object(), options);
            } catch (const mcp::CallError &error) {
                if (error.kind() == expected) {
                    return;
                }
                throw;
            }
            throw std::runtime_error("Controlled call unexpectedly completed");
        };
        const auto before_timeout = std::chrono::steady_clock::now();
        controlled_call({.timeout = 50ms}, mcp::CallError::Kind::timeout);
        if (std::chrono::steady_clock::now() - before_timeout >= 900ms) {
            throw std::runtime_error(
                "Call deadline did not interrupt the HTTP response");
        }

        std::stop_source stop;
        std::jthread canceller([&] {
            std::this_thread::sleep_for(40ms);
            stop.request_stop();
        });
        controlled_call({.stop_token = stop.get_token()},
                        mcp::CallError::Kind::cancelled);
        if (!modern.call_dynamic("routed", args, {.timeout = 1s}).is_object()) {
            throw std::runtime_error("Unexpected result after cancellation");
        }
        mcp::HttpClientTransport parallel_transport(
            [port] {
                return std::make_unique<httplib::Client>("127.0.0.1", port);
            },
            {.max_async_requests = 2});
        mcp::Client parallel(parallel_transport.transport());
        (void)parallel.connect_auto("parallel", "1");
        (void)parallel.list_tools();
        std::stop_source stop_one;
        auto slow = parallel.call_async("await_parallel", mcp::Json::object(),
                                        {.stop_token = stop_one.get_token()});
        if (parallel_started.get_future().wait_for(3s) !=
            std::future_status::ready) {
            throw std::runtime_error(
                "Parallel request did not reach the server");
        }
        auto fast = parallel.call_async("routed", args, {.timeout = 500ms});
        (void)fast.get();
        if (slow.wait_for(0s) != std::future_status::timeout) {
            throw std::runtime_error(
                "Fast request did not finish before the pending request");
        }
        stop_one.request_stop();
        try {
            (void)slow.get();
            throw std::runtime_error("Parallel cancellation was ignored");
        } catch (const mcp::CallError &error) {
            if (error.kind() != mcp::CallError::Kind::cancelled) {
                throw;
            }
        }
        auto during_close = parallel.call_async("await_shutdown");
        if (shutdown_started.get_future().wait_for(3s) !=
                std::future_status::ready ||
            !parallel.close(2s) || !parallel.close(2s)) {
            throw std::runtime_error(
                "Parallel HTTP client did not close cleanly");
        }
        try {
            (void)during_close.get();
            throw std::runtime_error(
                "Shutdown did not cancel the pending call");
        } catch (const mcp::CallError &error) {
            if (error.kind() != mcp::CallError::Kind::cancelled) {
                throw;
            }
        }
        try {
            (void)parallel.call_async("routed", args);
            throw std::runtime_error("Closed client admitted another call");
        } catch (const std::logic_error &) {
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
        if (!client.close(2s)) {
            throw std::runtime_error("Legacy client did not close");
        }
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
