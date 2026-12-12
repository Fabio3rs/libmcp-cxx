#include <mcp/http.hpp>
#include <mcp/http_oauth.hpp>

#include <openssl/evp.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

const mcp::ImageContent pixel{"iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAA"
                              "C0lEQVR42mP8/x8AAwMCAO+jHuoAAAAASUVORK5CYII=",
                              "image/png"};
const mcp::AudioContent sample{
    "UklGRiYAAABXQVZFZm10IBAAAAABAAEAQB8AAEAfAAABAAgAZGF0YQIAAACAgA==",
    "audio/wav"};

mcp::EmbeddedResource embedded(std::string uri) {
    return {mcp::TextResourceContents{std::move(uri), "Fixture resource",
                                      "text/plain"}};
}

mcp::FormElicitation form(std::string key, std::string message,
                          std::string property, std::string type) {
    return {std::move(key),
            std::move(message),
            {{"type", "object"},
             {"properties", {{property, {{"type", type}}}}},
             {"required", mcp::Json::array({property})}}};
}

void register_elicitation_fixture(mcp::Server &server) {
    const auto register_sampling = [&](std::string name, std::string key,
                                       bool multiple) {
        server.add_tool(
            std::move(name), "", mcp::arguments(),
            [key = std::move(key), multiple](const mcp::RequestContext &context) {
                if (context.input_responses) {
                    return mcp::ToolResult::text(context.input_responses->dump());
                }
                mcp::InputRequired input;
                input.sampling.push_back({key, {
                    {"messages", mcp::Json::array({
                        {{"role", "user"}, {"content", {
                            {"type", "text"}, {"text", "Generate a greeting"}}}}})},
                    {"maxTokens", 50}}});
                if (multiple) {
                    input.forms.push_back(form("user_name", "What is your name?",
                                               "name", "string"));
                    input.roots.push_back({"client_roots"});
                    input.state = "multiple";
                }
                return mcp::ToolResult::input_required(std::move(input));
            });
    };
    register_sampling("test_input_required_result_sampling", "capital_question", false);
    register_sampling("test_input_required_result_capabilities", "greeting", false);
    register_sampling("test_input_required_result_multiple_inputs", "greeting", true);
    server.add_tool(
        "test_input_required_result_list_roots", "List client roots",
        mcp::arguments(), [](const mcp::RequestContext &context) {
            if (!context.input_responses) {
                return mcp::ToolResult::input_required(
                    mcp::InputRequired{.roots = {{"client_roots"}}});
            }
            return mcp::ToolResult::text(
                context.input_responses->at("client_roots").at("roots").dump());
        });
    server.add_tool(
        "test_input_required_result_elicitation", "Ask for a name",
        mcp::arguments(), [](const mcp::RequestContext &context) {
            if (!context.input_responses) {
                return mcp::ToolResult::input_required({form(
                    "user_name", "What is your name?", "name", "string")});
            }
            const auto &answer = context.input_responses->at("user_name");
            if (answer.at("action") != "accept") {
                return mcp::ToolResult::error("Name declined");
            }
            return mcp::ToolResult::text(
                "Hello, " + answer.at("content").at("name").get<std::string>() +
                "!");
        });
    const auto verify_state = [](const mcp::RequestContext &context) {
        if (!context.request_state) {
            return mcp::ToolResult::input_required(
                {form("confirm", "Please confirm", "ok", "boolean")},
                "known-state");
        }
        if (*context.request_state == "known-state" &&
            context.input_responses->at("confirm").at("action") == "accept") {
            return mcp::ToolResult::text("state-ok");
        }
        return mcp::ToolResult::error("Confirmation declined");
    };
    for (const auto *name : {"test_input_required_result_request_state",
                             "test_input_required_result_tampered_state"}) {
        server.add_tool(name, "Confirm a stateful operation", mcp::arguments(),
                        verify_state);
    }
    server.add_tool(
        "test_input_required_result_multi_round", "Ask in two rounds",
        mcp::arguments(), [](const mcp::RequestContext &context) {
            if (!context.request_state) {
                return mcp::ToolResult::input_required(
                    {form("step1", "What is your name?", "name", "string")}, 1);
            }
            if (*context.request_state == 1) {
                return mcp::ToolResult::input_required(
                    {form("step2", "What is your favorite color?", "color",
                          "string")},
                    2);
            }
            return mcp::ToolResult::text("Complete");
        });
    server.add_tool(
        "test_url_approval", "Ask before opening a URL", mcp::arguments(),
        [](const mcp::RequestContext &context) {
            if (!context.input_responses) {
                return mcp::ToolResult::input_required(mcp::InputRequired{
                    .urls = {{"review", "Review the external request",
                              "https://accounts.example.test/review"}}});
            }
            const auto action =
                context.input_responses->at("review").at("action");
            return mcp::ToolResult::text(action == "accept"
                                             ? "Navigation accepted"
                                             : "Navigation declined");
        });
    server.add_interactive_prompt(
        {.name = "test_input_required_result_prompt",
         .description = "Ask for context before rendering"},
        [](const mcp::RequestContext &context,
           const mcp::Json &) -> mcp::InteractiveResult<mcp::PromptResult> {
            if (!context.input_responses) {
                return mcp::InputRequired{
                    {form("user_context", "What context should the prompt use?",
                          "context", "string")}};
            }
            const auto &answer = context.input_responses->at("user_context");
            if (answer.at("action") != "accept") {
                return mcp::PromptResult{
                    {mcp::user_message("Context declined")}};
            }
            return mcp::PromptResult{{mcp::user_message(
                answer.at("content").at("context").get<std::string>())}};
        });
}

