#include <mcp/server.hpp>
#include <mcp/stdio.hpp>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <sstream>

namespace {
int checks = 0;
void check(bool value, const char* message) {
    ++checks;
    if (!value) throw std::runtime_error(message);
}
mcp::Json request(std::string method, mcp::Json params = mcp::Json::object()) {
    return {{"jsonrpc", "2.0"}, {"id", 1}, {"method", std::move(method)}, {"params", std::move(params)}};
}
void ready(mcp::Server& server, mcp::Session& session) {
    auto init = server.dispatch(session, request("initialize", {{"protocolVersion", "future-version"},
        {"capabilities", mcp::Json::object()}, {"clientInfo", {{"name", "test"}, {"version", "1"}}}}));
    check((*init)["result"]["protocolVersion"] == mcp::protocol_version, "version negotiation");
    check(!server.dispatch(session, {{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}), "notification response");
}
}

int main() {
    try {
        mcp::Server server{"test", "1"};
        int called = 0;
        server.add_tool("small", "bounded integer", mcp::arguments(mcp::arg<std::uint8_t>("n").maximum(240)),
            [&](std::uint8_t value) { ++called; return value; });
        server.add_tool("fail", "sanitized unexpected exception", mcp::arguments(), []() -> int {
            throw std::runtime_error("private secret must not leak");
        });
        server.add_tool("void", "void result", mcp::arguments(), [] {});
        server.add_tool("business", "intentional useful failure", mcp::arguments(), []() -> int {
            throw mcp::ToolError("Choose a smaller value");
        });
        bool duplicate = false;
        try { server.add_tool("small", "", mcp::arguments(), [] { return 1; }); }
        catch (const std::invalid_argument&) { duplicate = true; }
        check(duplicate, "duplicate registration");
        mcp::Session session;
        check((*server.dispatch(session, request("tools/list")))["error"]["code"] == -32002, "before init");
        check((*server.dispatch(session, request("ping")))["result"].empty(), "ping");
        ready(server, session);
        check((*server.dispatch(session, request("tools/list")))["result"]["tools"].size() == 4, "list size");
        auto call = [&](const mcp::Json& args) {
            return *server.dispatch(session, request("tools/call", {{"name", "small"}, {"arguments", args}}));
        };
        auto result = call({{"n", 240}});
        check(result["result"]["structuredContent"]["value"] == 240, "typed call");
        check(mcp::Json::parse(result["result"]["content"][0]["text"].get<std::string>()) ==
              result["result"]["structuredContent"], "text mirrors structured output");
        for (const mcp::Json bad : {mcp::Json(-1), mcp::Json(241), mcp::Json(256), mcp::Json(1.1), mcp::Json(true), mcp::Json("7")})
            check(call({{"n", bad}})["result"]["isError"] == true, "bad numeric value accepted");
        check(call({{"n", 1}, {"extra", false}})["result"]["isError"] == true, "unknown field");
        check(called == 1, "callback executed for invalid input");
        auto notification = request("tools/call", {{"name", "small"}, {"arguments", {{"n", 1}}}});
        notification.erase("id");
        check(!server.dispatch(session, notification) && called == 1, "notification invoked callback");
        check((*server.dispatch(session, request("tools/call", {{"name", "missing"}})))["error"]["code"] == -32602, "unknown tool");
        check((*server.dispatch(session, request("unknown")))["error"]["code"] == -32601, "unknown method");
        auto secret = *server.dispatch(session, request("tools/call", {{"name", "fail"}}));
        check(secret["result"]["isError"] == true && secret.dump().find("private secret") == std::string::npos, "exception privacy");
        auto business = *server.dispatch(session, request("tools/call", {{"name", "business"}}));
        check(business["result"]["isError"] == true && business.dump().find("smaller") != std::string::npos, "tool error");
        check((*server.dispatch(session, request("tools/call", {{"name", "void"}})))["result"]["structuredContent"].is_object(), "void output");
        check((*server.dispatch(session, mcp::Json::array()))["error"]["code"] == -32600, "batch accepted");
        auto null_id = request("ping"); null_id["id"] = nullptr;
        check((*server.dispatch(session, null_id))["error"]["code"] == -32600, "null id accepted");
        check(!server.dispatch(session, {{"jsonrpc", "2.0"}, {"id", 99}, {"result", mcp::Json::object()}}), "response to response");
        bool sealed = false;
        try { server.add_tool("late", "", mcp::arguments(), [] { return 1; }); }
        catch (const std::logic_error&) { sealed = true; }
        check(sealed, "registry not frozen");
        for (const auto& malformed : {std::string("{\"x\":1,\"x\":2}"), std::string(80, '[') + "0" + std::string(80, ']')}) {
            bool rejected = false;
            try { (void)mcp::parse_message(malformed); } catch (const mcp::ParseError&) { rejected = true; }
            check(rejected, "duplicate or depth violation accepted");
        }
        std::istringstream input(std::string(200, 'x') + "\n{bad}\n{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"ping\"}\n");
        std::ostringstream output;
        check(mcp::run_stdio(server, input, output, {.max_message_bytes = 100}) == 0, "stdio return");
        std::istringstream lines(output.str()); std::string line;
        std::getline(lines, line); check(mcp::Json::parse(line)["error"]["code"] == -32600, "oversize response");
        std::getline(lines, line); check(mcp::Json::parse(line)["error"]["code"] == -32700, "parse response");
        std::getline(lines, line); check(mcp::Json::parse(line)["id"] == 7, "stdio recovery");
        std::cout << "protocol: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "protocol test failed: " << e.what() << '\n';
        return 1;
    }
}
