#include <atomic>
#include <barrier>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <future>
#include <iostream>
#include <limits>
#include <map>
#include <mcp/server.hpp>
#include <mcp/stdio.hpp>
#include <mutex>
#include <semaphore>
#include <sstream>
#include <system_error>
#include <thread>
#include <tuple>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {
struct ExplicitCallbackInput {
    int value;
};
} // namespace

template <> struct mcp::reflect<ExplicitCallbackInput> {
    inline static const auto fields =
        std::tuple{mcp::field<&ExplicitCallbackInput::value>("value")};
};

#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L

namespace {
struct CheckedInput {
    int value;
};
enum class ArithmeticError { negative };
} // namespace

template <> struct mcp::reflect<CheckedInput> {
    inline static const auto fields =
        std::tuple{mcp::field<&CheckedInput::value>("value")};
};

template <> struct mcp::tool_error_traits<ArithmeticError> {
    static std::string_view message(ArithmeticError) {
        return "Use a nonnegative value";
    }
};

#endif

namespace {
int checks = 0;
void check(bool value, const char *message) {
    ++checks;
    if (!value) {
        throw std::runtime_error(message);
    }
}
mcp::Json request(std::string method, mcp::Json params = mcp::Json::object()) {
    return {{"jsonrpc", "2.0"},
            {"id", 1},
            {"method", std::move(method)},
            {"params", std::move(params)}};
}
void ready(mcp::Server &server, mcp::Session &session) {
    auto init = server.dispatch(
        session,
        request("initialize",
                {{"protocolVersion", "future-version"},
                 {"capabilities", mcp::Json::object()},
                 {"clientInfo", {{"name", "test"}, {"version", "1"}}}}));
    check((*init)["result"]["protocolVersion"] == mcp::protocol_version,
          "version negotiation");
    check(!server.dispatch(session, {{"jsonrpc", "2.0"},
                                     {"method", "notifications/initialized"}}),
          "notification response");
}

int named_add(const int &left, int &&right) noexcept { return left + right; }

struct Counter {
    int total = 0;
    int add(int delta) & noexcept { return total += delta; }
};

struct Overloaded {
    int operator()(int value) const { return value; }
    int operator()(int a, int b) const { return a + b; }
};

template <class F, std::size_t N>
concept AcceptsNamedTool = requires(
    mcp::Server &server, const mcp::argument_names<N> &names, F &&callback) {
    server.tool("inferred", names, std::forward<F>(callback));
};

static_assert(mcp::function_traits<decltype(named_add)>::is_noexcept);
static_assert(mcp::function_traits<decltype(&Counter::add)>::arity == 1);
static_assert(
    std::same_as<mcp::function_traits<decltype(&Counter::add)>::class_type,
                 Counter>);
static_assert(
    std::same_as<mcp::callable_traits<decltype(named_add)>::parameter_types,
                 mcp::type_list<const int &, int &&>>);
static_assert(AcceptsNamedTool<decltype(named_add) &, 2>);
static_assert(!AcceptsNamedTool<decltype(named_add) &, 1>);
static_assert(!AcceptsNamedTool<Overloaded, 1>);
static_assert(!AcceptsNamedTool<decltype([](auto) {}), 1>);
static_assert(!AcceptsNamedTool<decltype([](int &) {}), 1>);

struct MalformedResultContract {
    using Input = void;
    using Output = int;
    using Error = void;
    static constexpr auto name = "malformed";
    static constexpr auto description = "Return a number";
    int operator()() const { return 0; }
};

struct EmptyResultContract {
    using Input = void;
    using Output = void;
    using Error = void;
    static constexpr auto name = "empty";
    static constexpr auto description = "Return an empty result";
};

struct SeparateContract {
    using Input = ExplicitCallbackInput;
    using Output = int;
    using Error = void;
    static constexpr auto name = "separate";
    static constexpr auto description = "Register a callback separately";
};

void test_client_errors() {
    mcp::Server server{"client-test", "1"};
    server.tool("malformed", mcp::args(), [] {
        return mcp::ToolResult::structured({{"value", "not an integer"}});
    });
    server.add_tool<EmptyResultContract>([] {});
    server.add_tool<SeparateContract>(
        [offset = std::make_unique<int>(2)](const mcp::RequestContext &,
                                            ExplicitCallbackInput args) {
            return args.value + *offset;
        });
    server.tool("failure", mcp::args(),
                [] { return mcp::ToolResult::error("Tool failed"); });
    mcp::Session session;
    std::optional<mcp::Json> pending;
    std::optional<mcp::Json> wire_result;
    mcp::Client client({
        [&](const mcp::Json &message, std::optional<mcp::ProtocolVersion>) {
            if (wire_result) {
                pending = mcp::Json{{"jsonrpc", "2.0"},
                                    {"id", message.at("id")},
                                    {"result", *wire_result}};
            } else {
                pending = server.dispatch(session, message);
            }
        },
        [&] { return std::exchange(pending, std::nullopt); },
    });
    (void)client.initialize("test", "1");
    check(client.call<EmptyResultContract>()
              .response["structuredContent"]
              .empty(),
          "void client contract");
    check(client.call<SeparateContract>({.value = 40}).value == 42,
          "client and server share a contract without sharing the move-only "
          "implementation");
    try {
        (void)client.call<MalformedResultContract>();
        check(false, "malformed structured result accepted");
    } catch (const mcp::CallError &error) {
        check(error.kind() == mcp::CallError::Kind::invalid_result,
              "typed client validates remote results");
    }
    wire_result = mcp::Json{{"content", mcp::Json::array()},
                            {"structuredContent", {{"value", 42}}},
                            {"_meta", {{"extension", "keep"}}}};
    const auto scalar = client.call<MalformedResultContract>();
    check(scalar.value == 42 && scalar.response == *wire_result,
          "typed scalar results retain metadata outside structured content");
    (*wire_result)["structuredContent"]["extra"] = true;
    try {
        (void)client.call<MalformedResultContract>();
        check(false,
              "typed scalar result accepted an unknown structured field");
    } catch (const mcp::CallError &error) {
        check(error.kind() == mcp::CallError::Kind::invalid_result &&
                  error.data() == *wire_result,
              "typed scalar wrapper enforces its advertised object shape");
    }
    check(client.call_dynamic("extension") == *wire_result,
          "dynamic calls preserve structured fields without a local contract");
    wire_result.reset();
    try {
        (void)client.call_dynamic("failure");
        check(false, "tool error accepted as success");
    } catch (const mcp::CallError &error) {
        check(error.kind() == mcp::CallError::Kind::tool &&
                  error.data()["isError"] == true,
              "tool failure preserves the remote result");
    }
    try {
        (void)client.call_dynamic("missing");
        check(false, "JSON-RPC error accepted as success");
    } catch (const mcp::CallError &error) {
        check(error.kind() == mcp::CallError::Kind::rpc &&
                  error.code() == -32602,
              "client distinguishes JSON-RPC errors");
    }
    wire_result = mcp::Json{
        {"content",
         mcp::Json::array({{{"type", "example/custom"}, {"payload", 42}}})}};
    check(client.call_dynamic("extension") == *wire_result,
          "dynamic calls preserve unknown content");
    (*wire_result)["content"].push_back(
        {{"type", "resource"},
         {"resource",
          {{"uri", "example://resource"},
           {"text", ""},
           {"mimeType", "text/plain"},
           {"_meta", {{"example/extension", mcp::Json::array({42})}}}}}});
    check(client.call_dynamic("extension") == *wire_result,
          "dynamic calls preserve resource metadata");
    const auto check_wire_error = [&](mcp::CallError::Kind kind,
                                      std::string_view message) {
        try {
            (void)client.call_dynamic("extension");
            check(false, "incorrect tool result accepted");
        } catch (const mcp::CallError &error) {
            check(error.kind() == kind && error.what() == message &&
                      error.data() == *wire_result,
                  "client preserves wire error classification and data");
        }
    };
    (*wire_result)["isError"] = true;
    check_wire_error(mcp::CallError::Kind::tool, "Remote tool failed");
    (*wire_result)["content"].push_back({{"type", "text"}, {"text", "detail"}});
    check_wire_error(mcp::CallError::Kind::tool, "detail");
    (*wire_result)["content"].push_back({{"type", "text"}});
    check_wire_error(mcp::CallError::Kind::invalid_result,
                     "Invalid tool content");
    (*wire_result)["structuredContent"] = 42;
    check_wire_error(mcp::CallError::Kind::invalid_result,
                     "Invalid tools/call result");
    wire_result =
        mcp::Json{{"content", mcp::Json::array()}, {"_meta", nullptr}};
    check_wire_error(mcp::CallError::Kind::invalid_result,
                     "Invalid tools/call result");
    for (const auto &malformed : mcp::Json::array({
             {{"type", "image"}, {"data", "AQID"}},
             {{"type", "audio"}, {"data", 42}, {"mimeType", "audio/wav"}},
             {{"type", "resource_link"}, {"uri", "example://resource"}},
             {{"type", "resource"},
              {"resource", {{"uri", "example://resource"}}}},
             {{"type", "resource"}, {"resource", {{"blob", "AQID"}}}},
             {{"type", "text"},
              {"text", "value"},
              {"_meta", mcp::Json::array()}},
             {{"type", "text"}, {"text", "value"}, {"annotations", false}},
             {{"type", "resource"},
              {"resource",
               {{"uri", "example://resource"},
                {"text", ""},
                {"mimeType", 42}}}},
             {{"type", "resource"},
              {"resource",
               {{"uri", "example://resource"},
                {"blob", "AQID"},
                {"_meta", false}}}},
         })) {
        wire_result = mcp::Json{{"content", mcp::Json::array({malformed})}};
        check_wire_error(mcp::CallError::Kind::invalid_result,
                         "Invalid tool content");
    }
    wire_result.reset();
    client.ping();
}

void test_remote_rpc_error() {
    const auto exercise = [](mcp::Json failure, bool valid) {
        std::optional<mcp::Json> pending;
        bool first = true;
        mcp::Client client({
            [&](const mcp::Json &message, std::optional<mcp::ProtocolVersion>) {
                pending =
                    mcp::Json{{"jsonrpc", "2.0"}, {"id", message.at("id")}};
                if (std::exchange(first, false)) {
                    (*pending)["error"] = failure;
                } else {
                    (*pending)["result"] = mcp::Json::object();
                }
            },
            [&] { return std::exchange(pending, std::nullopt); },
        });
        bool classified = false;
        try {
            client.ping();
        } catch (const mcp::CallError &error) {
            if (valid) {
                classified = error.kind() == mcp::CallError::Kind::rpc &&
                             error.code() == -32602 &&
                             error.data() == failure.at("data");
            } else {
                classified = error.kind() == mcp::CallError::Kind::protocol &&
                             !error.code() &&
                             error.data().at("error") == failure;
            }
        }
        check(classified, "typed remote error preserves code and data and "
                          "rejects malformed payloads");
        if (valid) {
            client.ping();
        }
    };
    exercise({{"code", -32602},
              {"message", "Invalid parameters"},
              {"data", {{"extension", true}}}},
             true);
    exercise({{"code", -32602.5}, {"message", "Fractional code"}}, false);
    exercise({{"code", std::numeric_limits<std::uint64_t>::max()},
              {"message", "Code out of range"}},
             false);
    exercise({{"code", -32602}, {"message", nullptr}}, false);
}

void test_client_response_ids() {
    const auto exercise = [](mcp::Json response_id, bool valid) {
        std::optional<mcp::Json> pending;
        mcp::Client client({
            [&](const mcp::Json &message, std::optional<mcp::ProtocolVersion>) {
                check(message.at("id") == 1, "client emits a numeric ID");
                pending = mcp::Json{{"jsonrpc", "2.0"},
                                    {"id", response_id},
                                    {"result", mcp::Json::object()}};
            },
            [&] { return std::exchange(pending, std::nullopt); },
        });
        try {
            client.ping();
            check(valid, "client accepted a mismatched response ID");
        } catch (const mcp::CallError &error) {
            check(!valid && error.kind() == mcp::CallError::Kind::protocol,
                  "client rejected a valid numeric ID");
        }
    };
    exercise(std::int64_t{1}, true);
    exercise(std::uint64_t{1}, true);
    exercise("1", false);
    exercise(1.0, false);
    exercise(-1, false);
    exercise(std::numeric_limits<std::uint64_t>::max(), false);
}

void test_initialize_result() {
    const auto exercise = [](mcp::Json capabilities, bool accepted,
                             std::string_view version = mcp::protocol_version) {
        const mcp::Json result = {
            {"protocolVersion", version},
            {"capabilities", std::move(capabilities)},
            {"serverInfo", {{"name", "peer"}, {"version", "1"}}},
            {"_meta", {{"extension", true}}}};
        unsigned notifications = 0;
        unsigned requests = 0;
        std::optional<mcp::Json> pending;
        mcp::Client client({
            [&](const mcp::Json &message, std::optional<mcp::ProtocolVersion>) {
                if (message.contains("id")) {
                    ++requests;
                    pending = mcp::Json{
                        {"jsonrpc", "2.0"},
                        {"id", message.at("id")},
                        {"result", message.at("method") == "initialize"
                                       ? result
                                       : mcp::Json::object()}};
                } else if (message.at("method") ==
                           "notifications/initialized") {
                    ++notifications;
                }
            },
            [&] { return std::exchange(pending, std::nullopt); },
        });
        if (accepted) {
            check(client.initialize("test", "1") == result &&
                      notifications == 1,
                  "client preserves capability and metadata extensions after "
                  "negotiation");
            if (!result.at("capabilities").contains("tools")) {
                const auto rejects_tools = [](auto &&operation) {
                    try {
                        operation();
                    } catch (const mcp::CallError &error) {
                        return error.kind() == mcp::CallError::Kind::protocol;
                    }
                    return false;
                };
                check(rejects_tools([&] { (void)client.list_tools(); }) &&
                          rejects_tools(
                              [&] { (void)client.call_dynamic("test"); }) &&
                          requests == 1,
                      "client rejects undisclosed tool operations without "
                      "sending them");
                client.ping();
                check(requests == 2,
                      "ping remains available without tools capability");
            }
        } else {
            bool rejected = false;
            try {
                (void)client.initialize("test", "1");
            } catch (const mcp::CallError &error) {
                rejected = error.kind() == mcp::CallError::Kind::protocol &&
                           error.data() == result;
            }
            check(rejected && notifications == 0,
                  "client rejects an invalid initialize result before "
                  "acknowledging it");
        }
    };
    exercise({{"extension", mcp::Json::array({1, 2})}}, true);
    exercise({{"tools", mcp::Json::object()}}, true);
    exercise({{"tools", {{"listChanged", false}, {"extension", 1}}}}, true);
    exercise({{"tools", true}}, false);
    exercise({{"tools", mcp::Json::object()}}, false, "2026-07-28");
    exercise({{"tools", {{"listChanged", "false"}}}}, false);
}

using MoveOnlyPrompt = mcp::detail::move_only_function<mcp::PromptMessage()>;

template <class F>
concept AcceptsPrompt = requires(mcp::Server &server, F &&fn) {
    server.prompt("review", "", mcp::args(), std::forward<F>(fn));
};

static_assert(AcceptsPrompt<MoveOnlyPrompt>);
static_assert(!AcceptsPrompt<MoveOnlyPrompt &>);

void test_completion() {
    mcp::Server server{"complete", "1"};
    server.prompt("review", "", mcp::args("language", "framework"),
                  [](std::string, std::string) { return mcp::PromptResult{}; },
                  {"review"});
    server.add_completion(
        mcp::PromptReference{"review"}, "framework",
        [](const mcp::RequestContext &, std::string_view prefix,
           const mcp::CompletionArguments &context) {
            if (context.contains("language") &&
                context.at("language") == "python" &&
                std::string_view("flask").starts_with(prefix)) {
                return mcp::CompletionResult{.values = {"flask"}};
            }
            return mcp::CompletionResult{};
        });
    server.add_resource_template(
        {.uri_template = "test://objects/{id}", .name = "Objects"},
        [](const mcp::RequestContext &, std::string_view, const mcp::Json &) {
            return std::vector<mcp::ResourceContents>{};
        });
    server.add_completion(
        mcp::ResourceTemplateReference{"test://objects/{id}"}, "id",
        [](const mcp::RequestContext &, std::string_view,
           const mcp::CompletionArguments &) {
            return mcp::CompletionResult{
                .values = std::vector<std::string>(105, "id")};
        });
    for (const auto version : {mcp::ProtocolVersion::v2025_11_25,
                               mcp::ProtocolVersion::v2026_07_28}) {
        mcp::AuthContext auth{
            .subject = "reader", .issuer = "fixture", .scopes = {"review"}};
        mcp::Session session;
        std::optional<mcp::Json> reply;
        mcp::Client client(
            {[&](const mcp::Json &message, auto) {
                 reply = server.dispatch(session, message, {}, &auth);
             },
             [&] { return std::exchange(reply, std::nullopt); }});
        const auto connected =
            client.connect(version, "completion-fixture", "1");
        check(connected.at("capabilities").contains("completions"),
              "Completion capability advertised after registration");
        const mcp::CompletionRequest prompt{mcp::PromptReference{"review"},
                                            "framework",
                                            "fl",
                                            {{"language", "python"}}};
        check(client.complete(prompt).values ==
                  std::vector<std::string>{"flask"},
              "Completion uses prefix and previous arguments");
        check(
            client
                .complete({mcp::PromptReference{"review"}, "language", "", {}})
                .values.empty(),
            "Arguments without a handler return no suggestions");
        const auto template_result = client.complete(
            {mcp::ResourceTemplateReference{"test://objects/{id}"},
             "id",
             "",
             {}});
        check(template_result.values.size() == 100 &&
                  template_result.total == 105 &&
                  template_result.has_more == true,
              "Template completion enforces the protocol result limit");
        auth.scopes.clear();
        bool denied = false;
        try {
            (void)client.complete(prompt);
        } catch (const mcp::CallError &error) {
            denied = error.code() == -32602;
        }
        check(denied,
              "Completion does not disclose restricted prompt arguments");
    }
}

void test_resource_templates() {
    mcp::Server server{"templates", "1"};
    server.set_catalog_page_size(1);
    const auto read = [](const mcp::RequestContext &, std::string_view uri,
                         const mcp::Json &arguments) {
        return std::vector<mcp::ResourceContents>{mcp::TextResourceContents{
            std::string(uri), arguments.at("id").get<std::string>(),
            "text/plain"}};
    };
    server.add_resource_template(
        {.uri_template = "test://objects/{id}/data", .name = "Objects"}, read);
    server.add_resource_template(
        {.uri_template = "test://private/{id}.json", .name = "Private"}, read,
        {"private"});
    for (const auto version : {mcp::ProtocolVersion::v2025_11_25,
                               mcp::ProtocolVersion::v2026_07_28}) {
        mcp::AuthContext auth{
            .subject = "reader", .issuer = "fixture", .scopes = {"private"}};
        mcp::Session session;
        std::optional<mcp::Json> reply;
        mcp::Client client(
            {[&](const mcp::Json &message, auto) {
                 reply = server.dispatch(session, message, {}, &auth);
             },
             [&] { return std::exchange(reply, std::nullopt); }});
        (void)client.connect(version, "template-test", "1");
        check(client.list_resources().at("resources").empty(),
              "Template-only server advertises resources");
        const auto page = client.list_resource_templates();
        const auto cursor = page.at("nextCursor").get<std::string>();
        check(page.at("resourceTemplates").at(0).at("uriTemplate") ==
                      "test://objects/{id}/data" &&
                  client.list_resource_templates(cursor)
                          .at("resourceTemplates")
                          .at(0)
                          .at("name") == "Private",
              "Resource templates use catalog pagination");
        check(client.read_resource("test://objects/a%20b/data")
                          .at("contents")
                          .at(0)
                          .at("text") == "a b" &&
                  client.read_resource("test://private/a.b.json")
                          .at("contents")
                          .at(0)
                          .at("text") == "a.b",
              "Resource templates decode scalar values and preserve literal "
              "suffixes");
        auth.scopes.clear();
        check(client.list_resource_templates().at("resourceTemplates").size() ==
                  1,
              "Resource templates are filtered by scope");
        for (const auto *uri :
             {"test://private/a.json", "test://objects/%ZZ/data",
              "test://objects/a/b/data"}) {
            bool rejected = false;
            try {
                (void)client.read_resource(uri);
            } catch (const mcp::CallError &error) {
                rejected =
                    error.code() ==
                    (version == mcp::ProtocolVersion::v2025_11_25 ? -32002
                                                                  : -32602);
            }
            check(rejected,
                  "Unauthorized or malformed URI cannot resolve a template");
        }
    }
}

void test_catalog_pagination() {
    for (const auto version : {mcp::ProtocolVersion::v2025_11_25,
                               mcp::ProtocolVersion::v2026_07_28}) {
        mcp::Server server{"catalog", "1",
                           mcp::ToolRegistration::while_serving};
        server.set_catalog_page_size(1);
        server.tool("a", mcp::args(), [] { return 1; });
        server.add_tool(mcp::make_tool("b", mcp::args(), [] {
                            return 2;
                        }).require_scope("private"));
        server.tool("c", mcp::args(), [] { return 3; });
        server.prompt("a", "First", mcp::args(), [] {
            return mcp::PromptResult{{mcp::user_message("First page")}};
        });
        server.prompt("b", "Second", mcp::args("word"), [](std::string word) {
            return mcp::PromptResult{{mcp::user_message(std::move(word))}};
        });
        for (const auto *uri : {"test://a", "test://b"}) {
            server.add_resource(
                {.uri = uri, .name = uri}, [uri](const mcp::RequestContext &) {
                    return std::vector<mcp::ResourceContents>{
                        mcp::TextResourceContents{uri, uri, "text/plain"}};
                });
        }
        mcp::AuthContext principal{.subject = "owner", .issuer = "fixture"};
        mcp::Session session;
        std::optional<mcp::Json> reply;
        mcp::Client client(
            {[&](const mcp::Json &message, auto) {
                 reply = server.dispatch(session, message, {}, &principal);
             },
             [&] { return std::exchange(reply, std::nullopt); }});
        (void)client.connect(version, "catalog-fixture", "1");
        const auto first = client.list_tools();
        check(first.tools.size() == 1 && first.tools.front().name == "a" &&
                  first.next_cursor,
              "tool catalog publishes a continuation");
        const auto second = client.list_tools(first.next_cursor);
        check(second.tools.size() == 1 && second.tools.front().name == "c" &&
                  !second.next_cursor,
              "tool catalog filters restricted entries before paging");

        const auto expect_invalid_cursor = [&](auto operation) {
            bool rejected = false;
            try {
                operation();
            } catch (const mcp::CallError &error) {
                rejected = error.code() == -32602;
            }
            check(rejected,
                  "catalog rejects cursor outside its original scope");
        };
        expect_invalid_cursor(
            [&] { (void)client.list_resources(first.next_cursor); });
        principal.subject = "different";
        expect_invalid_cursor(
            [&] { (void)client.list_tools(first.next_cursor); });
        principal.subject = "owner";
        principal.scopes = {"private"};
        expect_invalid_cursor(
            [&] { (void)client.list_tools(first.next_cursor); });
        principal.scopes.clear();

        const auto resources = client.list_resources();
        check(
            client.list_resources(resources.at("nextCursor").get<std::string>())
                    .at("resources")
                    .at(0)
                    .at("uri") == "test://b",
            "resource catalog paginates");
        const auto prompts = client.list_prompts();
        check(client.list_prompts(prompts.at("nextCursor").get<std::string>())
                      .at("prompts")
                      .at(0)
                      .at("name") == "b",
              "prompt catalog paginates");
        check(client.get_prompt("b", {{"word", "hello"}})
                      .at("messages")
                      .at(0)
                      .at("content")
                      .at("text") == "hello",
              "client renders a parameterized prompt");

        server.tool("d", mcp::args(), [] { return 4; });
        expect_invalid_cursor(
            [&] { (void)client.list_tools(first.next_cursor); });
    }
}

void test_prompt_registration() {
    mcp::Server server{"prompt-registration", "1"};
    const auto reject_empty = [&](auto callback) {
        try {
            server.prompt("review", "", mcp::args(), std::move(callback));
        } catch (const std::invalid_argument &) {
            return true;
        }
        return false;
    };
    check(reject_empty(MoveOnlyPrompt{}), "reject empty move-only prompt");
    check(reject_empty(std::function<mcp::PromptMessage()>{}),
          "reject empty copyable prompt");
    check(reject_empty(static_cast<mcp::PromptMessage (*)()>(nullptr)),
          "reject null prompt function pointer");

    MoveOnlyPrompt handler = [] {
        mcp::PromptMessage message;
        message.content = mcp::TextContent{.text = "review"};
        return message;
    };
    server.prompt("review", "", mcp::args(), std::move(handler));
    mcp::Session session;
    ready(server, session);
    const auto reply =
        server.dispatch(session, request("prompts/get", {{"name", "review"}}));
    const auto &message = reply->at("result").at("messages").at(0);
    check(message.at("role") == "user" &&
              message.at("content").at("text") == "review",
          "moved prompt handler returns message with default user role");
}

void test_prompt_dispatch() {
    using mcp::Json;
    const Json meta{
        {"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
        {"io.modelcontextprotocol/clientCapabilities", Json::object()},
        {"app/label", "sample"}};
    mcp::Session session;
    mcp::Server empty{"empty", "1"};
    check(
        !empty.dispatch(session, request("server/discover", {{"_meta", meta}}))
             ->at("result")
             .at("capabilities")
             .contains("prompts"),
        "empty registry omits prompt capability");
    check(empty.dispatch(session, request("prompts/list", {{"_meta", meta}}))
                  ->at("error")
                  .at("code") == -32601,
          "unadvertised prompt method");

    mcp::Server server{"prompts", "1", mcp::ToolRegistration::while_serving};
    int calls = 0;
    auto descriptor = mcp::PromptDescriptor{
        .name = "review",
        .arguments = {{.name = "code", .title = "Code", .required = true}}};
    auto render = [&](const mcp::RequestContext &context,
                      const Json &arguments) {
        ++calls;
        if (arguments.at("code") == "throw") {
            throw std::runtime_error("private handler detail");
        }
        check(context.metadata &&
                  *context.metadata == Json{{"app/label", "sample"}},
              "prompt application metadata");
        return mcp::PromptResult{.messages = {mcp::user_message(
                                     arguments.at("code").get<std::string>())}};
    };
    server.add_raw_prompt(descriptor, render);
    bool duplicate = false;
    try {
        server.add_raw_prompt(descriptor, render);
    } catch (const std::invalid_argument &) {
        duplicate = true;
    }
    check(duplicate, "duplicate prompt rejected");
    const auto send = [&](std::string method, Json params) {
        params["_meta"] = meta;
        return *server.dispatch(session,
                                request(std::move(method), std::move(params)));
    };
    const auto page = send("prompts/list", Json::object()).at("result");
    check(page.at("resultType") == "complete" && page.at("ttlMs") == 0 &&
              page.at("cacheScope") == "private" &&
              !page.contains("nextCursor"),
          "modern prompt listing fields");
    mcp::Session legacy;
    ready(server, legacy);
    const auto legacy_page =
        server.dispatch(legacy, request("prompts/list"))->at("result");
    check(legacy_page == Json{{"prompts", page.at("prompts")}},
          "legacy prompt listing fields");
    check(page.at("prompts").at(0).at("arguments").at(0).at("title") == "Code",
          "prompt argument title");
    check(
        send("prompts/list", {{"cursor", "unknown"}}).at("error").at("code") ==
            -32602,
        "invalid prompt cursor");
    check(send("prompts/get", {{"name", "other"}}).at("error").at("code") ==
              -32602,
          "unknown prompt");
    for (const Json &args :
         {Json::object(), Json(nullptr), Json::array(), Json{{"code", nullptr}},
          Json{{"code", 42}}, Json{{"code", "a"}, {"extra", "b"}}}) {
        check(send("prompts/get", {{"name", "review"}, {"arguments", args}})
                      .at("error")
                      .at("code") == -32602,
              "invalid prompt arguments");
    }
    for (const Json &continuation :
         {Json{{"requestState", 42}}, Json{{"requestState", "old"}},
          Json{{"inputResponses", false}},
          Json{{"inputResponses", Json::object()}}}) {
        Json params{{"name", "review"}, {"arguments", {{"code", "text"}}}};
        params.update(continuation);
        check(send("prompts/get", params).at("error").at("code") == -32602,
              "reject unsupported modern prompt continuation");
    }
    check(calls == 0, "rejected requests never invoke renderer");
    check(send("prompts/get",
               {{"name", "review"}, {"arguments", {{"code", "text"}}}})
                  .at("result")
                  .at("messages")
                  .at(0)
                  .at("content")
                  .at("text") == "text",
          "valid prompt arguments");
    check(send("prompts/get",
               {{"name", "review"}, {"arguments", {{"code", "throw"}}}})
                  .at("error")
                  .at("code") == -32603,
          "handler failure is an internal error");
    bool frozen = false;
    try {
        server.prompt("late", "", mcp::args(),
                      [] { return mcp::user_message("late"); });
    } catch (const std::logic_error &) {
        frozen = true;
    }
    check(frozen, "prompt registry frozen even with dynamic tools");
}

void test_tool_discovery_pagination() {
    mcp::Server server{"paged", "1"};
    server.add_tool("target", "", mcp::arguments(), [] { return 42; });
    auto descriptor = server.list_tools().at("tools").at(0);
    descriptor["_meta"] = {{"example.org/label", "preserve"}};
    descriptor["annotations"] = {{"readOnlyHint", true},
                                 {"example.org/hint", 42}};
    descriptor["inputSchema"]["x-example"] = mcp::Json::array({1, 2});
    const mcp::Json first{{"tools", mcp::Json::array()},
                          {"nextCursor", "page/2"},
                          {"_meta", {{"extension", "keep"}}}};
    mcp::Json second{{"tools", mcp::Json::array({descriptor})}};
    mcp::Session session;
    std::optional<mcp::Json> pending;
    unsigned forwarded_cursors = 0;
    mcp::Client client({
        [&](const mcp::Json &message, std::optional<mcp::ProtocolVersion>) {
            if (message.at("method") != "tools/list") {
                pending = server.dispatch(session, message);
                return;
            }
            const auto &params = message.at("params");
            const auto cursor = params.find("cursor");
            if (cursor != params.end()) {
                check(*cursor == "page/2",
                      "opaque pagination cursor forwarded unchanged");
                ++forwarded_cursors;
            }
            pending =
                mcp::Json{{"jsonrpc", "2.0"},
                          {"id", message.at("id")},
                          {"result", cursor == params.end() ? first : second}};
        },
        [&] { return std::exchange(pending, std::nullopt); },
    });
    (void)client.initialize("discovery-test", "1");
    const auto page = client.list_tools();
    check(page.response == first && page.next_cursor == "page/2" &&
              page.tools.empty(),
          "discovery exposes empty pages, cursors and extensions");
    const auto next = client.list_tools(page.next_cursor);
    check(next.tools.size() == 1 && next.tools[0].name == "target" &&
              next.tools[0].descriptor == descriptor && !next.next_cursor,
          "remote tool descriptor retains extensions and arbitrary schemas");
    const auto bound = client.bind<void, int>("target");
    check(bound().value == 42 && forwarded_cursors == 2,
          "binding discovers tools on later pages");

    second = first;
    bool rejected = false;
    try {
        (void)client.bind<void, int>("target");
    } catch (const mcp::CallError &error) {
        rejected = error.kind() == mcp::CallError::Kind::protocol;
    }
    check(rejected, "binding rejects repeated pagination cursors");

    second["nextCursor"] = 2;
    rejected = false;
    try {
        (void)client.list_tools(page.next_cursor);
    } catch (const mcp::CallError &error) {
        rejected = error.kind() == mcp::CallError::Kind::invalid_result &&
                   error.data() == second;
    }
    check(rejected, "discovery rejects a non-string pagination cursor");

    const auto rejects_page = [&](std::string_view message) {
        try {
            (void)client.list_tools(page.next_cursor);
        } catch (const mcp::CallError &error) {
            return error.kind() == mcp::CallError::Kind::invalid_result &&
                   error.what() == message && error.data() == second;
        }
        return false;
    };
    second = {{"tools", mcp::Json::array({descriptor})}, {"_meta", false}};
    check(rejects_page("Invalid tools/list result"),
          "discovery rejects malformed page metadata");
    second.erase("_meta");
    for (const auto *key : {"title", "description", "annotations", "_meta"}) {
        second["tools"][0] = descriptor;
        second["tools"][0][key] = 42;
        check(rejects_page("Invalid tool descriptor"),
              "discovery rejects malformed descriptor fields");
    }
}

void test_binding() {
    const auto in =
        mcp::Json{{"type", "object"}, {"properties", mcp::Json::object()}};
    const auto out = mcp::Json{{"type", "object"},
                               {"required", {"value"}},
                               {"additionalProperties", false},
                               {"properties",
                                {{"value",
                                  {{"type", "integer"},
                                   {"minimum", 0},
                                   {"maximum", 100},
                                   {"title", "The result"}}}}}};
    mcp::Server server{"binding", "1"};
    const auto add_remote = [&](std::string name, mcp::Json input,
                                std::optional<mcp::Json> output) {
        server.add_raw_tool(
            std::move(name), "", std::move(input),
            [](const mcp::Json &) {
                return mcp::ToolResult::structured({{"value", 42}});
            },
            std::move(output));
    };
    add_remote("compatible", in, out);
    auto unconstrained_property = out;
    unconstrained_property["properties"]["value"] = true;
    add_remote("unconstrained-input-property", unconstrained_property, out);
    add_remote("unconstrained-output-property", in, unconstrained_property);
    add_remote("missing-output", in, std::nullopt);
    auto wide = out;
    wide["properties"]["value"]["maximum"] = std::int64_t{3000000000};
    add_remote("wide-output", in, wide);
    auto exclusive = out;
    exclusive["properties"]["value"] = {
        {"type", "integer"},
        {"exclusiveMinimum", -2147483648.5},
        {"exclusiveMaximum", std::int64_t{2147483648}}};
    add_remote("exclusive-output", in, exclusive);
    exclusive["properties"]["value"]["exclusiveMaximum"] =
        std::int64_t{2147483649};
    add_remote("exclusive-wide-output", in, exclusive);
    exclusive["properties"]["value"]["maximum"] = 100;
    add_remote("exclusive-with-inclusive-output", in, exclusive);
    exclusive["properties"]["value"] = {{"type", "integer"},
                                        {"exclusiveMinimum", 41.3},
                                        {"exclusiveMaximum", 41.7}};
    add_remote("exclusive-empty-output", in, exclusive);
    exclusive["properties"]["value"] = {
        {"type", "integer"},
        {"minimum", 0},
        {"exclusiveMaximum", std::numeric_limits<std::uint64_t>::max()}};
    add_remote("exclusive-uint64-output", in, exclusive);
    auto required_input = in;
    required_input["properties"]["token"] = {{"type", "string"}};
    required_input["required"] = {"token"};
    add_remote("required-input", required_input, out);
    auto opaque = wide;
    opaque["allOf"] = mcp::Json::array({out});
    add_remote("opaque", in, opaque);
    using Map = std::map<std::string, std::int32_t>;
    const auto map_schema = mcp::schema<Map>();
    add_remote("map", map_schema, out);
    add_remote("map-output", in, map_schema);
    add_remote("wider-map-output", in, in);
    add_remote("named-map-output", in, out);
    add_remote("wide-named-map-output", in, wide);
    auto constrained_map = map_schema;
    constrained_map["properties"] = {
        {"value", {{"type", "integer"}, {"minimum", 0}}}};
    add_remote("constrained-map-input", constrained_map, out);
    using Tuple = std::tuple<std::int32_t, bool>;
    server.add_tool("tuple", "", mcp::arguments(),
                    [] { return Tuple{42, true}; });
    auto tuple_output = out;
    tuple_output["properties"]["value"] = mcp::schema<Tuple>();
    tuple_output["properties"]["value"].erase("maxItems");
    add_remote("tuple-prefix-length", in, tuple_output);
    tuple_output["properties"]["value"]["items"] = true;
    add_remote("tuple-unbounded-tail", in, tuple_output);
    tuple_output["properties"]["value"]["items"] = false;
    tuple_output["properties"]["value"]["prefixItems"][1] = {
        {"type", "string"}};
    add_remote("tuple-wrong-item", in, tuple_output);

    mcp::Session session;
    std::optional<mcp::Json> pending;
    mcp::Client client({
        [&](const mcp::Json &message, std::optional<mcp::ProtocolVersion>) {
            pending = server.dispatch(session, message);
        },
        [&] { return std::exchange(pending, std::nullopt); },
    });
    (void)client.initialize("test-binding", "1");
    const auto bound = client.bind<void, std::int32_t>("compatible");
    const auto unrestricted = client.bind<ExplicitCallbackInput, std::int32_t>(
        "unconstrained-input-property");
    check(unrestricted.compatibility().input.status ==
                  mcp::Compatibility::compatible &&
              unrestricted({.value = 42}).value == 42,
          "boolean true accepts typed input properties");
    check(bound.compatibility().input.status ==
                  mcp::Compatibility::compatible &&
              bound.compatibility().output.status ==
                  mcp::Compatibility::compatible &&
              bound().value == 42,
          "binding checks containment instead of schema equality");
    const auto unknown = client.bind<void, std::int32_t>("missing-output");
    check(unknown.compatibility().output.status ==
                  mcp::Compatibility::unknown &&
              unknown().value == 42,
          "missing output schema still permits runtime validation");
    const auto opaque_bound = client.bind<void, std::int32_t>("opaque");
    check(opaque_bound.compatibility().output.status ==
                  mcp::Compatibility::unknown &&
              opaque_bound().value == 42,
          "unsupported assertions cannot establish compatibility or "
          "incompatibility");
    for (const auto *name :
         {"exclusive-output", "exclusive-with-inclusive-output"}) {
        const auto exclusive_bound = client.bind<void, std::int32_t>(name);
        check(
            exclusive_bound.compatibility().output.status ==
                    mcp::Compatibility::compatible &&
                exclusive_bound().value == 42,
            "binding normalizes integer bounds and uses the stricter keyword");
    }
    check(client.bind<void, std::int32_t>("exclusive-empty-output")
                  .compatibility()
                  .output.status == mcp::Compatibility::unknown,
          "binding reports contradictory exclusive bounds as unknown");
    const auto wide_integer_status =
        std::numeric_limits<long double>::digits >= 64
            ? mcp::Compatibility::compatible
            : mcp::Compatibility::unknown;
    check(client.bind<void, std::uint64_t>("exclusive-uint64-output")
                  .compatibility()
                  .output.status == wide_integer_status,
          "binding compares uint64 endpoints only at sufficient precision");
    const auto map_input = client.bind<Map, std::int32_t>("map");
    check(map_input.compatibility().input.status ==
                  mcp::Compatibility::compatible &&
              map_input(Map{{"value", 15}}).value == 42,
          "binding compares typed map inputs");
    for (const auto *name : {"map-output", "named-map-output"}) {
        const auto map_bound = client.bind<void, Map>(name);
        check(map_bound.compatibility().output.status ==
                      mcp::Compatibility::compatible &&
                  map_bound().value.at("value") == 42,
              "binding accepts compatible typed map outputs");
    }
    for (const auto *name : {"wider-map-output", "wide-named-map-output"}) {
        bool rejected = false;
        try {
            (void)client.bind<void, Map>(name);
        } catch (const mcp::CallError &error) {
            rejected = error.kind() == mcp::CallError::Kind::binding;
        }
        check(rejected, "binding rejects wider additional or named map values");
    }
    bool rejected_map_input = false;
    try {
        (void)client.bind<Map, std::int32_t>("constrained-map-input");
    } catch (const mcp::CallError &error) {
        rejected_map_input = error.kind() == mcp::CallError::Kind::binding;
    }
    check(rejected_map_input,
          "binding rejects map values outside named property restrictions");
    const auto tuple_bound = client.bind<void, Tuple>("tuple");
    check(tuple_bound.compatibility().output.status ==
                  mcp::Compatibility::compatible &&
              tuple_bound().value == Tuple{42, true},
          "binding calls tools with fixed tuple results");
    check(client.bind<void, Tuple>("tuple-prefix-length")
                  .compatibility()
                  .output.status == mcp::Compatibility::compatible,
          "items false bounds tuple length even without maxItems");
    for (const auto *name : {"tuple-unbounded-tail", "tuple-wrong-item"}) {
        bool rejected = false;
        try {
            (void)client.bind<void, Tuple>(name);
        } catch (const mcp::CallError &error) {
            rejected = error.kind() == mcp::CallError::Kind::binding;
        }
        check(rejected,
              "binding rejects incompatible tuple tails and element types");
    }
    for (const auto *name :
         {"wide-output", "exclusive-wide-output",
          "unconstrained-output-property", "required-input", "missing-tool"}) {
        bool rejected = false;
        try {
            (void)client.bind<void, std::int32_t>(name);
        } catch (const mcp::CallError &error) {
            rejected = error.kind() == mcp::CallError::Kind::binding;
        }
        check(rejected,
              "binding rejects incompatible contracts and absent tools");
    }
}

void test_request_context() {
    mcp::Server server{"context", "1"};
    server.add_tool(
        "context", "", mcp::arguments(mcp::arg<int>("n")),
        [](const mcp::RequestContext &context, int n) {
            check(std::get<std::string_view>(context.id) == "context-id",
                  "context request id");
            check(context.version == mcp::ProtocolVersion::v2025_11_25,
                  "context negotiated version");
            check(context.metadata &&
                      context.metadata->at("progressToken") == 0,
                  "context metadata");
            check(context.stop_token.stop_requested(),
                  "caller cancellation token reaches callback");
            return n;
        });
    mcp::Session session;
    ready(server, session);
    check(session.version == mcp::ProtocolVersion::v2025_11_25,
          "session stores negotiated fallback");
    const auto tool = server.list_tools()["tools"][0];
    check(tool["inputSchema"]["properties"].size() == 1 &&
              tool["inputSchema"]["properties"].contains("n"),
          "context excluded from schema");
    auto call = request("tools/call", {{"name", "context"},
                                       {"arguments", {{"n", 15}}},
                                       {"_meta", {{"progressToken", 0}}}});
    call["id"] = "context-id";
    std::stop_source stop;
    stop.request_stop();
    check((*server.dispatch(
              session, call,
              stop.get_token()))["result"]["structuredContent"]["value"] == 15,
          "context reaches typed callback");
    call["params"]["_meta"] = false;
    check((*server.dispatch(session, call))["error"]["code"] == -32602,
          "non-object call metadata rejected");
}

void test_registry_publication() {
    for (int attempt = 0; attempt < 20; ++attempt) {
        mcp::Server server{"registry-race", "1"};
        mcp::ToolGroup group;
        group.add(mcp::make_tool("first", mcp::args(), [] {}));
        group.add(mcp::make_tool("second", mcp::args(), [] {}));
        std::barrier start(2);
        bool added = false;
        std::jthread writer([&] {
            start.arrive_and_wait();
            try {
                server.add_tools(std::move(group));
                added = true;
            } catch (const std::logic_error &) {
                // Sealing may win the registration race.
            }
        });
        start.arrive_and_wait();
        const auto snapshot = server.list_tools()["tools"].size();
        server.seal();
        writer.join();
        check(snapshot == 0 || snapshot == 2, "listing sees an atomic group");
        check(server.list_tools()["tools"].size() == (added ? 2 : 0),
              "sealed registry publishes all committed tools");
    }
}

void test_tool_execution_policy() {
    using namespace std::chrono_literals;
    mcp::Server server{"execution", "1"};
    std::atomic<int> active = 0;
    server.tool("serialized", mcp::args(), [&] {
        const auto parallel = active.fetch_add(1) + 1;
        std::this_thread::sleep_for(10ms);
        active.fetch_sub(1);
        return parallel;
    });

    std::mutex gate;
    std::condition_variable entered;
    int arrivals = 0;
    server.add_tool(mcp::make_tool("concurrent", mcp::args(), [&] {
                        std::unique_lock lock(gate);
                        ++arrivals;
                        entered.notify_all();
                        return entered.wait_for(lock, 2s,
                                                [&] { return arrivals == 2; });
                    }).execution(mcp::ToolExecution::Concurrent));

    mcp::Session one;
    mcp::Session two;
    ready(server, one);
    ready(server, two);
    const auto run_pair = [&](const char *name) {
        const auto call = request("tools/call", {{"name", name}});
        std::optional<mcp::Json> first;
        std::barrier start(2);
        std::jthread worker([&] {
            start.arrive_and_wait();
            first = server.dispatch(one, call);
        });
        start.arrive_and_wait();
        const auto second = server.dispatch(two, call);
        worker.join();
        return std::array{(*first)["result"]["structuredContent"]["value"],
                          (*second)["result"]["structuredContent"]["value"]};
    };
    check(run_pair("serialized") == std::array{mcp::Json(1), mcp::Json(1)},
          "default tools execute serially");
    check(run_pair("concurrent") ==
              std::array{mcp::Json(true), mcp::Json(true)},
          "opt-in callbacks overlap");
}

void test_typed_result_content() {
    const auto output = mcp::ToolResult::from_content({
        mcp::TextContent{"description"},
        mcp::ImageContent{"AQID", "image/png"},
        mcp::AudioContent{"BAUG", "audio/wav"},
        mcp::ResourceLink{
            .uri = "example://guide",
            .name = "guide",
            .title = "Guide",
            .size = 0,
            .icons =
                std::vector{mcp::Icon{.src = "https://example.org/icon.png",
                                      .theme = mcp::IconTheme::dark}},
            .metadata = {.annotations =
                             mcp::ContentAnnotations{
                                 .audience =
                                     std::vector{mcp::ContentRole::assistant},
                                 .priority = 0.0},
                         .meta = mcp::Json{{"example.org/info", 42}}},
        },
        mcp::EmbeddedResource{
            mcp::TextResourceContents{"example://text", "notes", "text/plain"}},
        mcp::EmbeddedResource{mcp::BlobResourceContents{
            .uri = "example://blob",
            .blob = "AQID",
            .meta = mcp::Json{{"example.org/nested", true}}}},
    });
    check(std::get<mcp::TextContent>(output.content().front()).text ==
              "description",
          "typed content access");
    check(!output.is_error() && !output.has_structured_content(),
          "mixed result flags");
    const auto copy = output;
    const auto &wire = copy.json();
    check(&wire == &output.json(), "copies share a stable JSON projection");
    check(wire["content"] ==
              mcp::Json::array({
                  {{"type", "text"}, {"text", "description"}},
                  {{"type", "image"},
                   {"data", "AQID"},
                   {"mimeType", "image/png"}},
                  {{"type", "audio"},
                   {"data", "BAUG"},
                   {"mimeType", "audio/wav"}},
                  {{"type", "resource_link"},
                   {"uri", "example://guide"},
                   {"name", "guide"},
                   {"title", "Guide"},
                   {"size", 0},
                   {"icons",
                    mcp::Json::array({{{"src", "https://example.org/icon.png"},
                                       {"theme", "dark"}}})},
                   {"annotations",
                    {{"audience", mcp::Json::array({"assistant"})},
                     {"priority", 0.0}}},
                   {"_meta", {{"example.org/info", 42}}}},
                  {{"type", "resource"},
                   {"resource",
                    {{"uri", "example://text"},
                     {"text", "notes"},
                     {"mimeType", "text/plain"}}}},
                  {{"type", "resource"},
                   {"resource",
                    {{"uri", "example://blob"},
                     {"blob", "AQID"},
                     {"_meta", {{"example.org/nested", true}}}}}},
              }),
          "typed content wire shape");

    mcp::Server server{"content", "1"};
    server.tool("mixed", mcp::args(), [output] { return output; });
    mcp::Session session;
    ready(server, session);
    const auto result =
        server.dispatch(session, request("tools/call", {{"name", "mixed"}}));
    check((*result)["result"] == wire, "dispatch serializes typed content");

    mcp::Session client_session;
    std::optional<mcp::Json> pending;
    mcp::Client client({
        [&](const mcp::Json &message, std::optional<mcp::ProtocolVersion>) {
            pending = server.dispatch(client_session, message);
        },
        [&] { return std::exchange(pending, std::nullopt); },
    });
    (void)client.initialize("content-client", "1");
    check(client.call_dynamic("mixed") == wire,
          "client accepts all standard content shapes and their metadata");
}

void test_shared_structured_result() {
    const mcp::Json object{{"nested", {{"key", mcp::Json::array({1, 2, 3})}}}};
    const auto cached = mcp::ToolResult::structured(object);
    const auto &projection = cached.json();
    mcp::Server server{"shared-result", "1"};
    server.tool("cached", mcp::args(), [cached] { return cached; });
    mcp::Session session;
    ready(server, session);
    for (int i = 0; i < 2; ++i) {
        const auto response = server.dispatch(
            session, request("tools/call", {{"name", "cached"}}));
        check((*response)["result"] == projection,
              "dispatch preserves a shared structured result");
    }
    check(cached.json()["structuredContent"] == object,
          "cached result remains available");
}

void test_stdio_invalid_response() {
    mcp::Server server{"invalid-output", "1"};
    server.tool("invalid_text", mcp::args(), [] {
        return mcp::ToolResult::text(std::string(1, char(0xff)));
    });
    const auto initialize = request(
        "initialize", {{"protocolVersion", mcp::protocol_version},
                       {"capabilities", mcp::Json::object()},
                       {"clientInfo", {{"name", "test"}, {"version", "1"}}}});
    auto call = request("tools/call", {{"name", "invalid_text"}});
    call["id"] = "tool/request";
    auto ping = request("ping");
    ping["id"] = 3;
    std::istringstream input(
        initialize.dump() + '\n' +
        R"({"jsonrpc":"2.0","method":"notifications/initialized"})"
        "\n" +
        call.dump() + '\n' + ping.dump() + '\n');
    std::ostringstream output;
    check(mcp::run_stdio(server, input, output) == 0,
          "stdio remains usable after serialization failure");
    std::istringstream replies(output.str());
    std::string line;
    check(static_cast<bool>(std::getline(replies, line)) &&
              mcp::parse_message(line).contains("result"),
          "stdio initializes before malformed output");
    check(static_cast<bool>(std::getline(replies, line)),
          "stdio emits a reply for malformed output");
    const auto failure = mcp::parse_message(line);
    check(failure["id"] == "tool/request" && failure["error"]["code"] == -32603,
          "stdio emits a JSON-RPC internal error with the original ID");
    check(static_cast<bool>(std::getline(replies, line)),
          "stdio emits the next reply");
    const auto reply = mcp::parse_message(line);
    check(reply["id"] == 3 && reply["result"].is_object(),
          "stdio handles the next ping");
}

void test_inferred_tools() {
    Counter borrowed;
    mcp::Server server{"inferred", "1"};
    bool null_receiver_rejected = false;
    try {
        server.tool("null", "", mcp::args("delta"), std::unique_ptr<Counter>{},
                    &Counter::add);
    } catch (const std::invalid_argument &) {
        null_receiver_rejected = true;
    }
    check(null_receiver_rejected,
          "inferred member registration rejects a null receiver");
    const auto null_rejected = [](auto &&register_tool) {
        try {
            register_tool();
            return false;
        } catch (const std::invalid_argument &) {
            return true;
        }
    };
    check(null_rejected([&] {
              server.tool("null", mcp::args("left", "right"),
                          static_cast<decltype(&named_add)>(nullptr));
          }),
          "inferred function registration rejects a null callback");
    check(null_rejected([&] {
              server.add_tool("null", "",
                              mcp::arguments(mcp::arg<int>("value")),
                              static_cast<int (*)(int)>(nullptr));
          }),
          "explicit argument registration rejects a null callback");
    check(null_rejected([&] {
              server.add_tool<ExplicitCallbackInput>(
                  "null", "",
                  static_cast<int (*)(const mcp::RequestContext &,
                                      ExplicitCallbackInput)>(nullptr));
          }),
          "explicit reflected registration rejects a null contextual callback");
    check(null_rejected([&] {
              server.tool("null", "", mcp::args("delta"), borrowed,
                          static_cast<decltype(&Counter::add)>(nullptr));
          }),
          "member registration rejects a null callback");
    server.tool("sum", mcp::args(std::string("left"), "right"), named_add);
    server.tool("owned", "Own the receiver", mcp::args("delta"),
                std::make_unique<Counter>(), &Counter::add);
    server.tool("borrowed", "Borrow the receiver", mcp::args("delta"),
                std::ref(borrowed), &Counter::add);
    server.tool("pointer", mcp::args("left", "right"), &named_add);
    server.tool("move_only", mcp::args("delta"),
                [counter = std::make_unique<Counter>()](int delta) {
                    return counter->add(delta);
                });
    server.add_tool("overloaded", "", mcp::arguments(mcp::arg<int>("value")),
                    Overloaded{});
    server.add_tool("generic", "", mcp::arguments(mcp::arg<int>("value")),
                    [](auto value) { return value; });

    mcp::Session session;
    ready(server, session);
    const auto invoke = [&](std::string name, mcp::Json arguments) {
        const auto response = server.dispatch(
            session,
            request("tools/call", {{"name", std::move(name)},
                                   {"arguments", std::move(arguments)}}));
        return response->at("result").at("structuredContent").at("value");
    };
    check(invoke("sum", {{"left", 20}, {"right", 22}}) == 42,
          "infer free function parameter and return types");
    check(invoke("pointer", {{"left", 1}, {"right", 2}}) == 3,
          "infer function pointer");
    check(invoke("owned", {{"delta", 2}}) == 2 &&
              invoke("owned", {{"delta", 3}}) == 5,
          "owned member receiver retains state");
    check(invoke("borrowed", {{"delta", 7}}) == 7 && borrowed.total == 7,
          "reference_wrapper borrows the receiver");
    check(invoke("move_only", {{"delta", 11}}) == 11 &&
              invoke("move_only", {{"delta", 8}}) == 19,
          "inferred move-only callback retains state");
    check(invoke("overloaded", {{"value", 13}}) == 13,
          "explicit argument works for overloaded functor");
    check(invoke("generic", {{"value", 12}}) == 12,
          "explicit argument works for generic callback");
}

void test_tool_groups() {
    mcp::Server server{"groups", "1"};
    auto draft = mcp::make_tool("stable", mcp::args(), [] { return 8; })
                     .title("Display title")
                     .annotations({.title = "Legacy title",
                                   .destructive = false,
                                   .idempotent = true,
                                   .open_world = false});
    draft.description("Detached description").read_only(false);
    check(server.list_tools()["tools"].empty(),
          "draft must not register implicitly");
    server.add_tool(std::move(draft));
    const auto published = server.list_tools()["tools"].at(0);
    check(published["title"] == "Display title" &&
              published["description"] == "Detached description",
          "title and description are advertised");
    check(published["annotations"] == mcp::Json{{"title", "Legacy title"},
                                                {"readOnlyHint", false},
                                                {"destructiveHint", false},
                                                {"idempotentHint", true},
                                                {"openWorldHint", false}},
          "explicit false and true hints survive serialization");

    mcp::ToolGroup collision;
    collision.add(mcp::make_tool("first", mcp::args(), [] { return 1; }));
    collision.add(mcp::make_tool("stable", mcp::args(), [] { return 2; }));
    bool rejected = false;
    try {
        server.add_tools(std::move(collision));
    } catch (const std::invalid_argument &) {
        rejected = true;
    }
    check(rejected && server.list_tools()["tools"].size() == 1,
          "group collision publishes no tools");

    mcp::ToolGroup duplicates;
    duplicates.add(mcp::make_tool("duplicate", mcp::args(), [] {}));
    duplicates.add(mcp::make_tool("duplicate", mcp::args(), [] {}));
    rejected = false;
    try {
        server.add_tools(std::move(duplicates));
    } catch (const std::invalid_argument &) {
        rejected = true;
    }
    check(rejected && server.list_tools()["tools"].size() == 1,
          "internal duplicates publish no tools");

    mcp::ToolGroup parent, child;
    parent.add(mcp::make_tool("first", mcp::args(), [] { return 1; }));
    child.add(
        mcp::make_tool("second", mcp::args(),
                       [value = std::make_unique<int>(42)] { return *value; }));
    parent.append(std::move(child));
    server.add_tools(std::move(parent));
    check(server.list_tools()["tools"].size() == 3,
          "composed groups publish every tool");
    mcp::Session session;
    ready(server, session);
    const auto response =
        server.dispatch(session, request("tools/call", {{"name", "second"}}));
    check(response->at("result").at("structuredContent").at("value") == 42,
          "group preserves callback ownership");
    mcp::ToolGroup late;
    late.add(mcp::make_tool("late", mcp::args(), [] {}));
    bool sealed = false;
    try {
        server.add_tools(std::move(late));
    } catch (const std::logic_error &) {
        sealed = true;
    }
    check(sealed && server.list_tools()["tools"].size() == 3,
          "sealed registry rejects group");
}

struct StandaloneCounter {
    using Input = void;
    using Output = int;
    using Error = void;

    static constexpr auto name = "standalone";
    static constexpr auto description = "Own a stateful tool";
    std::unique_ptr<int> count = std::make_unique<int>(0);

    Output operator()() { return ++*count; }
};

struct InvalidContract : StandaloneCounter {
    using Output = bool;
};

static_assert(mcp::ToolContract<StandaloneCounter>);
static_assert(mcp::ToolContract<InvalidContract>);
static_assert(!mcp::ToolImplementation<InvalidContract, InvalidContract>);
static_assert(mcp::ToolImplementation<StandaloneCounter, StandaloneCounter>);
static_assert(mcp::ToolContract<EmptyResultContract>);
static_assert(
    !mcp::ToolImplementation<EmptyResultContract, EmptyResultContract>);
static_assert(!mcp::ToolContract<int>);
static_assert(!mcp::expected_traits<int>::value);

#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L

struct CheckedTool {
    using Input = CheckedInput;
    using Output = int;
    using Error = ArithmeticError;

    static constexpr auto name = "checked";
    static constexpr auto description = "Check that an integer is nonnegative";

    std::expected<Output, Error> operator()(const Input &input) const {
        if (input.value < 0) {
            return std::unexpected(ArithmeticError::negative);
        }
        if (input.value == 17) {
            throw std::logic_error("private token");
        }
        return input.value;
    }
};

static_assert(mcp::ToolContract<CheckedTool>);
static_assert(
    mcp::expected_traits<const std::expected<void, ArithmeticError> &>::value);

void test_expected_tools() {
    mcp::Server server{"expected", "1"};
    server.add_tool(CheckedTool{});
    server.tool(
        "empty", mcp::args(),
        [first = true]() mutable -> std::expected<void, mcp::ToolError> {
            if (std::exchange(first, false)) {
                return {};
            }
            return std::unexpected(mcp::ToolError("Already completed"));
        });
    server.tool("private", mcp::args(),
                []() -> std::expected<int, std::string> {
                    return std::unexpected("private error text");
                });
    server.tool("raw", mcp::args(),
                []() -> std::expected<mcp::ToolResult, int> {
                    return mcp::ToolResult::text("plain text");
                });

    const auto tools = server.list_tools().at("tools");
    check(tools.at(0)["description"] == CheckedTool::description,
          "autonomous description published");
    check(tools.at(0)["outputSchema"]["properties"]["value"]["type"] ==
              "integer",
          "schema describes only expected success");
    check(tools.at(1)["outputSchema"]["additionalProperties"] == false,
          "void success has empty object schema");
    check(!tools.at(3).contains("outputSchema"),
          "custom tool result has no manufactured output schema");

    mcp::Session session;
    ready(server, session);
    const auto invoke = [&](std::string_view name,
                            mcp::Json arguments = mcp::Json::object()) {
        return *server.dispatch(
            session,
            request("tools/call",
                    {{"name", name}, {"arguments", std::move(arguments)}}));
    };
    check(invoke("checked",
                 {{"value", 4}})["result"]["structuredContent"]["value"] == 4,
          "expected value encoded");
    const auto failure = invoke("checked", {{"value", -1}});
    check(failure.contains("result") && failure["result"]["isError"] == true &&
              failure["result"]["content"][0]["text"] ==
                  "Use a nonnegative value" &&
              !failure["result"].contains("structuredContent"),
          "domain error is an MCP tool result");
    check(invoke("checked", {{"value", 17}})["result"]["content"][0]["text"] ==
              "Tool execution failed",
          "unexpected exception is sanitized");
    check(invoke("empty")["result"]["structuredContent"] == mcp::Json::object(),
          "expected void success");
    check(invoke("empty")["result"]["content"][0]["text"] ==
              "Already completed",
          "expected void error");
    check(invoke("private")["result"]["content"][0]["text"] ==
              "Tool execution failed",
          "unknown error is sanitized");
    check(invoke("raw")["result"]["content"][0]["text"] == "plain text",
          "expected ToolResult is passed through");
}

#endif

void test_protocol_revisions() {
    constexpr auto modern = mcp::ProtocolVersion::v2026_07_28;
    static_assert(mcp::parse_protocol_version("2026-07-28") == modern);
    mcp::Server server{"both", "1", mcp::ToolRegistration::while_serving};
    server.add_resource({.uri = "memory://status", .name = "status"},
                        [](const mcp::RequestContext &) {
                            return std::vector<mcp::ResourceContents>{
                                mcp::TextResourceContents{
                                    "memory://status", "ready", "text/plain"}};
                        });
    server.add_tool("values", "", mcp::arguments(),
                    [] { return std::vector<int>{1, 2}; });
    const mcp::Json raw_schema = {
        {"$schema", "https://json-schema.org/draft/2020-12/schema"},
        {"$defs", {{"integer", {{"type", "integer"}}}}},
        {"$ref", "#/$defs/integer"},
        {"examples", mcp::Json::array({42})}};
    server.add_raw_tool(
        "raw_integer", "", mcp::arguments().schema(),
        [](const mcp::Json &) {
            return mcp::ToolResult::structured(
                42, mcp::ProtocolVersion::v2026_07_28);
        },
        raw_schema);
    server.add_tool("ratio", "", mcp::arguments(), [] { return -2.5; });
    server.add_tool("enabled", "", mcp::arguments(), [] { return true; });
    server.add_tool("choice", "", mcp::arguments(), [] {
        return mcp::untagged_variant<int, std::string>{"two"};
    });
    server.add_tool("labels", "", mcp::arguments(),
                    [] { return std::map<std::string, int>{{"two", 2}}; });
    server.add_tool("nothing", "", mcp::arguments(),
                    [] { return std::optional<int>{}; });
    server.add_tool("inspect", "", mcp::arguments(),
                    [](const mcp::RequestContext &ctx) {
                        return ctx.client_info && ctx.client_capabilities &&
                               ctx.metadata && ctx.metadata->size() == 1 &&
                               ctx.metadata->contains("com.example.mcp/value");
                    });
    const mcp::Json meta{
        {"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
        {"io.modelcontextprotocol/clientCapabilities", mcp::Json::object()},
        {"io.modelcontextprotocol/clientInfo",
         {{"name", "probe"}, {"version", "1"}}},
        {"dev.mcp/hidden", 1},
        {"com.example.mcp/value", 2}};
    mcp::Session session;
    const auto dispatch = [&](std::string method, mcp::Json params) {
        return server
            .dispatch(session, request(std::move(method), std::move(params)))
            .value();
    };
    const auto inspected =
        dispatch("tools/call", {{"name", "inspect"}, {"_meta", meta}});
    check(inspected.at("result").at("structuredContent") == true,
          "application metadata is isolated");
    server.add_tool("late", "", mcp::arguments(),
                    [] { return std::string("published"); });
    check(dispatch("tools/call", {{"name", "late"}, {"_meta", meta}})
                  .at("result")
                  .at("structuredContent") == "published",
          "registration after first dispatch");
    auto unknown = meta;
    unknown["io.modelcontextprotocol/protocolVersion"] = "2099-01-01";
    const auto error =
        dispatch("server/discover", {{"_meta", unknown}}).at("error");
    check(error.at("code") == -32022 &&
              error.at("data").at("requested") == "2099-01-01" &&
              error.at("data").at("supported").size() == 2,
          "modern version rejection");
    check(dispatch("server/discover", mcp::Json::object()).contains("error"),
          "missing discovery metadata");
    check(dispatch("ping", {{"_meta", meta}}).at("error").at("code") == -32601,
          "modern ping removed");
    for (const auto version : {modern, mcp::ProtocolVersion::v2025_11_25}) {
        mcp::Session connection;
        std::optional<mcp::Json> reply;
        mcp::Client client(
            {[&](const mcp::Json &msg, std::optional<mcp::ProtocolVersion>) {
                 reply = server.dispatch(connection, msg);
             },
             [&] { return std::exchange(reply, std::nullopt); }});
        const auto info = client.connect(version, "test", "1");
        check(info.contains("resultType") == (version == modern),
              "era-specific discovery");
        if (version == modern) {
            check(info.at("_meta")
                          .at("io.modelcontextprotocol/serverInfo")
                          .at("name") == "both",
                  "server identity in result metadata");
        }
        check(client.list_resources().at("resources").at(0).at("uri") ==
                  "memory://status",
              "resource catalog");
        check(client.read_resource("memory://status")
                      .at("contents")
                      .at(0)
                      .at("text") == "ready",
              "resource read");
        try {
            (void)client.read_resource("memory://missing");
            check(false, "missing resource unexpectedly resolved");
        } catch (const mcp::CallError &failure) {
            check(failure.code() == (version == modern ? -32602 : -32002),
                  "resource error follows revision");
        }
        const auto listed = client.list_tools();
        const auto raw = std::ranges::find(listed.tools, "raw_integer",
                                           &mcp::RemoteTool::name);
        check(raw != listed.tools.end(), "raw tool listed for both revisions");
        const auto &schema = raw->descriptor.at("outputSchema");
        if (version == modern) {
            check(schema == raw_schema,
                  "modern raw output schema preserves local references");
        } else {
            const auto &inner = schema.at("properties").at("value");
            check(schema.at("$schema") == raw_schema.at("$schema") &&
                      inner.at("$ref") == "#/properties/value/$defs/integer" &&
                      inner.at("$defs") == raw_schema.at("$defs"),
                  "raw local pointers resolve inside the legacy envelope");
        }
        const auto raw_result = client.call_dynamic("raw_integer");
        const auto &payload_integer = raw_result.at("structuredContent");
        check((version == modern ? payload_integer
                                 : payload_integer.at("value")) == 42 &&
                  mcp::Json::parse(raw_result.at("content")
                                       .at(0)
                                       .at("text")
                                       .get<std::string>()) == payload_integer,
              "raw tool projects matching numeric text and structure");
        const auto arrays = client.bind<void, std::vector<int>>("values")();
        check(arrays.value == std::vector<int>({1, 2}),
              "bound array across revisions");
        const auto &payload = arrays.response.at("structuredContent");
        check(payload.is_array() == (version == modern) &&
                  mcp::Json::parse(arrays.response.at("content")
                                       .at(0)
                                       .at("text")
                                       .get<std::string>()) == payload,
              "matching text and structured projections");
        const auto verify_result = [&]<class T>(const char *name,
                                                const T &expected) {
            const auto bound = client.bind<void, T>(name);
            const auto result = bound();
            const auto &structured = result.response.at("structuredContent");
            check(mcp::encode(result.value) == mcp::encode(expected),
                  "typed result round trip in negotiated revision");
            check(mcp::Json::parse(result.response.at("content")
                                       .at(0)
                                       .at("text")
                                       .template get<std::string>()) ==
                      structured,
                  "text projection matches the structured value");
        };
        verify_result("ratio", -2.5);
        verify_result("enabled", true);
        verify_result("late", std::string("published"));
        verify_result("choice", mcp::untagged_variant<int, std::string>{"two"});
        verify_result("labels", std::map<std::string, int>{{"two", 2}});
        const auto absent = client.bind<void, std::optional<int>>("nothing")();
        check(!absent.value &&
                  absent.response.at("structuredContent").is_null() ==
                      (version == modern),
              "explicit null survives the client round trip");
    }
}

void test_tasks() {
    {
        using namespace std::chrono_literals;
        mcp::TaskStore store(2, 30s);
        const auto later = store.create();
        const auto early = store.create(nullptr, {}, 25ms);
        const auto id = store.snapshot(early).at("taskId").get<std::string>();
        std::promise<void> expired;
        auto completion = expired.get_future();
        const std::stop_callback notify(early.stop_token(),
                                        [&] { expired.set_value(); });
        check(completion.wait_for(3s) == std::future_status::ready &&
                  !later.stop_token().stop_requested() && !store.get(id) &&
                  !early.complete(mcp::ToolResult::text("late")),
              "task TTL expires independently of other store operations");
        (void)store.create();
    }

    {
        mcp::TaskStore store;
        mcp::AuthContext owner{
            .subject = "alice", .issuer = "fixture", .scopes = {"tasks:write"}};
        const auto task = store.create(&owner, {"tasks:write"});
        const auto id = store.snapshot(task).at("taskId").get<std::string>();
        auto reduced = owner;
        reduced.scopes.clear();
        auto other = owner;
        other.subject = "bob";
        check(
            !store.get(id, &other) && !store.get(id, &reduced) &&
                !store.update(id, mcp::Json::object(), &reduced) &&
                !store.cancel(id, &reduced) && store.get(id, &owner) &&
                store.cancel(id, &owner),
            "task access requires the owner and the original operation scopes");
    }

    mcp::Server server{"jobs", "1"};
    server.enable_tasks(
        std::make_shared<mcp::TaskStore>(4, std::chrono::minutes(2)));
    std::optional<mcp::TaskHandle> event;
    server.add_task_tool("wait", "", mcp::arguments().schema(),
                         [&](mcp::TaskHandle task, const mcp::RequestContext &,
                             const mcp::Json &) { event = std::move(task); });
    server.add_task_tool(
        "optional_task", "", mcp::arguments().schema(),
        [&](mcp::TaskHandle task, const mcp::RequestContext &,
            const mcp::Json &) {
            (void)task.complete(mcp::ToolResult::text("deferred"));
        },
        {},
        [](const mcp::RequestContext &, const mcp::Json &) {
            return mcp::ToolResult::text("immediate");
        });
    server.add_tool("inline", "", mcp::arguments(), [] { return 2; });
    mcp::Session session;
    std::optional<mcp::Json> reply;
    mcp::Client client({[&](const mcp::Json &msg, auto) {
                            reply = server.dispatch(session, msg);
                        },
                        [&] { return std::exchange(reply, std::nullopt); }});
    (void)client.connect_auto("tasks", "1");
    try {
        (void)client.call_dynamic("wait");
        check(false, "created task without negotiated extension");
    } catch (const mcp::CallError &error) {
        check(error.code() == -32021 && !event,
              "missing capability checked before invoking starter");
    }
    check(
        client.call_dynamic("optional_task").at("content").at(0).at("text") ==
                "immediate" &&
            client.call_with_tasks("optional_task").at("resultType") == "task",
        "task tool selects its fallback when the extension was not negotiated");
    check(client.call_with_tasks("inline").at("structuredContent") == 2,
          "inline tool under tasks capability");
    client.set_request_capabilities(
        {{"elicitation", {{"form", mcp::Json::object()}}}});
    const auto seed = client.call_with_tasks("wait");
    const auto id = seed.at("taskId").get<std::string>();
    check(seed.at("resultType") == "task" &&
              client.get_task(id).at("status") == "working",
          "published task");
    const mcp::Json input{
        {"method", "elicitation/create"},
        {"params",
         {{"mode", "form"},
          {"message", "Choose"},
          {"requestedSchema",
           {{"type", "object"}, {"properties", mcp::Json::object()}}}}}};
    check(event->request_input("choice", input),
          "task requests external input");
    check(client.get_task(id).at("inputRequests").at("choice") == input,
          "outstanding task input");
    client.update_task(id, {{"choice", {{"action", "accept"}}}});
    check(event->take_response("choice")->at("action") == "accept" &&
              !event->take_response("choice"),
          "task input delivered once");
    check(!event->request_input("choice", input), "input keys remain unique");
    check(event->complete(mcp::ToolResult::text("done")),
          "external event completes task");
    check(client.get_task(id).at("result").at("content").at(0).at("text") ==
              "done",
          "final task result");
    const auto other =
        client.call_with_tasks("wait").at("taskId").get<std::string>();
    client.cancel_task(other);
    check(event->stop_token().stop_requested() &&
              !event->complete(mcp::ToolResult::text("late")) &&
              client.get_task(other).at("status") == "cancelled",
          "terminal cancellation wins");
    try {
        (void)client.get_task("missing");
        check(false, "nonexistent task accepted");
    } catch (const mcp::CallError &error) {
        check(error.code() == -32602, "unknown task identifier");
    }

    mcp::Session legacy_session;
    mcp::Client legacy({[&](const mcp::Json &msg, auto) {
                            reply = server.dispatch(legacy_session, msg);
                        },
                        [&] { return std::exchange(reply, std::nullopt); }});
    (void)legacy.initialize("legacy-tasks", "1");
    check(legacy.call_dynamic("optional_task").at("content").at(0).at("text") ==
              "immediate",
          "legacy client receives the synchronous task fallback");
}

#ifndef _WIN32
void test_controlled_stdio_pipe() {
    using namespace std::chrono_literals;

    struct Pipe {
        int ends[2]{-1, -1};
        Pipe() {
            if (::pipe(ends) != 0) {
                throw std::runtime_error("Could not create test pipe");
            }
            for (const auto fd : ends) {
                if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
                    ::close(ends[0]);
                    ::close(ends[1]);
                    throw std::runtime_error("Could not set nonblocking mode");
                }
            }
        }
        ~Pipe() {
            ::close(ends[0]);
            ::close(ends[1]);
        }
        Pipe(const Pipe &) = delete;
        Pipe &operator=(const Pipe &) = delete;
    };

    {
        Pipe requests;
        Pipe replies;
        auto stream =
            mcp::stdio_client_transport(replies.ends[0], requests.ends[1]);
        ::close(requests.ends[0]);
        requests.ends[0] = -1;
        bool broken_pipe = false;
        try {
            stream.send(mcp::Json::object(), std::nullopt);
        } catch (const std::system_error &error) {
            broken_pipe = error.code() == std::errc::broken_pipe;
        }
        check(broken_pipe,
              "Closed MCP pipe returned an error without raising SIGPIPE");
    }

    for (const bool timeout : {true, false}) {
        Pipe requests;
        Pipe replies;
        std::stop_source stop;
        auto peer = std::async(std::launch::async, [&] {
            auto stream =
                mcp::stdio_client_transport(requests.ends[0], replies.ends[1]);
            mcp::Server server{"pipe", "1"};
            server.add_tool("silent", "", mcp::arguments(), [] { return 1; });
            mcp::Session session;
            const mcp::ClientTransport::CallControl guard{
                std::chrono::steady_clock::now() + 4s, {}};
            const auto discovery = stream.receive_controlled(guard);
            stream.send_controlled(*server.dispatch(session, *discovery),
                                   mcp::ProtocolVersion::v2026_07_28, guard);
            const auto call = stream.receive_controlled(guard);
            if (!timeout) {
                stop.request_stop();
            }
            const auto cancellation = stream.receive_controlled(guard);
            return call && cancellation &&
                   cancellation->at("method") == "notifications/cancelled" &&
                   cancellation->at("params").at("requestId") == call->at("id");
        });
        mcp::Client client(
            mcp::stdio_client_transport(replies.ends[0], requests.ends[1]));
        (void)client.connect_auto("pipe-test", "1");
        const mcp::CallOptions options{
            .timeout = timeout ? std::optional<std::chrono::milliseconds>{50ms}
                               : std::nullopt,
            .stop_token = timeout ? std::stop_token{} : stop.get_token()};
        bool interrupted = false;
        try {
            (void)client.call_dynamic("silent", mcp::Json::object(), options);
        } catch (const mcp::CallError &error) {
            interrupted =
                error.kind() == (timeout ? mcp::CallError::Kind::timeout
                                         : mcp::CallError::Kind::cancelled);
        }
        check(interrupted && peer.get(),
              "Stdio pipe interruption reached the peer");
        try {
            (void)client.call_dynamic("silent");
            check(false, "Interrupted stdio stream was reused");
        } catch (const std::logic_error &) {
        }
    }
}
#endif

void test_client_close_deadline() {
    using namespace std::chrono_literals;
    mcp::Server server{"close-test", "1"};
    server.add_tool("wait", "", mcp::arguments(), [] { return 1; });
    mcp::Session session;
    std::optional<mcp::Json> reply;
    std::binary_semaphore started{0};
    std::binary_semaphore finish{0};
    mcp::Client client({
        .send = [&](const mcp::Json &message,
                    auto) { reply = server.dispatch(session, message); },
        .receive = [&] { return std::exchange(reply, std::nullopt); },
        .fork_exchange =
            [&] {
                return mcp::ClientTransport{
                    .send = [](const mcp::Json &, auto) {},
                    .receive = [] { return std::optional<mcp::Json>{}; },
                    .send_controlled =
                        [&](const mcp::Json &, auto,
                            const mcp::ClientTransport::CallControl &control) {
                            started.release();
                            (void)finish.try_acquire_for(3s);
                            if (control.stop_token.stop_requested()) {
                                throw mcp::CallError(
                                    mcp::CallError::Kind::cancelled,
                                    "fixture cancelled");
                            }
                        },
                };
            },
        .max_async_requests = 1,
    });
    (void)client.initialize("test", "1");
    auto call = client.call_async("wait");
    check(started.try_acquire_for(2s), "Slow exchange entered the transport");
    const auto drained = client.close(10ms);
    finish.release();
    check(!drained && client.close(2s), "Close times out and can be retried");
    try {
        (void)call.get();
        check(false, "Close failed to deliver a stop request");
    } catch (const mcp::CallError &error) {
        check(error.kind() == mcp::CallError::Kind::cancelled,
              "Drained call reports cancellation");
    }
}

void test_stdio_worker_reuse() {
    using namespace std::chrono_literals;
    std::binary_semaphore replies{0};
    class Output : public std::stringbuf {
      public:
        explicit Output(std::binary_semaphore &ready) : ready_(ready) {}
        int sync() override {
            ready_.release();
            return 0;
        }

      private:
        std::binary_semaphore &ready_;
    } output_buffer(replies);

    class Input : public std::streambuf {
      public:
        Input(std::binary_semaphore &ready, std::string frame)
            : ready_(ready), frame_(std::move(frame)) {}
        int_type underflow() override {
            if (sent_ != 0 && !ready_.try_acquire_for(3s)) {
                return traits_type::eof();
            }
            if (sent_ == 4) {
                return traits_type::eof();
            }
            ++sent_;
            setg(frame_.data(), frame_.data(), frame_.data() + frame_.size());
            return traits_type::to_int_type(*gptr());
        }

      private:
        std::binary_semaphore &ready_;
        std::string frame_;
        unsigned sent_ = 0;
    } input_buffer(
        replies,
        R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"count","_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientInfo":{"name":"test","version":"1"},"io.modelcontextprotocol/clientCapabilities":{}}}})"
        "\n");

    mcp::Server server{"pool", "1"};
    server.add_tool("count", "", mcp::arguments(), [] {
        thread_local int count = 0;
        return ++count;
    });
    std::istream input(&input_buffer);
    std::ostream output(&output_buffer);
    check(mcp::run_stdio(server, input, output,
                         {.max_concurrent_requests = 1}) == 0,
          "stdio pool ran to completion");
    std::istringstream responses(output_buffer.str());
    std::string line;
    for (int count = 1; count <= 4; ++count) {
        check(static_cast<bool>(std::getline(responses, line)) &&
                  mcp::Json::parse(line).at("result").at("structuredContent") ==
                      count,
              "stdio reused the worker for successive calls with the same ID");
    }
}