void register_legacy_input_fixture(mcp::Server &server) {
    server.add_tool(
        "test_elicitation", "Request user input",
        mcp::arguments(mcp::arg<std::string>("message")),
        [](const mcp::RequestContext &context, std::string message) {
            if (context.input_responses) {
                return mcp::ToolResult::text(
                    "User response: " + context.input_responses->at("user").dump());
            }
            return mcp::ToolResult::input_required({{"user", std::move(message),
                mcp::Json::parse(R"({"type":"object","properties":{
                    "username":{"type":"string"},"email":{"type":"string"}},
                    "required":["username","email"]})")}});
        });
    server.add_tool(
        "test_sampling", "Request a model response",
        mcp::arguments(mcp::arg<std::string>("prompt")),
        [](const mcp::RequestContext &context, std::string prompt) {
            if (context.input_responses) {
                return mcp::ToolResult::text(
                    "LLM response: " + context.input_responses->at("sample")
                        .at("content").at("text").get<std::string>());
            }
            mcp::InputRequired input;
            input.sampling.push_back({"sample", {
                {"maxTokens", 100},
                {"messages", mcp::Json::array({{{"role", "user"}, {"content", {
                    {"type", "text"}, {"text", std::move(prompt)}}}}})}}});
            return mcp::ToolResult::input_required(std::move(input));
        });
    const auto add_form = [&](std::string name, mcp::Json schema) {
        server.add_tool(
            std::move(name), "Request a conformance form", mcp::arguments(),
            [schema = std::move(schema)](const mcp::RequestContext &context) {
                if (!context.input_responses) {
                    return mcp::ToolResult::input_required(
                        {{"form", "Complete the form", schema}});
                }
                return mcp::ToolResult::text(
                    "Elicitation completed: " + context.input_responses->at("form").dump());
            });
    };
    add_form("test_elicitation_sep1034_defaults", mcp::Json::parse(R"({
        "type":"object","properties":{
            "name":{"type":"string","default":"John Doe"},
            "age":{"type":"integer","default":30},
            "score":{"type":"number","default":95.5},
            "status":{"type":"string","enum":["active","inactive","pending"],"default":"active"},
            "verified":{"type":"boolean","default":true}
        }})"));
    add_form("test_elicitation_sep1330_enums", mcp::Json::parse(R"({
        "type":"object","properties":{
            "untitledSingle":{"type":"string","enum":["option1","option2","option3"]},
            "titledSingle":{"type":"string","oneOf":[{"const":"value1","title":"First"}]},
            "legacyEnum":{"type":"string","enum":["opt1"],"enumNames":["Option One"]},
            "untitledMulti":{"type":"array","items":{"type":"string","enum":["option1","option2"]}},
            "titledMulti":{"type":"array","items":{"anyOf":[{"const":"value1","title":"First"},
                                                           {"const":"value2","title":"Second"}]}}
        }})"));
}

void register_fixture(mcp::Server &server) {
    server.add_raw_tool(
        "header_probe", "Validate a header-routed argument",
        mcp::Json::parse(R"({
          "type": "object",
          "properties": {"region": {"type": "string", "x-mcp-header": "Region"}},
          "required": ["region"]
        })"),
        [](const mcp::Json &arguments) {
            return mcp::ToolResult::text(arguments.at("region").get<std::string>());
        });
    server.add_raw_tool(
        "json_schema_2020_12_tool", "Advertise a JSON Schema 2020-12 contract",
        mcp::Json::parse(R"({
          "$schema": "https://json-schema.org/draft/2020-12/schema",
          "type": "object",
          "$defs": {
            "address": {
              "$anchor": "addressDef",
              "type": "object",
              "properties": {"street": {"type": "string"}, "city": {"type": "string"}}
            }
          },
          "properties": {
            "name": {"type": "string"},
            "address": {"$ref": "#/$defs/address"},
            "contactMethod": {"type": "string", "enum": ["phone", "email"]},
            "phone": {"type": "string"},
            "email": {"type": "string"}
          },
          "allOf": [{"anyOf": [{"required": ["phone"]}, {"required": ["email"]}]}],
          "if": {"properties": {"contactMethod": {"const": "phone"}},
                 "required": ["contactMethod"]},
          "then": {"required": ["phone"]},
          "else": {"required": ["email"]},
          "additionalProperties": false
        })"),
        [](const mcp::Json &) { return mcp::ToolResult::text("Fixture schema"); });
    server.tool("test_simple_text", "Return fixture text", mcp::args(),
                [] { return mcp::ToolResult::text("Fixture text"); });
    server.tool("test_image_content", "Return a PNG pixel", mcp::args(),
                [] { return mcp::ToolResult::from_content({pixel}); });
    server.tool("test_audio_content", "Return a WAV sample", mcp::args(),
                [] { return mcp::ToolResult::from_content({sample}); });
    server.tool("test_embedded_resource", "Return a fixture resource",
                mcp::args(), [] {
                    return mcp::ToolResult::from_content(
                        {embedded("test://embedded-resource")});
                });
    server.tool("test_multiple_content_types", "Return several content types",
                mcp::args(), [] {
                    return mcp::ToolResult::from_content(
                        {mcp::TextContent{"Mixed content"}, pixel,
                         embedded("test://mixed-content-resource")});
                });
    server.tool("test_error_handling", "Return a tool-level error", mcp::args(),
                [] { return mcp::ToolResult::error("Fixture error"); });
    server.add_tool("test_tool_with_progress",
                    "Report progress before returning", mcp::arguments(),
                    [](const mcp::RequestContext &context) {
                        using namespace std::chrono_literals;
                        context.report_progress(0, 100, "Started");
                        std::this_thread::sleep_for(50ms);
                        context.report_progress(50, 100, "Halfway");
                        std::this_thread::sleep_for(50ms);
                        context.report_progress(100, 100, "Finished");
                        return mcp::ToolResult::text("Finished");
                    });
    server.add_resource(
        {.uri = "test://static-text",
         .name = "Text",
         .mime_type = "text/plain"},
        [](const mcp::RequestContext &) {
            return std::vector<mcp::ResourceContents>{mcp::TextResourceContents{
                "test://static-text", "Fixture text", "text/plain"}};
        });
    server.add_resource(
        {.uri = "test://static-binary",
         .name = "Image",
         .mime_type = "image/png"},
        [](const mcp::RequestContext &) {
            return std::vector<mcp::ResourceContents>{mcp::BlobResourceContents{
                "test://static-binary", pixel.data, pixel.mime_type}};
        });
    server.add_resource_template(
        {.uri_template = "test://template/{id}/data",
         .name = "Data",
         .mime_type = "application/json"},
        [](const mcp::RequestContext &, std::string_view uri,
           const mcp::Json &arguments) {
            return std::vector<mcp::ResourceContents>{mcp::TextResourceContents{
                std::string(uri), arguments.dump(), "application/json"}};
        });
    server.prompt("test_simple_prompt", "Text prompt", mcp::args(), [] {
        return mcp::PromptResult{{mcp::user_message("Fixture prompt")}};
    });
    server.prompt(
        "test_prompt_with_arguments", "Parameterized prompt",
        mcp::args("arg1", "arg2"), [](std::string first, std::string second) {
            return mcp::PromptResult{{mcp::user_message(first + " " + second)}};
        });
    server.add_completion(
        mcp::PromptReference{"test_prompt_with_arguments"}, "arg1",
        [](const mcp::RequestContext &, std::string_view prefix,
           const mcp::CompletionArguments &) {
            mcp::CompletionResult result;
            for (std::string_view value :
                 {"paris", "park", "party", "testing"}) {
                if (value.starts_with(prefix)) {
                    result.values.emplace_back(value);
                }
            }
            return result;
        });
    server.prompt("test_prompt_with_embedded_resource", "Resource prompt",
                  mcp::args("resourceUri"), [](std::string uri) {
                      return mcp::PromptResult{
                          {{mcp::ContentRole::user, embedded(std::move(uri))},
                           mcp::user_message("Read the resource")}};
                  });
    server.prompt("test_prompt_with_image", "Image prompt", mcp::args(), [] {
        return mcp::PromptResult{{{mcp::ContentRole::user, pixel},
                                  mcp::user_message("Read the image")}};
    });
}

