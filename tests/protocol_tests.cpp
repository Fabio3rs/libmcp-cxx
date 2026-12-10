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

int named_add(const int& left, int&& right) noexcept {
    return left + right;
}

struct Counter {
    int total = 0;
    int add(int delta) & noexcept { return total += delta; }
};

struct Overloaded {
    int operator()(int value) const { return value; }
    int operator()(int a, int b) const { return a + b; }
};

template<class F, std::size_t N>
concept AcceptsNamedTool = requires(mcp::Server& server, const mcp::argument_names<N>& names, F&& callback) {
    server.tool("inferred", names, std::forward<F>(callback));
};

static_assert(mcp::function_traits<decltype(named_add)>::is_noexcept);
static_assert(mcp::function_traits<decltype(&Counter::add)>::arity == 1);
static_assert(std::same_as<mcp::function_traits<decltype(&Counter::add)>::class_type, Counter>);
static_assert(std::same_as<mcp::callable_traits<decltype(named_add)>::parameter_types,
                           mcp::type_list<const int&, int&&>>);
static_assert(AcceptsNamedTool<decltype(named_add)&, 2>);
static_assert(!AcceptsNamedTool<decltype(named_add)&, 1>);
static_assert(!AcceptsNamedTool<Overloaded, 1>);
static_assert(!AcceptsNamedTool<decltype([](auto) {}), 1>);
static_assert(!AcceptsNamedTool<decltype([](int&) {}), 1>);

void test_inferred_tools() {
    Counter borrowed;
    mcp::Server server{"inferred", "1"};
    bool null_receiver_rejected = false;
    try {
        server.tool("null", "", mcp::args("delta"), std::unique_ptr<Counter>{}, &Counter::add);
    } catch (const std::invalid_argument&) {
        null_receiver_rejected = true;
    }
    check(null_receiver_rejected, "inferred member registration rejects a null receiver");
    bool null_callback_rejected = false;
    try {
        server.tool("null", mcp::args("left", "right"), static_cast<decltype(&named_add)>(nullptr));
    } catch (const std::invalid_argument&) {
        null_callback_rejected = true;
    }
    check(null_callback_rejected, "inferred function registration rejects a null callback");
    server.tool("sum", mcp::args(std::string("left"), "right"), named_add);
    server.tool("owned", "Own the receiver", mcp::args("delta"), std::make_unique<Counter>(), &Counter::add);
    server.tool("borrowed", "Borrow the receiver", mcp::args("delta"), std::ref(borrowed), &Counter::add);
    server.tool("pointer", mcp::args("left", "right"), &named_add);
    server.tool("move_only", mcp::args("delta"),
                [counter = std::make_unique<Counter>()](int delta) { return counter->add(delta); });
    server.add_tool("overloaded", "", mcp::arguments(mcp::arg<int>("value")), Overloaded{});
    server.add_tool("generic", "", mcp::arguments(mcp::arg<int>("value")), [](auto value) { return value; });

    mcp::Session session;
    ready(server, session);
    const auto invoke = [&](std::string name, mcp::Json arguments) {
        const auto response = server.dispatch(session,
            request("tools/call", {{"name", std::move(name)}, {"arguments", std::move(arguments)}}));
        return response->at("result").at("structuredContent").at("value");
    };
    check(invoke("sum", {{"left", 20}, {"right", 22}}) == 42, "infer free function parameter and return types");
    check(invoke("pointer", {{"left", 1}, {"right", 2}}) == 3, "infer function pointer");
    check(invoke("owned", {{"delta", 2}}) == 2 && invoke("owned", {{"delta", 3}}) == 5,
          "owned member receiver retains state");
    check(invoke("borrowed", {{"delta", 7}}) == 7 && borrowed.total == 7,
          "reference_wrapper borrows the receiver");
    check(invoke("move_only", {{"delta", 11}}) == 11 && invoke("move_only", {{"delta", 8}}) == 19,
          "inferred move-only callback retains state");
    check(invoke("overloaded", {{"value", 13}}) == 13, "explicit argument works for overloaded functor");
    check(invoke("generic", {{"value", 12}}) == 12, "explicit argument works for generic callback");
}


void test_tool_groups() {
    mcp::Server server{"groups", "1"};
    auto draft = mcp::make_tool("stable", mcp::args(), [] { return 8; })
        .title("Display title")
        .annotations({.title = "Legacy title", .destructive = false, .idempotent = true, .open_world = false});
    draft.description("Detached description").read_only(false);
    check(server.list_tools()["tools"].empty(), "draft must not register implicitly");
    server.add_tool(std::move(draft));
    const auto published = server.list_tools()["tools"].at(0);
    check(published["title"] == "Display title" && published["description"] == "Detached description",
          "title and description are advertised");
    check(published["annotations"] == mcp::Json{{"title", "Legacy title"}, {"readOnlyHint", false},
          {"destructiveHint", false}, {"idempotentHint", true}, {"openWorldHint", false}},
          "explicit false and true hints survive serialization");

    mcp::ToolGroup collision;
    collision.add(mcp::make_tool("first", mcp::args(), [] { return 1; }));
    collision.add(mcp::make_tool("stable", mcp::args(), [] { return 2; }));
    bool rejected = false;
    try { server.add_tools(std::move(collision)); }
    catch (const std::invalid_argument&) { rejected = true; }
    check(rejected && server.list_tools()["tools"].size() == 1, "group collision publishes no tools");

    mcp::ToolGroup duplicates;
    duplicates.add(mcp::make_tool("duplicate", mcp::args(), [] {}));
    duplicates.add(mcp::make_tool("duplicate", mcp::args(), [] {}));
    rejected = false;
    try { server.add_tools(std::move(duplicates)); }
    catch (const std::invalid_argument&) { rejected = true; }
    check(rejected && server.list_tools()["tools"].size() == 1, "internal duplicates publish no tools");

    mcp::ToolGroup parent, child;
    parent.add(mcp::make_tool("first", mcp::args(), [] { return 1; }));
    child.add(mcp::make_tool("second", mcp::args(), [value = std::make_unique<int>(42)] { return *value; }));
    parent.append(std::move(child));
    server.add_tools(std::move(parent));
    check(server.list_tools()["tools"].size() == 3, "composed groups publish every tool");
    mcp::Session session;
    ready(server, session);
    const auto response = server.dispatch(session, request("tools/call", {{"name", "second"}}));
    check(response->at("result").at("structuredContent").at("value") == 42, "group preserves callback ownership");
    mcp::ToolGroup late;
    late.add(mcp::make_tool("late", mcp::args(), [] {}));
    bool sealed = false;
    try { server.add_tools(std::move(late)); }
    catch (const std::logic_error&) { sealed = true; }
    check(sealed && server.list_tools()["tools"].size() == 3, "sealed registry rejects group");
}

}

int main() {
    try {
        test_inferred_tools();
        test_tool_groups();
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