void test_stdio_cancel() {
    using namespace std::chrono_literals;
    mcp::Server server{"cancel", "1"};
    std::atomic<bool> stopped = false;
    server.add_tool("wait", "", mcp::arguments(),
                    [&](const mcp::RequestContext &context) {
                        std::mutex mutex;
                        std::condition_variable_any changed;
                        std::unique_lock lock(mutex);
                        changed.wait_for(lock, context.stop_token, 5s,
                                         [] { return false; });
                        stopped.store(context.stop_token.stop_requested());
                        return 1;
                    });
    mcp::Json meta{
        {"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
        {"io.modelcontextprotocol/clientCapabilities", mcp::Json::object()}};
    auto call = request("tools/call", {{"name", "wait"}, {"_meta", meta}});
    auto busy = call;
    busy["id"] = 2;
    mcp::Json cancel{{"jsonrpc", "2.0"},
                     {"method", "notifications/cancelled"},
                     {"params", {{"requestId", 1}}}};
    std::istringstream input(call.dump() + "\n" + busy.dump() + "\n" +
                             cancel.dump() + "\n");
    std::ostringstream output;
    check(mcp::run_stdio(server, input, output,
                         {.max_concurrent_requests = 1}) == 0,
          "asynchronous stdio");
    const auto response = mcp::Json::parse(output.str());
    check(response.at("id") == 2 && response.contains("error") && stopped,
          "capacity enforced, cancellation observed and cancelled reply "
          "suppressed");
}

void test_probe_fallback() {
    for (const int reject : {-32601, -32602, -32022}) {
        mcp::Server legacy{"legacy", "1"};
        mcp::Session session;
        std::vector<std::string> methods;
        std::optional<mcp::Json> reply;
        mcp::Client client(
            {[&](const mcp::Json &msg, auto) {
                 methods.push_back(msg.at("method").get<std::string>());
                 if (methods.back() == "server/discover") {
                     reply = mcp::rpc_error(msg.at("id"), reject,
                                            "Discovery rejected");
                     if (reject == -32022) {
                         (*reply)["error"]["data"] = {
                             {"supported", {"2099-01-01"}}};
                     }
                 } else {
                     reply = legacy.dispatch(session, msg);
                 }
             },
             [&] { return std::exchange(reply, std::nullopt); }});
        try {
            const auto info = client.connect_auto("test", "1");
            check(reject != -32022 &&
                      info.at("protocolVersion") == "2025-11-25",
                  "legacy probe fallback");
            check(methods ==
                      std::vector<std::string>{"server/discover", "initialize",
                                               "notifications/initialized"},
                  "fallback has no application request to replay");
        } catch (const mcp::CallError &error) {
            check(reject == -32022 && error.code() == reject &&
                      methods.size() == 1,
                  "modern version rejection propagated");
        }
    }
}

void test_standalone_tool() {
    mcp::Server server{"standalone", "1"};
    server.add_tool(StandaloneCounter{});
    mcp::ToolGroup group;
    group.add(mcp::make_tool(StandaloneCounter{}));
    bool rejected = false;
    try {
        server.add_tools(std::move(group));
    } catch (const std::invalid_argument &) {
        rejected = true;
    }
    check(rejected, "autonomous tools share duplicate validation");

    mcp::Session session;
    ready(server, session);
    const auto invoke = [&] {
        return *server.dispatch(
            session, request("tools/call", {{"name", "standalone"}}));
    };
    check(invoke()["result"]["structuredContent"]["value"] == 1 &&
              invoke()["result"]["structuredContent"]["value"] == 2,
          "autonomous callback owns move-only state");
}

} // namespace

