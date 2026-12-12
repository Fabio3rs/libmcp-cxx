#include <mcp/apps.hpp>
#include <atomic>
#include <barrier>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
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

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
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
    static mcp::ToolErrorDetails details(ArithmeticError) {
        return {.code = "negative_value", .path = "/value",
                .details = {{"minimum", 0}}};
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
    check((*init)["result"]["protocolVersion"].get<std::string>() == mcp::protocol_version,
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

void test_dynamic_parameters() {
    std::string source = "owned";
    auto retained = mcp::param("text", std::string_view(source));
    source = "changed";
    const auto options =
        mcp::params(retained, mcp::param("literal", "value"),
                    mcp::param("absent", std::optional<int>{}),
                    mcp::param("missing", mcp::presence<int>{}),
                    mcp::param("optional", std::optional<int>{7}),
                    mcp::param("null", nullptr),
                    mcp::param("presence_null", mcp::presence<int>{nullptr}),
                    mcp::param("present", mcp::presence<int>{std::in_place, 8}),
                    mcp::param("raw", mcp::Json{{"a", 9}}));
    check(options == mcp::Json{{"text", "owned"},
                               {"literal", "value"},
                               {"optional", 7},
                               {"null", nullptr},
                               {"presence_null", nullptr},
                               {"present", 8},
                               {"raw", {{"a", 9}}}} &&
              mcp::params().is_object() && mcp::params().empty() &&
              mcp::params(retained).at("text") == "owned",
          "parameters own encoded values and preserve absence and null");
    try {
        (void)mcp::params(mcp::param("duplicate", std::optional<int>{}),
                          mcp::param("duplicate", 1));
        check(false, "duplicate parameter accepted");
    } catch (const std::invalid_argument &) {
    }
    try {
        (void)mcp::param("", 1);
        check(false, "empty parameter name accepted");
    } catch (const std::invalid_argument &) {
    }
    try {
        const char *null_string = nullptr;
        (void)mcp::param("null_string", null_string);
        check(false, "null C string parameter accepted");
    } catch (const std::invalid_argument &) {
    }
}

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
    struct ClearTimeout {
        std::unique_ptr<int> state = std::make_unique<int>(1);
        void operator()(mcp::CallOptions &options) && {
            if (state && options.timeout == std::chrono::seconds(1)) {
                options.timeout.reset();
            }
        }
    };
    static_assert(mcp::CallModifier<ClearTimeout>);
    static_assert(!mcp::CallModifier<ClearTimeout &>);
    static_assert(!mcp::CallModifier<mcp::Json>);
    const mcp::call_args::Timeout timeout{std::chrono::seconds(1)};
    check(client.call<SeparateContract>({.value = 40}, timeout, ClearTimeout{})
                  .value == 42,
          "typed call applies move-only modifiers in argument order");
    const auto bound = client.bind<ExplicitCallbackInput, int>("separate");
    check(bound({.value = 40}, timeout, ClearTimeout{}).value == 42 &&
              client.call_dynamic("separate",
                                  mcp::params(mcp::param("value", 40)), timeout,
                                  ClearTimeout{})
                      .at("structuredContent")
                      .at("value") == 42,
          "bound and dynamic calls use the same modifier composition");
    std::stop_source stop;
    stop.request_stop();
    try {
        (void)client.call<EmptyResultContract>(
            mcp::call_args::StopToken{stop.get_token()});
        check(false, "typed call accepted a cancelled request");
    } catch (const mcp::CallError &error) {
        check(error.kind() == mcp::CallError::Kind::cancelled,
              "typed void call forwards cancellation options");
    }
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
                  mcp::tool_args::RequireScope{"review"},
                  mcp::tool_args::Title{"Code review"},
                  mcp::tool_args::RequireScope{"read"},
                  mcp::tool_args::Icons{{{.src = "https://example.org/review.png"}}});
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
        }, mcp::tool_args::Description{"Object by identifier"});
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
            .subject = "reader", .issuer = "fixture", .scopes = {"review", "read"}};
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
        const auto prompt_page = client.list_prompts();
        const auto &review = prompt_page.at("prompts").at(0);
        check(review.at("title") == "Code review" &&
                  review.at("icons").at(0).at("src") ==
                      "https://example.org/review.png" &&
                  review.at("arguments").size() == 2,
              "Typed prompt modifiers preserve callback-derived arguments");
        check(client.list_resource_templates().at("resourceTemplates").at(0)
                      .at("description") == "Object by identifier",
              "Resource template modifiers appear in the catalog");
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
        auth.scopes.pop_back();
        bool denied = false;
        try {
            (void)client.complete(prompt);
        } catch (const mcp::CallError &error) {
            denied = error.code() == -32602;
        }
        check(denied,
              "Completion requires every scope declared by the prompt");
    }
}