// The conformance fixtures own their workers until the HTTP listener exits.
class TaskFixtures {
  public:
    void register_tools(mcp::Server &server) {
        using namespace std::chrono_literals;
        server.enable_tasks(std::make_shared<mcp::TaskStore>());
        const auto no_arguments = mcp::arguments().schema();
        const auto compute_arguments =
            mcp::arguments(mcp::arg<int>("seconds"),
                           mcp::arg<std::optional<std::string>>("label")).schema();
        server.tool("greet", "Greet the caller", mcp::args("name"), [](std::string name) {
            return mcp::ToolResult::text("Hello, " + name + "!");
        });
        server.add_task_tool(
            "slow_compute", "Compute after a delay", compute_arguments,
            [this](mcp::TaskHandle task, const mcp::RequestContext &,
                   const mcp::Json &args) {
                const auto delay = std::chrono::seconds(
                    std::clamp(args.at("seconds").get<int>(), 0, 60));
                launch(std::move(task), [delay](mcp::TaskHandle task, std::stop_token stop) {
                    if (wait(stop, delay)) {
                        (void)task.complete(mcp::ToolResult::text("Computed"));
                    }
                });
            },
            {}, [](const mcp::RequestContext &, const mcp::Json &) {
                return mcp::ToolResult::text("Computed synchronously");
            });
        server.add_task_tool(
            "failing_job", "Report a tool failure", no_arguments,
            [](mcp::TaskHandle task, const mcp::RequestContext &, const mcp::Json &) {
                (void)task.complete(mcp::ToolResult::error("Fixture tool failure"));
            });
        server.add_task_tool(
            "protocol_error_job", "Report a protocol failure", no_arguments,
            [](mcp::TaskHandle task, const mcp::RequestContext &, const mcp::Json &) {
                (void)task.fail(-32603, "Fixture protocol failure");
            });
        server.add_interactive_task_tool(
            "test_tool_with_task", "Gather a name before creating a task",
            no_arguments,
            [](const mcp::RequestContext &context, const mcp::Json &)
                -> std::optional<mcp::InputRequired> {
                if (context.input_responses) {
                    return std::nullopt;
                }
                return mcp::InputRequired{
                    {form("user_name", "What is your name?", "name", "string")},
                    mcp::Json::object()};
            },
            [this](mcp::TaskHandle task, const mcp::RequestContext &context,
                   const mcp::Json &) {
                const auto &answer = context.input_responses->at("user_name");
                if (answer.at("action") != "accept") {
                    throw mcp::ToolError("Name declined");
                }
                auto name = answer.at("content").at("name").get<std::string>();
                launch(std::move(task), [name = std::move(name)](
                                            mcp::TaskHandle task, std::stop_token stop) {
                    if (!stop.stop_requested()) {
                        (void)task.complete(mcp::ToolResult::text("Hello, " + name + "!"));
                    }
                });
            });
        for (const auto *name : {"confirm_delete", "multi_input"}) {
            const bool multiple = std::string_view(name) == "multi_input";
            server.add_task_tool(
                name, "Request input through a task", no_arguments,
                [this, multiple](mcp::TaskHandle task, const mcp::RequestContext &,
                                 const mcp::Json &) {
                    std::vector<std::string> keys{"confirm"};
                    if (multiple) {
                        keys.emplace_back("reason");
                    }
                    for (const auto &key : keys) {
                        (void)task.request_input(form(key, "Confirm the operation",
                                                      "confirm", "boolean"));
                    }
                    launch(std::move(task),
                           [keys = std::move(keys)](mcp::TaskHandle task,
                                                    std::stop_token stop) {
                               for (const auto &key : keys) {
                                   while (!task.take_response(key)) {
                                       if (!wait(stop, 10ms)) {
                                           return;
                                       }
                                   }
                               }
                               (void)task.complete(mcp::ToolResult::text("Confirmed"));
                           });
                });
        }
    }

