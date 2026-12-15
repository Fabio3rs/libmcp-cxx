#include "protocol_test_fixtures.hpp"

#include <mcp/client.hpp>
#include <chrono>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace mcp_test {

void test_input_continuation_limits() {
    mcp::Server server{"continuation-limits", "1"};
    server.set_input_continuation_limits([](mcp::InputContinuationLimits &limits) {
        limits.max_continuation_bytes = 2048;
        limits.max_stored_bytes = 1024;
        limits.max_inputs_per_round = 2;
        limits.max_rounds = 1;
    });
    const mcp::Json schema{{"type", "object"}, {"properties", mcp::Json::object()}};
    server.add_tool("limited", "", mcp::arguments(),
                    [&](const mcp::RequestContext &) {
                        return mcp::ToolResult::input_required(
                            {{"first", "First", schema}, {"second", "Second", schema}},
                            std::string(600, 'x'));
                    });
    server.add_tool("excess_inputs", "", mcp::arguments(), [&] {
        return mcp::ToolResult::input_required(
            {{"one", "One", schema}, {"two", "Two", schema}, {"three", "Three", schema}},
            nullptr);
    });
    mcp::Session session;
    auto message = request("tools/call",
        {{"name", "limited"},
         {"_meta", {{"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
                    {"io.modelcontextprotocol/clientCapabilities",
                     {{"elicitation", mcp::Json::object()}}}}}});
    const auto dispatch = [&](const mcp::Json &value) {
        return *server.dispatch(session, value);
    };
    auto excess_inputs = message;
    excess_inputs["params"]["name"] = "excess_inputs";
    check(dispatch(excess_inputs).at("error").at("code") == -32603,
          "The input count limit rejects an oversized round");
    const auto opening = dispatch(message).at("result");
    check(opening.at("resultType") == "input_required",
          "One continuation fits the shared budget");
    check(dispatch(message).at("error").at("code") == -32603,
          "A second continuation exceeds the shared budget");
    auto reply = message;
    reply["params"]["requestState"] = opening.at("requestState");
    reply["params"]["inputResponses"]["first"] = {
        {"action", "accept"}, {"content", {{"large", std::string(600, 'y')}}}};
    check(dispatch(reply).at("error").at("code") == -32602,
          "Partial answers cannot overrun the shared budget");
    reply["params"]["inputResponses"] = mcp::Json::object();
    check(dispatch(reply).at("result").at("inputRequests").size() == 2,
          "Rejected partial answers leave the pending inputs unchanged");
    const mcp::Json answer{{"action", "accept"}, {"content", mcp::Json::object()}};
    reply["params"]["inputResponses"] = {{"first", answer}, {"second", answer}};
    check(dispatch(reply).at("error").at("code") == -32603,
          "The handler cannot open another round after the configured limit");
    check(dispatch(reply).at("error").at("code") == -32602,
          "The round limit does not restore a consumed continuation");
    check(dispatch(message).at("result").at("resultType") == "input_required",
          "Completing a round releases its retained bytes");

    mcp::Server expiring{"expiring-continuation", "1"};
    expiring.set_input_continuation_limits({
        .capacity = 1, .ttl = std::chrono::milliseconds(1)});
    expiring.add_tool("limited", "", mcp::arguments(), [&] {
        return mcp::ToolResult::input_required({{"first", "First", schema}}, nullptr);
    });
    mcp::Session expiring_session;
    const auto expiring_open = expiring.dispatch(expiring_session, message)->at("result");
    std::this_thread::sleep_until(
        std::chrono::steady_clock::now() + std::chrono::milliseconds(2));
    const auto replacement = expiring.dispatch(expiring_session, message)->at("result");
    check(replacement.at("requestState") != expiring_open.at("requestState"),
          "Admission reclaims an expired continuation slot");
    reply["params"]["requestState"] = expiring_open.at("requestState");
    check(expiring.dispatch(expiring_session, reply)->at("error").at("code") == -32602,
          "A reclaimed request state cannot be resumed");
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
                .forms = {{"approval_details",
                           "Review details",
                           {{"type", "object"},
                            {"properties", mcp::Json::object()}}}},
                .urls = {{"authorization", "Review the request",
                          std::string(destination)}}});
        });

    // The form sorts before the URL. Reject the whole round before asking
    // the legacy peer for any input, even if it advertised both modes.
    mcp::Session legacy;
    unsigned exchanges = 0;
    legacy.legacy_input_exchange = [&](auto, const auto &, auto) {
        ++exchanges;
        return std::optional<mcp::Json>{};
    };
    const auto init = request(
        "initialize",
        {{"protocolVersion", "2025-11-25"},
         {"clientInfo", {{"name", "editor"}, {"version", "1"}}},
         {"capabilities",
          {{"elicitation",
            {{"form", mcp::Json::object()}, {"url", mcp::Json::object()}}}}}});
    check(server.dispatch(legacy, init)->contains("result"),
          "legacy peer can advertise both modes");
    (void)server.dispatch(
        legacy, {{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
    const auto mixed = server.dispatch(
        legacy, request("tools/call", {{"name", "mixed_approval"}}));
    check(mixed->at("result").at("isError") == true && exchanges == 0,
          "legacy exchange never starts a round containing URL elicitation");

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

} // namespace mcp_test