void test_resource_templates() {
    using namespace std::chrono_literals;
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
        const auto deadline = std::chrono::steady_clock::now() + 30s;
        unsigned controlled = 0;
        mcp::Client client({
            .send =
                [&](const mcp::Json &message, auto) {
                    reply = server.dispatch(session, message, {}, &auth);
                },
            .receive = [&] { return std::exchange(reply, std::nullopt); },
            .send_controlled =
                [&](const mcp::Json &message, auto,
                    const mcp::ClientTransport::CallControl &control) {
                    check(
                        control.deadline == deadline,
                        "resource read uses the earliest configured deadline");
                    ++controlled;
                    reply = server.dispatch(session, message, {}, &auth);
                },
        });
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
        check(client.read_resource("test://objects/a%20b/data",
                                   mcp::call_args::Timeout{60s},
                                   mcp::call_args::Deadline{deadline})
                          .at("contents")
                          .at(0)
                          .at("text") == "a b" &&
                  client.read_resource("test://private/a.b.json")
                          .at("contents")
                          .at(0)
                          .at("text") == "a.b",
              "Resource templates decode scalar values and preserve literal "
              "suffixes");
        check(controlled == 1, "call control is restored after resource read");
        const auto expired =
            mcp::call_args::Deadline{std::chrono::steady_clock::now() - 1s};
        try {
            (void)client.list_resource_templates(cursor, expired);
            check(false, "expired deadline was accepted");
        } catch (const mcp::CallError &error) {
            check(error.kind() == mcp::CallError::Kind::timeout &&
                      controlled == 1,
                  "expired deadline prevents transport I/O");
        }
        std::stop_source stop;
        stop.request_stop();
        const mcp::call_args::StopToken cancelled{stop.get_token()};
        const auto rejects_without_io = [&](auto operation) {
            try {
                operation();
                return false;
            } catch (const mcp::CallError &error) {
                return error.kind() == mcp::CallError::Kind::cancelled;
            }
        };
        check(rejects_without_io(
                  [&] { (void)client.list_tools({}, cancelled); }) &&
                  rejects_without_io(
                      [&] { (void)client.list_resources({}, cancelled); }) &&
                  rejects_without_io(
                      [&] { (void)client.list_prompts({}, cancelled); }) &&
                  rejects_without_io(
                      [&] { (void)client.get_prompt("p", {}, cancelled); }) &&
                  rejects_without_io(
                      [&] { (void)client.complete({}, cancelled); }) &&
                  rejects_without_io([&] {
                      (void)client.call_with_tasks("t", {}, cancelled);
                  }) &&
                  rejects_without_io(
                      [&] { (void)client.get_task("id", cancelled); }) &&
                  rejects_without_io(
                      [&] { client.update_task("id", {}, cancelled); }) &&
                  rejects_without_io(
                      [&] { client.cancel_task("id", cancelled); }) &&
                  controlled == 1,
              "catalog, prompt, completion and task operations honor "
              "cancellation");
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

void test_catalog_byte_budget() {
    constexpr std::size_t budget = 760;
    const std::string description(140, '\n');
    for (const auto version : {mcp::ProtocolVersion::v2025_11_25,
                               mcp::ProtocolVersion::v2026_07_28}) {
        mcp::Server server{"catalog", "1"};
        server.set_catalog_limits(mcp::catalog_args::MaxItemsPerPage{20},
                                  mcp::catalog_args::MaxBytesPerPage{budget});
        server.set_catalog_page_size(20);
        for (const std::string name : {"a", "b", "c"}) {
            auto tool = mcp::make_tool(name, mcp::args(), [] { return 1; });
            tool.description(description);
            server.add_tool(std::move(tool));
            server.prompt(name, description, mcp::args(),
                          [] { return mcp::PromptResult{}; });
            const auto uri = "test://" + name;
            server.add_resource(
                {.uri = uri, .name = name, .description = description},
                [](const mcp::RequestContext &) {
                    return std::vector<mcp::ResourceContents>{};
                });
            server.add_resource_template(
                {.uri_template = uri + "/{id}",
                 .name = name,
                 .description = description},
                [](const mcp::RequestContext &, std::string_view,
                   const mcp::Json &) {
                    return std::vector<mcp::ResourceContents>{};
                });
        }
        auto large = mcp::make_tool("z", mcp::args(), [] { return 1; });
        large.description(std::string(budget, 'x')).require_scope("large");
        server.add_tool(std::move(large));

        mcp::Session session;
        mcp::AuthContext principal{.subject = "owner", .issuer = "fixture"};
        std::optional<mcp::Json> reply;
        std::size_t response_bytes = 0;
        mcp::Client client(
            {[&](const mcp::Json &message, auto) {
                 reply = server.dispatch(session, message, {}, &principal);
                 response_bytes = reply ? reply->dump().size() : 0;
             },
             [&] { return std::exchange(reply, std::nullopt); }});
        (void)client.connect(version, "catalog-bytes", "1");
        const auto verify = [&](auto list, const char *field) {
            std::optional<std::string> cursor;
            std::vector<std::string> names;
            unsigned pages = 0;
            do {
                const auto page = list(cursor);
                check(++pages <= 3 && response_bytes <= budget,
                      "catalog response fits the byte budget");
                for (const auto &descriptor : page.at(field)) {
                    names.push_back(
                        descriptor.at("name").template get<std::string>());
                }
                cursor.reset();
                if (page.contains("nextCursor")) {
                    cursor = page.at("nextCursor").template get<std::string>();
                }
            } while (cursor);
            check(pages > 1 && names == std::vector<std::string>{"a", "b", "c"},
                  "byte pagination retains all visible descriptors in order");
        };
        verify(
            [&](auto cursor) {
                const auto page = client.list_tools(cursor);
                mcp::Json entries = mcp::Json::array();
                for (const auto &tool : page.tools) {
                    entries.push_back(tool.descriptor);
                }
                mcp::Json result{{"tools", std::move(entries)}};
                if (page.next_cursor) {
                    result["nextCursor"] = *page.next_cursor;
                }
                return result;
            },
            "tools");
        verify([&](auto cursor) { return client.list_prompts(cursor); },
               "prompts");
        verify([&](auto cursor) { return client.list_resources(cursor); },
               "resources");
        verify(
            [&](auto cursor) { return client.list_resource_templates(cursor); },
            "resourceTemplates");

        principal.scopes = {"large"};
        bool rejected = false;
        try {
            std::optional<std::string> cursor;
            for (unsigned page = 0; page < 4; ++page) {
                cursor = client.list_tools(cursor).next_cursor;
                if (!cursor) {
                    break;
                }
            }
        } catch (const mcp::CallError &error) {
            rejected = error.code() == -32603 &&
                       std::string_view(error.what()).find("page byte limit") !=
                           std::string_view::npos;
        }
        check(rejected,
              "an oversized visible descriptor is reported explicitly");

        const auto compact_page = [version](std::size_t byte_limit) {
            mcp::Server compact{"compact-catalog", "1"};
            compact.set_catalog_limits({2, byte_limit});
            const auto result = [] { return mcp::PromptResult{}; };
            compact.prompt("a", std::string(100, 'x'), mcp::args(), result);
            compact.prompt("b", "", mcp::args(), result);
            mcp::Session session;
            std::optional<mcp::Json> reply;
            std::size_t wire_size = 0;
            mcp::Client client(
                {[&](const mcp::Json &message, auto) {
                     reply = compact.dispatch(session, message);
                     wire_size = reply ? reply->dump().size() : 0;
                 },
                 [&] { return std::exchange(reply, std::nullopt); }});
            (void)client.connect(version, "compact", "1");
            const auto page = client.list_prompts();
            check(page.at("prompts").size() == 2 &&
                      !page.contains("nextCursor"),
                  "terminal page can fit without reserving cursor bytes");
            return wire_size;
        };
        const auto exact_size = compact_page(1024);
        check(compact_page(exact_size) == exact_size,
              "terminal page fits the exact wire budget");
    }
}

void test_client_extension_advertisement() {
    const mcp::Json extensions{{"example.test/view", {{"enabled", true}}}};
    const mcp::Json server_settings{{"version", "1"}};
    for (const auto revision : {mcp::ProtocolVersion::v2025_11_25,
                                mcp::ProtocolVersion::v2026_07_28}) {
        mcp::Server server{"extensions", "1"};
        unsigned invocations = 0;
        server.add_tool(mcp::make_tool("answer", mcp::args(), [&] {
                            ++invocations;
                            return 42;
                        }),
                        mcp::tool_args::RequireClientExtension{"example.test/view"});
        server.register_extension("example.test/view", server_settings);
        bool duplicated = false;
        try {
            server.register_extension("example.test/view");
        } catch (const std::invalid_argument &) {
            duplicated = true;
        }
        check(duplicated, "duplicate extension registration is rejected");
        mcp::Session session;
        std::optional<mcp::Json> reply;
        std::vector<mcp::Json> requests;
        mcp::Client client({
            [&](const mcp::Json &input, auto) {
                requests.push_back(input);
                reply = server.dispatch(session, input);
            },
            [&] { return std::exchange(reply, std::nullopt); },
        });
        client.set_client_extensions(extensions);
        const auto connected = client.connect(revision, "client", "1");
        check(connected.at("capabilities").at("extensions").at("example.test/view") ==
                  server_settings,
              "server advertises extensions in both revisions");
        (void)client.call_dynamic("answer");
        if (revision == mcp::ProtocolVersion::v2025_11_25) {
            check(requests.at(0).at("params").at("capabilities").at("extensions") ==
                      extensions,
                  "legacy initialize announces configured extension settings");
        } else {
            const auto on_wire = [](const mcp::Json &input) -> const mcp::Json & {
                return input.at("params").at("_meta")
                    .at("io.modelcontextprotocol/clientCapabilities").at("extensions");
            };
            check(on_wire(requests.front()) == extensions &&
                      on_wire(requests.back()) == extensions,
                  "modern discovery and requests announce configured extensions");
        }
        auto missing = requests.back();
        if (revision == mcp::ProtocolVersion::v2025_11_25) {
            session.legacy_client_capabilities.erase("extensions");
        } else {
            missing["params"]["_meta"]["io.modelcontextprotocol/clientCapabilities"]
                .erase("extensions");
        }
        const auto denied = server.dispatch(session, missing);
        check(invocations == 1 &&
                  denied->at("error").at("data").at("requiredCapabilities") ==
                      mcp::Json{{"extensions", {{"example.test/view", mcp::Json::object()}}}},
              "the tool requires its extension in the applicable capability envelope");
        bool rejected = false;
        try {
            client.set_client_extensions(mcp::Json::object());
        } catch (const std::logic_error &) {
            rejected = true;
        }
        check(rejected, "configured extension defaults are set before connecting");
    }
}

void test_implicit_catalog_options() {
    using namespace std::chrono_literals;
    mcp::Server server{"implicit-catalog", "1"};
    server.set_catalog_page_size(1);
    server.tool("first", mcp::args(), [] { return 0; });
    server.tool("target", mcp::args(), [] { return 42; });
    mcp::Session session;
    std::optional<mcp::Json> reply;
    const auto dispatch = [&](const mcp::Json &message) {
        reply = server.dispatch(session, message);
    };

    const auto deadline = std::chrono::steady_clock::now() + 5s;
    const mcp::Json capabilities{{"roots", mcp::Json::object()}};
    std::vector<std::string> methods;
    std::vector<std::size_t> remaining_bytes;
    mcp::Client client({
        .send = [&](const mcp::Json &message, auto) { dispatch(message); },
        .receive = [&] { return std::exchange(reply, std::nullopt); },
        .needs_tool_schema = [](std::string_view) { return true; },
        .send_controlled =
            [&](const mcp::Json &message, auto,
                const mcp::ClientTransport::CallControl &control) {
                const auto &meta = message.at("params").at("_meta");
                check(meta.value("example.test/route", "") == "workspace" &&
                          meta.at("io.modelcontextprotocol/clientCapabilities") ==
                              capabilities,
                      "Implicit catalog lookup preserves the call envelope");
                check(control.deadline == deadline,
                      "Implicit catalog lookup shares the call deadline");
                methods.push_back(message.at("method").get<std::string>());
                remaining_bytes.push_back(control.remaining_response_bytes());
                dispatch(message);
            },
    });
    (void)client.connect(mcp::ProtocolVersion::v2026_07_28, "test", "1");
    const auto result = client.call_dynamic(
        "target", mcp::Json::object(),
        mcp::call_args::Deadline{deadline},
        mcp::call_args::MaxResponseSize{4096},
        mcp::call_args::Metadata{{{"example.test/route", "workspace"}}},
        mcp::call_args::RequestCapabilities{capabilities});
    check(result.at("structuredContent") == 42 &&
              methods == std::vector<std::string>{
                  "tools/list", "tools/list", "tools/call"},
          "Implicit lookup traverses the catalog before calling the tool");
    check(remaining_bytes.size() == 3 && remaining_bytes[0] == 4096 &&
              remaining_bytes[1] < remaining_bytes[0] &&
              remaining_bytes[2] < remaining_bytes[1],
          "Catalog pages and tool result share one response budget");
}

void test_required_client_capability() {
    mcp::Server server{"capabilities", "1"};
    unsigned invocations = 0;
    auto tool = mcp::make_tool("guarded", mcp::args(), [&] {
        ++invocations;
        return 42;
    });
    mcp::tool_args::RequireClientCapability{"sampling"}(tool);
    server.add_tool(std::move(tool));
    mcp::Session session;
    std::optional<mcp::Json> response;
    unsigned sent = 0;
    mcp::Json wire;
    mcp::Client client({
        [&](const mcp::Json &message, auto) {
            ++sent;
            wire = message;
            response = server.dispatch(session, message);
        },
        [&] { return std::exchange(response, std::nullopt); }});
    (void)client.connect(mcp::ProtocolVersion::v2026_07_28, "test", "1");
    for (const auto &caps : {mcp::Json::object(), mcp::Json{{"sampling", false}}}) {
        client.set_request_capabilities(caps);
        bool rejected = false;
        try {
            (void)client.call_dynamic("guarded");
        } catch (const mcp::CallError &error) {
            rejected = error.code() == -32021 &&
                error.data().at("requiredCapabilities") ==
                    mcp::Json{{"sampling", mcp::Json::object()}};
        }
        check(rejected && invocations == 0,
              "Missing or malformed capability prevents tool invocation");
    }
    client.set_request_capabilities({{"sampling", mcp::Json::object()}});
    check(client.call_dynamic("guarded").at("structuredContent") == 42 &&
              invocations == 1,
          "Declared client capability permits the tool invocation");

    const auto before_invalid = sent;
    for (const auto &invalid : {
             mcp::Json::array(),
             mcp::Json{{"extensions", {{"example.com/custom", true}}}},
             mcp::Json{{"extensions", {{"io.modelcontextprotocol/tasks",
                                       mcp::Json::object()}}}}}) {
        bool rejected = false;
        try {
            (void)client.call_dynamic(
                "guarded", mcp::Json::object(),
                mcp::call_args::RequestCapabilities{invalid});
        } catch (const std::invalid_argument &) {
            rejected = true;
        }
        check(rejected && sent == before_invalid,
              "Invalid capabilities are rejected before dispatch");
    }
    try {
        (void)client.call_dynamic(
            "guarded", mcp::Json::object(),
            mcp::call_args::RequestCapabilities{mcp::Json::object()});
        check(false, "Capability inherited despite per-call replacement");
    } catch (const mcp::CallError &error) {
        check(error.code() == -32021 && invocations == 1,
              "An empty capability override suppresses the client's defaults");
    }
    const mcp::Json custom{{"example.com/settings", {{"enabled", true}}}};
    const auto combined = client.call_dynamic(
        "guarded", mcp::Json::object(),
        mcp::call_args::RequestCapabilities{{{"extensions", custom}}},
        mcp::call_args::OnSampling{
            .callback = [](const mcp::SamplingRequest &) -> mcp::Json {
                throw std::logic_error("Unexpected sampling request");
            },
            .tools = true});
    const auto &caps = wire.at("params").at("_meta")
                           .at("io.modelcontextprotocol/clientCapabilities");
    check(combined.at("structuredContent") == 42 &&
              caps.at("extensions") == custom &&
              caps.at("sampling") == mcp::Json{{"tools", mcp::Json::object()}},
          "Installed callbacks compose with the per-call capability set");
    (void)client.call_dynamic("guarded");
    const auto &restored = wire.at("params").at("_meta")
                               .at("io.modelcontextprotocol/clientCapabilities");
    check(restored == mcp::Json{{"sampling", mcp::Json::object()}},
          "The next call uses the configured defaults again");
}

void test_legacy_input_callbacks() {
    std::istringstream input(
        R"({"jsonrpc":"2.0","id":1,"result":{"protocolVersion":"2025-11-25","capabilities":{"tools":{}},"serverInfo":{"name":"peer","version":"1"}}})" "\n"
        R"({"jsonrpc":"2.0","id":"form","method":"elicitation/create","params":{"message":"Confirm","requestedSchema":{"type":"object","properties":{"ok":{"type":"boolean"}},"required":["ok"]}}})" "\n"
        R"({"jsonrpc":"2.0","id":"roots","method":"roots/list"})" "\n"
        R"({"jsonrpc":"2.0","id":"sample","method":"sampling/createMessage","params":{"messages":[{"role":"user","content":{"type":"text","text":"Hi"}}],"maxTokens":10}})" "\n"
        R"({"jsonrpc":"2.0","id":"invalid","method":"elicitation/create","params":{"message":"Missing schema"}})" "\n"
        R"({"jsonrpc":"2.0","id":2,"result":{"content":[{"type":"text","text":"Completed"}]}})" "\n");
    std::ostringstream output;
    mcp::Client client(mcp::stdio_client_transport(input, output));
    client.set_legacy_input_handlers({
        .on_elicitation = [](const mcp::FormElicitation &) {
            return mcp::ElicitationAnswer{mcp::ElicitationAnswer::Action::Accept,
                                          mcp::Json{{"ok", true}}};
        },
        .on_roots = [](const mcp::RootsRequest &) {
            return std::vector<mcp::Root>{{"file:///workspace"}};
        },
        .on_sampling = [](const mcp::SamplingRequest &) {
            return mcp::Json{{"role", "assistant"}, {"model", "fixture"},
                             {"content", {{"type", "text"}, {"text", "Hello"}}}};
        }});
    (void)client.initialize("legacy-input", "1");
    const auto result = client.call_dynamic("work");
    check(result.at("content").at(0).at("text") == "Completed",
          "Legacy input callbacks preserve the pending tool result");
    std::istringstream requests(output.str());
    std::string line;
    std::vector<mcp::Json> sent;
    while (std::getline(requests, line)) {
        sent.push_back(mcp::Json::parse(line));
    }
    const auto &caps = sent.at(0).at("params").at("capabilities");
    check(caps.contains("elicitation") && caps.contains("roots") &&
              caps.contains("sampling") && sent.size() == 7,
          "Legacy client advertises the installed input callbacks");
    check(sent.at(3).at("id") == "form" &&
              sent.at(3).at("result").at("content").at("ok") == true &&
              sent.at(4).at("id") == "roots" &&
              sent.at(4).at("result").at("roots").at(0).at("uri") == "file:///workspace" &&
              sent.at(5).at("id") == "sample" &&
              sent.at(5).at("result").at("model") == "fixture" &&
              sent.at(6).at("id") == "invalid" &&
              sent.at(6).at("error").at("code") == -32602,
          "Legacy responses correlate with each server request and reject malformed input");
}

void test_legacy_logging() {
    mcp::Server server{"logging-test", "1"};
    server.enable_logging();
    std::function<bool(mcp::LogLevel, const mcp::Json &, std::string_view)> saved;
    server.add_tool("emit", "", mcp::arguments(), [&](const mcp::RequestContext &context) {
        saved = context.log_reporter;
        (void)context.log(mcp::LogLevel::Debug, "filtered");
        (void)context.log(mcp::LogLevel::Warning, mcp::Json{{"step", 1}}, "test");
        return mcp::ToolResult::text("done");
    });
    mcp::Session first;
    mcp::Session second;
    const auto connect = [&](mcp::Session &session) {
        const auto request = mcp::Json::parse(R"({
            "jsonrpc":"2.0","id":1,"method":"initialize","params":{
                "protocolVersion":"2025-11-25","capabilities":{},
                "clientInfo":{"name":"test","version":"1"}}})");
        check(server.dispatch(session, request)->at("result").at("capabilities")
                  .contains("logging"),
              "Legacy server advertises logging when enabled");
        (void)server.dispatch(session,
            {{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
    };
    connect(first);
    connect(second);
    const auto level = server.dispatch(first,
        {{"jsonrpc", "2.0"}, {"id", 2}, {"method", "logging/setLevel"},
         {"params", {{"level", "warning"}}}});
    check(level->at("result") == mcp::Json::object(),
          "Legacy logging accepts a valid minimum severity");
    std::vector<mcp::Json> events;
    const auto invoke = [&](mcp::Session &session) {
        return server.dispatch(session,
            {{"jsonrpc", "2.0"}, {"id", 3}, {"method", "tools/call"},
             {"params", {{"name", "emit"}}}}, {}, nullptr,
            [&](const mcp::Json &event) { events.push_back(event); return true; });
    };
    check(invoke(first)->contains("result") && events.size() == 1 &&
              events.front().at("method") == "notifications/message" &&
              events.front().at("params") == mcp::Json{
                  {"level", "warning"}, {"logger", "test"}, {"data", {{"step", 1}}}},
          "Legacy logging filters severity and preserves structured data");
    check(saved && !saved(mcp::LogLevel::Warning, "late", {}),
          "A retained callback cannot log after its request");
    check(invoke(second)->contains("result") && events.size() == 1,
          "Logging level is isolated between sessions");
}

void test_catalog_pagination() {
    for (const auto version : {mcp::ProtocolVersion::v2025_11_25,
                               mcp::ProtocolVersion::v2026_07_28}) {
        mcp::Server server{"catalog", "1",
                           mcp::ToolRegistration::while_serving};
        server.set_catalog_page_size(1);
        server.tool("a", mcp::args(), [] { return 1; });
        server.add_tool(
            mcp::make_tool("b", mcp::args(), [] { return 2; }),
            mcp::tool_args::RequireScope{"private"}, mcp::tool_args::ReadOnly{},
            mcp::tool_args::Icons{{{.src = "https://example.org/tool.png"}}},
            mcp::tool_args::Metadata{{{"example.org/label", "private"}}});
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
                },
                mcp::tool_args::Title{"Initial"},
                [uri](mcp::ResourceLink &descriptor) { descriptor.title = uri; },
                mcp::tool_args::Metadata{{{"example.org/label", uri}}});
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

        const auto expect_invalid_cursor = [&](auto operation, int code = -32602) {
            bool rejected = false;
            try {
                operation();
            } catch (const mcp::CallError &error) {
                rejected = error.code() == code;
            }
            check(rejected,
                  "catalog rejects cursor outside its original scope");
        };
        const mcp::call_args::Metadata workspace{
            {{"example.test/workspace", "one"}}};
        const auto contextual = client.list_tools({}, workspace);
        expect_invalid_cursor(
            [&] { (void)client.list_tools(contextual.next_cursor); });
        check(client.list_tools(contextual.next_cursor, workspace)
                      .tools.at(0).name == "c",
              "Catalog continuation preserves its application metadata");
        if (version == mcp::ProtocolVersion::v2026_07_28) {
            expect_invalid_cursor([&] {
                (void)client.list_tools(
                    first.next_cursor, mcp::call_args::RequestCapabilities{
                        {{"roots", mcp::Json::object()}}});
            });
        }
        expect_invalid_cursor(
            [&] { (void)client.list_resources(first.next_cursor); });
        principal.subject = "different";
        expect_invalid_cursor(
            [&] { (void)client.list_tools(first.next_cursor); },
            version == mcp::ProtocolVersion::v2025_11_25 ? -32001 : -32602);
        principal.subject = "owner";
        principal.scopes = {"private"};
        expect_invalid_cursor(
            [&] { (void)client.list_tools(first.next_cursor); });
        const auto authorized_start = client.list_tools();
        const auto authorized_page =
            client.list_tools(authorized_start.next_cursor);
        const auto &visible = authorized_page.tools.at(0).descriptor;
        check(visible.at("name") == "b" &&
                  visible.at("annotations").at("readOnlyHint") == true &&
                  visible.at("icons").at(0).at("src") ==
                      "https://example.org/tool.png" &&
                  visible.at("_meta").at("example.org/label") == "private",
              "authorized clients receive tool modifiers in both protocol "
              "revisions");
        principal.scopes.clear();

        const auto resources = client.list_resources();
        const auto &resource = resources.at("resources").at(0);
        check(resource.at("title") == resource.at("uri") &&
                  resource.at("_meta").at("example.org/label") == resource.at("uri"),
              "Resource modifiers compose in order and preserve metadata");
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
        const auto rendered = client.get_prompt_typed(
            "b", {{"word", "hello"}}, mcp::call_args::MaxResponseSize{4096});
        check(rendered.messages.at(0).role == mcp::ContentRole::user &&
                  std::get<mcp::TextContent>(rendered.messages.at(0).content.value())
                          .text == "hello" &&
                  rendered.response.at("messages").at(0).at("content").at("text") ==
                      "hello",
              "client renders a parameterized prompt with typed content");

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

    bool expired = false;
    try {
        (void)client.bind<void, int>(
            "target", mcp::call_args::Deadline{std::chrono::steady_clock::now()});
    } catch (const mcp::CallError &error) {
        expired = error.kind() == mcp::CallError::Kind::timeout;
    }
    check(expired && !pending && forwarded_cursors == 2,
          "binding checks the deadline before requesting pages");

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
    second = mcp::Json{{"tools", mcp::Json::array({descriptor})}};
    const auto reply_size = [](const mcp::Json &result) {
        return mcp::Json{{"jsonrpc", "2.0"}, {"id", 10}, {"result", result}}
            .dump().size();
    };
    bool budget_exceeded = false;
    try {
        (void)client.bind<void, int>(
            "target", mcp::call_args::MaxResponseSize{
                          std::max(reply_size(first), reply_size(second))});
    } catch (const mcp::CallError &error) {
        budget_exceeded = error.kind() == mcp::CallError::Kind::response_too_large;
    }
    check(budget_exceeded, "binding charges all pages to the same byte budget");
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
    std::stop_source stop;
    server.add_tool(
        "context", "", mcp::arguments(mcp::arg<int>("n")),
        [token = stop.get_token()](const mcp::RequestContext &context, int n) {
            check(std::get<std::string_view>(context.id) == "context-id",
                  "context request id");
            check(context.version == mcp::ProtocolVersion::v2025_11_25,
                  "context negotiated version");
            check(context.metadata &&
                      context.metadata->at("progressToken") == 0,
                  "context metadata");
            check(context.stop_token == token,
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

    std::binary_semaphore held{0};
    std::binary_semaphore release{0};
    std::atomic<unsigned> entered_held = 0;
    server.tool("held", mcp::args(), [&] {
        const auto count = ++entered_held;
        if (count == 1) {
            held.release();
            (void)release.try_acquire_for(3s);
        }
        return count;
    });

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

    const auto call = request("tools/call", {{"name", "held"}});
    auto first = std::async(std::launch::async, [&] {
        return server.dispatch(one, call);
    });
    const bool acquired = held.try_acquire_for(3s);
    std::stop_source cancel;
    std::binary_semaphore dispatched{0};
    auto second = std::async(std::launch::async, [&] {
        dispatched.release();
        return server.dispatch(two, call, cancel.get_token());
    });
    const bool queued = dispatched.try_acquire_for(3s);
    cancel.request_stop();
    release.release();
    check(acquired && queued && first.get()->contains("result") &&
              second.get()->at("result").at("isError") == true &&
              entered_held == 1,
          "A cancelled request cannot enter a handler after its serialization lock is released");
}

void test_app_resource() {
    constexpr std::string_view uri = "ui://fixture/panel";
    const std::string html = "<!doctype html><html><title>Panel</title></html>";
    mcp::Server server{"apps-fixture", "1"};
    server.register_extension(std::string(mcp::apps::extension_id));
    mcp::apps::add_resource(
        server, {.uri = std::string(uri), .name = "Panel"}, html,
        {.csp = mcp::apps::ResourceCsp{.connect_domains = {"https://example.test"}},
         .permissions = mcp::apps::ResourcePermissions{.clipboard_write = true},
         .prefers_border = false},
        {"ui:read"});
    const std::string dynamic_uri = "ui://fixture/dynamic";
    unsigned renders = 0;
    mcp::ResourceLink dynamic{.uri = dynamic_uri, .name = "Dynamic panel"};
    dynamic.metadata.meta = {
        {"ui", {{"domain", "https://ui.example.test"},
                 {"csp", {{"frameDomains", {"https://frames.example.test"}}}}}},
        {"example.test/descriptor", "dynamic"},
    };
    mcp::apps::add_resource(
        server, std::move(dynamic),
        [prefix = std::make_unique<std::string>("<p>"), &renders](
            const mcp::RequestContext &context) {
            ++renders;
            return *prefix + context.auth->subject + "</p>";
        },
        {.prefers_border = true}, {"ui:render"});
    using mcp::apps::ToolVisibility;
    const auto make_view = [](std::string name) {
        return mcp::make_tool(std::move(name), mcp::args(), [] {
            return mcp::multimodal_result(42).text("Panel fallback");
        });
    };
    server.add_tool(make_view("view"),
                    mcp::apps::ToolUi{.resource_uri = std::string(uri),
                                      .visibility = std::vector{ToolVisibility::model,
                                                      ToolVisibility::app}});
    server.add_tool(make_view("app_only"),
                    mcp::apps::ToolUi{.visibility = std::vector{ToolVisibility::app}});
    for (const auto version : {mcp::ProtocolVersion::v2025_11_25,
                               mcp::ProtocolVersion::v2026_07_28}) {
        mcp::Session session;
        mcp::AuthContext auth{.subject = "reader", .issuer = "test"};
        std::optional<mcp::Json> reply;
        mcp::Client client({
            [&](const mcp::Json &message, auto) {
                reply = server.dispatch(session, message, {}, &auth);
            },
            [&] { return std::exchange(reply, std::nullopt); },
        });
        client.set_client_extensions(mcp::apps::client_extensions());
        (void)client.connect(version, "test", "1");
        const auto tools = client.list_tools().tools;
        check(tools.size() == 2 && tools.back().name == "view",
              "MCP Apps clients discover both tool audiences");
        const auto ui = mcp::apps::read_tool_ui(tools.back());
        check(ui && ui->resource_uri == uri && ui->visibility ==
                  std::vector{ToolVisibility::model, ToolVisibility::app},
              "MCP Apps clients read the typed UI association");

        mcp::Session plain_session;
        mcp::Client plain({
            [&](const mcp::Json &message, auto) {
                reply = server.dispatch(plain_session, message, {}, &auth);
            },
            [&] { return std::exchange(reply, std::nullopt); },
        });
        (void)plain.connect(version, "plain", "1");
        const auto plain_tools = plain.list_tools().tools;
        check(plain_tools.size() == 1 && plain_tools.front().name == "view" &&
                  !mcp::apps::read_tool_ui(plain_tools.front()),
              "Clients without MCP Apps discover the fallback tool");
        const auto fallback = plain.call_dynamic("view");
        const auto expected_content = version == mcp::ProtocolVersion::v2025_11_25
                                          ? mcp::Json{{"value", 42}}
                                          : mcp::Json(42);
        check(fallback.at("content").at(0).at("text") == "Panel fallback" &&
                  fallback.at("structuredContent") == expected_content,
              "MCP Apps fallback retains text and structured content");
        bool denied = false;
        try {
            (void)mcp::apps::read_resource(client, uri);
        } catch (const mcp::CallError &error) {
            denied = error.kind() == mcp::CallError::Kind::rpc;
        }
        check(denied, "MCP Apps capability does not bypass resource scopes");
        auth.scopes = {"ui:read"};
        const auto resource = mcp::apps::read_resource(client, uri, {}, html.size());
        const auto &metadata = resource.metadata.value().at("ui");
        check(resource.html == html &&
                  metadata.at("csp").at("connectDomains").at(0) ==
                      "https://example.test" &&
                  metadata.at("permissions").at("clipboardWrite").is_object() &&
                  metadata.at("prefersBorder") == false,
              "MCP Apps reading preserves HTML and host-facing restrictions");
        bool limited = false;
        try {
            (void)mcp::apps::read_resource(client, uri, {}, html.size() - 1);
        } catch (const mcp::CallError &error) {
            limited = error.kind() == mcp::CallError::Kind::response_too_large;
        }
        check(limited, "MCP Apps reading respects the HTML size limit");
        const auto before = renders;
        try {
            (void)mcp::apps::read_resource(client, dynamic_uri);
            check(false, "MCP Apps rendered without its required scope");
        } catch (const mcp::CallError &error) {
            check(error.kind() == mcp::CallError::Kind::rpc && renders == before,
                  "Resource authorization precedes rendering");
        }
        auth.scopes.push_back("ui:render");
        const auto rendered = mcp::apps::read_resource(client, dynamic_uri);
        check(rendered.html == "<p>reader</p>" && renders == before + 1 &&
                  rendered.metadata->at("example.test/descriptor") == "dynamic" &&
                  rendered.metadata->at("ui").at("domain") == "https://ui.example.test" &&
                  rendered.metadata->at("ui").at("csp").at("frameDomains").at(0) ==
                      "https://frames.example.test" &&
                  rendered.metadata->at("ui").at("prefersBorder") == true,
              "The dynamic app preserves wire metadata and renders for the caller");
        auth.subject = "another";
        mcp::Session other_session;
        mcp::Client other({
            [&](const mcp::Json &message, auto) {
                reply = server.dispatch(other_session, message, {}, &auth);
            },
            [&] { return std::exchange(reply, std::nullopt); },
        });
        other.set_client_extensions(mcp::apps::client_extensions());
        (void)other.connect(version, "another", "1");
        check(mcp::apps::read_resource(other, dynamic_uri).html == "<p>another</p>" &&
                  renders == before + 2,
              "Dynamic app content is rendered for each authorized read");
    }
}

void test_binary_multimodal_result() {
    const std::array bytes{std::byte{0}, std::byte{0xff}, std::byte{0x80}};
    const auto image = mcp::ImageContent::from_bytes(bytes, "image/png");
    const auto audio =
        mcp::AudioContent::from_bytes(std::span{bytes}.first(2), "audio/wav");
    const auto blob = mcp::BlobResourceContents::from_bytes(
        "example://binary", std::span{bytes}.first(1));
    check(image.data == "AP+A" && image.encoded_size() == 4 &&
              std::ranges::equal(image.decode_bytes(3), bytes),
          "image helpers preserve all byte values");
    check(audio.data == "AP8=" && audio.encoded_size() == 4 &&
              std::ranges::equal(audio.decode_bytes(2),
                                 std::span{bytes}.first(2)),
          "audio helpers handle one padding character");
    check(
        blob.uri == "example://binary" && !blob.mime_type &&
            blob.blob == "AA==" && blob.encoded_size() == 4 &&
            std::ranges::equal(blob.decode_bytes(1), std::span{bytes}.first(1)),
        "binary resources handle two padding characters");
    check(
        mcp::ImageContent::from_bytes({}, "image/png").decode_bytes(0).empty(),
        "empty content round trips with a zero byte budget");
    bool limited = false;
    try {
        (void)image.decode_bytes(2);
    } catch (const std::length_error &) {
        limited = true;
    }
    check(limited, "decode enforces the caller's byte limit");
    for (auto malformed :
         {"AAA", "A===", "AA=A", "A A=", "AB==", "AAF=", "AA==AAAA", "AP-A"}) {
        bool rejected = false;
        try {
            (void)mcp::ImageContent{malformed, "image/png"}.decode_bytes();
        } catch (const std::invalid_argument &) {
            rejected = true;
        }
        check(rejected, "noncanonical Base64 content is rejected");
    }

    const mcp::TypedCallResult<void> empty_result{
        .response = {{"content", mcp::Json::array({{{"type", "text"},
                                                   {"text", "done"}},
                                                  {{"type", "future"}}})}}};
    check(std::get<mcp::TextContent>(empty_result.content_at(0).value()).text == "done" &&
              !empty_result.content_at(1) &&
              empty_result.response.at("content").at(1).at("type") == "future",
          "void results expose known blocks and preserve unknown blocks");

    const auto link = mcp::decode_content({
        {"type", "resource_link"}, {"uri", "test://preview"}, {"name", "Preview"},
        {"size", std::numeric_limits<std::uint64_t>::max()},
        {"_meta", {{"example", true}}},
        {"annotations", {{"audience", {"assistant"}}, {"priority", 0.5}}},
        {"icons", mcp::Json::array({{{"src", "test://icon"}, {"theme", "dark"}}})}});
    const auto &preview = std::get<mcp::ResourceLink>(link.value());
    check(preview.size == std::numeric_limits<std::uint64_t>::max() &&
              preview.metadata.meta->at("example") == true &&
              preview.metadata.annotations->audience->front() == mcp::ContentRole::assistant &&
              preview.icons->front().theme == mcp::IconTheme::dark &&
              !mcp::decode_content({{"type", "vendor-extension"}}),
          "content decoding preserves typed metadata and permits unknown extensions");
    bool malformed_content = false;
    try {
        (void)mcp::decode_content({{"type", "image"}, {"data", ""}});
    } catch (const std::invalid_argument &) {
        malformed_content = true;
    }
    check(malformed_content, "known content requires its wire fields");

    mcp::Server server{"multimodal", "1"};
    server.add_resource({.uri = blob.uri, .name = "Binary"},
                        [&](const mcp::RequestContext &) {
                            return std::vector<mcp::ResourceContents>{blob};
                        });
    server.add_tool<MalformedResultContract>([&] {
        return mcp::multimodal_result(42)
            .text("preview")
            .image(bytes, "image/png")
            .audio(std::span{bytes}.first(2), "audio/wav")
            .block(mcp::EmbeddedResource{blob});
    });
    server.add_raw_tool(
        "raw_multimodal", "Return a scalar and image",
        mcp::arguments().schema(),
        [&](const mcp::Json &) {
            return mcp::ToolResult::from_content(
                {image}, 42, mcp::ProtocolVersion::v2026_07_28);
        },
        mcp::Json{{"type", "integer"}});
    for (const auto version : {mcp::ProtocolVersion::v2025_11_25,
                               mcp::ProtocolVersion::v2026_07_28}) {
        mcp::Session session;
        std::optional<mcp::Json> reply;
        mcp::Client client(
            {[&](const mcp::Json &message, auto) {
                 reply = server.dispatch(session, message);
             },
             [&] { return std::exchange(reply, std::nullopt); }});
        (void)client.connect(version, "multimodal-fixture", "1");
        const auto resource = client.read_resource_typed(
            blob.uri, mcp::call_args::MaxResponseSize{4096});
        check(resource.contents.size() == 1 &&
                  std::ranges::equal(
                      std::get<mcp::BlobResourceContents>(resource.contents.at(0))
                          .decode_bytes(1),
                      std::span{bytes}.first(1)) &&
                  resource.response.at("contents").at(0).at("blob") == blob.blob,
              "typed resource reads retain the original response and blob bytes");
        const auto result = client.call<MalformedResultContract>();
        const auto &blocks = result.response.at("content");
        const bool legacy = version == mcp::ProtocolVersion::v2025_11_25;
        check(result.value == 42 && blocks.size() == (legacy ? 5 : 4) &&
                  blocks.at(0).at("text") == "preview" &&
                  blocks.at(1).at("data") == image.data &&
                  blocks.at(2).at("data") == audio.data &&
                  blocks.at(3).at("resource").at("blob") == blob.blob,
              "typed result retains content blocks in both revisions");
        const auto decoded_image = result.content_at(1);
        const auto decoded_audio = result.content_at(2);
        const auto decoded_resource = result.content_at(3);
        check(std::ranges::equal(
                  std::get<mcp::ImageContent>(decoded_image.value()).decode_bytes(3), bytes) &&
              std::ranges::equal(
                  std::get<mcp::AudioContent>(decoded_audio.value()).decode_bytes(2),
                  std::span{bytes}.first(2)) &&
              std::get<mcp::BlobResourceContents>(
                  std::get<mcp::EmbeddedResource>(decoded_resource.value()).resource)
                      .decode_bytes(1).size() == 1,
              "client decodes multimodal wire blocks into SDK types");
        const auto raw = client.call_dynamic("raw_multimodal");
        check(raw.at("content").size() == (legacy ? 2 : 1) &&
                  raw.at("content").at(0).at("data") == image.data &&
                  raw.at("structuredContent") ==
                      (legacy ? mcp::Json{{"value", 42}} : mcp::Json(42)),
              "raw legacy scalar projection preserves binary content");
        if (legacy) {
            check(
                mcp::Json::parse(blocks.at(4).at("text").get<std::string>()) ==
                    result.response.at("structuredContent"),
                "legacy result includes the structured text fallback");
        }
    }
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

void test_tool_elicitation() {
    // The fixture asks two questions in its first round and one in its second.
    mcp::Server server{"elicitation", "1"};
    const mcp::Json schema{{"type", "object"},
                           {"properties", {{"ok", {{"type", "boolean"}}}}},
                           {"required", mcp::Json::array({"ok"})}};
    unsigned invocations = 0;
    server.add_tool(
        "confirm", "", mcp::arguments(mcp::arg<int>("value")),
        [&](const mcp::RequestContext &context, int value) {
            ++invocations;
            if (context.version == mcp::ProtocolVersion::v2025_11_25) {
                return mcp::ToolResult::text("legacy fallback");
            }
            if (!context.request_state) {
                return mcp::ToolResult::input_required(
                    {{"first", "Review", schema},
                     {"second", "Confirm", schema}},
                    1);
            }
            for (const auto &answer : *context.input_responses) {
                if (answer.at("action") != "accept" ||
                    !answer.at("content").value("ok", false)) {
                    return mcp::ToolResult::error("Approval declined");
                }
            }
            if (*context.request_state == 1) {
                return mcp::ToolResult::input_required(
                    {{"final", "Approve", schema}}, 2);
            }
            return mcp::ToolResult::structured(value, context.version);
        });
    mcp::AuthContext alice{.subject = "alice", .issuer = "fixture"};
    mcp::AuthContext bob{.subject = "bob", .issuer = "fixture"};
    auto input =
        request("tools/call",
                {{"name", "confirm"},
                 {"arguments", {{"value", 42}}},
                 {"_meta",
                  {{"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
                   {"io.modelcontextprotocol/clientCapabilities",
                    {{"elicitation", mcp::Json::object()}}}}}});
    mcp::Session session;
    const auto dispatch = [&](const mcp::Json &message,
                              const mcp::AuthContext &auth) {
        return *server.dispatch(session, message, {}, &auth);
    };
    const auto accepted =
        mcp::Json{{"action", "accept"}, {"content", {{"ok", true}}}};
    const auto opt_in = dispatch(input, alice).at("result");
    check(opt_in.at("resultType") == "input_required" && invocations == 1,
          "server opens an elicitation round");
    auto retry = input;
    retry["id"] = 2;
    retry["params"]["requestState"] = opt_in.at("requestState");
    retry["params"]["inputResponses"] = {{"first", accepted},
                                         {"unknown", nullptr}};
    check(dispatch(retry, bob).at("error").at("code") == -32602,
          "the continuation is bound to the authenticated identity");
    auto unbound = retry;
    unbound["params"].erase("requestState");
    check(dispatch(unbound, alice).at("error").at("code") == -32602 &&
              invocations == 1,
          "Responses without the issued continuation must not invoke the tool");
    auto rerouted = retry;
    rerouted["params"]["_meta"]["example.test/workspace"] = "another";
    check(dispatch(rerouted, alice).at("error").at("code") == -32602 &&
              invocations == 1,
          "Changing application metadata cannot reuse an MRTR continuation");
    retry["params"]["_meta"]["traceparent"] =
        "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";
    auto changed = retry;
    changed["params"]["arguments"]["value"] = 43;
    check(dispatch(changed, alice).at("error").at("code") == -32602,
          "the continuation is bound to the original arguments");
    changed = retry;
    changed["params"]["requestState"] = std::string(64, '0');
    check(dispatch(changed, alice).at("error").at("code") == -32602,
          "the server rejects forged continuation tokens");
    for (auto invalid : {mcp::Json::object(), mcp::Json{{"ok", "yes"}}}) {
        auto invalid_retry = retry;
        invalid_retry["params"]["inputResponses"]["first"]["content"] =
            std::move(invalid);
        check(dispatch(invalid_retry, alice).at("error").at("code") == -32602 &&
                  invocations == 1,
              "Invalid form content neither invokes the tool nor consumes state");
    }
    const auto partial = dispatch(retry, alice).at("result");
    check(partial.at("inputRequests").size() == 1 &&
              partial.at("inputRequests").contains("second") &&
              invocations == 1,
          "partial responses only re-request outstanding input");
    retry["params"]["inputResponses"] = {{"second", accepted}};
    const auto second_round = dispatch(retry, alice).at("result");
    check(second_round.at("inputRequests").contains("final") &&
              second_round.at("requestState") != opt_in.at("requestState") &&
              invocations == 2,
          "additional rounds issue a new continuation");
    check(dispatch(retry, alice).at("error").at("code") == -32602,
          "a consumed continuation cannot replay the operation");
    retry["params"]["requestState"] = second_round.at("requestState");
    retry["params"]["inputResponses"] = {{"final", accepted}};
    check(dispatch(retry, alice).at("result").at("structuredContent") == 42 &&
              invocations == 3,
          "completed elicitation returns the tool output");
    input["params"]["_meta"]["io.modelcontextprotocol/clientCapabilities"] =
        mcp::Json::object();
    check(dispatch(input, alice).at("error").at("code") == -32021,
          "server never requests undeclared elicitation");

    std::optional<mcp::Json> response;
    bool strip_result_type = false;
    mcp::Client client({[&](const mcp::Json &message, auto) {
                            response =
                                server.dispatch(session, message, {}, &alice);
                            if (strip_result_type && response &&
                                response->contains("result")) {
                                response->at("result").erase("resultType");
                            }
                        },
                        [&] { return std::exchange(response, std::nullopt); }});
    (void)client.connect_auto("test", "1");
    std::vector<std::string> prompts;
    mcp::call_args::OnElicitation respond{
        [&](const mcp::FormElicitation &form) {
            prompts.push_back(form.key);
            return mcp::ElicitationAnswer{
                mcp::ElicitationAnswer::Action::Accept,
                mcp::Json{{"ok", true}}};
        }};
    const auto result =
        client.call_dynamic("confirm", {{"value", 42}}, respond);
    check(result.at("structuredContent") == 42 &&
              prompts == std::vector<std::string>{"first", "second", "final"},
          "client orchestrates multiple forms and rounds");
    strip_result_type = true;
    try {
        (void)client.call_dynamic("confirm", {{"value", 42}}, respond);
        check(false, "client accepted a modern result without resultType");
    } catch (const mcp::CallError &error) {
        check(error.kind() == mcp::CallError::Kind::invalid_result &&
                  prompts.size() == 3,
              "client rejects a missing discriminator before asking for input");
    }
    strip_result_type = false;
    bool rejected_callback = false;
    try {
        (void)client.call_dynamic(
            "confirm", {{"value", 42}},
            mcp::call_args::OnElicitation{[](const mcp::FormElicitation &) {
                return mcp::ElicitationAnswer{
                    mcp::ElicitationAnswer::Action::Accept,
                    mcp::Json{{"ok", "yes"}}};
            }});
    } catch (const mcp::CallError &error) {
        rejected_callback = error.kind() == mcp::CallError::Kind::binding;
    }
    check(rejected_callback, "Client rejects a malformed form callback result");
    respond.max_rounds = 1;
    try {
        (void)client.call_dynamic("confirm", {{"value", 42}}, respond);
        check(false, "client accepted too many input rounds");
    } catch (const mcp::CallError &error) {
        check(error.kind() == mcp::CallError::Kind::invalid_result,
              "client bounds the number of input rounds");
    }
    mcp::Session legacy_session;
    mcp::Client legacy({[&](const mcp::Json &message, auto) {
                            response = server.dispatch(legacy_session, message,
                                                       {}, &alice);
                        },
                        [&] { return std::exchange(response, std::nullopt); }});
    (void)legacy.initialize("test", "1");
    check(legacy.call_dynamic("confirm", {{"value", 42}}, respond)
                  .at("content")
                  .at(0)
                  .at("text") == "legacy fallback",
          "legacy clients receive the tool's fallback without MRTR");
}

void test_modern_sampling() {
    mcp::Server server{"sampling", "1"};
    server.add_tool("generate", "", mcp::arguments(),
                    [](const mcp::RequestContext &context) {
                        if (!context.input_responses) {
                            mcp::InputRequired input;
                            input.sampling.push_back({"model", {
                                {"messages", mcp::Json::array({
                                    {{"role", "user"}, {"content", {
                                        {"type", "text"}, {"text", "Hello"}}}}})},
                                {"maxTokens", 10}}});
                            return mcp::ToolResult::input_required(std::move(input));
                        }
                        return mcp::ToolResult::text(
                            context.input_responses->at("model").at("content")
                                .at("text").get<std::string>());
                    });
    mcp::Session session;
    std::optional<mcp::Json> reply;
    mcp::Client client({
        [&](const mcp::Json &message, auto) { reply = server.dispatch(session, message); },
        [&] { return std::exchange(reply, std::nullopt); }});
    (void)client.connect_auto("sampling", "1");
    bool missing = false;
    try {
        (void)client.call_dynamic("generate");
    } catch (const mcp::CallError &error) {
        missing = error.code() == -32021 &&
                  error.data().at("requiredCapabilities").contains("sampling");
    }
    check(missing, "Server never requests undeclared sampling capability");
    const auto result = client.call_dynamic(
        "generate", mcp::Json::object(),
        mcp::call_args::OnSampling{[](const mcp::SamplingRequest &input) {
            check(input.key == "model" && input.params.at("maxTokens") == 10,
                  "Sampling callback receives its key and request parameters");
            return mcp::Json{{"role", "assistant"}, {"model", "local-fixture"},
                             {"content", {{"type", "text"}, {"text", "Result"}}}};
        }});
    check(result.at("content").at(0).at("text") == "Result",
          "Client completes and resumes a sampling input round");
}

void test_modern_roots() {
    mcp::Server server{"roots", "1"};
    server.add_tool("inspect", "", mcp::arguments(),
                    [](const mcp::RequestContext &context) {
                        if (!context.input_responses) {
                            return mcp::ToolResult::input_required(
                                mcp::InputRequired{.roots = {{"workspace"}}});
                        }
                        return mcp::ToolResult::text(
                            context.input_responses->at("workspace")
                                .at("roots").at(0).at("uri").get<std::string>());
                    });
    mcp::Session session;
    std::optional<mcp::Json> reply;
    mcp::Client client({
        [&](const mcp::Json &message, auto) {
            reply = server.dispatch(session, message);
        },
        [&] { return std::exchange(reply, std::nullopt); }});
    (void)client.connect_auto("roots", "1");
    bool missing = false;
    try {
        (void)client.call_dynamic("inspect");
    } catch (const mcp::CallError &error) {
        missing = error.code() == -32021 &&
                  error.data().at("requiredCapabilities").contains("roots");
    }
    check(missing, "Server never requests undeclared roots capability");
    bool rejected = false;
    try {
        (void)client.call_dynamic(
            "inspect", mcp::Json::object(),
            mcp::call_args::OnRoots{[](const mcp::RootsRequest &) {
                return std::vector<mcp::Root>{{"file:///workspace/%2e%2e/shared"}};
            }});
    } catch (const mcp::CallError &error) {
        rejected = error.kind() == mcp::CallError::Kind::binding;
    }
    check(rejected, "Client rejects traversal in a roots callback result");
    const auto result = client.call_dynamic(
        "inspect", mcp::Json::object(),
        mcp::call_args::OnRoots{[](const mcp::RootsRequest &request) {
            check(request.key == "workspace", "Roots callback keeps the request key");
            return std::vector<mcp::Root>{{"file:///workspace/my%20project", "Project"}};
        }});
    check(result.at("content").at(0).at("text") == "file:///workspace/my%20project",
          "Modern client completes and resumes a roots input round");
}

void test_url_elicitation() {
    mcp::Server server{"url-elicitation", "1"};
    constexpr std::string_view destination =
        "https://accounts.example.test/connect?flow=review";
    bool externally_verified = false;
    server.add_tool(
        "approve", "", mcp::arguments(),
        [&](const mcp::RequestContext &context) {
            if (context.input_responses &&
                context.input_responses->at("authorization").at("action") !=
                    "accept") {
                return mcp::ToolResult::text("Declined");
            }
            if (context.request_state && externally_verified) {
                return mcp::ToolResult::structured(42, context.version);
            }
            return mcp::ToolResult::input_required(mcp::InputRequired{
                .state = "approval",
                .urls = {{"authorization", "Review the request",
                          std::string(destination)}}});
        });
    server.add_tool(
        "mixed_approval", "", mcp::arguments(),
        [&](const mcp::RequestContext &context) {
            if (context.input_responses) {
                return mcp::ToolResult::structured(
                    context.input_responses->size(), context.version);
            }
            return mcp::ToolResult::input_required(mcp::InputRequired{
                .forms = {{"details",
                           "Review details",
                           {{"type", "object"},
                            {"properties", mcp::Json::object()}}}},
                .urls = {{"authorization", "Review the request",
                          std::string(destination)}}});
        });

    for (auto invalid :
         {"javascript:alert(1)", "https://user@example.test/",
          "https://%65xample.test/", "https://example.test:77777/",
          "https://[::::]/", "https://example.test/%xx",
          "https://example.test\\other.test/"}) {
        bool rejected = false;
        try {
            (void)mcp::ToolResult::input_required(
                mcp::InputRequired{.urls = {{"x", "Review", invalid}}});
        } catch (const std::invalid_argument &) {
            rejected = true;
        }
        check(rejected, "invalid or ambiguous URLs cannot be published");
    }

    mcp::Session session;
    const auto raw =
        request("tools/call",
                {{"name", "approve"},
                 {"_meta",
                  {{"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
                   {"io.modelcontextprotocol/clientCapabilities",
                    {{"elicitation", {{"form", mcp::Json::object()}}}}}}}});
    const auto unsupported = server.dispatch(session, raw)->at("error");
    check(unsupported.at("code") == -32021 && unsupported.at("data")
                                                  .at("requiredCapabilities")
                                                  .at("elicitation")
                                                  .contains("url"),
          "form-only clients do not receive URL requests");
    auto opted_in = raw;
    auto &capabilities = opted_in["params"]["_meta"]
                                 ["io.modelcontextprotocol/clientCapabilities"];
    capabilities["elicitation"] = {{"url", mcp::Json::object()}};
    const auto first = server.dispatch(session, opted_in)->at("result");
    auto retry = opted_in;
    retry["id"] = 2;
    retry["params"]["requestState"] = first.at("requestState");
    retry["params"]["inputResponses"] = {
        {"authorization",
         {{"action", "accept"}, {"content", {{"unexpected", true}}}}}};
    check(server.dispatch(session, retry)->at("error").at("code") == -32602,
          "URL responses cannot carry form data");
    retry["id"] = 3;
    retry["params"]["inputResponses"] = {
        {"authorization", {{"action", "accept"}}}};
    const auto pending = server.dispatch(session, retry)->at("result");
    check(pending.at("resultType") == "input_required" &&
              pending.at("requestState") != first.at("requestState"),
          "consent alone cannot complete the external operation");

    std::optional<mcp::Json> response;
    bool sent_data = false;
    mcp::Client client(
        {[&](const mcp::Json &input, auto) {
             if (input.at("method") == "tools/call") {
                 const auto &params = input.at("params");
                 if (const auto answers = params.find("inputResponses");
                     answers != params.end() &&
                     answers->at("authorization").contains("content")) {
                     sent_data = true;
                 }
             }
             response = server.dispatch(session, input);
         },
         [&] { return std::exchange(response, std::nullopt); }});
    (void)client.connect_auto("test", "1");
    const auto declined = client.call_dynamic(
        "approve", mcp::Json::object(),
        mcp::call_args::OnUrlElicitation{[](const mcp::UrlElicitation &) {
            return mcp::ElicitationAnswer::Action::Decline;
        }});
    check(declined.at("content").at(0).at("text") == "Declined",
          "the client can decline navigation");
    const mcp::call_args::OnUrlElicitation open{
        [&](const mcp::UrlElicitation &input) {
            check(input.url == destination && input.key == "authorization",
                  "client exposes the full URL and its key");
            externally_verified = true;
            return mcp::ElicitationAnswer::Action::Accept;
        }};
    check(client.call_dynamic("approve", mcp::Json::object(), open)
                      .at("structuredContent") == 42 &&
              !sent_data,
          "URL-only clients send consent without content");
    check(
        client.call_dynamic("mixed_approval", mcp::Json::object(), open,
                            mcp::call_args::OnElicitation{
                                [](const mcp::FormElicitation &) {
                                    return mcp::ElicitationAnswer{
                                        mcp::ElicitationAnswer::Action::Accept,
                                        mcp::Json::object()};
                                }})
                    .at("structuredContent") == 2 &&
            !sent_data,
        "both modes can be negotiated in the same round");
}

void test_prompt_and_resource_elicitation() {
    mcp::Server server{"interactive-content", "1"};
    const auto input = [] {
        return mcp::InputRequired{
            {{"confirm",
              "Approve access?",
              {{"type", "object"},
               {"properties", {{"ok", {{"type", "boolean"}}}}}}}},
            "awaiting-confirmation"};
    };
    const auto approved = [](const mcp::RequestContext &context) {
        return context.request_state &&
               *context.request_state == "awaiting-confirmation" &&
               context.input_responses->at("confirm").at("action") ==
                   "accept" &&
               context.input_responses->at("confirm").at("content").value(
                   "ok", false);
    };
    server.interactive_prompt(
        "test://review", "Review", mcp::args("subject"),
        [&](const mcp::RequestContext &context,
            std::optional<std::string> subject)
            -> mcp::InteractiveResult<mcp::PromptResult> {
            if (context.version == mcp::ProtocolVersion::v2026_07_28 &&
                !context.input_responses) {
                return input();
            }
            return mcp::PromptResult{{mcp::user_message(
                approved(context) ? subject.value_or("Prompt approved")
                                  : "Prompt fallback")}};
        });
    using ContentResult =
        mcp::InteractiveResult<std::vector<mcp::ResourceContents>>;
    server.add_interactive_resource(
        {.uri = "test://review", .name = "Review"},
        [&](const mcp::RequestContext &context) -> ContentResult {
            if (!context.input_responses) {
                return input();
            }
            return std::vector<mcp::ResourceContents>{mcp::TextResourceContents{
                "test://review",
                approved(context) ? "Resource approved" : "Declined"}};
        });
    server.add_interactive_resource_template(
        {.uri_template = "test://reviews/{id}", .name = "Reviews"},
        [&](const mcp::RequestContext &context, std::string_view uri,
            const mcp::Json &arguments) -> ContentResult {
            if (!context.input_responses) {
                return input();
            }
            return std::vector<mcp::ResourceContents>{mcp::TextResourceContents{
                std::string(uri), approved(context)
                                      ? arguments.at("id").get<std::string>()
                                      : "Declined"}};
        });

    mcp::Session session;
    const mcp::Json meta{
        {"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
        {"io.modelcontextprotocol/clientCapabilities",
         {{"elicitation", mcp::Json::object()}}},
    };
    auto prompt =
        request("prompts/get", {{"name", "test://review"}, {"_meta", meta}});
    const auto first = server.dispatch(session, prompt)->at("result");
    check(first.at("resultType") == "input_required",
          "prompt can request a form");
    auto read = request(
        "resources/read",
        {{"uri", "test://review"},
         {"_meta", meta},
         {"requestState", first.at("requestState")},
         {"inputResponses",
          {{"confirm", {{"action", "accept"}, {"content", {{"ok", true}}}}}}}});
    check(
        server.dispatch(session, read)->at("error").at("code") == -32602,
        "a token cannot cross methods even when the target name is identical");
    prompt["id"] = 2;
    prompt["params"]["requestState"] = first.at("requestState");
    prompt["params"]["inputResponses"] = read.at("params").at("inputResponses");
    check(server.dispatch(session, prompt)
                  ->at("result")
                  .at("messages")
                  .at(0)
                  .at("content")
                  .at("text") == "Prompt approved",
          "a failed cross-method attempt does not consume the prompt token");

    std::optional<mcp::Json> response;
    mcp::Client client({[&](const mcp::Json &message, auto) {
                            response = server.dispatch(session, message);
                        },
                        [&] { return std::exchange(response, std::nullopt); }});
    (void)client.connect_auto("test", "1");
    const mcp::call_args::OnElicitation accept{
        [](const mcp::FormElicitation &) {
            return mcp::ElicitationAnswer{
                mcp::ElicitationAnswer::Action::Accept,
                mcp::Json{{"ok", true}}};
        }};
    check(client.get_prompt("test://review", {{"subject", "Reviewed"}}, accept)
                  .at("messages")
                  .at(0)
                  .at("content")
                  .at("text") == "Reviewed",
          "client drives elicitation for prompts");
    check(client.read_resource("test://review", accept)
                  .at("contents")
                  .at(0)
                  .at("text") == "Resource approved",
          "client drives elicitation for resources");
    check(client.read_resource("test://reviews/42", accept)
                  .at("contents")
                  .at(0)
                  .at("text") == "42",
          "client drives elicitation for resource templates");
}

void test_subscription_peer_validation() {
    mcp::Server server{"subscription-validation", "1"};
    mcp::Session session;
    std::optional<mcp::Json> response;
    bool wrong_id = true;
    unsigned delivered = 0;
    mcp::Client client({
        .send = [&](const mcp::Json &request,
                    auto) { response = server.dispatch(session, request); },
        .receive = [&] { return std::exchange(response, std::nullopt); },
        .kind = mcp::ClientTransport::Kind::streamable_http,
        .send_controlled =
            [&](const mcp::Json &request, auto,
                const mcp::ClientTransport::CallControl &control) {
                const auto id = request.at("id").get<std::uint64_t>();
                control.on_notification({
                    {"jsonrpc", "2.0"},
                    {"method", "notifications/subscriptions/acknowledged"},
                    {"params",
                     {{"_meta",
                       {{"io.modelcontextprotocol/subscriptionId",
                         wrong_id ? id + 1 : id}}},
                      {"notifications", {{"promptsListChanged", true}}}}},
                });
            },
    });
    (void)client.connect_auto("test", "1");
    for (const bool wrong_token : {true, false}) {
        wrong_id = wrong_token;
        bool rejected = false;
        try {
            (void)client.listen(
                {.tools_list_changed = true},
                [&](const mcp::SubscriptionEvent &) { ++delivered; });
        } catch (const mcp::CallError &error) {
            rejected = error.kind() == mcp::CallError::Kind::protocol;
        }
        check(rejected && delivered == 0,
              "subscription rejects wrong IDs and overbroad acknowledgments");
    }
}

void test_subscription_backpressure() {
    using namespace std::chrono_literals;
    mcp::Server server{"subscription-pressure", "1"};
    server.enable_subscriptions(
        mcp::subscription_args::MaxPendingEvents{2},
        mcp::subscription_args::MaxPendingBytes{1024},
        mcp::subscription_args::MaxPendingEvents{1});
    mcp::Session session{.can_listen = true};
    const auto listen =
        request("subscriptions/listen",
                {{"_meta",
                  {{"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
                   {"io.modelcontextprotocol/clientCapabilities",
                    mcp::Json::object()}}},
                 {"notifications", {{"toolsListChanged", true}}}});
    std::promise<void> ack;
    auto ack_ready = ack.get_future();
    std::binary_semaphore release_ack{0};
    std::stop_source stop;
    auto subscription = std::async(std::launch::async, [&] {
        return server.dispatch(
            session, listen, stop.get_token(), nullptr,
            [&](const mcp::Json &note) {
                if (note.at("method") ==
                    "notifications/subscriptions/acknowledged") {
                    ack.set_value();
                    return release_ack.try_acquire_for(3s);
                }
                return true;
            });
    });
    const auto ready = ack_ready.wait_for(3s) == std::future_status::ready;
    if (ready) {
        server.notify_tools_changed();
        server.notify_tools_changed();
        release_ack.release();
    }
    const auto completed =
        subscription.wait_for(3s) == std::future_status::ready;
    if (!completed) {
        stop.request_stop();
    }
    const auto reply = subscription.get();
    check(ready && completed && reply &&
              reply->at("error").at("data").at("reason") ==
                  "subscription_queue_overflow",
          "a saturated subscription reports loss to the client");
}

void test_subscription_shared_capacity() {
    mcp::Server server{"subscription-capacity", "1"};
    server.enable_subscriptions(mcp::subscription_args::MaxActive{1});
    server.add_resource({.uri = "test://one", .name = "One"},
                        [](const mcp::RequestContext &) {
                            return std::vector<mcp::ResourceContents>{};
                        });
    mcp::Session legacy;
    server.prepare_legacy_subscriptions(legacy);
    ready(server, legacy);
    const auto subscribe = request("resources/subscribe", {{"uri", "test://one"}});
    const auto unsubscribe = request("resources/unsubscribe", {{"uri", "test://one"}});
    mcp::Session modern{.can_listen = true};
    const auto listen = request(
        "subscriptions/listen",
        {{"_meta", {{"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
                    {"io.modelcontextprotocol/clientCapabilities", mcp::Json::object()}}},
         {"notifications", {{"toolsListChanged", true}}}});

    check(server.dispatch(legacy, subscribe)->contains("result"),
          "legacy subscription obtains the server slot");
    bool notified = false;
    const auto excess = server.dispatch(modern, listen, {}, nullptr,
                                        [&](const mcp::Json &) {
                                            notified = true;
                                            return false;
                                        });
    check(!notified && excess->at("error").at("code") == -32603,
          "legacy subscription counts against modern admission");
    check(server.dispatch(legacy, unsubscribe)->contains("result"),
          "removing the last legacy URI clears its capacity reservation");

    bool legacy_rejected = false;
    (void)server.dispatch(modern, listen, {}, nullptr, [&](const mcp::Json &) {
        const auto reply = server.dispatch(legacy, subscribe);
        legacy_rejected = reply->contains("error") &&
                          reply->at("error").at("code") == -32603;
        return false;
    });
    check(legacy_rejected && server.dispatch(legacy, subscribe)->contains("result"),
          "modern subscription counts against legacy admission until completion");
    const auto retained = legacy;
    server.notify_resource_updated("test://one");
    server.close_legacy_subscriptions(legacy);
    mcp::Json discarded;
    check(!server.take_legacy_notification(retained, discarded, nullptr) &&
              discarded.is_null(),
          "ending a legacy session closes its retained subscription state");
    mcp::Session replacement;
    server.prepare_legacy_subscriptions(replacement);
    ready(server, replacement);
    check(server.dispatch(replacement, subscribe)->contains("result"),
          "a retained session copy does not keep a closed subscription slot");
    server.notify_resource_updated("test://one");
    server.close_subscriptions();
    server.notify_resource_updated("test://one");
    mcp::Json notification;
    check(!server.take_legacy_notification(replacement, notification, nullptr) &&
              notification.is_null() &&
              server.dispatch(replacement, subscribe)->contains("error"),
          "shutdown discards legacy events and prevents further subscriptions");
}

void test_client_progress_filter() {
    mcp::Server server{"progress-client", "1"};
    server.tool("measure", mcp::args(), [] { return 42; });
    mcp::Session session;
    std::deque<mcp::Json> messages;
    mcp::Client client(
        {[&](const mcp::Json &request, auto) {
             if (request.at("method") == "tools/call") {
                 const auto token =
                     request.at("params").at("_meta").at("progressToken");
                 check(token == request.at("id"),
                       "client uses the request ID as token");
                 const auto note = [&](mcp::Json id, mcp::Json progress) {
                     messages.push_back(
                         {{"jsonrpc", "2.0"},
                          {"method", "notifications/progress"},
                          {"params",
                           {{"progressToken", std::move(id)},
                            {"progress", std::move(progress)}}}});
                 };
                 note("unrelated", 100);
                 note(token, 0);
                 note(token, 0);
                 note(token, "invalid");
                 note(token, 1);
             }
             if (auto reply = server.dispatch(session, request)) {
                 messages.push_back(std::move(*reply));
             }
         },
         [&]() -> std::optional<mcp::Json> {
             if (messages.empty()) {
                 return std::nullopt;
             }
             auto next = std::move(messages.front());
             messages.pop_front();
             return next;
         }});
    (void)client.initialize("test", "1");
    std::vector<double> updates;
    const auto result = client.call_dynamic(
        "measure", mcp::Json::object(),
        {.on_progress = [&](const mcp::ProgressUpdate &update) {
            updates.push_back(update.progress);
            if (update.progress == 0) {
                throw std::runtime_error("observer failure");
            }
        }});
    check(updates == std::vector<double>{0, 1} &&
              result.at("structuredContent").at("value") == 42,
          "client ignores invalid progress and isolates observer exceptions");
}

void test_call_metadata_and_notifications() {
    for (const auto version : {mcp::ProtocolVersion::v2025_11_25,
                               mcp::ProtocolVersion::v2026_07_28}) {
        mcp::Server server{"call-modifiers", "1"};
        server.tool("measure", mcp::args(), [] { return 42; });
        mcp::Session session;
        std::deque<mcp::Json> messages;
        std::vector<mcp::Json> calls;
        mcp::Client client(
            {[&](const mcp::Json &request, auto) {
                 if (request.at("method") == "tools/call") {
                     calls.push_back(request);
                     messages.push_back(
                         {{"jsonrpc", "2.0"}, {"method", "notifications/example"},
                          {"params", {{"status", "working"}}}});
                 }
                 if (auto reply = server.dispatch(session, request)) {
                     messages.push_back(std::move(*reply));
                 }
             },
             [&]() -> std::optional<mcp::Json> {
                 if (messages.empty()) {
                     return std::nullopt;
                 }
                 auto next = std::move(messages.front());
                 messages.pop_front();
                 return next;
             }});
        (void)client.connect(version, "test", "1");
        if (version == mcp::ProtocolVersion::v2025_11_25) {
            bool rejected = false;
            try {
                (void)client.call_dynamic(
                    "measure", mcp::Json::object(),
                    mcp::call_args::RequestCapabilities{mcp::Json::object()});
            } catch (const std::logic_error &) {
                rejected = true;
            }
            check(rejected && calls.empty(),
                  "The legacy session rejects per-request capabilities locally");
        }
        std::vector<mcp::Json> observed;
        const auto result = client.call_dynamic(
            "measure", mcp::Json::object(),
            mcp::call_args::Metadata{{{"example.com/correlation", "trace-42"}}},
            mcp::call_args::OnNotification{[&](const mcp::Json &note) {
                observed.push_back(note);
                throw std::runtime_error("observer failure");
            }});
        const auto expected = version == mcp::ProtocolVersion::v2025_11_25
                                  ? mcp::Json{{"value", 42}} : mcp::Json(42);
        check(result.at("structuredContent") == expected &&
                  observed.size() == 1 &&
                  observed.front().at("method") == "notifications/example" &&
                  observed.front().at("params").at("status") == "working",
              "generic notification delivery preserves the call result");
        const auto &meta = calls.front().at("params").at("_meta");
        check(meta.at("example.com/correlation") == "trace-42",
              "application metadata is sent in both revisions");
        if (version == mcp::ProtocolVersion::v2026_07_28) {
            check(meta.at("io.modelcontextprotocol/protocolVersion") ==
                      "2026-07-28",
                  "application metadata preserves negotiated metadata");
        }
        for (const auto &invalid : {
                 mcp::Json::array(),
                 mcp::Json{{"progressToken", "replacement"}},
                 mcp::Json{{"io.modelcontextprotocol/protocolVersion", "fake"}},
                 mcp::Json{{"io.mcp/identity", "fake"}}}) {
            bool rejected = false;
            try {
                (void)client.call_dynamic(
                    "measure", mcp::Json::object(),
                    mcp::call_args::Metadata{invalid});
            } catch (const std::invalid_argument &) {
                rejected = true;
            }
            check(rejected && calls.size() == 1,
                  "reserved and malformed metadata is rejected before sending");
        }
        (void)client.call_dynamic("measure");
        const auto &params = calls.back().at("params");
        check(observed.size() == 1 &&
                  (!params.contains("_meta") ||
                   !params.at("_meta").contains("example.com/correlation")),
              "metadata and notification observers are scoped to one call");
    }
}

void test_legacy_session_identity() {
    mcp::Server server{"legacy-identity", "1"};
    unsigned calls = 0;
    server.add_tool(mcp::make_tool("protected", mcp::args(), [&] {
                        ++calls;
                        return 42;
                    }),
                    mcp::tool_args::RequireScope{"read"});
    constexpr std::string_view uri = "test://legacy-identity";
    server.add_resource({.uri = std::string(uri), .name = "Resource"},
                        [uri](const mcp::RequestContext &) {
                            return std::vector<mcp::ResourceContents>{
                                mcp::TextResourceContents{std::string(uri), "value"}};
                        },
                        {"read"});
    server.enable_subscriptions();
    mcp::Session session;
    server.prepare_legacy_subscriptions(session);
    mcp::AuthContext owner{
        .subject = "alice", .issuer = "host", .scopes = {"read"}};
    auto other = owner;
    other.issuer = "other";
    const auto init = request(
        "initialize",
        {{"protocolVersion", "2025-11-25"},
         {"capabilities", mcp::Json::object()},
         {"clientInfo", {{"name", "custom-transport"}, {"version", "1"}}}});
    const mcp::Json initialized{
        {"jsonrpc", "2.0"}, {"method", "notifications/initialized"}};
    check(server.dispatch(session, init, {}, &owner)->contains("result"),
          "Legacy initialization binds the authenticated identity");
    (void)server.dispatch(session, initialized, {}, &other);
    check(session.phase == mcp::Session::Phase::initialized,
          "A different issuer cannot complete an existing legacy handshake");
    (void)server.dispatch(session, initialized, {}, &owner);
    const auto invoke = request("tools/call", {{"name", "protected"}});
    const auto denied = server.dispatch(session, invoke, {}, &other);
    const auto anonymous = server.dispatch(session, invoke);
    check(denied->at("error").at("code") == -32001 &&
              anonymous->at("error").at("code") == -32001 && calls == 0,
          "An authenticated legacy session rejects different and missing identities");
    check(server.dispatch(session, invoke, {}, &owner)->contains("result") &&
              calls == 1,
          "The original principal can use the legacy session");
    const auto subscribe = request("resources/subscribe", {{"uri", uri}});
    check(server.dispatch(session, subscribe, {}, &owner)->contains("result"),
          "The legacy session owner can subscribe to a permitted resource");
    server.notify_resource_updated(uri);
    mcp::Json notification;
    check(!server.take_legacy_notification(session, notification, &other) &&
              notification.is_null() &&
              server.take_legacy_notification(session, notification, &owner) &&
              notification.at("params").at("uri").get<std::string>() == uri,
          "A different identity cannot consume the owner's legacy events");
    owner.scopes.clear();
    check(server.dispatch(session, invoke, {}, &owner)->contains("error") &&
              calls == 1,
          "The session evaluates current scopes for its principal");
}

void test_expired_dispatch_identity() {
    using namespace std::chrono_literals;
    mcp::Server server{"identity-expiration", "1"};
    unsigned calls = 0;
    server.add_tool(mcp::make_tool("protected", mcp::args(), [&] {
                        ++calls;
                        return 42;
                    }),
                    mcp::tool_args::RequireScope{"read"});
    for (const auto version : {mcp::ProtocolVersion::v2025_11_25,
                               mcp::ProtocolVersion::v2026_07_28}) {
        mcp::Session session;
        mcp::AuthContext identity{
            .subject = "alice", .issuer = "host", .scopes = {"read"}};
        std::optional<mcp::Json> reply;
        mcp::Client client({
            [&](const mcp::Json &message, auto) {
                reply = server.dispatch(session, message, {}, &identity);
            },
            [&] { return std::exchange(reply, std::nullopt); },
        });
        (void)client.connect(version, "custom-transport", "1");
        const auto before = calls;
        identity.expires_at = std::chrono::system_clock::now() - 1s;
        bool rejected = false;
        try {
            (void)client.call_dynamic("protected");
        } catch (const mcp::CallError &error) {
            rejected = error.code() == -32000;
        }
        check(rejected && calls == before,
              "Expired host identity cannot invoke a scoped handler");
        identity.expires_at.reset();
        (void)client.call_dynamic("protected");
        check(calls == before + 1,
              "Fresh host identity can invoke the scoped handler");
    }

    mcp::Session pending{.phase = mcp::Session::Phase::initialized};
    const mcp::AuthContext expired{
        .subject = "alice", .issuer = "host",
        .expires_at = std::chrono::system_clock::now() - 1s};
    (void)server.dispatch(pending, {{"jsonrpc", "2.0"},
                                   {"method", "notifications/initialized"}},
                          {}, &expired);
    check(pending.phase == mcp::Session::Phase::initialized,
          "Expired host identity cannot advance the legacy handshake");
}

void test_cache_hints() {
    using namespace std::chrono_literals;
    mcp::Server server{"cache-hints", "1"};
    server.set_catalog_page_size(1);
    server.set_cache_hint(mcp::CacheOperation::list_tools,
                          {.ttl = 1h, .scope = mcp::CacheScope::public_});
    server.set_cache_hint(mcp::CacheOperation::list_prompts, {.ttl = 1h});
    server.prompt("example", "", mcp::args(), [] {
        return mcp::user_message("Single page");
    });
    server.set_cache_hint(mcp::CacheOperation::read_resource, {.ttl = 30s});
    server.tool("a", mcp::args(), [] { return 1; });
    server.tool("b", mcp::args(), [] { return 2; });
    server.add_resource(
        {.uri = "test://cached", .name = "Cached"},
        [](const mcp::RequestContext &) {
            return std::vector<mcp::ResourceContents>{
                mcp::TextResourceContents{"test://cached", "snapshot", "text/plain"}};
        });
    server.add_interactive_resource(
        {.uri = "test://interactive", .name = "Interactive"},
        [](const mcp::RequestContext &context)
            -> mcp::InteractiveResult<std::vector<mcp::ResourceContents>> {
            if (!context.input_responses) {
                return mcp::InputRequired{
                    {{"confirm", "Proceed?",
                      {{"type", "object"}, {"properties", mcp::Json::object()}}}},
                    mcp::Json::object()};
            }
            return std::vector<mcp::ResourceContents>{mcp::TextResourceContents{
                "test://interactive", "specific to this call", "text/plain"}};
        });
    bool invalid = false;
    try {
        server.set_cache_hint(mcp::CacheOperation::discover, {.ttl = -1ms});
    } catch (const std::invalid_argument &) {
        invalid = true;
    }
    check(invalid, "Cache hint TTL must be nonnegative");
    for (const auto version : {mcp::ProtocolVersion::v2025_11_25,
                               mcp::ProtocolVersion::v2026_07_28}) {
        mcp::Session session;
        std::optional<mcp::Json> response;
        bool saw_uncacheable_round = false;
        mcp::Client client({[&](const mcp::Json &message, auto) {
                                response = server.dispatch(session, message);
                                if (response && response->contains("result")) {
                                    const auto &result = response->at("result");
                                    if (result.value("resultType", "") == "input_required") {
                                        saw_uncacheable_round = !result.contains("ttlMs") &&
                                                                !result.contains("cacheScope");
                                    }
                                }
                            },
                            [&] { return std::exchange(response, std::nullopt); }});
        const auto discovery = client.connect(version, "cache-test", "1");
        const bool modern = version == mcp::ProtocolVersion::v2026_07_28;
        const auto first = client.list_tools();
        const auto second = client.list_tools(first.next_cursor);
        const auto reading = client.read_resource("test://cached");
        const auto hint = mcp::read_cache_hint(reading);
        if (modern) {
            check(first.cache_hint && second.cache_hint &&
                      first.cache_hint->ttl > 0ms && first.cache_hint->ttl <= 5min &&
                      second.cache_hint->ttl > 0ms && second.cache_hint->ttl <= 5min &&
                      first.cache_hint->scope == mcp::CacheScope::public_ &&
                      second.cache_hint->scope == mcp::CacheScope::public_,
                  "Catalog pages keep their cache scope but cannot outlive their cursors");
            const auto prompt_hint = mcp::read_cache_hint(client.list_prompts());
            check(prompt_hint && prompt_hint->ttl == 1h,
                  "A complete catalog without cursors keeps its configured TTL");
            const auto discovery_hint = mcp::read_cache_hint(discovery);
            check(hint && hint->ttl == 30s && hint->scope == mcp::CacheScope::private_ &&
                      discovery_hint && discovery_hint->ttl == 0ms,
                  "Cache policy is selected per operation");
            const auto resumed = client.read_resource(
                "test://interactive",
                mcp::call_args::OnElicitation{[](const mcp::FormElicitation &) {
                    return mcp::ElicitationAnswer{
                        mcp::ElicitationAnswer::Action::Accept, mcp::Json::object()};
                }});
            const auto resumed_hint = mcp::read_cache_hint(resumed);
            check(saw_uncacheable_round && resumed_hint && resumed_hint->ttl == 0ms,
                  "Interactive resource reads cannot reuse cache hints for finished snapshots");
        } else {
            check(!first.cache_hint && !second.cache_hint && !hint &&
                      !reading.contains("ttlMs"),
                  "Legacy responses do not receive modern cache hints");
        }
    }
    mcp::Session authenticated;
    const auto list = request(
        "tools/list",
        {{"_meta", {{"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
                   {"io.modelcontextprotocol/clientCapabilities", mcp::Json::object()}}}});
    const mcp::AuthContext auth{
        .subject = "alice", .issuer = "auth",
        .expires_at = std::chrono::system_clock::now() + 1s};
    const auto bounded = mcp::read_cache_hint(
        server.dispatch(authenticated, list, {}, &auth)->at("result"));
    check(bounded && bounded->scope == mcp::CacheScope::private_ &&
              bounded->ttl <= 1s,
          "Authenticated results stay private and freshness is bounded by expiry");
    check(!mcp::read_cache_hint({{"resultType", "complete"}, {"ttlMs", -1},
                                {"cacheScope", "public"}}) &&
              !mcp::read_cache_hint({{"resultType", "input_required"}, {"ttlMs", 100},
                                    {"cacheScope", "public"}}),
          "Malformed and incomplete results cannot enable caching");
}

void test_request_observer() {
    mcp::Server server{"observed", "1"};
    server.enable_tasks(std::make_shared<mcp::TaskStore>());
    server.tool("ok", mcp::args(), [] { return 42; });
    server.tool("rejected", mcp::args(),
                [] { return mcp::ToolResult::error("Business error"); });
    server.tool("ask", mcp::args(), [] {
        return mcp::ToolResult::input_required(
            {{"confirm", "Continue?",
              {{"type", "object"}, {"properties", mcp::Json::object()}}}});
    });
    server.add_task_tool("defer", "", mcp::arguments().schema(),
                         [](mcp::TaskHandle, const mcp::RequestContext &,
                            const mcp::Json &) {});
    struct Snapshot {
        std::string method;
        mcp::ProtocolVersion version;
        std::chrono::nanoseconds elapsed;
        mcp::RequestOutcome outcome;
        std::optional<std::int64_t> code;
        bool stopped;
    };
    std::vector<Snapshot> observations;
    server.set_request_observer([&](const mcp::RequestObservation &event) {
        observations.push_back({std::string(event.method), event.version,
                                event.elapsed, event.outcome,
                                event.rpc_error_code, event.stop_requested});
        throw std::runtime_error("metrics callback failure");
    });
    using enum mcp::RequestOutcome;
    mcp::Session legacy;
    ready(server, legacy);
    check(observations.size() == 1 &&
              observations.front().method == "initialize" &&
              observations.front().version == mcp::ProtocolVersion::v2025_11_25 &&
              observations.front().outcome == complete,
          "Observer sees legacy requests and skips notifications");
    observations.clear();

    const mcp::Json meta{
        {"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
        {"io.modelcontextprotocol/clientCapabilities",
         {{"elicitation", {{"form", mcp::Json::object()}}},
          {"extensions", {{"io.modelcontextprotocol/tasks", mcp::Json::object()}}}}}};
    mcp::Session modern;
    const auto invoke = [&](const char *method, mcp::Json params,
                            std::stop_token stop = {}) {
        params["_meta"] = meta;
        return *server.dispatch(modern, request(method, std::move(params)), stop);
    };
    check(invoke("tools/call", {{"name", "ok"}}).at("result")
                  .at("structuredContent") == 42 &&
              observations.back().outcome == complete,
          "Observer exceptions do not interrupt successful execution");
    check(invoke("tools/call", {{"name", "rejected"}}).at("result").at("isError") ==
              true && observations.back().outcome == tool_error,
          "Observer separates tool errors from protocol errors");
    check(invoke("unregistered/method", mcp::Json::object()).at("error").at("code") ==
              -32601 && observations.back().method == "unknown" &&
              observations.back().outcome == protocol_error &&
              observations.back().code == -32601,
          "Observer groups unknown methods and reports the JSON-RPC code");
    check(invoke("tools/call", {{"name", "ask"}}).at("result").at("resultType") ==
              "input_required" && observations.back().outcome == input_required,
          "Observer records a suspended interaction");
    check(invoke("tools/call", {{"name", "defer"}}).at("result").at("resultType") ==
              "task" && observations.back().outcome == task,
          "Observer records acceptance of asynchronous tasks");
    std::stop_source stop;
    stop.request_stop();
    (void)invoke("tools/call", {{"name", "ok"}}, stop.get_token());
    check(observations.size() == 6 && observations.back().stopped &&
              std::ranges::all_of(observations, [](const Snapshot &event) {
                  return event.version == mcp::ProtocolVersion::v2026_07_28 &&
                         event.elapsed >= std::chrono::nanoseconds::zero();
              }),
          "Observer reports protocol version, elapsed time and cancellation signal");
    bool sealed = false;
    try {
        server.set_request_observer({});
    } catch (const std::logic_error &) {
        sealed = true;
    }
    check(sealed, "Observer configuration is sealed once serving starts");
}

void test_trace_context() {
    const std::string parent =
        "00-0af7651916cd43dd8448eb211c80319c-00f067aa0ba902b7-01";
    const mcp::TraceContext context{.traceparent = parent,
                                    .tracestate = "vendor=abc,2tenant@sys=123",
                                    .baggage = "project=alpha%20beta;region=local"};
    for (const auto version : {mcp::ProtocolVersion::v2025_11_25,
                               mcp::ProtocolVersion::v2026_07_28}) {
        mcp::Server server{"tracing", "1"};
        std::optional<mcp::TraceContext> captured;
        unsigned calls = 0;
        server.add_tool("capture", "", mcp::arguments(),
                        [&](const mcp::RequestContext &request_context) {
                            ++calls;
                            captured = request_context.trace;
                            return mcp::ToolResult::text("captured");
                        });
        mcp::Session session;
        std::optional<mcp::Json> reply;
        bool malformed_peer = false;
        mcp::Client client({
            [&](const mcp::Json &message, auto) {
                auto incoming = message;
                if (malformed_peer && incoming.at("method") == "tools/call") {
                    auto &meta = incoming["params"]["_meta"];
                    meta["traceparent"] = "00-00000000000000000000000000000000-00f067aa0ba902b7-01";
                    meta["baggage"] = "peer=still-valid";
                }
                reply = server.dispatch(session, incoming);
            },
            [&] { return std::exchange(reply, std::nullopt); }});
        (void)client.connect(version, "trace-test", "1");
        (void)client.call_dynamic("capture", mcp::Json::object(),
                                  mcp::call_args::Trace{context});
        check(captured && captured->traceparent == context.traceparent &&
                  captured->tracestate == context.tracestate &&
                  captured->baggage == context.baggage,
              "Trace context reaches the handler in both revisions");
        (void)client.call_dynamic("capture");
        check(!captured && calls == 2, "Trace context is scoped to one call");
        for (const auto &invalid : {
                 mcp::TraceContext{.traceparent = parent + "-extra"},
                 mcp::TraceContext{.traceparent = parent,
                                   .tracestate = "duplicate=a,duplicate=b"},
                 mcp::TraceContext{.tracestate = "vendor=standalone"},
                 mcp::TraceContext{.baggage = "project=unescaped whitespace"},
                 mcp::TraceContext{.baggage = "project=invalid%2"},
                 mcp::TraceContext{.baggage = "p=" + std::string(8191, 'a')}}) {
            bool rejected = false;
            try {
                (void)client.call_dynamic("capture", mcp::Json::object(),
                                          mcp::call_args::Trace{invalid});
            } catch (const std::invalid_argument &) {
                rejected = true;
            }
            check(rejected && calls == 2,
                  "Invalid tracing metadata is rejected before sending");
        }
        bool metadata_rejected = false;
        try {
            (void)client.call_dynamic(
                "capture", mcp::Json::object(),
                mcp::call_args::Metadata{{{"traceparent", parent}}});
        } catch (const std::invalid_argument &) {
            metadata_rejected = true;
        }
        check(metadata_rejected && calls == 2,
              "Application metadata cannot write reserved tracing keys");
        malformed_peer = true;
        (void)client.call_dynamic("capture", mcp::Json::object(),
                                  mcp::call_args::Trace{context});
        check(captured && !captured->traceparent && !captured->tracestate &&
                  captured->baggage == "peer=still-valid",
              "Malformed incoming parent does not invalidate an independent baggage field");
    }
}

void test_stdio_client_send_budget() {
    const auto ping = request("ping");
    const auto frame = ping.dump();
    std::istringstream input;
    std::ostringstream output;
    auto transport = mcp::stdio_client_transport(
        input, output, {.max_message_bytes = frame.size()});
    bool limited = false;
    try {
        transport.send(request("ping", {{"extra", std::string(128, 'x')}}), {});
    } catch (const mcp::ParseError &) {
        limited = true;
    }
    check(limited && output.str().empty(),
          "stdio client rejects oversized requests before writing");
    transport.send(ping, {});
    check(output.str() == frame + '\n',
          "stdio client accepts a request at its exact byte limit");
}

void test_stdio_response_budget() {
    const std::string initialized =
        R"({"jsonrpc":"2.0","id":1,"result":{"protocolVersion":"2025-11-25","capabilities":{"tools":{}},"serverInfo":{"name":"test","version":"1"}}})";
    const std::string note =
        R"({ "jsonrpc": "2.0", "method": "notifications/example" })";
    const std::string reply =
        R"({"jsonrpc":"2.0","id":2,"result":{"content":[{"type":"text","text":"ready"}]}})";
    const auto budget = note.size() + reply.size();
    for (const auto allowed : {budget, budget - 1}) {
        std::istringstream input(initialized + '\n' + note + '\n' + reply + '\n');
        std::ostringstream output;
        mcp::Client client(mcp::stdio_client_transport(input, output));
        (void)client.initialize("budget-test", "1");
        int notifications = 0;
        bool limited = false;
        try {
            const auto result = client.call_dynamic(
                "test", mcp::Json::object(),
                mcp::call_args::MaxResponseSize{allowed},
                mcp::call_args::OnNotification{[&](const mcp::Json &) {
                    ++notifications;
                }});
            check(result.at("content").at(0).at("text") == "ready",
                  "stdio permits the response at the exact budget");
        } catch (const mcp::CallError &error) {
            check(error.kind() == mcp::CallError::Kind::response_too_large,
                  "stdio reports the response byte limit separately");
            limited = true;
        }
        check(notifications == 1 && limited == (allowed < budget),
              "stdio budgets raw JSON bytes across messages in a call");
    }
}

void test_stdio_progress() {
    for (bool modern : {false, true}) {
        mcp::Server server{"progress", "1"};
        decltype(mcp::RequestContext::progress_reporter) saved;
        std::vector<bool> delivered;
        server.add_tool(
            "measure", "", mcp::arguments(),
            [&](const mcp::RequestContext &context) {
                if (context.progress_reporter) {
                    saved = context.progress_reporter;
                }
                delivered.push_back(context.report_progress(0, 2, "start"));
                delivered.push_back(context.report_progress(0, 2, "repeat"));
                delivered.push_back(context.report_progress(
                    std::numeric_limits<double>::infinity()));
                delivered.push_back(
                    context.report_progress(1, 2, std::string(1024, 'x')));
                delivered.push_back(
                    context.report_progress(1, {}, std::string(1, char(0xff))));
                delivered.push_back(context.report_progress(1));
                return 2;
            });
        mcp::Json meta = mcp::Json::object();
        std::string prefix;
        if (modern) {
            meta["io.modelcontextprotocol/protocolVersion"] = "2026-07-28";
            meta["io.modelcontextprotocol/clientCapabilities"] =
                mcp::Json::object();
        } else {
            prefix =
                request("initialize",
                        {{"protocolVersion", mcp::protocol_version},
                         {"capabilities", mcp::Json::object()},
                         {"clientInfo", {{"name", "test"}, {"version", "1"}}}})
                    .dump() +
                "\n" +
                R"({"jsonrpc":"2.0","method":"notifications/initialized"})"
                "\n";
        }
        auto call =
            request("tools/call", {{"name", "measure"}, {"_meta", meta}});
        call["id"] = 2;
        auto opted_in = call;
        opted_in["id"] = 3;
        opted_in["params"]["_meta"]["progressToken"] =
            modern ? mcp::Json(42) : mcp::Json("work");
        std::istringstream input(prefix + call.dump() + "\n" + opted_in.dump() +
                                 "\n");
        std::ostringstream output;
        check(mcp::run_stdio(server, input, output,
                             {.max_message_bytes = 512}) == 0,
              "stdio completes calls with progress");
        check(delivered == std::vector<bool>{false, false, false, false, false,
                                             false, true, false, false, false,
                                             false, true},
              "progress respects opt-in, monotonicity and the frame limit");
        check(saved && !saved(2, {}, {}),
              "a retained reporter expires on completion");

        auto frames = mcp::Json::array();
        std::istringstream stream(output.str());
        for (std::string line; std::getline(stream, line);) {
            frames.push_back(mcp::parse_message(line));
        }
        if (!modern) {
            frames.erase(frames.begin());
        }
        check(frames.size() == 4 && frames[0].at("id") == 2 &&
                  frames[3].at("id") == 3,
              "progress notifications precede their response and omit an id");
        const auto &first = frames[1].at("params");
        const auto &last = frames[2].at("params");
        check(frames[1].at("method") == "notifications/progress" &&
                  !frames[1].contains("id") &&
                  first.at("progressToken") ==
                      opted_in["params"]["_meta"]["progressToken"] &&
                  first.at("progress") == 0 && first.at("total") == 2 &&
                  first.at("message") == "start" && last.at("progress") == 1 &&
                  !last.contains("total") && !last.contains("message"),
              "stdio forwards progress token and optional wire fields");
    }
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

void test_stdio_server_response_budget() {
    mcp::Server server{"output-budget", "1"};
    server.tool("large_text", mcp::args(), [] {
        return mcp::ToolResult::text(std::string(4096, 'x'));
    });
    const auto initialize = request(
        "initialize", {{"protocolVersion", mcp::protocol_version},
                       {"capabilities", mcp::Json::object()},
                       {"clientInfo", {{"name", "test"}, {"version", "1"}}}});
    auto call = request("tools/call", {{"name", "large_text"}});
    call["id"] = "large";
    auto ping = request("ping");
    ping["id"] = 3;
    constexpr std::size_t limit = 512;
    for (const bool use_executor : {false, true}) {
        std::istringstream input(
            initialize.dump() + '\n' +
            R"({"jsonrpc":"2.0","method":"notifications/initialized"})"
            "\n" + call.dump() + '\n' + ping.dump() + '\n');
        std::ostringstream output;
        mcp::StdioOptions options{.max_response_bytes = limit};
        if (use_executor) {
            options.max_concurrent_requests = 1;
            options.executor = [](std::function<void()> work) {
                work();
                return true;
            };
        }
        check(mcp::run_stdio(server, input, output, options) == 0,
              "stdio recovers from an oversized response");
        std::istringstream replies(output.str());
        std::string line;
        check(static_cast<bool>(std::getline(replies, line)) &&
                  line.size() <= limit && mcp::parse_message(line).contains("result"),
              "stdio initializes within the response budget");
        check(static_cast<bool>(std::getline(replies, line)) && line.size() <= limit,
              "stdio sends a bounded error");
        const auto error = mcp::parse_message(line);
        check(error["id"] == "large" && error["error"]["code"] == -32603,
              "stdio keeps the request ID on response overflow");
        check(static_cast<bool>(std::getline(replies, line)) &&
                  mcp::parse_message(line)["id"] == 3 && !std::getline(replies, line),
              "stdio handles the next request without emitting extra frames");
    }
    std::istringstream input(ping.dump() + '\n');
    std::ostringstream output;
    check(mcp::run_stdio(server, input, output,
                         mcp::stdio_args::MaxResponseBytes{8}) == 3 &&
              output.str().empty(),
          "stdio stops without writing a partial or empty frame");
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
    struct CustomDescription {
        std::unique_ptr<std::string> value;
        void operator()(mcp::ToolDefinition &tool) && {
            tool.description(std::move(*value));
        }
    };
    static_assert(mcp::ToolModifier<CustomDescription>);
    static_assert(!mcp::ToolModifier<CustomDescription &>);
    static_assert(!mcp::ToolModifier<mcp::call_args::Timeout>);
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
    server.add_tool(
        std::move(draft), mcp::tool_args::Description{"replaced"},
        CustomDescription{
            std::make_unique<std::string>("Detached description")},
        mcp::tool_args::ReadOnly{true}, mcp::tool_args::ReadOnly{false},
        mcp::tool_args::Icons{{{.src = "https://example.org/tool.png"}}},
        mcp::tool_args::Metadata{{{"example.org/label", "demo"}}});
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
    check(published.at("icons").at(0).at("src") ==
                  "https://example.org/tool.png" &&
              published.at("_meta").at("example.org/label") == "demo",
          "tool modifiers publish icons and object metadata");
    try {
        server.add_tool(mcp::make_tool("invalid", mcp::args(), [] {}),
                        mcp::tool_args::Metadata{mcp::Json::array()});
        check(false, "non-object tool metadata accepted");
    } catch (const std::invalid_argument &) {
        check(server.list_tools()["tools"].size() == 1,
              "invalid modifier cannot publish a partial registration");
    }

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

    for (const auto version : {mcp::ProtocolVersion::v2025_11_25,
                               mcp::ProtocolVersion::v2026_07_28}) {
        mcp::Session connection;
        std::optional<mcp::Json> response;
        mcp::Client client({[&](const mcp::Json &message, auto) {
                                response = server.dispatch(connection, message);
                            },
                            [&] { return std::exchange(response, std::nullopt); }});
        (void)client.connect(version, "domain-error-client", "1");
        try {
            (void)client.call<CheckedTool>({.value = -1});
            check(false, "a typed error must not decode as a success");
        } catch (const mcp::CallError &error) {
            const auto details = error.tool_error_details();
            check(error.kind() == mcp::CallError::Kind::tool &&
                      std::string_view(error.what()) == "Use a nonnegative value" &&
                      details && details->code == "negative_value" &&
                      details->path == "/value" &&
                      details->details == mcp::Json{{"minimum", 0}} &&
                      !error.data().contains("structuredContent"),
                  "Structured tool error remains distinct from output schema");
        }
        try {
            (void)client.call<CheckedTool>({.value = 17});
            check(false, "an unexpected exception must not decode as a success");
        } catch (const mcp::CallError &error) {
            check(!error.tool_error_details() &&
                      std::string_view(error.what()) == "Tool execution failed",
                  "Unexpected exceptions do not publish domain metadata");
        }
    }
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

void test_typed_task_input_stage() {
    mcp::Server server{"typed-task-input", "1"};
    server.enable_tasks(std::make_shared<mcp::TaskStore>(1));
    unsigned stages = 0;
    unsigned starts = 0;
    server.add_task_tool<SeparateContract>(
        [&](mcp::TypedTaskHandle<int> task, const mcp::RequestContext &ctx,
            ExplicitCallbackInput input) {
            ++starts;
            const auto &answer = ctx.input_responses->at("check");
            const bool accepted = answer.at("content").at("ok").get<bool>();
            (void)task.complete(accepted ? input.value + 1 : input.value);
        },
        nullptr, {}, {},
        [&](const mcp::RequestContext &ctx, const ExplicitCallbackInput &input)
            -> std::optional<mcp::InputRequired> {
            ++stages;
            if (ctx.input_responses) {
                return std::nullopt;
            }
            const mcp::Json schema{
                {"type", "object"}, {"properties", {{"ok", {{"type", "boolean"}}}}},
                {"required", {"ok"}}};
            return mcp::InputRequired{
                {{"check", "Approve " + std::to_string(input.value), schema}},
                mcp::Json::object()};
        });
    mcp::Session session;
    std::optional<mcp::Json> reply;
    mcp::Client client({
        [&](const mcp::Json &message, auto) { reply = server.dispatch(session, message); },
        [&] { return std::exchange(reply, std::nullopt); },
    });
    (void)client.connect(mcp::ProtocolVersion::v2026_07_28, "test", "1");
    const auto result = client.call_with_tasks<SeparateContract>(
        {.value = 41}, mcp::call_args::OnElicitation{
            [&](const mcp::FormElicitation &form) {
                check(form.message == "Approve 41" && starts == 0,
                      "The input stage saw decoded arguments before task creation");
                return mcp::ElicitationAnswer{
                    mcp::ElicitationAnswer::Action::Accept, mcp::Json{{"ok", true}}};
            }});
    const auto &task = std::get<mcp::RemoteTask>(result);
    check(client.get_task<SeparateContract>(task.id).result.value().value == 42 &&
              stages == 2 && starts == 1,
          "Typed input advances to a single task and preserves its typed result");
}

void test_tasks() {
    {
        using namespace mcp::task_store_args;
        mcp::TaskStore store(MaxResultBytes{512}, MaxStoredBytes{650},
                             MaxInputRequests{1});
        const auto first = store.create();
        const auto second = store.create();
        const auto text = mcp::ToolResult::text(std::string(350, 'x'));
        check(!first.complete(mcp::ToolResult::text(std::string(512, 'x'))) &&
                  first.snapshot().at("status") == "working" &&
                  first.complete(text) &&
                  !second.complete(text) &&
                  second.snapshot().at("status") == "working",
              "Task completion respects per-result and aggregate JSON limits");
        check(second.request_input(mcp::RootsRequest{"root"}) &&
                  !second.request_input(mcp::RootsRequest{"extra"}) &&
                  second.snapshot().at("inputRequests").size() == 1,
              "Task input limits preserve the outstanding requests");
    }

    {
        auto store = std::make_unique<mcp::TaskStore>();
        const auto task = store->create();
        bool rejected_during_stop = false;
        const std::stop_callback attempt(task.stop_token(), [&] {
            rejected_during_stop =
                !task.complete(mcp::ToolResult::text("late"));
        });
        store.reset();
        check(
            task.stop_token().stop_requested() && rejected_during_stop &&
                !task.fail(-1, "late") &&
                !task.request_input(mcp::RootsRequest{"late"}),
            "task handles cannot advance once their store closes");
    }

    {
        using namespace std::chrono_literals;
        mcp::TaskStore store(mcp::task_store_args::Capacity{2},
                             mcp::task_store_args::Ttl{30s});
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
        auto expired = owner;
        expired.expires_at = std::chrono::system_clock::now() - std::chrono::seconds(1);
        check(!store.get(id, &expired) &&
                  !store.update(id, mcp::Json::object(), &expired) &&
                  !store.cancel(id, &expired) && !task.stop_token().stop_requested(),
              "Credential expiration prevents access without cancelling the task");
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
        const auto anonymous = store.snapshot(store.create())
                                   .at("taskId").get<std::string>();
        const mcp::AuthContext empty_identity{};
        check(!store.get(anonymous, &empty_identity) && store.get(anonymous),
              "An empty supplied identity cannot access an anonymous task");
    }

    mcp::Server server{"jobs", "1"};
    server.enable_tasks(
        std::make_shared<mcp::TaskStore>(8, std::chrono::minutes(2)));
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
    std::optional<mcp::TypedTaskHandle<int>> typed_event;
    int typed_input = 0;
    server.add_task_tool<SeparateContract>(
        [&](mcp::TypedTaskHandle<int> task, const mcp::RequestContext &,
            ExplicitCallbackInput input) {
            typed_input = input.value;
            typed_event = std::move(task);
        },
        [](ExplicitCallbackInput input) { return input.value + 1; });
    bool completed_void = false;
    server.add_task_tool<EmptyResultContract>(
        [&](mcp::TypedTaskHandle<void> task, const mcp::RequestContext &) {
            completed_void = task.complete();
        });
    server.add_tool(MalformedResultContract{});
    server.add_tool("inline", "", mcp::arguments(), [] { return 2; });
    mcp::Session session;
    std::optional<mcp::Json> reply;
    mcp::Client client({
        .send = [&](const mcp::Json &msg, auto) {
            reply = server.dispatch(session, msg);
        },
        .receive = [&] { return std::exchange(reply, std::nullopt); },
        .send_controlled = [&](const mcp::Json &msg, auto,
                               const mcp::ClientTransport::CallControl &control) {
            reply = server.dispatch(session, msg, control.stop_token);
        },
    });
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
    const auto seed = client.call_with_tasks(
        "wait", mcp::Json::object(),
        mcp::call_args::RequestCapabilities{
            {{"extensions", {{"example.com/workflow", mcp::Json::object()}}}}});
    const auto id = seed.at("taskId").get<std::string>();
    check(seed.at("resultType") == "task" &&
              client.get_task(id).at("status") == "working" &&
              !client.answer_task_inputs(seed),
          "Published task needs no input before the starter requests any");
    const mcp::Json schema{{"type", "object"},
                           {"properties", {{"ok", {{"type", "boolean"}}}}},
                           {"required", {"ok"}}};
    const mcp::Json input{
        {"method", "elicitation/create"},
        {"params", {{"mode", "form"}, {"message", "Choose"},
                    {"requestedSchema", schema}}}};
    check(event->request_input(mcp::FormElicitation{"choice", "Choose", schema}) &&
              event->request_input(mcp::RootsRequest{"files"}),
          "Task publishes typed form and roots requests");
    check(client.get_task(id).at("inputRequests").at("choice") == input,
          "Typed form follows the MRTR wire format");
    const mcp::Json answer{{"action", "accept"}, {"content", {{"ok", true}}}};
    const mcp::Json invalid_roots{{"roots", {{{"uri", "https://wrong.example/"}}}}};
    bool rejected = false;
    try {
        client.update_task(id, {{"choice", answer}, {"files", invalid_roots}});
    } catch (const mcp::CallError &error) {
        rejected = error.code() == -32602;
    }
    check(rejected && !event->take_response("choice") &&
              client.get_task(id).at("inputRequests").size() == 2,
          "An invalid matched response cannot consume any responses in the batch");
    client.update_task(id, {{"choice", answer}, {"unknown", mcp::Json::object()}});
    check(client.get_task(id).at("status") == "input_required" &&
              client.get_task(id).at("inputRequests").size() == 1 &&
              !event->take_response("unknown"),
          "Partial answers preserve outstanding input and ignore unknown keys");
    const auto delivered = event->take_response("choice");
    check(delivered == answer && !event->take_response("choice"),
          "Task input is delivered once");
    check(!event->request_input("choice", input), "Input keys remain unique");
    const mcp::Json roots{{"roots", {{{"uri", "file:///workspace"}}}}};
    const auto pending = client.get_task(id);
    bool unsupported = false;
    try {
        (void)client.answer_task_inputs(pending);
    } catch (const mcp::CallError &error) {
        unsupported = error.kind() == mcp::CallError::Kind::invalid_result;
    }
    check(unsupported && client.get_task(id).at("inputRequests").contains("files"),
          "A missing task input handler does not submit responses");
    std::stop_source stop;
    bool cancelled = false;
    try {
        (void)client.answer_task_inputs(
            pending, mcp::call_args::StopToken{stop.get_token()},
            mcp::call_args::OnRoots{[&](const mcp::RootsRequest &) {
                stop.request_stop();
                return std::vector<mcp::Root>{{"file:///workspace"}};
            }});
    } catch (const mcp::CallError &error) {
        cancelled = error.kind() == mcp::CallError::Kind::cancelled;
    }
    check(cancelled && !event->take_response("files") &&
              client.get_task(id).at("inputRequests").contains("files"),
          "Cancellation inside the callback prevents the update");
    unsigned prompts = 0;
    check(client.answer_task_inputs(
              pending, mcp::call_args::OnRoots{[&](const mcp::RootsRequest &input) {
                  ++prompts;
                  check(input.key == "files", "Task input callback receives its key");
                  return std::vector<mcp::Root>{{"file:///workspace"}};
              }}) &&
              prompts == 1 && client.get_task(id).at("status") == "working" &&
              event->take_response("files") == roots,
          "The client submits a typed response for the selected task snapshot");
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

    for (int retry = 0; retry < 5; ++retry) {
        bool rejected = false;
        try {
            (void)client.call_with_tasks("separate", {{"value", "invalid"}});
        } catch (const mcp::CallError &error) {
            rejected = error.kind() == mcp::CallError::Kind::tool;
        }
        check(rejected && !typed_event,
              "typed task validates arguments before allocating a task");
    }
    auto typed_call = client.call_with_tasks<SeparateContract>(
        {.value = 41}, mcp::call_args::StopToken{std::stop_token{}});
    const auto &typed_task = std::get<mcp::RemoteTask>(typed_call);
    const auto working = client.get_task<SeparateContract>(typed_task.id);
    check(!working.result && working.response.at("status") == "working",
          "typed polling preserves an unfinished snapshot");
    check(typed_input == 41 && typed_event &&
              typed_event->complete(
                  mcp::multimodal_result(typed_input + 1).text("computed")),
          "external worker completes a task using its typed output");
    const auto completed = client.get_task<SeparateContract>(typed_task.id);
    check(completed.result && completed.result->value == 42 &&
              completed.result->response.at("content").at(0).at("text") == "computed" &&
              completed.response.at("status") == "completed",
          "typed polling decodes the scalar and preserves its content");
    bool wrong_contract = false;
    try {
        (void)client.get_task<EmptyResultContract>(typed_task.id);
    } catch (const mcp::CallError &error) {
        wrong_contract = error.kind() == mcp::CallError::Kind::invalid_result;
    }
    check(wrong_contract, "typed polling rejects an incompatible result");
    const auto inline_call = client.call_with_tasks<MalformedResultContract>();
    check(std::get<mcp::TypedCallResult<int>>(inline_call).value == 0,
          "typed task negotiation decodes an immediate result");
    check(client.call<SeparateContract>({.value = 41}).value == 42,
          "typed task fallback returns the same contract without negotiation");

    const auto void_call = client.call_with_tasks<EmptyResultContract>();
    const auto &void_task = std::get<mcp::RemoteTask>(void_call);
    const auto empty = client.get_task<EmptyResultContract>(void_task.id);
    check(completed_void && empty.result &&
              empty.result->response.at("structuredContent") ==
                  mcp::Json::object(),
          "a typed task supports void input and output");

    const auto failed_id =
        client.call_with_tasks("wait").at("taskId").get<std::string>();
    check(event->fail(-32603, "execution failed"),
          "fixture records a task error");
    const auto failed = client.get_task<SeparateContract>(failed_id);
    check(!failed.result && failed.response.at("status") == "failed" &&
              failed.response.at("error").at("code") == -32603,
          "typed polling preserves a task protocol error");

    const auto tool_error_id =
        client.call_with_tasks("wait").at("taskId").get<std::string>();
    check(event->complete(mcp::ToolResult::error(
              "rejected input", {.code = "approval_denied"})),
          "fixture records a completed tool error");
    bool tool_error = false;
    try {
        (void)client.get_task<SeparateContract>(tool_error_id);
    } catch (const mcp::CallError &error) {
        const auto detail = error.tool_error_details();
        tool_error = error.kind() == mcp::CallError::Kind::tool &&
                     std::string_view(error.what()) == "rejected input" &&
                     detail && detail->code == "approval_denied";
    }
    check(tool_error,
          "typed polling reports a completed tool error distinctly");

#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
    const auto domain_call =
        client.call_with_tasks<SeparateContract>({.value = -1});
    const auto &domain_task = std::get<mcp::RemoteTask>(domain_call);
    check(typed_event && typed_event->complete(std::expected<int, ArithmeticError>{
                             std::unexpected(ArithmeticError::negative)}),
          "typed Task completes with an application error");
    bool domain_error = false;
    try {
        (void)client.get_task<SeparateContract>(domain_task.id);
    } catch (const mcp::CallError &error) {
        const auto details = error.tool_error_details();
        domain_error = error.kind() == mcp::CallError::Kind::tool &&
                       std::string_view(error.what()) == "Use a nonnegative value" &&
                       details && details->code == "negative_value" &&
                       details->path == "/value" &&
                       details->details.at("minimum") == 0;
    }
    check(domain_error, "typed Task preserves the public error traits");
#endif

    mcp::Session legacy_session;
    mcp::Client legacy({[&](const mcp::Json &msg, auto) {
                            reply = server.dispatch(legacy_session, msg);
                        },
                        [&] { return std::exchange(reply, std::nullopt); }});
    (void)legacy.initialize("legacy-tasks", "1");
    check(legacy.call_dynamic("optional_task").at("content").at(0).at("text") ==
              "immediate",
          "legacy client receives the synchronous task fallback");
    check(legacy.call<SeparateContract>({.value = 41}).value == 42,
          "legacy typed task fallback wraps the scalar result for the client");
}

template <class PipeHandle>
void test_stdio_multiplexing(mcp::ProtocolVersion version, PipeHandle input,
                             PipeHandle output, PipeHandle peer_input,
                             PipeHandle peer_output) {
    using namespace std::chrono_literals;
    auto peer = std::async(std::launch::async, [&] {
        auto stream =
            mcp::stdio_client_transport(peer_input, peer_output);
        mcp::Server server{"multiplexed-pipe", "1"};
        server.tool("echo", "", mcp::args("value"),
                        [](int value) { return value; });
        mcp::Session session;
        const mcp::ClientTransport::CallControl guard{
            std::chrono::steady_clock::now() + 6s, {}};
        const auto reply = [&](const mcp::Json &message) {
            stream.send_controlled(*server.dispatch(session, message),
                                   version, guard);
        };
        reply(stream.receive_controlled(guard).value());
        if (version == mcp::ProtocolVersion::v2025_11_25) {
            const auto initialized = stream.receive_controlled(guard).value();
            if (initialized.at("method") != "notifications/initialized") {
                throw std::runtime_error("Missing legacy initialized notification");
            }
            (void)server.dispatch(session, initialized);
        }
        const auto single = stream.receive_controlled(guard).value();
        stream.send_controlled(
            {{"jsonrpc", "2.0"}, {"id", "unrelated"}, {"result", 0}},
            version, guard);
        reply(single);
        const auto first = stream.receive_controlled(guard).value();
        const auto second = stream.receive_controlled(guard).value();
        reply(second);
        reply(first);
    });
    mcp::Client client(mcp::stdio_client_transport(
        input, output,
        mcp::stdio_args::MaxParallelClientRequests{1},
        mcp::stdio_args::MaxParallelClientRequests{2},
        mcp::stdio_args::MaxInFlightBytes{4096}));
    (void)client.connect(version, "multiplexer-test", "1");
    const auto unwrap = [version](const mcp::Json &result) {
        const auto &content = result.at("structuredContent");
        return version == mcp::ProtocolVersion::v2025_11_25
                   ? content.at("value").get<int>() : content.get<int>();
    };
    check(unwrap(client.call_async("echo", {{"value", 3}}, {.timeout = 4s})
                     .get()) == 3,
          "A response with a foreign string ID cannot consume a numeric request");
    auto first = client.call_async("echo", {{"value", 1}}, {.timeout = 4s});
    auto second = client.call_async("echo", {{"value", 2}}, {.timeout = 4s});
    check(unwrap(first.get()) == 1 && unwrap(second.get()) == 2,
          "Concurrent MCP calls match out-of-order replies on one pipe");
    peer.get();
    check(client.close(2s), "Closing multiplexed stdio stops the shared reader");
}

#ifndef _WIN32
void test_controlled_stdio_pipe() {
    using namespace std::chrono_literals;

    {
        std::istringstream input;
        std::ostringstream output;
        bool rejected = false;
        try {
            (void)mcp::stdio_client_transport(
                input, output, mcp::stdio_args::MaxParallelClientRequests{2});
        } catch (const std::invalid_argument &) {
            rejected = true;
        }
        check(rejected, "Blocking stdio streams reject client multiplexing");
    }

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

    {
        Pipe requests;
        Pipe replies;
        auto stream = mcp::stdio_client_transport(replies.ends[0], requests.ends[1]);
        constexpr std::string_view frame = "{}\n";
        check(::write(replies.ends[1], frame.data(), frame.size()) ==
                  static_cast<ssize_t>(frame.size()),
              "Write a frame to the nonblocking response pipe");
        std::atomic<std::size_t> remaining{1};
        try {
            (void)stream.receive_controlled(
                {.deadline = std::chrono::steady_clock::now() + 2s,
                 .response_budget = &remaining});
            check(false, "Nonblocking stdio ignored the response budget");
        } catch (const mcp::CallError &error) {
            check(error.kind() == mcp::CallError::Kind::response_too_large,
                  "Nonblocking stdio reports the response byte limit");
        }
    }

    for (const auto version : {mcp::ProtocolVersion::v2025_11_25,
                               mcp::ProtocolVersion::v2026_07_28}) {
        Pipe requests;
        Pipe replies;
        test_stdio_multiplexing(version, replies.ends[0], requests.ends[1],
                                requests.ends[0], replies.ends[1]);
    }

    {
        Pipe requests;
        Pipe replies;
        std::stop_source stop;
        auto peer = std::async(std::launch::async, [&] {
            auto stream =
                mcp::stdio_client_transport(requests.ends[0], replies.ends[1]);
            mcp::Server server{"cancel-multiplexed-pipe", "1"};
            server.tool("echo", "", mcp::args("value"),
                            [](int value) { return value; });
            mcp::Session session;
            const mcp::ClientTransport::CallControl guard{
                std::chrono::steady_clock::now() + 6s, {}};
            const auto reply = [&](const mcp::Json &message) {
                stream.send_controlled(*server.dispatch(session, message),
                                       mcp::ProtocolVersion::v2026_07_28, guard);
            };
            reply(stream.receive_controlled(guard).value());
            auto stale = stream.receive_controlled(guard).value();
            auto next = stream.receive_controlled(guard).value();
            if (stale.at("params").at("arguments").at("value") == 2) {
                std::swap(stale, next);
            }
            stop.request_stop();
            const auto notice = stream.receive_controlled(guard).value();
            if (notice.at("method") != "notifications/cancelled" ||
                notice.at("params").at("requestId") != stale.at("id")) {
                throw std::runtime_error("Wrong cancellation on multiplexed pipe");
            }
            reply(stale);
            const mcp::Json progress{
                {"jsonrpc", "2.0"}, {"method", "notifications/progress"},
                {"params", {{"progressToken", next.at("id")}, {"progress", 1}}}};
            stream.send_controlled(progress, mcp::ProtocolVersion::v2026_07_28,
                                   guard);
            reply(next);
        });
        mcp::Client client(mcp::stdio_client_transport(
            replies.ends[0], requests.ends[1],
            {.max_parallel_client_requests = 2}));
        (void)client.connect_auto("multiplexer-cancel-test", "1");
        auto abandoned = client.call_async(
            "echo", {{"value", 1}}, {.timeout = 4s, .stop_token = stop.get_token()});
        int progress_events = 0;
        auto next = client.call_async(
            "echo", {{"value", 2}},
            {.timeout = 4s, .on_progress = [&](const mcp::ProgressUpdate &) {
                 ++progress_events;
             }});
        bool was_cancelled = false;
        try {
            (void)abandoned.get();
        } catch (const mcp::CallError &error) {
            was_cancelled = error.kind() == mcp::CallError::Kind::cancelled;
        }
        check(was_cancelled,
              "Multiplexed stdio sends cancellation for the abandoned request");
        check(next.get().at("structuredContent") == 2 && progress_events == 1,
              "A late reply after cancellation does not block progress or the next result");
        peer.get();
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
#else
void test_controlled_stdio_pipe() {
    using namespace std::chrono_literals;
    using Pipe = std::unique_ptr<void, decltype(&CloseHandle)>;
    const auto prefix = L"\\\\.\\pipe\\libmcp-test-" +
                        std::to_wstring(GetCurrentProcessId());
    const auto make_pipe = [&](const std::wstring &name, DWORD direction) {
        Pipe pipe(CreateNamedPipeW(name.c_str(), direction | FILE_FLAG_OVERLAPPED,
                                  PIPE_TYPE_BYTE, 1, 256, 256, 0, nullptr),
                  CloseHandle);
        check(pipe.get() != INVALID_HANDLE_VALUE, "Create overlapped pipe");
        return pipe;
    };
    const auto open_peer = [](const std::wstring &name, DWORD access,
                              DWORD flags = FILE_ATTRIBUTE_NORMAL) {
        Pipe peer(CreateFileW(name.c_str(), access, 0, nullptr, OPEN_EXISTING,
                              flags, nullptr),
                  CloseHandle);
        check(peer.get() != INVALID_HANDLE_VALUE, "Open overlapped pipe peer");
        return peer;
    };
    const auto incoming = make_pipe(prefix + L"-incoming", PIPE_ACCESS_INBOUND);
    const auto outgoing = make_pipe(prefix + L"-outgoing", PIPE_ACCESS_OUTBOUND);
    const auto writer = open_peer(prefix + L"-incoming", GENERIC_WRITE);
    const auto reader = open_peer(prefix + L"-outgoing", GENERIC_READ);
    const auto rejects_synchronous = [](HANDLE input, HANDLE output) {
        try {
            (void)mcp::stdio_client_transport(input, output);
            return false;
        } catch (const std::invalid_argument &) {
            return true;
        }
    };
    check(rejects_synchronous(reader.get(), outgoing.get()) &&
              rejects_synchronous(incoming.get(), writer.get()),
          "Windows stdio rejects either synchronous pipe handle");
    auto transport = mcp::stdio_client_transport(incoming.get(), outgoing.get());
    try {
        (void)transport.receive_controlled(
            {.deadline = std::chrono::steady_clock::now() + 50ms});
        check(false, "Windows stdio pending read ignored its deadline");
    } catch (const mcp::CallError &error) {
        check(error.kind() == mcp::CallError::Kind::timeout,
              "Windows stdio reports a read timeout");
    }
    std::stop_source stop;
    std::jthread cancel([&] {
        std::this_thread::sleep_for(30ms);
        stop.request_stop();
    });
    try {
        (void)transport.receive_controlled(
            {.deadline = std::chrono::steady_clock::now() + 2s,
             .stop_token = stop.get_token()});
        check(false, "Windows stdio pending read ignored a stop request");
    } catch (const mcp::CallError &error) {
        check(error.kind() == mcp::CallError::Kind::cancelled,
              "Windows stdio reports read cancellation");
    }
    DWORD bytes{};
    constexpr char frame[] = "{}\n";
    check(WriteFile(writer.get(), frame, sizeof(frame) - 1, &bytes, nullptr),
          "Write a complete frame after cancelling the pending read");
    check(transport.receive_controlled(
              {.deadline = std::chrono::steady_clock::now() + 2s}) ==
              mcp::Json::object(),
          "Windows stdio receives a frame after cancelling the prior read");
    transport.send_controlled(mcp::Json::object(), {},
                              {.deadline = std::chrono::steady_clock::now() + 2s});
    char received[sizeof(frame)]{};
    check(ReadFile(reader.get(), received, sizeof(frame) - 1, &bytes, nullptr) &&
              std::string_view(received, bytes) == frame,
          "Windows stdio sends a newline-delimited frame");
    check(WriteFile(writer.get(), frame, sizeof(frame) - 1, &bytes, nullptr),
          "Write a frame to the overlapped response pipe");
    std::atomic<std::size_t> remaining{1};
    try {
        (void)transport.receive_controlled(
            {.deadline = std::chrono::steady_clock::now() + 2s,
             .response_budget = &remaining});
        check(false, "Overlapped stdio ignored the response budget");
    } catch (const mcp::CallError &error) {
        check(error.kind() == mcp::CallError::Kind::response_too_large,
              "Overlapped stdio reports the response byte limit");
    }
    try {
        transport.send_controlled(
            mcp::Json{{"data", std::string(256 * 1024, 'x')}}, {},
            {.deadline = std::chrono::steady_clock::now() + 50ms});
        check(false, "Windows stdio blocked write ignored its deadline");
    } catch (const mcp::CallError &error) {
        check(error.kind() == mcp::CallError::Kind::timeout,
              "Windows stdio reports a write timeout");
    }

    const auto mux_in = make_pipe(prefix + L"-mux-in", PIPE_ACCESS_INBOUND);
    const auto mux_out = make_pipe(prefix + L"-mux-out", PIPE_ACCESS_OUTBOUND);
    const auto mux_writer =
        open_peer(prefix + L"-mux-in", GENERIC_WRITE, FILE_FLAG_OVERLAPPED);
    const auto mux_reader =
        open_peer(prefix + L"-mux-out", GENERIC_READ, FILE_FLAG_OVERLAPPED);
    for (const auto version : {mcp::ProtocolVersion::v2025_11_25,
                               mcp::ProtocolVersion::v2026_07_28}) {
        test_stdio_multiplexing(version, mux_in.get(), mux_out.get(),
                                mux_reader.get(), mux_writer.get());
    }
}
#endif

void test_client_executor() {
    using namespace std::chrono_literals;
    mcp::Server server{"executor", "1"};
    server.add_tool<SeparateContract>(
        [](ExplicitCallbackInput input) { return input.value + 1; });
    mcp::Session session;
    std::optional<mcp::Json> reply;
    unsigned forks = 0;
    unsigned sends = 0;
    unsigned closes = 0;
    bool slow_factory = false;
    bool accept = true;
    std::function<void()> queued;
    mcp::Client client(
        {.send = [&](const mcp::Json &message,
                     auto) { reply = server.dispatch(session, message); },
         .receive = [&] { return std::exchange(reply, std::nullopt); },
         .close_exchange = [&](const auto &) { ++closes; },
         .max_async_requests = 1,
         .prepare_fork_exchange =
             [&] {
                 return [&, snapshot = session]() mutable {
                     ++forks;
                     if (slow_factory) {
                         std::this_thread::sleep_for(20ms);
                     }
                     auto child = std::make_shared<mcp::Session>(snapshot);
                     auto result = std::make_shared<std::optional<mcp::Json>>();
                     return mcp::ClientTransport{
                         .send = [](const mcp::Json &, auto) {},
                         .receive =
                             [result] {
                                 return std::exchange(*result, std::nullopt);
                             },
                         .send_controlled =
                             [&, child,
                              result](const mcp::Json &message, auto,
                                      const mcp::ClientTransport::CallControl
                                          &control) {
                                 ++sends;
                                 *result = server.dispatch(*child, message,
                                                           control.stop_token);
                             },
                     };
                 };
             }},
        [&](std::function<void()> work) {
            if (!accept) {
                return false;
            }
            queued = std::move(work);
            return true;
        });
    (void)client.initialize("test", "1");
    const auto expect_error = [](auto &future, mcp::CallError::Kind kind) {
        if (future.wait_for(0s) != std::future_status::ready) {
            return false;
        }
        try {
            (void)future.get();
        } catch (const mcp::CallError &error) {
            return error.kind() == kind;
        }
        return false;
    };

    std::stop_source stop;
    auto cancelled =
        client.call_async("separate", {{"value", 41}},
                          mcp::call_args::StopToken{stop.get_token()});
    bool limited = false;
    try {
        (void)client.call_async("separate");
    } catch (const mcp::CallError &error) {
        limited = error.kind() == mcp::CallError::Kind::binding;
    }
    stop.request_stop();
    check(limited && expect_error(cancelled, mcp::CallError::Kind::cancelled),
          "queued client calls count against capacity and can settle before "
          "execution");
    std::exchange(queued, {})();
    check(forks == 0, "cancelled host work does not open a client exchange");

    auto timed_out = client.call_async(
        "separate", {{"value", 41}},
        mcp::call_args::Deadline{std::chrono::steady_clock::now() + 200ms});
    const bool settled_in_queue =
        timed_out.wait_for(3s) == std::future_status::ready;
    std::exchange(queued, {})();
    check(settled_in_queue &&
              expect_error(timed_out, mcp::CallError::Kind::timeout) && forks == 0,
          "an expired queued call settles without running the executor");

    accept = false;
    auto rejected = client.call_async("separate", {{"value", 41}});
    check(expect_error(rejected, mcp::CallError::Kind::binding) && forks == 0,
          "host rejection settles the future without connection I/O");
    accept = true;
    auto typed = client.call_async<SeparateContract>({.value = 41});
    std::exchange(queued, {})();
    check(typed.get().value == 42 && forks == 1,
          "host executor returns a typed result");

    unsigned completions = 0;
    int value = 0;
    client.call_async_then<SeparateContract>(
        {.value = 41},
        [owned = std::make_unique<int>(1), &value, &completions](auto outcome) {
            ++completions;
            value = std::get<0>(outcome).value + *owned;
        },
        mcp::call_args::Timeout{1s});
    check(completions == 0, "completion waits for the host scheduler");
    std::exchange(queued, {})();
    check(completions == 1 && value == 43 && forks == 2,
          "host executor delivers a typed result to a move-only callback");

    std::optional<mcp::CallError::Kind> callback_error;
    const auto capture_error = [&](mcp::CallOutcome<mcp::Json> outcome) {
        ++completions;
        if (const auto *error = std::get_if<1>(&outcome)) {
            try {
                std::rethrow_exception(*error);
            } catch (const mcp::CallError &failure) {
                callback_error = failure.kind();
            }
        }
    };
    accept = false;
    client.call_async_then("separate", {{"value", 41}}, capture_error);
    check(completions == 2 && callback_error == mcp::CallError::Kind::binding,
          "executor rejection reaches the callback inline");
    accept = true;
    std::stop_source callback_stop;
    client.call_async_then("separate", {{"value", 41}}, capture_error,
                           mcp::call_args::StopToken{callback_stop.get_token()});
    callback_stop.request_stop();
    std::exchange(queued, {})();
    check(completions == 3 &&
              callback_error == mcp::CallError::Kind::cancelled && forks == 2,
          "queued cancellation delivers one callback and never opens a "
          "connection");

    std::optional<mcp::CallError::Kind> void_callback_error;
    client.call_async_then<EmptyResultContract>(
        [&](mcp::CallOutcome<mcp::TypedCallResult<void>> outcome) {
            try {
                std::rethrow_exception(std::get<1>(outcome));
            } catch (const mcp::CallError &error) {
                void_callback_error = error.kind();
            }
        },
        mcp::call_args::Deadline{std::chrono::steady_clock::now() - 1s});
    check(!queued && void_callback_error == mcp::CallError::Kind::timeout &&
              forks == 2,
          "a no-argument typed callback respects its deadline modifier");

    slow_factory = true;
    const auto previous_sends = sends;
    auto factory_timeout = client.call_async(
        "separate", {{"value", 41}}, mcp::call_args::Timeout{1ms});
    std::exchange(queued, {})();
    check(expect_error(factory_timeout, mcp::CallError::Kind::timeout) &&
              sends == previous_sends && forks == 3,
          "a deferred connection factory consumes the call timeout");

    bool cancelled_during_close = false;
    client.call_async_then("separate", {{"value", 41}},
        [&](mcp::CallOutcome<mcp::Json> outcome) {
            std::this_thread::sleep_for(20ms);
            try {
                std::rethrow_exception(std::get<1>(outcome));
            } catch (const mcp::CallError &error) {
                cancelled_during_close = error.kind() == mcp::CallError::Kind::cancelled;
            }
        });
    check(!client.close(1ms) && cancelled_during_close && closes == 0,
          "close does not start transport shutdown after a slow cancellation callback");
    check(client.close(1s) && closes == 1,
          "close retry completes transport shutdown after callbacks settle");
    std::exchange(queued, {})();
    check(forks == 3,
          "host work invoked after close does not open another exchange");
}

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
    auto call = client.call_async("wait", mcp::Json::object(),
                                  mcp::call_args::Timeout{5s});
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
    static_assert(!mcp::StdioModifier<mcp::call_args::Timeout>);
    try {
        (void)mcp::stdio_client_transport(input, output,
                                          mcp::stdio_args::MaxMessageBytes{0});
        check(false, "stdio client accepted an invalid limit from a modifier");
    } catch (const std::invalid_argument &) {
    }
    try {
        (void)mcp::run_stdio(server, input, output,
                             mcp::stdio_args::MaxJsonDepth{0});
        check(false, "stdio server accepted an invalid limit from a modifier");
    } catch (const std::invalid_argument &) {
    }
    check(mcp::run_stdio(server, input, output,
                         mcp::stdio_args::MaxConcurrentRequests{0},
                         mcp::stdio_args::MaxConcurrentRequests{1}) == 0,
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

void test_stdio_write_failure() {
    using namespace std::chrono_literals;
    std::binary_semaphore written(0);
    class OutputBuffer : public std::stringbuf {
      public:
        explicit OutputBuffer(std::binary_semaphore &written)
            : written_(written) {}
        int sync() override {
            written_.release();
            return -1;
        }

      private:
        std::binary_semaphore &written_;
    } sink(written);
    class InputBuffer : public std::stringbuf {
      public:
        InputBuffer(std::string frame, std::binary_semaphore &written)
            : std::stringbuf(std::move(frame), std::ios::in),
              written_(written) {}
        int_type underflow() override {
            if (!written_.try_acquire_for(3s)) {
                throw std::runtime_error("worker did not flush its reply");
            }
            return traits_type::eof();
        }

      private:
        std::binary_semaphore &written_;
    } source(
        R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"probe","_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}}}})"
        "\n",
        written);
    mcp::Server server{"write-failure", "1"};
    server.add_tool("probe", "", mcp::arguments(), [] { return 1; });
    std::istream input(&source);
    std::ostream output(&sink);
    check(mcp::run_stdio(server, input, output,
                         {.max_concurrent_requests = 1}) == 3,
          "stdio propagates a worker write failure at EOF");
}

void test_stdio_write_failure_stops_workers() {
    using namespace std::chrono_literals;
    std::binary_semaphore entered{0};
    std::binary_semaphore reading{0};
    std::binary_semaphore stopped{0};
    bool stopped_while_reading = false;
    class BrokenOutput : public std::stringbuf {
      public:
        int sync() override { return -1; }
    } sink;
    class BlockingInput : public std::stringbuf {
      public:
        BlockingInput(std::string frames, std::binary_semaphore &reading,
                      std::binary_semaphore &stopped, bool &observed)
            : std::stringbuf(std::move(frames), std::ios::in),
              reading_(reading), stopped_(stopped), observed_(observed) {}

        int_type underflow() override {
            reading_.release();
            observed_ = stopped_.try_acquire_for(2s);
            return traits_type::eof();
        }

      private:
        std::binary_semaphore &reading_;
        std::binary_semaphore &stopped_;
        bool &observed_;
    } source(
        R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"wait","_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}}}})" "\n"
        R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"break","_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}}}})" "\n",
        reading, stopped, stopped_while_reading);
    mcp::Server server{"write-failure-stop", "1"};
    server.add_tool("wait", "", mcp::arguments(),
                    [&](const mcp::RequestContext &context) {
                        std::mutex mutex;
                        std::condition_variable_any changed;
                        std::unique_lock lock(mutex);
                        const std::stop_callback signal(
                            context.stop_token, [&] { stopped.release(); });
                        entered.release();
                        changed.wait(lock, context.stop_token, [] { return false; });
                        return 1;
                    });
    server.tool("break", mcp::args(), [&] {
        if (!entered.try_acquire_for(3s) || !reading.try_acquire_for(3s)) {
            throw std::runtime_error("Worker or input did not start");
        }
        return 2;
    });
    std::istream input(&source);
    std::ostream output(&sink);
    check(mcp::run_stdio(server, input, output,
                         {.max_concurrent_requests = 2}) == 3 &&
              stopped_while_reading,
          "A worker receives stop after output fails while input is still blocked");
}

void test_stdio_legacy_server_input() {
    using namespace std::chrono_literals;
    mcp::Server server{"legacy-stdio", "1"};
    server.add_tool("confirm", "", mcp::arguments(),
                    [](const mcp::RequestContext &context) {
                        if (!context.input_responses) {
                            return mcp::ToolResult::input_required(
                                {{"confirmation", "Continue?",
                                  {{"type", "object"},
                                   {"properties", {{"ok", {{"type", "boolean"}}}}}}}});
                        }
                        return mcp::ToolResult::text(
                            context.input_responses->at("confirmation")
                                .at("content").at("ok") == true ? "Approved" : "Declined");
                    });
    std::counting_semaphore<4> frames(0);
    class Output final : public std::stringbuf {
      public:
        explicit Output(std::counting_semaphore<4> &ready) : ready_(ready) {}
        int sync() override {
            ready_.release();
            return 0;
        }
      private:
        std::counting_semaphore<4> &ready_;
    } output_buffer(frames);
    class Input final : public std::stringbuf {
      public:
        explicit Input(std::counting_semaphore<4> &ready)
            : std::stringbuf(
                  R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{"elicitation":{"form":{}}},"clientInfo":{"name":"client","version":"1"}}})" "\n"
                  R"({"jsonrpc":"2.0","method":"notifications/initialized"})" "\n"
                  R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"confirm"}})" "\n",
                  std::ios::in),
              ready_(ready) {}
        int_type underflow() override {
            if (!ready_.try_acquire_for(3s)) {
                return traits_type::eof();
            }
            if (answered_ || !ready_.try_acquire_for(3s)) {
                return traits_type::eof();
            }
            answered_ = true;
            str(R"({"jsonrpc":"2.0","id":"mcp-stdio-input-1","result":{"action":"accept","content":{"ok":true}}})" "\n");
            return std::stringbuf::underflow();
        }
      private:
        std::counting_semaphore<4> &ready_;
        bool answered_ = false;
    } input_buffer(frames);
    std::istream input(&input_buffer);
    std::ostream output(&output_buffer);
    check(mcp::run_stdio(server, input, output,
                         mcp::stdio_args::MaxConcurrentRequests{1},
                         mcp::stdio_args::LegacyInputTimeout{2s}) == 0,
          "Legacy stdio server shuts down after its reverse request");
    std::istringstream replies(output_buffer.str());
    std::string line;
    (void)std::getline(replies, line);
    check(static_cast<bool>(std::getline(replies, line)) &&
              mcp::Json::parse(line).at("method") == "elicitation/create",
          "Legacy stdio emits a reverse request while the tool is pending");
    check(static_cast<bool>(std::getline(replies, line)) &&
              mcp::Json::parse(line).at("result").at("content").at(0).at("text") == "Approved",
          "Legacy stdio correlates the response and resumes the original tool");
}

void test_custom_task_storage() {
    using namespace std::chrono_literals;
    class Execution final : public mcp::TaskExecution {
      public:
        std::stop_token stop_token() const override { return stop.get_token(); }
        mcp::Json snapshot() const override { return wire; }
        bool complete(mcp::Json result) override {
            if (stop.stop_requested() || wire.at("status") != "working") {
                return false;
            }
            wire["status"] = "completed";
            wire["result"] = std::move(result);
            return true;
        }
        bool fail(int code, std::string message) override {
            wire["status"] = "failed";
            wire["error"] = {{"code", code}, {"message", std::move(message)}};
            return true;
        }
        bool request_input(std::string key, mcp::Json request) override {
            wire["status"] = "input_required";
            wire["inputRequests"] = {{std::move(key), std::move(request)}};
            return true;
        }
        std::optional<mcp::Json> take_response(std::string_view key) override {
            const auto it = responses.find(key);
            if (it == responses.end()) {
                return std::nullopt;
            }
            auto response = std::move(*it);
            responses.erase(it);
            return response;
        }
        mcp::Json wire;
        mcp::Json responses = mcp::Json::object();
        std::stop_source stop;
    };
    class Storage final : public mcp::TaskStorage {
      public:
        mcp::TaskHandle create(const mcp::AuthContext *auth,
                               std::vector<std::string> required_scopes,
                               std::optional<std::chrono::milliseconds> ttl) override {
            owner = auth->subject;
            issuer = auth->issuer;
            scopes = std::move(required_scopes);
            observed_ttl = ttl;
            execution = std::make_shared<Execution>();
            execution->wire = {
                {"taskId", "external-" + std::to_string(++count)},
                {"status", "working"}, {"ttlMs", ttl.value_or(1s).count()},
                {"createdAt", "2026-12-01T00:00:00Z"},
                {"lastUpdatedAt", "2026-12-01T00:00:00Z"}};
            return mcp::TaskHandle(execution);
        }
        std::optional<mcp::Json> get(const std::string &id,
                                     const mcp::AuthContext *auth) const override {
            if (fail_reads) {
                throw std::runtime_error("private storage details");
            }
            return permits(id, auth) ? std::optional{execution->snapshot()}
                                     : std::nullopt;
        }
        bool cancel(const std::string &id, const mcp::AuthContext *auth) override {
            if (!permits(id, auth)) {
                return false;
            }
            execution->wire["status"] = "cancelled";
            execution->stop.request_stop();
            return true;
        }
        bool update(const std::string &id, const mcp::Json &responses,
                    const mcp::AuthContext *auth) override {
            if (!permits(id, auth)) {
                return false;
            }
            execution->responses = responses;
            execution->wire.erase("inputRequests");
            execution->wire["status"] = "working";
            return true;
        }

        std::shared_ptr<Execution> execution;
        std::optional<std::chrono::milliseconds> observed_ttl;
        std::string owner;
        std::string issuer;
        std::vector<std::string> scopes;
        unsigned count = 0;
        bool fail_reads = false;

      private:
        bool permits(const std::string &id, const mcp::AuthContext *auth) const {
            return execution && execution->wire.at("taskId") == id &&
                   auth && auth->subject == owner && auth->issuer == issuer &&
                   mcp::detail::permits_scopes(auth, scopes);
        }
    };
    auto storage = std::make_shared<Storage>();
    mcp::Server server{"custom-tasks", "1"};
    server.enable_task_storage(storage);
    std::optional<mcp::TaskHandle> handle;
    server.add_task_tool("defer", "", mcp::arguments().schema(),
                         [&](mcp::TaskHandle task, const mcp::RequestContext &,
                             const mcp::Json &) { handle = std::move(task); },
                         {"tasks:write"}, {}, 22s);
    const mcp::AuthContext alice{
        .subject = "alice", .issuer = "host", .scopes = {"tasks:write"}};
    auto bob = alice;
    bob.subject = "bob";
    mcp::Session session;
    const auto invoke = [&](std::string method, mcp::Json params,
                            const mcp::AuthContext &auth) {
        params["_meta"] = {
            {"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
            {"io.modelcontextprotocol/clientCapabilities",
             {{"extensions", {{"io.modelcontextprotocol/tasks", mcp::Json::object()}}}}}};
        return *server.dispatch(session, request(std::move(method), std::move(params)),
                                {}, &auth);
    };
    const auto created = invoke("tools/call", {{"name", "defer"}}, alice).at("result");
    const auto id = created.at("taskId").get<std::string>();
    check(created.at("resultType") == "task" && handle &&
              storage->observed_ttl == 22s && storage->owner == "alice" &&
              storage->scopes == std::vector<std::string>{"tasks:write"},
          "The server forwards task ownership, scopes and TTL to custom storage");
    check(handle->request_input(mcp::FormElicitation{
              "confirm", "Continue?",
              {{"type", "object"}, {"properties", mcp::Json::object()}}}) &&
              invoke("tasks/get", {{"taskId", id}}, alice).at("result")
                  .at("status") == "input_required",
          "A custom handle exposes intermediate state through tasks/get");
    const mcp::Json update{
        {"taskId", id},
        {"inputResponses", {{"confirm", {{"action", "accept"},
                                         {"content", mcp::Json::object()}}}}}};
    check(invoke("tasks/update", update, bob).contains("error") &&
              !handle->take_response("confirm") &&
              invoke("tasks/update", update, alice).contains("result") &&
              handle->take_response("confirm")->at("action") == "accept",
          "Input responses reach the custom handle only for its owner");
    check(handle->complete(mcp::ToolResult::text("stored")) &&
              invoke("tasks/get", {{"taskId", id}}, alice).at("result").at("result")
                  .at("resultType") == "complete",
          "The custom execution provider receives a complete MCP tool result");
    storage->fail_reads = true;
    const auto failure = invoke("tasks/get", {{"taskId", id}}, alice).at("error");
    check(failure.at("code") == -32603 && failure.at("message") == "Task provider failed",
          "Custom task backend failures return a sanitized protocol error");
    storage->fail_reads = false;
    const auto next = invoke("tools/call", {{"name", "defer"}}, alice).at("result");
    check(invoke("tasks/cancel", {{"taskId", next.at("taskId")}}, alice)
                  .contains("result") &&
              handle->stop_token().stop_requested() &&
              !handle->complete(mcp::ToolResult::text("too late")),
          "Custom task cancellation reaches application workers");
}

void test_stdio_host_identity() {
    mcp::Server server{"stdio-identity", "1"};
    auto store = std::make_shared<mcp::TaskStore>();
    server.enable_tasks(store);
    const mcp::AuthContext alice{
        .subject = "alice", .issuer = "test-host", .scopes = {"project:read"}};
    unsigned calls = 0;
    auto protected_tool = mcp::ToolDefinition::contextual(
        "identity", mcp::arguments().schema(),
        [&](const mcp::RequestContext &context, const mcp::Json &) {
            ++calls;
            return mcp::ToolResult::text(context.auth ? context.auth->subject : "");
        });
    protected_tool.require_scope("project:read");
    server.add_tool(std::move(protected_tool));
    const auto wire = [](std::string method, mcp::Json params) {
        params["_meta"] = {
            {"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
            {"io.modelcontextprotocol/clientCapabilities",
             {{"extensions", {{"io.modelcontextprotocol/tasks", mcp::Json::object()}}}}},
            {"example.com/identity", "mallory"}};
        return request(std::move(method), std::move(params));
    };
    const auto exchange = [&](const mcp::Json &message, mcp::StdioOptions options) {
        std::istringstream input(message.dump() + '\n');
        std::ostringstream output;
        check(mcp::run_stdio(server, input, output, std::move(options)) == 0,
              "stdio processes the request");
        return mcp::parse_message(output.str());
    };
    const auto call = wire("tools/call", {{"name", "identity"}});
    check(exchange(call, {}).contains("error"),
          "Client metadata does not authorize a protected stdio operation");
    for (const bool scheduled : {false, true}) {
        auto options = mcp::detail::compose_configuration<mcp::StdioOptions>(
            mcp::stdio_args::Identity{alice});
        if (scheduled) {
            options.max_concurrent_requests = 1;
            options.executor = [](std::function<void()> work) {
                work();
                return true;
            };
        }
        check(exchange(call, options).at("result").at("content").at(0).at("text") ==
                  "alice",
              "The host identity reaches both direct and scheduled dispatch");
        options.identity->expires_at = std::chrono::system_clock::now();
        check(exchange(call, options).at("error").at("code") == -32000,
              "An expired stdio identity is rejected before dispatch");
    }
    unsigned decisions = 0;
    auto options = mcp::detail::compose_configuration<mcp::StdioOptions>(
        mcp::stdio_args::Identity{alice},
        mcp::stdio_args::Authorize{
            [&](const mcp::AuthContext *identity, const mcp::Json &message) {
                ++decisions;
                return identity && identity->subject == "alice" &&
                       message.at("method") == "tools/call" &&
                       message.at("params").at("name") == "identity" &&
                       message.at("params").value("arguments", mcp::Json::object())
                           .value("project", "") == "current";
            }});
    options.max_concurrent_requests = 1;
    options.executor = [](std::function<void()> work) {
        work();
        return true;
    };
    std::size_t calls_before_policy = calls;
    check(exchange(call, options).at("error").at("code") == -32001 &&
              calls == calls_before_policy && decisions == 1,
          "A host policy can refuse a request with valid scopes before dispatch");
    auto permitted = call;
    permitted.at("params")["arguments"] = {{"project", "current"}};
    check(exchange(permitted, options).contains("result") &&
              calls == calls_before_policy + 1 && decisions == 2,
          "A host policy receives trusted identity, method and arguments");
    ++calls_before_policy;
    options.authorize = [](const mcp::AuthContext *, const mcp::Json &) -> bool {
        throw std::runtime_error("never disclose auth provider details");
    };
    const auto rejected = exchange(call, options).at("error");
    check(rejected.at("code") == -32603 &&
              rejected.at("message") == "Stdio authorization provider failed" &&
              calls == calls_before_policy,
          "A failed host policy denies dispatch and suppresses provider details");
    const auto task = store->create(&alice, {"project:read"});
    const auto get = wire("tasks/get", {{"taskId", store->snapshot(task).at("taskId")}});
    auto bob = alice;
    bob.subject = "bob";
    check(exchange(get, {.identity = alice}).contains("result") &&
              exchange(get, {.identity = bob}).contains("error"),
          "StdIO task access is isolated by host identity across streams");
}

void test_stdio_cancel(bool host_executor = false) {
    using namespace std::chrono_literals;
    mcp::Server server{"cancel", "1"};
    std::atomic<bool> stopped = false;
    std::atomic<bool> progress_before_stop = false;
    std::atomic<bool> progress_after_stop = false;
    std::atomic<int> invoked = 0;
    std::binary_semaphore started(0);
    server.add_tool("wait", "", mcp::arguments(),
                    [&](const mcp::RequestContext &context) {
                        ++invoked;
                        std::binary_semaphore interrupted(0);
                        const std::stop_callback wake(context.stop_token,
                                                      [&] { interrupted.release(); });
                        progress_before_stop = context.report_progress(0);
                        started.release();
                        (void)interrupted.try_acquire_for(5s);
                        stopped.store(context.stop_token.stop_requested());
                        progress_after_stop = context.report_progress(1);
                        return 1;
                    });
    mcp::Json meta{
        {"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
        {"progressToken", "wait"},
        {"io.modelcontextprotocol/clientCapabilities", mcp::Json::object()}};
    auto call = request("tools/call", {{"name", "wait"}, {"_meta", meta}});
    std::stop_source cancelled_before_dispatch;
    cancelled_before_dispatch.request_stop();
    mcp::Session session;
    const auto cancelled =
        server.dispatch(session, call, cancelled_before_dispatch.get_token());
    check(cancelled && cancelled->at("result").at("isError") == true &&
              invoked == 0,
          "a callback is skipped if its request is already cancelled");
    auto busy = call;
    busy["id"] = 2;
    mcp::Json cancel{{"jsonrpc", "2.0"},
                     {"method", "notifications/cancelled"},
                     {"params", {{"requestId", 1}}}};
    class InputBuffer : public std::stringbuf {
      public:
        InputBuffer(std::string first, std::string rest,
                    std::binary_semaphore &started)
            : std::stringbuf(std::move(first), std::ios::in),
              rest_(std::move(rest)), started_(started) {}

      protected:
        int_type underflow() override {
            if (rest_.empty() || !started_.try_acquire_for(3s)) {
                return traits_type::eof();
            }
            str(std::exchange(rest_, {}));
            return std::stringbuf::underflow();
        }

      private:
        std::string rest_;
        std::binary_semaphore &started_;
    } buffer(call.dump() + "\n", busy.dump() + "\n" + cancel.dump() + "\n",
             started);
    std::istream input(&buffer);
    std::ostringstream output;
    std::jthread worker;
    mcp::StdioOptions options{.max_concurrent_requests = 1};
    if (host_executor) {
        options.executor = [&](std::function<void()> work) {
            worker = std::jthread(std::move(work));
            return true;
        };
    }
    check(mcp::run_stdio(server, input, output, std::move(options)) == 0,
          "asynchronous stdio");
    std::istringstream frames(output.str());
    std::string line;
    check(static_cast<bool>(std::getline(frames, line)) &&
              mcp::parse_message(line).at("method") == "notifications/progress",
          "async stdio writes progress before cancellation");
    check(static_cast<bool>(std::getline(frames, line)),
          "the busy request receives its error");
    const auto response = mcp::parse_message(line);
    check(progress_before_stop && !progress_after_stop &&
              !std::getline(frames, line),
          "cancellation suppresses subsequent notification frames");
    check(response.at("id") == 2 && response.contains("error") && stopped &&
              invoked == 1,
          "capacity enforced, cancellation observed and cancelled reply "
          "suppressed");
}

void test_stdio_executor_admission() {
    unsigned invoked = 0;
    mcp::Server server{"host-executor", "1"};
    server.tool("run", mcp::args(), [&] { return ++invoked; });
    const auto call =
        request("tools/call",
                {{"name", "run"},
                 {"_meta",
                  {{"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
                   {"io.modelcontextprotocol/clientCapabilities",
                    mcp::Json::object()}}}});
    const auto frame = call.dump() + "\n";
    std::function<void()> queued;
    mcp::StdioOptions options{.max_concurrent_requests = 1,
                              .executor = [&](std::function<void()> work) {
                                  queued = std::move(work);
                                  return true;
                              }};
    {
        std::istringstream input(frame);
        std::ostringstream output;
        check(mcp::run_stdio(server, input, output, options) == 0 && queued &&
                  invoked == 0 && output.str().empty(),
              "shutdown discards queued host work");
    }
    std::exchange(queued, {})();
    check(invoked == 0,
          "late host work is safe after the streams are destroyed");

    class CancelledInput : public std::stringbuf {
      public:
        CancelledInput(std::string content, std::function<void()> &queued)
            : std::stringbuf(std::move(content), std::ios::in),
              queued_(queued) {}
        int_type underflow() override {
            if (queued_) {
                std::exchange(queued_, {})();
                submitted = true;
            }
            return traits_type::eof();
        }
        bool submitted = false;

      private:
        std::function<void()> &queued_;
    } buffer(
        frame +
            R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":1}})"
            "\n",
        queued);
    std::istream input(&buffer);
    std::ostringstream output;
    check(mcp::run_stdio(server, input, output, options) == 0 &&
              buffer.submitted && invoked == 0 && output.str().empty(),
          "cancelled host work is discarded before dispatch even before EOF");

    options.max_in_flight_bytes = frame.size() - 1;
    std::istringstream retry(frame + frame);
    std::ostringstream replies;
    unsigned submissions = 0;
    options.executor = [&](std::function<void()> work) {
        if (++submissions == 1) {
            return false;
        }
        work();
        work();
        return true;
    };
    check(mcp::run_stdio(server, retry, replies, options) == 0 &&
              submissions == 2 && invoked == 1,
          "executor rejection releases the request ID and completion occurs "
          "once");
    std::istringstream responses(replies.str());
    std::string line;
    check(static_cast<bool>(std::getline(responses, line)) &&
              mcp::Json::parse(line).contains("error") &&
              static_cast<bool>(std::getline(responses, line)) &&
              mcp::Json::parse(line).contains("result") &&
              !std::getline(responses, line),
          "executor rejection and completion each produce one reply");

    std::istringstream after_cancel(
        frame +
        R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":1}})"
        "\n" + frame);
    std::ostringstream after_cancel_output;
    unsigned accepted = 0;
    options.executor = [&](std::function<void()> work) {
        if (++accepted == 1) {
            queued = std::move(work);
        } else {
            std::exchange(queued, {})();
            work();
        }
        return true;
    };
    check(mcp::run_stdio(server, after_cancel, after_cancel_output, options) == 0 &&
              accepted == 2 && invoked == 2 &&
              mcp::parse_message(after_cancel_output.str()).contains("result"),
          "cancelling queued work releases its ID, slot and bytes before the host runs it");

    auto second_call = call;
    second_call["id"] = 2;
    CancelledInput saturated(frame + second_call.dump() + "\n", queued);
    std::istream saturated_input(&saturated);
    std::ostringstream saturated_output;
    options.max_concurrent_requests = 2;
    options.executor = [&](std::function<void()> work) {
        queued = std::move(work);
        return true;
    };
    check(mcp::run_stdio(server, saturated_input, saturated_output, options) == 0 &&
              saturated.submitted && invoked == 3,
          "stdio admits only the request that fits the concurrent byte budget");
    std::istringstream bounded(saturated_output.str());
    std::getline(bounded, line);
    const auto excess = mcp::parse_message(line);
    check(excess.at("id") == 2 &&
              excess.at("error").at("message") == "Concurrent request byte limit reached",
          "stdio rejects excess input independently of the request count");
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

void test_modern_discovery_retry() {
    for (const bool accepted : {false, true}) {
        mcp::Server server{"modern", "1"};
        mcp::Session session;
        std::optional<mcp::Json> reply;
        std::vector<mcp::Json> sent;
        mcp::Client client({
            [&](const mcp::Json &message, auto) {
                sent.push_back(message);
                if (sent.size() == 1) {
                    reply = mcp::rpc_error(message.at("id"), -32022, "Retry discovery");
                    (*reply)["error"]["data"] = {
                        {"requested", "2026-07-28"}, {"supported", {"2026-07-28"}}};
                } else if (accepted) {
                    reply = server.dispatch(session, message);
                } else {
                    reply = mcp::rpc_error(message.at("id"), -32601, "Discovery rejected");
                }
            },
            [&] { return std::exchange(reply, std::nullopt); }});
        bool connected = false;
        try {
            (void)client.connect_auto("test", "1");
            connected = true;
        } catch (const mcp::CallError &error) {
            check(error.code() == -32601, "Discovery retry preserves the peer error");
        }
        check(connected == accepted && sent.size() == 2 &&
                  sent.at(1).at("method") == "server/discover" &&
                  sent.at(0).at("id") != sent.at(1).at("id") &&
                  sent.at(0).at("params") == sent.at(1).at("params"),
              "Modern discovery retries once without switching to initialize");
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
        test_typed_task_input_stage();
        test_tasks();
        test_custom_task_storage();
        test_stdio_host_identity();
        test_stdio_cancel();
        test_stdio_legacy_server_input();
        test_stdio_cancel(true);
        test_stdio_executor_admission();
        test_stdio_write_failure();
        test_stdio_write_failure_stops_workers();
        test_stdio_server_response_budget();
        test_stdio_worker_reuse();
        test_client_executor();
        test_client_close_deadline();
        test_controlled_stdio_pipe();
        test_probe_fallback();
        test_modern_discovery_retry();
        test_protocol_revisions();
        test_request_context();
        test_dynamic_parameters();
        test_client_errors();
        test_client_response_ids();
        test_remote_rpc_error();
        test_initialize_result();
        test_catalog_pagination();
        test_legacy_logging();
        test_legacy_input_callbacks();
        test_client_extension_advertisement();
        test_required_client_capability();
        test_implicit_catalog_options();
        test_catalog_byte_budget();
        test_resource_templates();
        test_completion();
        test_prompt_registration();
        test_prompt_dispatch();
        test_tool_discovery_pagination();
        test_binding();
        test_registry_publication();
        test_tool_execution_policy();
        test_typed_result_content();
        test_app_resource();
        test_binary_multimodal_result();
        test_shared_structured_result();
        test_stdio_invalid_response();
        test_stdio_progress();
        test_client_progress_filter();
        test_call_metadata_and_notifications();
        test_trace_context();
        test_request_observer();
        test_legacy_session_identity();
        test_expired_dispatch_identity();
        test_cache_hints();
        test_stdio_client_send_budget();
        test_stdio_response_budget();
        test_subscription_backpressure();
        test_subscription_shared_capacity();
        test_subscription_peer_validation();
        test_tool_elicitation();
        test_modern_roots();
        test_modern_sampling();
        test_prompt_and_resource_elicitation();
        test_url_elicitation();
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
                             {.max_message_bytes = 100, .max_response_bytes = 512}) == 0,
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