  private:
    static bool wait(std::stop_token stop, std::chrono::milliseconds duration) {
        std::mutex mutex;
        std::unique_lock lock(mutex);
        std::condition_variable_any changed;
        changed.wait_for(lock, stop, duration, [] { return false; });
        return !stop.stop_requested();
    }

    template <class Work> void launch(mcp::TaskHandle handle, Work work) {
        std::scoped_lock lock(mutex_);
        workers_.emplace_back(
            [handle = std::move(handle), work = std::move(work)](std::stop_token shutdown) {
                std::stop_source stop;
                const auto cancel = [&] { stop.request_stop(); };
                const std::stop_callback stop_task(handle.stop_token(), cancel);
                const std::stop_callback stop_worker(shutdown, cancel);
                work(handle, stop.get_token());
            });
    }

    std::mutex mutex_;
    std::vector<std::jthread> workers_;
};

int serve(bool subscriptions = false) {
    TaskFixtures task_fixtures;
    auto server = std::make_shared<mcp::Server>("libmcp-cxx-conformance", "1");
    // The modern header and schema probes both inspect only the first page.
    server->set_catalog_page_size(subscriptions ? 6 : 5);
    register_fixture(*server);
    register_elicitation_fixture(*server);
    server->enable_subscriptions();
    if (!subscriptions) {
        server->add_resource(
            {.uri = "test://watched-resource", .name = "Watched resource"},
            [](const mcp::RequestContext &) {
                return std::vector<mcp::ResourceContents>{mcp::TextResourceContents{
                    "test://watched-resource", "Fixture text", "text/plain"}};
            });
        using namespace std::chrono_literals;
        register_legacy_input_fixture(*server);
        server->enable_logging();
        server->add_tool("test_tool_with_logging", "", mcp::arguments(),
                     [](const mcp::RequestContext &context) {
                         (void)context.log(mcp::LogLevel::Info, "Tool execution started");
                         std::this_thread::sleep_for(50ms);
                         (void)context.log(mcp::LogLevel::Info, "Tool processing data");
                         std::this_thread::sleep_for(50ms);
                         (void)context.log(mcp::LogLevel::Info, "Tool execution completed");
                         return mcp::ToolResult::text("Completed");
                     });
    }
    if (subscriptions) {
        // The routing header probe invokes the first listed tool with empty
        // arguments and no extension capabilities.
        server->add_tool("check_connection", "Check fixture connectivity",
                         mcp::arguments(),
                         [] { return mcp::ToolResult::text("Ready"); });
        task_fixtures.register_tools(*server);
        server->add_tool(mcp::make_tool(
            "test_missing_capability", mcp::args(),
            [] { return mcp::ToolResult::text("Capability present"); })
                .require_client_capability("sampling"));
        server->add_tool(
            "test_streaming_elicitation", "", mcp::arguments(),
            [](const mcp::RequestContext &context) {
                (void)context.report_progress(0, 1, "Preparing input");
                if (!context.input_responses) {
                    return mcp::ToolResult::input_required(
                        {form("confirm", "Please confirm", "ok", "boolean")});
                }
                return mcp::ToolResult::text("Completed");
            });
        server->enable_logging();
        server->add_tool("test_logging_tool", "", mcp::arguments(),
                         [](const mcp::RequestContext &context) {
                             (void)context.log(mcp::LogLevel::Info, "Diagnostic log");
                             return mcp::ToolResult::text("Completed");
                         });
        server->tool("test_publish_changes", "Publish a catalog event",
                     mcp::args(), [instance = server.get()] {
                         instance->notify_tools_changed();
                         return mcp::ToolResult::text("Published");
                     });
        server->tool("test_trigger_tool_change", "Publish a tools-list event",
                     mcp::args(), [instance = server.get()] {
                         instance->notify_tools_changed();
                         return mcp::ToolResult::text("Published");
                     });
        server->tool("test_trigger_prompt_change", "Publish a prompts-list event",
                     mcp::args(), [instance = server.get()] {
                         instance->notify_prompts_changed();
                         return mcp::ToolResult::text("Published");
                     });
        server->tool("test_close_subscriptions", "Close notification streams",
                     mcp::args(), [instance = server.get()] {
                         instance->close_subscriptions();
                         return mcp::ToolResult::text("Closed");
                     });
    }
    httplib::Server http;
    const auto port = http.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        throw std::runtime_error("Could not bind conformance listener");
    }
    const auto suffix = ":" + std::to_string(port);
    mcp::HttpTransport transport(
        server, {.access = mcp::HttpOptions::Access::InsecureLocalDevelopment,
                 .allowed_origins = {"http://127.0.0.1" + suffix,
                                     "http://localhost" + suffix},
                 .legacy_input_timeout = subscriptions
                     ? std::chrono::milliseconds(0)
                     : std::chrono::milliseconds(3000)});
    transport.mount(http);
    std::cout << "http://127.0.0.1:" << port << "/mcp" << std::endl;
    return http.listen_after_bind() ? 0 : 1;
}