int main() {
    try {
        test_tasks();
        test_stdio_cancel();
        test_stdio_worker_reuse();
        test_client_close_deadline();
#ifndef _WIN32
        test_controlled_stdio_pipe();
#endif
        test_probe_fallback();
        test_protocol_revisions();
        test_request_context();
        test_client_errors();
        test_client_response_ids();
        test_remote_rpc_error();
        test_initialize_result();
        test_catalog_pagination();
        test_resource_templates();
        test_completion();
        test_prompt_registration();
        test_prompt_dispatch();
        test_tool_discovery_pagination();
        test_binding();
        test_registry_publication();
        test_tool_execution_policy();
        test_typed_result_content();
        test_shared_structured_result();
        test_stdio_invalid_response();
        test_inferred_tools();
        test_tool_groups();
        test_standalone_tool();
#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
        test_expected_tools();
#endif
        mcp::Server server{"test", "1"};
        int called = 0;
        server.add_tool(
            "small", "bounded integer",
            mcp::arguments(mcp::arg<std::uint8_t>("n").maximum(240)),
            [&](std::uint8_t value) {
                ++called;
                return value;
            });
        server.add_tool("fail", "sanitized unexpected exception",
                        mcp::arguments(), []() -> int {
                            throw std::runtime_error(
                                "private secret must not leak");
                        });
        server.add_tool("void", "void result", mcp::arguments(), [] {});
        server.add_tool(
            "business", "intentional useful failure", mcp::arguments(),
            []() -> int { throw mcp::ToolError("Choose a smaller value"); });
        bool duplicate = false;
        try {
            server.add_tool("small", "", mcp::arguments(), [] { return 1; });
        } catch (const std::invalid_argument &) {
            duplicate = true;
        }
        check(duplicate, "duplicate registration");
        mcp::Session session;
        check((*server.dispatch(
                  session, request("tools/list")))["error"]["code"] == -32002,
              "before init");
        check((*server.dispatch(session, request("ping")))["result"].empty(),
              "ping");
        ready(server, session);
        check((*server.dispatch(session,
                                request("tools/list")))["result"]["tools"]
                      .size() == 4,
              "list size");
        for (const auto &cursor :
             {mcp::Json("unknown"), mcp::Json(42), mcp::Json(nullptr)}) {
            const auto listing = server.dispatch(
                session, request("tools/list", {{"cursor", cursor}}));
            check((*listing)["error"]["code"] == -32602,
                  "unsupported tool list cursor");
        }
        auto call = [&](const mcp::Json &args) {
            return *server.dispatch(
                session, request("tools/call",
                                 {{"name", "small"}, {"arguments", args}}));
        };
        auto result = call({{"n", 240}});
        check(result["result"]["structuredContent"]["value"] == 240,
              "typed call");
        check(mcp::Json::parse(
                  result["result"]["content"][0]["text"].get<std::string>()) ==
                  result["result"]["structuredContent"],
              "text mirrors structured output");
        for (const mcp::Json bad :
             {mcp::Json(-1), mcp::Json(241), mcp::Json(256), mcp::Json(1.1),
              mcp::Json(true), mcp::Json("7")}) {
            check(call({{"n", bad}})["result"]["isError"] == true,
                  "bad numeric value accepted");
        }
        check(call({{"n", 1}, {"extra", false}})["result"]["isError"] == true,
              "unknown field");
        check(called == 1, "callback executed for invalid input");
        auto notification = request(
            "tools/call", {{"name", "small"}, {"arguments", {{"n", 1}}}});
        notification.erase("id");
        check(!server.dispatch(session, notification) && called == 1,
              "notification invoked callback");
        check((*server.dispatch(
                  session, request("tools/call",
                                   {{"name", "missing"}})))["error"]["code"] ==
                  -32602,
              "unknown tool");
        check((*server.dispatch(session,
                                request("unknown")))["error"]["code"] == -32601,
              "unknown method");
        auto secret = *server.dispatch(
            session, request("tools/call", {{"name", "fail"}}));
        check(secret["result"]["isError"] == true &&
                  secret.dump().find("private secret") == std::string::npos,
              "exception privacy");
        auto business = *server.dispatch(
            session, request("tools/call", {{"name", "business"}}));
        check(business["result"]["isError"] == true &&
                  business.dump().find("smaller") != std::string::npos,
              "tool error");
        check((*server.dispatch(
                  session,
                  request("tools/call",
                          {{"name", "void"}})))["result"]["structuredContent"]
                  .is_object(),
              "void output");
        check((*server.dispatch(session,
                                mcp::Json::array()))["error"]["code"] == -32600,
              "batch accepted");
        for (const auto &id :
             {mcp::Json("client-1"), mcp::Json(std::int64_t{-1}),
              mcp::Json(std::uint64_t{18446744073709551615ULL})}) {
            auto ping = request("ping");
            ping["id"] = id;
            check((*server.dispatch(session, ping))["id"].dump() == id.dump(),
                  "ping id round trip");
            ping["params"] = mcp::Json::array();
            const auto error = *server.dispatch(session, ping);
            check(error["id"].dump() == id.dump() &&
                      error["error"]["code"] == -32602,
                  "invalid params preserve the request id");
        }
        auto null_id = request("ping");
        null_id["id"] = nullptr;
        check((*server.dispatch(session, null_id))["error"]["code"] == -32600,
              "null id accepted");
        check(!server.dispatch(session, {{"jsonrpc", "2.0"},
                                         {"id", 99},
                                         {"result", mcp::Json::object()}}),
              "response to response");
        bool sealed = false;
        try {
            server.add_tool("late", "", mcp::arguments(), [] { return 1; });
        } catch (const std::logic_error &) {
            sealed = true;
        }
        check(sealed, "registry not frozen");
        for (const auto &malformed :
             {std::string("{\"x\":1,\"x\":2}"),
              std::string(80, '[') + "0" + std::string(80, ']')}) {
            bool rejected = false;
            try {
                (void)mcp::parse_message(malformed);
            } catch (const mcp::ParseError &) {
                rejected = true;
            }
            check(rejected, "duplicate or depth violation accepted");
        }
        const auto nested = R"([{"key":1},{"key":[true,null]}])";
        check(mcp::parse_message(nested, 3) == mcp::Json::parse(nested),
              "sibling objects can reuse keys and parse at the depth boundary");
        check(mcp::parse_message("[]", 0).is_array(),
              "empty root array fits at depth zero");
        for (const auto malformed :
             {R"({"key":1,"\u006bey":2})", R"([1] [2])", "1e999", "\"\xff\""}) {
            bool rejected = false;
            try {
                (void)mcp::parse_message(malformed);
            } catch (const mcp::ParseError &) {
                rejected = true;
            }
            check(rejected, "invalid escape-equivalent key, suffix, number or "
                            "UTF-8 accepted");
        }
        bool depth_rejected = false;
        try {
            (void)mcp::parse_message(nested, 2);
        } catch (const mcp::ParseError &) {
            depth_rejected = true;
        }
        check(depth_rejected, "nested scalar exceeds the depth boundary");
        std::istringstream input(
            std::string(200, 'x') +
            "\n{bad}\n{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"ping\"}\n");
        std::ostringstream output;
        check(mcp::run_stdio(server, input, output,
                             {.max_message_bytes = 100}) == 0,
              "stdio return");
        std::istringstream lines(output.str());
        std::string line;
        std::getline(lines, line);
        check(mcp::Json::parse(line)["error"]["code"] == -32600,
              "oversize response");
        std::getline(lines, line);
        check(mcp::Json::parse(line)["error"]["code"] == -32700,
              "parse response");
        std::getline(lines, line);
        check(mcp::Json::parse(line)["id"] == 7, "stdio recovery");
        std::cout << "protocol: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "protocol test failed: " << e.what() << '\n';
        return 1;
    }
}