std::string_view environment(const char *name) {
    if (const auto *value = std::getenv(name)) {
        return value;
    }
    return {};
}

// The pinned runner uses plaintext listeners. Preserve URL identity inside
// the SDK and map only verified fixture endpoints to the private loopback.
std::optional<int> fixture_oauth_port(std::string_view url) {
    constexpr std::string_view prefixes[]{"https://localhost:",
                                          "https://127.0.0.1:"};
    for (const auto prefix : prefixes) {
        if (!url.starts_with(prefix)) {
            continue;
        }
        auto port = url.substr(prefix.size());
        port = port.substr(0, port.find_first_of("/?"));
        int number{};
        const auto [end, error] =
            std::from_chars(port.data(), port.data() + port.size(), number);
        if (error == std::errc{} && end == port.data() + port.size() &&
            number > 0 && number <= 65535) {
            return number;
        }
    }
    return std::nullopt;
}

std::string fixture_oauth_url(std::string_view url) {
    if (url.starts_with("http://")) {
        auto candidate = "https" + std::string(url.substr(4));
        if (fixture_oauth_port(candidate)) {
            return candidate;
        }
    }
    return std::string(url);
}

struct FixtureOAuthReply {
    mcp::OAuthDiscoveryResponse document;
    std::string location;
};

FixtureOAuthReply fixture_oauth_request(std::string_view url,
                                       std::size_t max_bytes,
                                       std::string_view content_type = {},
                                       std::string body = {},
                                       std::string_view authorization = {}) {
    using namespace std::chrono_literals;
    const auto port = fixture_oauth_port(url);
    if (!port) {
        throw std::runtime_error("OAuth fixture URL is outside loopback");
    }
    httplib::Client http("127.0.0.1", *port);
    http.set_connection_timeout(3s);
    http.set_read_timeout(3s);
    const auto path_start = url.find('/', std::string_view("https://").size());
    httplib::Request request;
    request.method = content_type.empty() ? "GET" : "POST";
    request.path = path_start == std::string_view::npos
                       ? "/" : std::string(url.substr(path_start));
    request.body = std::move(body);
    if (!content_type.empty()) {
        request.set_header("Content-Type", std::string(content_type));
    }
    if (!authorization.empty()) {
        request.set_header("Authorization", std::string(authorization));
    }
    std::string received;
    request.content_receiver = [&](const char *data, std::size_t size,
                                   std::uint64_t, std::uint64_t) {
        if (size > max_bytes - received.size()) {
            return false;
        }
        received.append(data, size);
        return true;
    };
    const auto response = http.send(request);
    if (!response) {
        throw std::runtime_error("OAuth fixture HTTP request failed");
    }
    return {{response->status, response->get_header_value("Content-Type"),
             std::move(received)}, response->get_header_value("Location")};
}

mcp::OAuthDiscoveryResponse fixture_oauth_get(std::string_view url,
                                              std::size_t max_bytes) {
    auto result = fixture_oauth_request(url, max_bytes).document;
    if (result.status == 200) {
        auto &body = result.body;
        auto document = mcp::parse_message(body);
        const auto convert = [](mcp::Json &value) {
            if (value.is_string()) {
                value = fixture_oauth_url(value.get_ref<const std::string &>());
            }
        };
        for (const auto *field : {"resource", "issuer", "authorization_endpoint",
                                  "token_endpoint", "registration_endpoint"}) {
            if (auto value = document.find(field); value != document.end()) {
                convert(*value);
            }
        }
        if (auto servers = document.find("authorization_servers");
            servers != document.end() && servers->is_array()) {
            for (auto &issuer : *servers) {
                convert(issuer);
            }
        }
        body = document.dump();
    }
    return result;
}

std::string fixture_oauth_form(std::string_view body) {
    httplib::Params fields;
    httplib::detail::parse_query_text(std::string(body), fields);
    if (auto resource = fields.find("resource"); resource != fields.end() &&
        fixture_oauth_port(resource->second)) {
        resource->second.replace(0, 5, "http");
    }
    std::string form;
    for (const auto &[key, value] : fields) {
        if (!form.empty()) {
            form += '&';
        }
        form += httplib::encode_uri_component(key) + '=' +
                httplib::encode_uri_component(value);
    }
    return form;
}

constexpr auto fixture_redirect_uri = "http://127.0.0.1:8765/callback";

struct FixtureOAuthSession {
    mcp::OAuthProtectedResource resource;
    mcp::OAuthAuthorizationServer server;
    mcp::OAuthRegisteredClient client;
    std::optional<mcp::OAuthTokenClientSecret> secret;
    mcp::OAuthCredentials credentials;
};

mcp::OAuthDiscoveryOptions fixture_discovery_options() {
    return {.allow_url = [](std::string_view endpoint) {
                return fixture_oauth_port(endpoint).has_value();
            },
            .get = fixture_oauth_get};
}

mcp::OAuthCredentials exchange_fixture_oauth(
    const mcp::OAuthProtectedResource &resource,
    const mcp::OAuthAuthorizationServer &server,
    const mcp::OAuthRegisteredClient &client,
    const std::optional<mcp::OAuthTokenClientSecret> &secret,
    const mcp::OAuthDiscoveryOptions &options, bool request_refresh = false) {
    mcp::OAuthCodeFlow flow(
        resource, server, client,
        {.redirect_uri = fixture_redirect_uri, .allow_url = options.allow_url,
         .sha256 = [](std::string_view input) {
             std::array<unsigned char, 32> digest{};
             unsigned size{};
             if (EVP_Digest(input.data(), input.size(), digest.data(), &size,
                            EVP_sha256(), nullptr) != 1 || size != digest.size()) {
                 throw std::runtime_error("Fixture PKCE digest failed");
             }
             return digest;
         },
         .request_offline_access = request_refresh});
    const auto authorization = flow.authorization_url();
    const auto query = authorization.find('?');
    const auto browser = fixture_oauth_request(
        authorization.substr(0, query + 1) +
            fixture_oauth_form(std::string_view(authorization).substr(query + 1)),
        options.max_document_bytes);
    const auto callback = std::string(fixture_redirect_uri) + '?';
    if (browser.document.status < 300 || browser.document.status >= 400 ||
        !browser.location.starts_with(callback)) {
        throw std::runtime_error("OAuth fixture did not redirect to its callback");
    }
    auto code = mcp::parse_oauth_code_response(
        std::string_view(browser.location).substr(callback.size()));
    if (code.issuer) {
        code.issuer = fixture_oauth_url(*code.issuer);
    }
    return flow.exchange_credentials(
        code, {.allow_url = options.allow_url,
               .post = [](auto endpoint, auto body, auto max_bytes) {
                   return fixture_oauth_request(
                       endpoint, max_bytes, "application/x-www-form-urlencoded",
                       fixture_oauth_form(body)).document;
               },
               .client_secret = secret,
               .post_with_authorization = [](auto endpoint, auto body,
                                             auto authorization, auto max_bytes) {
                   return fixture_oauth_request(
                       endpoint, max_bytes, "application/x-www-form-urlencoded",
                       fixture_oauth_form(body), authorization).document;
               }});
}

std::optional<FixtureOAuthSession>
run_fixture_oauth(std::string_view url, std::string_view scenario,
                  const mcp::HttpAuthorizationError &error) {
    mcp::OAuthBearerChallenge challenge;
    if (!error.challenges().empty()) {
        challenge = error.challenges().front();
        if (challenge.resource_metadata) {
            challenge.resource_metadata =
                fixture_oauth_url(*challenge.resource_metadata);
        }
    }
    const auto options = fixture_discovery_options();
    auto identifier = fixture_oauth_url(url);
    if (scenario == "auth/metadata-var2") {
        // This scenario configures the entire origin as the resource.
        identifier = identifier.substr(
            0, identifier.find('/', std::string_view("https://").size()));
    }
    const auto resource =
        mcp::discover_oauth_resource(identifier, options, challenge);
    const auto server = mcp::discover_oauth_authorization_server(
        resource, resource.authorization_servers.front(), options);
    const bool preregistered = scenario == "auth/pre-registration";
    const bool use_cimd = scenario == "auth/basic-cimd";
    const bool request_refresh = scenario.starts_with("auth/offline-access-");
    const bool confidential = scenario.starts_with("auth/metadata-") ||
        scenario.starts_with("auth/iss-") ||
        scenario.starts_with("auth/scope-") ||
        scenario == "auth/token-endpoint-auth-basic" ||
        scenario == "auth/token-endpoint-auth-post" ||
        scenario == "auth/offline-access-not-supported" ||
        scenario == "auth/authorization-server-migration";
    if (!confidential && !request_refresh && !use_cimd &&
        scenario != "auth/token-endpoint-auth-none" && !preregistered) {
        return std::nullopt;
    }
    mcp::OAuthClientRegistrationOptions registration{
        .allow_url = options.allow_url,
        .post_json = [](auto endpoint, auto body, auto max_bytes) {
            return fixture_oauth_request(endpoint, max_bytes, "application/json",
                                         std::string(body)).document;
        }};
    if (use_cimd) {
        // The pinned runner recognizes this fixture identity without fetching it.
        registration.metadata_document_url =
            "https://conformance-test.local/client-metadata.json";
        registration.post_json = {};
    }
    std::optional<mcp::OAuthTokenClientSecret> secret;
    if (preregistered) {
        const auto context =
            mcp::Json::parse(environment("MCP_CONFORMANCE_CONTEXT"));
        const auto issuer =
            fixture_oauth_url(context.at("issuer").get<std::string>());
        const auto id = context.at("client_id").get<std::string>();
        registration.preregistered =
            mcp::OAuthRegisteredClient{issuer, id, {fixture_redirect_uri}};
        secret = mcp::OAuthTokenClientSecret{
            issuer, id, server.token_endpoint,
            context.at("client_secret").get<std::string>()};
    }
    const mcp::OAuthPublicClientMetadata metadata{
        .client_name = "libmcp-cxx-conformance",
        .redirect_uris = {fixture_redirect_uri},
        .request_refresh = request_refresh};
    std::optional<mcp::OAuthRegisteredClient> client;
    if (confidential && server.registration_endpoint) {
        using Method = mcp::OAuthTokenClientSecret::Method;
        auto registered = mcp::register_oauth_confidential_client(
            resource, server, metadata,
            scenario == "auth/token-endpoint-auth-post" ? Method::Post : Method::Basic,
            registration);
        client = std::move(registered.client);
        secret = std::move(registered.token_auth);
    } else {
        client = mcp::resolve_oauth_public_client(resource, server, metadata,
                                                 registration);
    }
    if (!client) {
        return std::nullopt;
    }
    auto credentials = exchange_fixture_oauth(
        resource, server, *client, secret, options, request_refresh);
    return FixtureOAuthSession{resource, server, std::move(*client),
                               std::move(secret), std::move(credentials)};
}

void run_client(std::string_view url) {
    using namespace std::chrono_literals;
    if (!url.starts_with("http://")) {
        throw std::invalid_argument("Expected HTTP fixture URL");
    }
    const auto path = url.find('/', 7);
    httplib::Client http(std::string(url.substr(0, path)));
    http.set_connection_timeout(3s);
    http.set_read_timeout(3s);
    const auto revision = mcp::parse_protocol_version(
        environment("MCP_CONFORMANCE_PROTOCOL_VERSION"));
    if (!revision) {
        throw std::invalid_argument(
            "Conformance runner did not specify an MCP revision");
    }
    const auto scenario = environment("MCP_CONFORMANCE_SCENARIO");
    if (scenario == "elicitation-sep1034-client-defaults") {
        mcp::HttpClientTransport interactive(
            [origin = std::string(url.substr(0, path))] {
                auto connection = std::make_unique<httplib::Client>(origin);
                connection->set_connection_timeout(3s);
                connection->set_read_timeout(3s);
                return connection;
            },
            {.path = std::string(url.substr(path)),
             .legacy_input_get_stream = true});
        mcp::Client client(interactive.transport());
        client.set_legacy_input_handlers({
            .on_elicitation = [](const mcp::FormElicitation &input) {
                auto values = mcp::Json::object();
                for (const auto &[name, field] : input.schema.at("properties").items()) {
                    if (const auto value = field.find("default"); value != field.end()) {
                        values[name] = *value;
                    }
                }
                return mcp::ElicitationAnswer{mcp::ElicitationAnswer::Action::Accept,
                                              std::move(values)};
            }});
        (void)client.connect(*revision, "libmcp-cxx-conformance", "1");
        (void)client.call_dynamic("test_client_elicitation_defaults");
        return;
    }
    if (scenario == "request-metadata") {
        // The runner accepts tools/call but advertises no tools. Give only
        // discovery and catalog replies the descriptors that the SDK requires.
        httplib::Server proxy;
        const auto route = path == std::string_view::npos
                               ? "/" : std::string(url.substr(path));
        proxy.Post(route, [&](const httplib::Request &request,
                              httplib::Response &response) {
            auto headers = request.headers;
            headers.erase("Host");
            headers.erase("Content-Length");
            headers.erase("Content-Type");
            const auto upstream = http.Post(route, headers, request.body,
                                            "application/json");
            if (!upstream) {
                response.status = 502;
                return;
            }
            response.status = upstream->status;
            auto reply = mcp::Json::parse(upstream->body);
            if (auto result = reply.find("result"); result != reply.end()) {
                if (result->contains("supportedVersions")) {
                    result->at("capabilities").emplace(
                        "tools", mcp::Json::object());
                } else if (result->contains("tools") &&
                           result->at("tools").empty()) {
                    result->at("tools").push_back(
                        {{"name", "test_request_metadata"},
                         {"inputSchema", {{"type", "object"}}}});
                }
            }
            response.set_content(reply.dump(), "application/json");
        });
        const auto port = proxy.bind_to_any_port("127.0.0.1");
        if (port <= 0) {
            throw std::runtime_error("Could not bind metadata fixture adapter");
        }
        std::jthread listener([&](std::stop_token stop) {
            const std::stop_callback shutdown(stop, [&] { proxy.stop(); });
            proxy.listen_after_bind();
        });
        httplib::Client local("127.0.0.1", port);
        local.set_connection_timeout(3s);
        local.set_read_timeout(3s);
        mcp::HttpClientTransport transport(local, {.path = route});
        mcp::Client client(transport.transport());
        (void)client.connect(*revision, "libmcp-cxx-conformance", "1");
        (void)client.call_dynamic(
            "test_request_metadata", mcp::Json::object(),
            mcp::call_args::OnElicitation{[](const mcp::FormElicitation &) {
                return mcp::ElicitationAnswer{
                    mcp::ElicitationAnswer::Action::Decline};
            }},
            mcp::call_args::OnRoots{[](const mcp::RootsRequest &) {
                return std::vector<mcp::Root>{{"file:///workspace"}};
            }},
            mcp::call_args::OnSampling{[](const mcp::SamplingRequest &) {
                return mcp::Json{
                    {"role", "assistant"}, {"model", "fixture"},
                    {"content", {{"type", "text"}, {"text", "Hello"}}}};
            }});
        return;
    }
    mcp::HttpClientTransport transport(
        http, {.path = path == std::string_view::npos
                           ? "/"
                           : std::string(url.substr(path))});
    mcp::Client client(transport.transport());
    try {
        (void)client.connect(*revision, "libmcp-cxx-conformance", "1");
        if (scenario.starts_with("auth/")) {
            (void)client.list_tools();
        }
    } catch (const mcp::HttpAuthorizationError &error) {
        if (!scenario.starts_with("auth/")) {
            throw;
        }
        if (const auto session = run_fixture_oauth(url, scenario, error)) {
            http.set_default_headers(
                {{"Authorization", "Bearer " + session->credentials.tokens.access_token}});
            mcp::Client authorized(transport.transport());
            (void)authorized.connect(*revision, "libmcp-cxx-conformance", "1");
            if (scenario == "auth/authorization-server-migration") {
                try {
                    (void)authorized.list_tools();
                    (void)authorized.list_tools();
                } catch (const mcp::HttpAuthorizationError &changed) {
                    if (changed.code() != 401) {
                        throw;
                    }
                    // The fixture explicitly reauthorizes a read-only operation.
                    http.set_default_headers({});
                    const auto replacement = run_fixture_oauth(url, scenario, changed);
                    if (!replacement ||
                        replacement->credentials.key.issuer ==
                            session->credentials.key.issuer) {
                        throw std::runtime_error("OAuth fixture issuer did not migrate");
                    }
                    http.set_default_headers(
                        {{"Authorization", "Bearer " +
                            replacement->credentials.tokens.access_token}});
                    (void)authorized.list_tools();
                }
                return;
            }
            const auto catalog = authorized.list_tools();
            if (scenario == "auth/scope-step-up" && !catalog.tools.empty()) {
                const auto &name = catalog.tools.front().name;
                try {
                    (void)authorized.call_dynamic(name);
                } catch (const mcp::HttpAuthorizationError &step_up) {
                    if (step_up.challenges().empty()) {
                        throw;
                    }
                    const auto increased = mcp::oauth_step_up_resource(
                        session->resource, session->credentials,
                        step_up.challenges().front());
                    const auto fresh = exchange_fixture_oauth(
                        increased, session->server, session->client,
                        session->secret, fixture_discovery_options());
                    http.set_default_headers(
                        {{"Authorization", "Bearer " + fresh.tokens.access_token}});
                    // Retrying this fixture tool is safe after the explicit 403.
                    (void)authorized.call_dynamic(name);
                }
            }
        }
        return;
    }
    if (scenario == "tools_call") {
        (void)client.call_dynamic("add_numbers", {{"a", 1}, {"b", 2}});
    } else if (scenario == "sse-retry") {
        const auto result = client.call_dynamic(
            "test_reconnection", mcp::Json::object(),
            mcp::call_args::Timeout{5s});
        if (result.at("content").at(0).at("text") !=
            "Reconnection test completed successfully") {
            throw std::runtime_error("SSE fixture could not resume the tool response");
        }
    } else if (scenario == "http-custom-headers") {
        const auto context =
            mcp::Json::parse(environment("MCP_CONFORMANCE_CONTEXT"));
        for (const auto &call : context.at("toolCalls")) {
            (void)client.call_dynamic(call.at("name").get<std::string>(),
                                      call.at("arguments"));
        }
    } else if (scenario == "http-standard-headers") {
        (void)client.list_tools();
        (void)client.call_dynamic("test_headers");
        (void)client.list_resources();
        (void)client.read_resource("file:///path/to/file%20name.txt");
        (void)client.list_prompts();
        (void)client.get_prompt("test_prompt");
    } else if (scenario == "http-invalid-tool-headers") {
        const auto catalog = client.list_tools();
        if (catalog.tools.size() != 1 ||
            catalog.tools.front().name != "valid_tool") {
            throw std::runtime_error(
                "Client exposed unexpected tool descriptions");
        }
        (void)client.call_dynamic("valid_tool", {{"region", "us-west1"}});
    } else if (scenario == "json-schema-ref-no-deref") {
        (void)client.list_tools();
    } else if (scenario == "json-schema-2020-12-preservation") {
        const auto catalog = client.list_tools();
        const auto tool = std::ranges::find(catalog.tools, "json_schema_2020_12_tool",
                                            &mcp::RemoteTool::name);
        if (tool == catalog.tools.end()) {
            throw std::runtime_error("Schema preservation tool is missing");
        }
        (void)client.call_dynamic(
            "json_schema_echo", {{"schema", tool->descriptor.at("inputSchema")}});
    } else if (scenario == "sep-2322-client-request-state") {
        const mcp::call_args::OnElicitation confirm{
            [](const mcp::FormElicitation &) {
                return mcp::ElicitationAnswer{
                    mcp::ElicitationAnswer::Action::Accept,
                    mcp::Json{{"confirmed", true}}};
            }};
        (void)client.call_dynamic("test_mrtr_echo_state", mcp::Json::object(),
                                  confirm);
        (void)client.call_dynamic("test_mrtr_no_state", mcp::Json::object(),
                                  confirm);
        (void)client.call_dynamic("test_mrtr_unrelated");
        try {
            (void)client.call_dynamic("test_mrtr_no_result_type",
                                      mcp::Json::object(), confirm);
            throw std::runtime_error("Accepted a modern result without resultType");
        } catch (const mcp::CallError &error) {
            if (error.kind() != mcp::CallError::Kind::invalid_result) {
                throw;
            }
        }
    }
}

} // namespace

int main(int argc, char **argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "server") {
            return serve();
        }
        if (argc == 2 && std::string_view(argv[1]) == "server-subscriptions") {
            return serve(true);
        }
        if (argc == 3 && std::string_view(argv[1]) == "client") {
            run_client(argv[2]);
            return 0;
        }
        throw std::invalid_argument("Usage: mcp_conformance_fixture server | "
                                    "server-subscriptions | client URL");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
