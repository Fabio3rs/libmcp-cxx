#pragma once

#include <charconv>
#include <array>

#include <mcp/server.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace mcp::detail::protocol {

inline constexpr std::string_view log_level_key = "io.modelcontextprotocol/logLevel";

inline constexpr std::array<std::string_view, 8> log_levels{
    "debug", "info", "notice", "warning", "error", "critical", "alert", "emergency"};

inline std::optional<LogLevel> read_log_level(std::string_view name) {
    for (std::size_t i = 0; i < log_levels.size(); ++i) {
        if (log_levels[i] == name) {
            return static_cast<LogLevel>(i);
        }
    }
    return std::nullopt;
}

namespace error_code {
inline constexpr int parse_error = -32700;
inline constexpr int invalid_request = -32600;
inline constexpr int method_not_found = -32601;
inline constexpr int invalid_params = -32602;
inline constexpr int internal_error = -32603;
inline constexpr int resource_not_found = -32002;
inline constexpr int header_mismatch = -32020;
inline constexpr int missing_capability = -32021;
inline constexpr int unsupported_version = -32022;
} // namespace error_code

inline bool modern_error_code(std::int64_t code) {
    return code == error_code::unsupported_version ||
           code == error_code::missing_capability ||
           code == error_code::header_mismatch;
}

inline std::optional<RequestId> read_id(const Json &value) {
    if (value.is_string()) {
        return value.get_ref<const std::string &>();
    }
    if (value.is_number_unsigned()) {
        return value.get<std::uint64_t>();
    }
    if (value.is_number_integer()) {
        return value.get<std::int64_t>();
    }
    return std::nullopt;
}

inline Json write_id(const RequestId &id) {
    return std::visit([](auto value) { return Json(value); }, id);
}

inline bool matches_numeric_id(const RequestId &id, std::uint64_t expected) {
    return std::visit(
        [expected](auto value) {
            if constexpr (std::is_integral_v<decltype(value)>) {
                return std::cmp_equal(value, expected);
            } else {
                return false;
            }
        },
        id);
}

inline Json write_request(const RequestId &id, std::string_view method,
                          Json params) {
    return {
        {"jsonrpc", "2.0"},
        {"id", write_id(id)},
        {"method", method},
        {"params", std::move(params)},
    };
}

inline Json write_notification(std::string_view method) {
    return {{"jsonrpc", "2.0"}, {"method", method}};
}

inline Json write_success(const RequestId &id, Json result) {
    return {
        {"jsonrpc", "2.0"},
        {"id", write_id(id)},
        {"result", std::move(result)},
    };
}

struct SerializedResponse {
    std::string text;
    bool fallback = false;
};

enum class Method : unsigned char {
    discover,
    ping,
    initialize,
    initialized,
    list_tools,
    call_tool,
    list_prompts,
    get_prompt,
    complete,
    list_resources,
    list_resource_templates,
    read_resource,
    get_task,
    update_task,
    cancel_task,
    listen,
    unknown,
};

inline bool supports_input_required(Method method) {
    return method == Method::call_tool || method == Method::get_prompt ||
           method == Method::read_resource;
}

inline Method read_method(std::string_view name) {
    if (name == "server/discover") {
        return Method::discover;
    }
    if (name == "ping") {
        return Method::ping;
    }
    if (name == "initialize") {
        return Method::initialize;
    }
    if (name == "notifications/initialized") {
        return Method::initialized;
    }
    if (name == "subscriptions/listen") {
        return Method::listen;
    }
    if (name == "tasks/get") {
        return Method::get_task;
    }
    if (name == "tasks/update") {
        return Method::update_task;
    }
    if (name == "tasks/cancel") {
        return Method::cancel_task;
    }
    if (name == "prompts/list") {
        return Method::list_prompts;
    }
    if (name == "completion/complete") {
        return Method::complete;
    }
    if (name == "prompts/get") {
        return Method::get_prompt;
    }
    if (name == "resources/list") {
        return Method::list_resources;
    }
    if (name == "resources/templates/list") {
        return Method::list_resource_templates;
    }
    if (name == "resources/read") {
        return Method::read_resource;
    }
    if (name == "tools/list") {
        return Method::list_tools;
    }
    if (name == "tools/call") {
        return Method::call_tool;
    }
    return Method::unknown;
}

struct Operation {
    Method method;
    std::string_view name;
    // This view borrows the parsed message for the duration of dispatch.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members)
    const Json &params;
};

struct Request {
    RequestId id;
    Operation operation;
};
struct Notification {
    Operation operation;
};
struct RemoteRpcError {
    std::int64_t code;
    std::string_view message;
    const Json *data;
};
struct InvalidResponse {};
struct Response {
    RequestId id;
    std::variant<std::reference_wrapper<const Json>, RemoteRpcError,
                 InvalidResponse>
        payload;
};
struct RpcError {
    std::optional<RequestId> id;
    int code;
    std::string_view message;
};

using Incoming = std::variant<Request, Notification, Response, RpcError>;

inline const Json &empty_object() {
    static const Json value = Json::object();
    return value;
}

inline bool optional_object_member(const Json &object, std::string_view key) {
    const auto member = object.find(key);
    return member == object.end() || member->is_object();
}

inline const std::string *read_string(const Json &object,
                                      std::string_view key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) {
        return nullptr;
    }
    return &it->get_ref<const std::string &>();
}

inline Response read_response(const RequestId &id, const Json &payload,
                              bool is_error) {
    if (!payload.is_object()) {
        return {.id = id, .payload = InvalidResponse{}};
    }
    if (!is_error) {
        return {.id = id, .payload = std::cref(payload)};
    }

    const auto *message = read_string(payload, "message");
    const auto code = payload.find("code");
    if ((message == nullptr) || code == payload.end() ||
        !code->is_number_integer() ||
        (code->is_number_unsigned() &&
         code->get<std::uint64_t>() >
             static_cast<std::uint64_t>(
                 std::numeric_limits<std::int64_t>::max()))) {
        return {.id = id, .payload = InvalidResponse{}};
    }
    const auto data = payload.find("data");
    return {
        .id = id,
        .payload =
            RemoteRpcError{
                .code = code->get<std::int64_t>(),
                .message = *message,
                .data = data == payload.end() ? nullptr : &*data,
            },
    };
}

// Views borrow from the parsed envelope for the duration of dispatch.
inline Incoming read_envelope(const Json &wire) {
    const bool has_id = wire.contains("id");
    const auto id = has_id ? read_id(wire.at("id")) : std::nullopt;
    if (!wire.is_object() || !wire.contains("jsonrpc") ||
        wire.at("jsonrpc") != "2.0") {
        return RpcError{
            .id = id,
            .code = error_code::invalid_request,
            .message = "Invalid JSON-RPC envelope",
        };
    }

    const bool has_result = wire.contains("result");
    const bool has_error = wire.contains("error");
    if (!wire.contains("method") && id && has_result != has_error) {
        return read_response(*id, wire.at(has_error ? "error" : "result"),
                             has_error);
    }
    if (!wire.contains("method") || !wire.at("method").is_string() ||
        (has_id && !id) || has_result || has_error) {
        return RpcError{
            .id = id,
            .code = error_code::invalid_request,
            .message = "Invalid JSON-RPC request",
        };
    }

    const std::string_view name =
        wire.at("method").get_ref<const std::string &>();
    const Operation operation{
        .method = read_method(name),
        .name = name,
        .params = wire.contains("params") ? wire.at("params") : empty_object(),
    };
    if (id) {
        return Request{.id = *id, .operation = operation};
    }
    return Notification{operation};
}

// Shared by clientInfo and serverInfo in both revisions. Strings borrow the
// parsed message or the configured server metadata. icons is only used when
// writing; readers validate it and leave typed access to the public views.
struct Implementation {
    std::string_view name;
    std::string_view version;
    std::optional<std::string_view> title{};
    std::optional<std::string_view> description{};
    std::optional<std::string_view> website_url{};
    const std::vector<Icon> *icons = nullptr;
};
struct ClientCapabilities {
    // This view borrows the parsed message for the duration of dispatch.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members)
    const Json &advertised;
};
struct ToolsCapability {
    std::optional<bool> list_changed;
};
struct ServerCapabilities {
    std::optional<ToolsCapability> tools;
    bool resources = false;
    bool prompts = false;
    bool completions = false;
    bool logging = false;
    bool resource_subscriptions = false;
};
struct InitializeRequest {
    std::string_view requested_version;
    ClientCapabilities capabilities;
    Implementation client;
};

inline std::optional<IconTheme> read_icon_theme(const Json &theme) {
    if (theme == "light") {
        return IconTheme::light;
    }
    if (theme == "dark") {
        return IconTheme::dark;
    }
    return std::nullopt;
}

inline bool valid_icon(const Json &icon) {
    if (!read_string(icon, "src") ||
        (icon.contains("mimeType") && !read_string(icon, "mimeType"))) {
        return false;
    }
    if (const auto theme = icon.find("theme");
        theme != icon.end() && !read_icon_theme(*theme)) {
        return false;
    }
    const auto sizes = icon.find("sizes");
    return sizes == icon.end() ||
           (sizes->is_array() &&
            std::ranges::all_of(
                *sizes, [](const Json &size) { return size.is_string(); }));
}

inline bool valid_icons(const Json &icons) {
    return icons.is_array() && std::ranges::all_of(icons, valid_icon);
}

// Owning conversion of an array accepted by valid_icons.
inline std::vector<Icon> read_icons(const Json &icons) {
    std::vector<Icon> result;
    result.reserve(icons.size());
    for (const auto &icon : icons) {
        auto &item =
            result.emplace_back(Icon{.src = icon.at("src").get<std::string>()});
        if (const auto *mime = read_string(icon, "mimeType")) {
            item.mime_type = *mime;
        }
        if (const auto sizes = icon.find("sizes"); sizes != icon.end()) {
            item.sizes = sizes->get<std::vector<std::string>>();
        }
        if (const auto theme = icon.find("theme"); theme != icon.end()) {
            item.theme = read_icon_theme(*theme);
        }
    }
    return result;
}

inline Json write_icon(const Icon &icon) {
    Json result{{"src", icon.src}};
    if (icon.mime_type) {
        result.emplace("mimeType", *icon.mime_type);
    }
    if (icon.sizes) {
        result.emplace("sizes", *icon.sizes);
    }
    if (icon.theme) {
        result.emplace("theme",
                       *icon.theme == IconTheme::light ? "light" : "dark");
    }
    return result;
}

inline Json write_icons(std::span<const Icon> icons) {
    auto result = Json::array();
    for (const auto &icon : icons) {
        result.push_back(write_icon(icon));
    }
    return result;
}

// Validates every field the revision defines. Unknown fields remain in the
// original object for callers that expose raw JSON.
inline std::optional<Implementation> read_implementation(const Json &object) {
    if (!object.is_object()) {
        return std::nullopt;
    }
    const auto *name = read_string(object, "name");
    const auto *version = read_string(object, "version");
    if ((name == nullptr) || (version == nullptr)) {
        return std::nullopt;
    }
    for (const std::string_view key : {"title", "description", "websiteUrl"}) {
        if (const auto field = object.find(key);
            field != object.end() && !field->is_string()) {
            return std::nullopt;
        }
    }
    if (const auto icons = object.find("icons");
        icons != object.end() && !valid_icons(*icons)) {
        return std::nullopt;
    }
    const auto text =
        [&](std::string_view key) -> std::optional<std::string_view> {
        if (const auto *value = read_string(object, key)) {
            return *value;
        }
        return std::nullopt;
    };
    return Implementation{.name = *name,
                          .version = *version,
                          .title = text("title"),
                          .description = text("description"),
                          .website_url = text("websiteUrl")};
}

inline Json write_implementation(const Implementation &implementation) {
    Json result{{"name", implementation.name},
                {"version", implementation.version}};
    if (implementation.title) {
        result.emplace("title", *implementation.title);
    }
    if (implementation.description) {
        result.emplace("description", *implementation.description);
    }
    if (implementation.website_url) {
        result.emplace("websiteUrl", *implementation.website_url);
    }
    if (implementation.icons) {
        result.emplace("icons", write_icons(*implementation.icons));
    }
    return result;
}

inline std::optional<InitializeRequest> read_initialize(const Json &params) {
    const auto *version = read_string(params, "protocolVersion");
    const auto capabilities = params.find("capabilities");
    const auto client = params.find("clientInfo");
    if ((version == nullptr) || capabilities == params.end() ||
        !capabilities->is_object() || client == params.end() ||
        !client->is_object()) {
        return std::nullopt;
    }
    const auto implementation = read_implementation(*client);
    if (!implementation) {
        return std::nullopt;
    }
    return InitializeRequest{
        .requested_version = *version,
        .capabilities = {*capabilities},
        .client = *implementation,
    };
}

inline Json write_params(const InitializeRequest &request) {
    return {
        {"protocolVersion", request.requested_version},
        {"capabilities", request.capabilities.advertised},
        {"clientInfo", write_implementation(request.client)},
    };
}

inline constexpr std::string_view version_key =
    "io.modelcontextprotocol/protocolVersion";
inline constexpr std::string_view capabilities_key =
    "io.modelcontextprotocol/clientCapabilities";
inline constexpr std::string_view client_info_key =
    "io.modelcontextprotocol/clientInfo";
inline constexpr std::string_view server_info_key =
    "io.modelcontextprotocol/serverInfo";

inline constexpr std::string_view tasks_extension =
    "io.modelcontextprotocol/tasks";

inline const Json *object_member(const Json *object, std::string_view key) {
    if (!object) {
        return nullptr;
    }
    const auto it = object->find(key);
    return it != object->end() && it->is_object() ? &*it : nullptr;
}

inline const Json *extension(const Json *capabilities, std::string_view id) {
    return object_member(object_member(capabilities, "extensions"), id);
}

inline bool supports_tasks(const Json &capabilities) {
    return extension(&capabilities, tasks_extension) != nullptr;
}

inline constexpr std::string_view tool_error_details_key =
    "io.github.fabio3rs.libmcp-cxx/toolError";

inline constexpr std::string_view subscription_id_key =
    "io.modelcontextprotocol/subscriptionId";

inline bool valid_subscription_filter(const Json &filter,
                                      std::size_t max_resource_uris) {
    if (!filter.is_object()) {
        return false;
    }
    for (const auto *key :
         {"toolsListChanged", "promptsListChanged", "resourcesListChanged"}) {
        if (const auto flag = filter.find(key);
            flag != filter.end() && !flag->is_boolean()) {
            return false;
        }
    }
    const auto uris = filter.find("resourceSubscriptions");
    return uris == filter.end() ||
           (uris->is_array() && uris->size() <= max_resource_uris &&
            std::ranges::all_of(*uris, [](const Json &uri) {
                return uri.is_string() &&
                       !uri.get_ref<const std::string &>().empty();
            }));
}

inline bool valid_form_schema(const Json &schema) {
    const auto *type = read_string(schema, "type");
    const auto properties = schema.find("properties");
    return type && *type == "object" && properties != schema.end() &&
           properties->is_object();
}

inline bool valid_url_ip_literal(std::string_view address) {
    constexpr std::string_view hex = "0123456789abcdefABCDEF";
    const auto groups = [&](std::string_view part) -> std::optional<unsigned> {
        unsigned count = 0;
        while (!part.empty()) {
            const auto colon = part.find(':');
            const auto group = part.substr(0, colon);
            if (group.empty() || group.size() > 4 ||
                group.find_first_not_of(hex) != std::string_view::npos) {
                return std::nullopt;
            }
            ++count;
            if (colon == std::string_view::npos) {
                break;
            }
            part.remove_prefix(colon + 1);
            if (part.empty()) {
                return std::nullopt;
            }
        }
        return count;
    };
    const auto compressed = address.find("::");
    if (compressed == std::string_view::npos) {
        return groups(address) == 8U;
    }
    const auto before = groups(address.substr(0, compressed));
    const auto after = groups(address.substr(compressed + 2));
    return before && after && *before + *after < 8;
}

inline bool valid_url_domain(std::string_view host) {
    constexpr std::string_view alnum =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    if (host.ends_with('.')) {
        host.remove_suffix(1);
    }
    if (host.empty() || host.ends_with('.')) {
        return false;
    }
    for (;;) {
        const auto dot = host.find('.');
        const auto label = host.substr(0, dot);
        if (label.empty() || label.size() > 63 ||
            !alnum.contains(label.front()) || !alnum.contains(label.back()) ||
            label.find_first_not_of("abcdefghijklmnopqrstuvwxyz"
                                    "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") !=
                std::string_view::npos) {
            return false;
        }
        if (dot == std::string_view::npos) {
            return true;
        }
        host.remove_prefix(dot + 1);
    }
}

inline bool valid_elicitation_url(std::string_view url) {
    constexpr std::string_view scheme = "https://";
    constexpr std::string_view url_chars =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
        "-._~:/?#[]@!$&'()*+,;=%";
    if (!url.starts_with(scheme) ||
        url.find_first_not_of(url_chars) != std::string_view::npos) {
        return false;
    }
    const auto target = url.substr(scheme.size());
    const auto authority = target.substr(0, target.find_first_of("/?#"));
    const bool literal = authority.starts_with('[');
    const auto separator = authority.find(literal ? ']' : ':');
    if (literal) {
        if (separator == std::string_view::npos ||
            !valid_url_ip_literal(authority.substr(1, separator - 1))) {
            return false;
        }
    } else if (!valid_url_domain(authority.substr(0, separator))) {
        return false;
    }
    if (separator != std::string_view::npos) {
        auto port = authority.substr(separator + (literal ? 1 : 0));
        if (!literal || !port.empty()) {
            if (!port.starts_with(':')) {
                return false;
            }
            port.remove_prefix(1);
            unsigned number = 0;
            const auto [end, error] =
                std::from_chars(port.data(), port.data() + port.size(), number);
            if (error != std::errc{} || end != port.data() + port.size() ||
                number == 0 || number > 65535) {
                return false;
            }
        }
    }
    constexpr std::string_view hex = "0123456789abcdefABCDEF";
    for (auto i = url.find('%'); i != std::string_view::npos;
         i = url.find('%', i + 3)) {
        const auto escape = url.substr(i + 1, 2);
        if (escape.size() != 2 ||
            escape.find_first_not_of(hex) != std::string_view::npos) {
            return false;
        }
    }
    return true;
}

inline bool valid_sampling_content(const Json &content, bool tools) {
    const auto valid_block = [&](const Json &block) {
        const auto *type = read_string(block, "type");
        if (!type) {
            return false;
        }
        if (*type == "text") {
            return read_string(block, "text") != nullptr;
        }
        if (*type == "image" || *type == "audio") {
            return read_string(block, "data") && read_string(block, "mimeType");
        }
        if (tools && *type == "tool_use") {
            return read_string(block, "id") && read_string(block, "name") &&
                   block.contains("input") && block.at("input").is_object();
        }
        return tools && *type == "tool_result" && read_string(block, "toolUseId") &&
               block.contains("content") && block.at("content").is_array();
    };
    return content.is_array() ? std::ranges::all_of(content, valid_block)
                              : valid_block(content);
}

inline bool valid_sampling_params(const Json &params) {
    const auto messages = params.find("messages");
    const auto max_tokens = params.find("maxTokens");
    if (messages == params.end() || !messages->is_array() ||
        max_tokens == params.end() || !max_tokens->is_number_integer() ||
        *max_tokens <= 0) {
        return false;
    }
    if (const auto *context = read_string(params, "includeContext");
        params.contains("includeContext") &&
        (!context || (*context != "none" && *context != "thisServer" &&
                      *context != "allServers"))) {
        return false;
    }
    if (const auto tools = params.find("tools");
        tools != params.end() &&
        (!tools->is_array() ||
         !std::ranges::all_of(*tools, [](const Json &tool) {
             return read_string(tool, "name") && tool.contains("inputSchema") &&
                    tool.at("inputSchema").is_object();
         }))) {
        return false;
    }
    if (const auto choice = params.find("toolChoice");
        choice != params.end() && !choice->is_object()) {
        return false;
    }
    return std::ranges::all_of(*messages, [](const Json &message) {
        const auto *role = read_string(message, "role");
        const auto content = message.find("content");
        return role && (*role == "user" || *role == "assistant") &&
               content != message.end() && valid_sampling_content(*content, true);
    });
}

inline bool sampling_needs_tools(const Json &params) {
    return params.contains("tools") || params.contains("toolChoice") ||
           std::ranges::any_of(params.at("messages"), [](const Json &message) {
               return !valid_sampling_content(message.at("content"), false);
           });
}

inline bool sampling_needs_context(const Json &params) {
    const auto *context = read_string(params, "includeContext");
    return context && *context != "none";
}

inline bool valid_sampling_answer(const Json &answer, const Json &params) {
    const auto *role = read_string(answer, "role");
    const auto content = answer.find("content");
    return role && (*role == "assistant" || *role == "user") &&
           read_string(answer, "model") &&
           (!answer.contains("stopReason") || read_string(answer, "stopReason")) &&
           content != answer.end() &&
           valid_sampling_content(*content, sampling_needs_tools(params));
}

inline Json write_input_requests(InputRequired &input) {
    auto requests = Json::object();
    for (auto &form : input.forms) {
        if (form.key.empty() || form.message.empty() ||
            !valid_form_schema(form.schema) || requests.contains(form.key)) {
            throw std::invalid_argument("Invalid form elicitation");
        }
        requests[form.key] = {
            {"method", "elicitation/create"},
            {"params",
             {{"mode", "form"},
              {"message", std::move(form.message)},
              {"requestedSchema", std::move(form.schema)}}},
        };
    }
    for (auto &link : input.urls) {
        if (link.key.empty() || link.message.empty() ||
            !valid_elicitation_url(link.url) || requests.contains(link.key)) {
            throw std::invalid_argument("Invalid URL elicitation");
        }
        requests[link.key] = {
            {"method", "elicitation/create"},
            {"params",
             {{"mode", "url"},
              {"message", std::move(link.message)},
              {"url", std::move(link.url)}}},
        };
    }
    for (const auto &roots : input.roots) {
        if (roots.key.empty() || requests.contains(roots.key)) {
            throw std::invalid_argument("Invalid roots input request");
        }
        requests[roots.key] = {{"method", "roots/list"}};
    }
    for (auto &sampling : input.sampling) {
        if (sampling.key.empty() || requests.contains(sampling.key) ||
            !valid_sampling_params(sampling.params)) {
            throw std::invalid_argument("Invalid sampling input request");
        }
        requests[sampling.key] = {{"method", "sampling/createMessage"},
                                  {"params", std::move(sampling.params)}};
    }
    if (requests.empty()) {
        throw std::invalid_argument(
            "At least one input request is required");
    }
    return requests;
}

inline bool supports_elicitation(const Json *capabilities,
                                 ProtocolVersion version,
                                 std::string_view mode) {
    // The legacy reverse exchange only implements form elicitation.
    if (mode == "url" && version != ProtocolVersion::v2026_07_28) {
        return false;
    }
    const auto *elicitation = object_member(capabilities, "elicitation");
    return elicitation && ((elicitation->empty() && mode == "form") ||
                           object_member(elicitation, mode));
}

inline Json missing_input_capabilities(const Json &requests,
                                       const Json *capabilities,
                                       ProtocolVersion version) {
    auto missing = Json::object();
    for (const auto &request : requests) {
        if (request.at("method") == "sampling/createMessage") {
            const auto &params = request.at("params");
            const auto *sampling = object_member(capabilities, "sampling");
            if (!sampling) {
                missing["sampling"] = Json::object();
            }
            for (const auto &[name, needed] :
                 {std::pair{"tools", sampling_needs_tools(params)},
                  std::pair{"context", sampling_needs_context(params)}}) {
                if (needed && !object_member(sampling, name)) {
                    missing["sampling"][name] = Json::object();
                }
            }
            continue;
        }
        if (request.at("method") == "roots/list") {
            if (!object_member(capabilities, "roots")) {
                missing["roots"] = Json::object();
            }
            continue;
        }
        const auto &mode =
            request.at("params").at("mode").get_ref<const std::string &>();
        if (!supports_elicitation(capabilities, version, mode)) {
            missing["elicitation"][mode] = Json::object();
        }
    }
    return missing;
}

inline std::optional<SamplingRequest> read_sampling_request(std::string key,
                                                           const Json &request) {
    const auto *method = read_string(request, "method");
    const auto params = request.find("params");
    if (key.empty() || !method || *method != "sampling/createMessage" ||
        params == request.end() || !valid_sampling_params(*params)) {
        return std::nullopt;
    }
    return SamplingRequest{std::move(key), *params};
}

inline std::optional<RootsRequest> read_roots_request(std::string key,
                                                       const Json &request) {
    const auto *method = read_string(request, "method");
    const auto params = request.find("params");
    if (key.empty() || !method || *method != "roots/list" ||
        (params != request.end() && !params->is_object())) {
        return std::nullopt;
    }
    return RootsRequest{std::move(key)};
}

inline bool valid_root_uri(std::string_view uri) {
    if (!uri.starts_with("file://") ||
        uri.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
                              "0123456789-._~!$&'()*+,;=:@/%[]") != uri.npos) {
        return false;
    }
    uri.remove_prefix(7);
    const auto slash = uri.find('/');
    if (slash == uri.npos || (slash != 0 && !valid_url_domain(uri.substr(0, slash)))) {
        return false;
    }
    const auto path = uri.substr(slash);
    std::string decoded;
    for (std::size_t i = 0; i < path.size(); ++i) {
        auto byte = static_cast<unsigned char>(path[i]);
        if (byte == '%') {
            const auto digits = path.substr(i + 1, 2);
            unsigned value{};
            const auto [end, error] = std::from_chars(
                digits.data(), digits.data() + digits.size(), value, 16);
            if (digits.size() != 2 || error != std::errc{} ||
                end != digits.data() + digits.size() || value < 0x20 ||
                value == 0x7f || value == '/' || value == '\\' || value == '%') {
                return false;
            }
            byte = static_cast<unsigned char>(value);
            i += 2;
        }
        decoded.push_back(static_cast<char>(byte));
    }
    return !decoded.starts_with("//") && !decoded.ends_with("/.") &&
           !decoded.ends_with("/..") && !decoded.contains("/./") &&
           !decoded.contains("/../");
}

inline bool valid_roots_answer(const Json &answer) {
    const auto roots = answer.find("roots");
    return roots != answer.end() && roots->is_array() &&
           std::ranges::all_of(*roots, [](const Json &root) {
               const auto *uri = read_string(root, "uri");
               return uri && valid_root_uri(*uri) &&
                      (!root.contains("name") || read_string(root, "name"));
           });
}

inline Json write_roots_answer(std::vector<Root> roots) {
    auto entries = Json::array();
    for (auto &root : roots) {
        Json entry{{"uri", std::move(root.uri)}};
        if (root.name) {
            entry["name"] = std::move(*root.name);
        }
        entries.push_back(std::move(entry));
    }
    return {{"roots", std::move(entries)}};
}

inline std::optional<FormElicitation>
read_form_elicitation(std::string key, const Json &request) {
    const auto *method = read_string(request, "method");
    const auto params = request.find("params");
    if (key.empty() || !method || *method != "elicitation/create" ||
        params == request.end() || !params->is_object()) {
        return std::nullopt;
    }
    const auto *message = read_string(*params, "message");
    const auto mode = params->find("mode");
    const auto schema = params->find("requestedSchema");
    if (!message || schema == params->end() || !valid_form_schema(*schema) ||
        (mode != params->end() && *mode != "form")) {
        return std::nullopt;
    }
    return FormElicitation{std::move(key), *message, *schema};
}

inline std::optional<UrlElicitation> read_url_elicitation(std::string key,
                                                          const Json &request) {
    const auto *method = read_string(request, "method");
    const auto params = request.find("params");
    if (key.empty() || !method || *method != "elicitation/create" ||
        params == request.end() || !params->is_object()) {
        return std::nullopt;
    }
    const auto *mode = read_string(*params, "mode");
    const auto *message = read_string(*params, "message");
    const auto *url = read_string(*params, "url");
    if (!mode || *mode != "url" || !message || !url ||
        !valid_elicitation_url(*url)) {
        return std::nullopt;
    }
    return UrlElicitation{std::move(key), *message, *url};
}

inline bool valid_url_answer(const Json &answer) {
    const auto *action = read_string(answer, "action");
    return action &&
           (*action == "accept" || *action == "decline" ||
            *action == "cancel") &&
           !answer.contains("content");
}

inline bool form_size_within(const Json &schema, std::size_t size,
                             std::string_view minimum, std::string_view maximum) {
    const auto allows = [&](std::string_view key, auto compare) {
        const auto limit = schema.find(key);
        return limit == schema.end() ||
               (limit->is_number_integer() && *limit >= 0 &&
                compare(size, limit->get<std::uint64_t>()));
    };
    return allows(minimum, std::greater_equal{}) &&
           allows(maximum, std::less_equal{});
}

inline bool form_enum_matches(const Json &schema, const Json &value) {
    if (const auto options = schema.find("enum");
        options != schema.end() &&
        (!options->is_array() || std::ranges::find(*options, value) == options->end())) {
        return false;
    }
    for (const auto *keyword : {"oneOf", "anyOf"}) {
        if (const auto choices = schema.find(keyword); choices != schema.end()) {
            if (!choices->is_array()) {
                return false;
            }
            const auto matches = std::ranges::count_if(*choices, [&](const Json &choice) {
                const auto constant = choice.find("const");
                return constant != choice.end() && *constant == value;
            });
            if (matches == 0 || (std::string_view(keyword) == "oneOf" && matches != 1)) {
                return false;
            }
        }
    }
    return true;
}

inline bool valid_form_field(const Json &schema, const Json &value) {
    const auto *type = read_string(schema, "type");
    if (!type || !form_enum_matches(schema, value)) {
        return false;
    }
    if (*type == "boolean") {
        return value.is_boolean();
    }
    if (*type == "number" || *type == "integer") {
        if (!value.is_number()) {
            return false;
        }
        const auto number = value.get<long double>();
        if (!std::isfinite(number) ||
            (*type == "integer" && std::trunc(number) != number)) {
            return false;
        }
        const auto minimum = schema.find("minimum");
        const auto maximum = schema.find("maximum");
        return (minimum == schema.end() ||
                (minimum->is_number() && number >= minimum->get<long double>())) &&
               (maximum == schema.end() ||
                (maximum->is_number() && number <= maximum->get<long double>()));
    }
    if (*type == "string" && value.is_string()) {
        const auto &text = value.get_ref<const std::string &>();
        const auto characters = std::ranges::count_if(text, [](unsigned char byte) {
            return (byte & 0xc0) != 0x80;
        });
        return form_size_within(schema, static_cast<std::size_t>(characters),
                                "minLength", "maxLength");
    }
    if (*type == "array" && value.is_array()) {
        const auto items = schema.find("items");
        return items != schema.end() && items->is_object() &&
               form_size_within(schema, value.size(), "minItems", "maxItems") &&
               std::ranges::all_of(value, [&](const Json &item) {
                   return item.is_string() && form_enum_matches(*items, item);
               });
    }
    return false;
}

inline bool valid_form_answer(const Json &answer, const Json &schema) {
    const auto *action = read_string(answer, "action");
    const auto content = answer.find("content");
    if (!action || (content != answer.end() && !content->is_object())) {
        return false;
    }
    if (*action != "accept") {
        return *action == "decline" || *action == "cancel";
    }
    if (content == answer.end() || !valid_form_schema(schema)) {
        return false;
    }
    const auto required = schema.find("required");
    if (required != schema.end() &&
        (!required->is_array() ||
         !std::ranges::all_of(*required, [&](const Json &key) {
             return key.is_string() &&
                    content->contains(key.get_ref<const std::string &>());
         }))) {
        return false;
    }
    const auto &properties = schema.at("properties");
    for (const auto &[name, value] : content->items()) {
        const auto property = properties.find(name);
        if (property == properties.end()) {
            if (schema.value("additionalProperties", Json(true)) == false) {
                return false;
            }
        } else if (!valid_form_field(*property, value)) {
            return false;
        }
    }
    return true;
}

inline Json write_elicitation_answer(ElicitationAnswer answer) {
    using Action = ElicitationAnswer::Action;
    Json result;
    switch (answer.action) {
    case Action::Accept:
        result["action"] = "accept";
        if (answer.content) {
            result["content"] = std::move(*answer.content);
        }
        break;
    case Action::Decline:
        result["action"] = "decline";
        break;
    case Action::Cancel:
        result["action"] = "cancel";
        break;
    }
    return result;
}

inline bool valid_input_answer(const Json &request, const Json &answer) {
    const auto &method = request.at("method");
    if (method == "roots/list") {
        return valid_roots_answer(answer);
    }
    const auto &params = request.at("params");
    if (method == "sampling/createMessage") {
        return valid_sampling_answer(answer, params);
    }
    const auto *mode = read_string(params, "mode");
    return mode && *mode == "url"
               ? valid_url_answer(answer)
               : valid_form_answer(answer, params.at("requestedSchema"));
}

inline bool valid_task(const Json &value, bool detailed) {
    const auto *id = read_string(value, "taskId");
    const auto *status = read_string(value, "status");
    const auto ttl = value.find("ttlMs");
    if ((id == nullptr) || id->empty() || (status == nullptr) ||
        (read_string(value, "createdAt") == nullptr) ||
        (read_string(value, "lastUpdatedAt") == nullptr) ||
        ttl == value.end() ||
        !(ttl->is_null() || (ttl->is_number_integer() && *ttl >= 0))) {
        return false;
    }
    if (*status == "working" || *status == "cancelled") {
        return true;
    }
    if (*status == "completed") {
        return !detailed ||
               (value.contains("result") && value.at("result").is_object());
    }
    if (*status == "failed") {
        return !detailed ||
               (value.contains("error") && value.at("error").is_object());
    }
    if (*status == "input_required") {
        return !detailed || (value.contains("inputRequests") &&
                             value.at("inputRequests").is_object());
    }
    return false;
}

inline Json task_capabilities() {
    return {{"extensions", {{tasks_extension, Json::object()}}}};
}

inline Json supported_versions() {
    return Json::array({
        protocol_version_name(ProtocolVersion::v2026_07_28),
        protocol_version_name(ProtocolVersion::v2025_11_25),
    });
}

inline Json catalog_metadata(Json metadata) {
    if (!metadata.is_object()) {
        return Json::object();
    }
    for (const auto key :
         {"progressToken", "traceparent", "tracestate", "baggage"}) {
        metadata.erase(key);
    }
    metadata.erase(std::string(log_level_key));
    return metadata;
}

inline bool reserved_meta_key(std::string_view key) {
    if (key == "progressToken" || key == "traceparent" ||
        key == "tracestate" || key == "baggage") {
        return true;
    }
    const auto slash = key.find('/');
    if (slash == std::string_view::npos) {
        return false;
    }
    auto prefix = key.substr(0, slash);
    const auto dot = prefix.find('.');
    if (dot == std::string_view::npos) {
        return false;
    }
    prefix.remove_prefix(dot + 1);
    const auto label = prefix.substr(0, prefix.find('.'));
    return label == "modelcontextprotocol" || label == "mcp";
}

inline Json application_metadata(const Json &meta) {
    auto result = Json::object();
    for (const auto &[key, value] : meta.items()) {
        if (!reserved_meta_key(key)) {
            result.emplace(key, value);
        }
    }
    return result;
}

struct InitializeResult {
    ProtocolVersion version;
    ServerCapabilities capabilities;
    Implementation server;
    // Absent and empty are distinct. The reader borrows the parsed result.
    std::optional<std::string_view> instructions{};
    // Application _meta, written only. Null when absent.
    const Json *meta = nullptr;
};

// Absent: nullopt inside the outer optional. Malformed: outer nullopt.
inline std::optional<std::optional<std::string_view>>
read_instructions(const Json &result) {
    const auto field = result.find("instructions");
    if (field == result.end()) {
        return std::optional<std::string_view>{};
    }
    if (!field->is_string()) {
        return std::nullopt;
    }
    return std::optional<std::string_view>{
        field->get_ref<const std::string &>()};
}

inline std::optional<InitializeResult>
read_initialize_result(const Json &wire) {
    const auto *advertised = read_string(wire, "protocolVersion");
    const auto version = (advertised != nullptr)
                             ? parse_protocol_version(*advertised)
                             : std::nullopt;
    const auto capabilities = wire.find("capabilities");
    const auto server = wire.find("serverInfo");
    if (version != ProtocolVersion::v2025_11_25 || capabilities == wire.end() ||
        !capabilities->is_object() || server == wire.end()) {
        return std::nullopt;
    }
    const auto implementation = read_implementation(*server);
    const auto instructions = read_instructions(wire);
    if (!implementation || !instructions ||
        !optional_object_member(wire, "_meta")) {
        return std::nullopt;
    }

    const auto resources = capabilities->find("resources");
    if (resources != capabilities->end() && !resources->is_object()) {
        return std::nullopt;
    }
    const auto completions = capabilities->find("completions");
    if (completions != capabilities->end() && !completions->is_object()) {
        return std::nullopt;
    }
    const auto prompts = capabilities->find("prompts");
    if (prompts != capabilities->end() && !prompts->is_object()) {
        return std::nullopt;
    }
    const auto logging = capabilities->find("logging");
    if (logging != capabilities->end() && !logging->is_object()) {
        return std::nullopt;
    }
    bool resource_subscriptions = false;
    if (resources != capabilities->end()) {
        if (const auto flag = resources->find("subscribe"); flag != resources->end()) {
            if (!flag->is_boolean()) {
                return std::nullopt;
            }
            resource_subscriptions = flag->get<bool>();
        }
    }
    std::optional<InitializeResult> result(std::in_place);
    result->version = *version;
    result->server = *implementation;
    result->instructions = *instructions;
    auto &offered = result->capabilities;
    offered.resources = resources != capabilities->end();
    offered.prompts = prompts != capabilities->end();
    offered.completions = completions != capabilities->end();
    offered.logging = logging != capabilities->end();
    offered.resource_subscriptions = resource_subscriptions;
    if (const auto tools = capabilities->find("tools");
        tools != capabilities->end()) {
        if (!tools->is_object()) {
            return std::nullopt;
        }
        auto &settings = offered.tools.emplace();
        if (const auto changed = tools->find("listChanged");
            changed != tools->end()) {
            if (!changed->is_boolean()) {
                return std::nullopt;
            }
            settings.list_changed = changed->get<bool>();
        }
    }
    return result;
}

inline Json write_result(const InitializeResult &result) {
    auto capabilities = Json::object();
    if (result.capabilities.completions) {
        capabilities.emplace("completions", Json::object());
    }
    if (result.capabilities.prompts) {
        capabilities.emplace("prompts", Json::object());
    }
    if (result.capabilities.resources) {
        auto &resources = capabilities["resources"] = Json::object();
        if (result.capabilities.resource_subscriptions) {
            resources["subscribe"] = true;
        }
    }
    if (result.capabilities.logging) {
        capabilities.emplace("logging", Json::object());
    }
    if (const auto &tools = result.capabilities.tools) {
        auto advertised = Json::object();
        if (tools->list_changed) {
            advertised.emplace("listChanged", *tools->list_changed);
        }
        capabilities.emplace("tools", std::move(advertised));
    }
    Json wire{
        {"protocolVersion", protocol_version_name(result.version)},
        {"capabilities", std::move(capabilities)},
        {"serverInfo", write_implementation(result.server)},
    };
    if (result.instructions) {
        wire.emplace("instructions", *result.instructions);
    }
    if (result.meta != nullptr) {
        wire.emplace("_meta", *result.meta);
    }
    return wire;
}

// The common modern envelope (resultType, cache hints and _meta serverInfo)
// is added by the shared success path of the server.
struct DiscoverResult {
    Json capabilities;
    std::optional<std::string_view> instructions{};
    // Application _meta; the server adds serverInfo to the same object.
    const Json *meta = nullptr;
};

inline Json write_result(DiscoverResult result) {
    Json wire{
        {"supportedVersions", supported_versions()},
        {"capabilities", std::move(result.capabilities)},
    };
    if (result.instructions) {
        wire.emplace("instructions", *result.instructions);
    }
    if (result.meta != nullptr) {
        wire.emplace("_meta", *result.meta);
    }
    return wire;
}

// Borrowed fields of a validated MCP 2026-07-28 discovery result.
struct DiscoveredServer {
    const Json *capabilities = nullptr;
    std::optional<std::string_view> instructions{};
    // Null when the optional serverInfo metadata was omitted.
    const Json *server_info = nullptr;
};

// _meta is a ResultMetaObject. A present serverInfo must be an Implementation.
inline std::optional<const Json *> read_result_server_info(const Json &result) {
    const auto meta = result.find("_meta");
    if (meta == result.end()) {
        return static_cast<const Json *>(nullptr);
    }
    if (!meta->is_object()) {
        return std::nullopt;
    }
    const auto info = meta->find(server_info_key);
    if (info == meta->end()) {
        return static_cast<const Json *>(nullptr);
    }
    if (!read_implementation(*info)) {
        return std::nullopt;
    }
    return &*info;
}

inline std::optional<DiscoveredServer>
read_discover_result(const Json &result) {
    const auto type = result.find("resultType");
    const auto versions = result.find("supportedVersions");
    const auto caps = result.find("capabilities");
    if (!result.is_object() || type == result.end() || *type != "complete" ||
        versions == result.end() || !versions->is_array() ||
        std::ranges::none_of(*versions,
                             [](const Json &item) {
                                 return item.is_string() &&
                                        item.get_ref<const std::string &>() ==
                                            protocol_version_name(
                                                ProtocolVersion::v2026_07_28);
                             }) ||
        caps == result.end() || !caps->is_object()) {
        return std::nullopt;
    }
    for (const std::string_view key :
         {"tools", "resources", "prompts", "logging", "completions"}) {
        if (!optional_object_member(*caps, key)) {
            return std::nullopt;
        }
    }
    const auto instructions = read_instructions(result);
    const auto server_info = read_result_server_info(result);
    if (!instructions || !server_info) {
        return std::nullopt;
    }
    return DiscoveredServer{.capabilities = &*caps,
                            .instructions = *instructions,
                            .server_info = *server_info};
}

struct ToolDescriptor {
    std::string name;
    std::string description;
    std::optional<std::string> title;
    Json input_schema;
    std::optional<Json> output_schema;
    ToolAnnotations annotations;
    std::vector<Icon> icons;
    std::optional<Json> metadata;
    bool legacy_value_envelope = false;
    std::optional<Json> raw_legacy_schema;
};

inline Json write_tool(const ToolDescriptor &tool, ProtocolVersion version) {
    Json result{
        {"name", tool.name},
        {"description", tool.description},
        {"inputSchema", tool.input_schema},
    };
    if (tool.title) {
        result.emplace("title", *tool.title);
    }
    if (!tool.icons.empty()) {
        result.emplace("icons", write_icons(tool.icons));
    }
    if (tool.metadata) {
        result.emplace("_meta", *tool.metadata);
    }
    if (tool.output_schema) {
        const auto &schema = *tool.output_schema;
        if (tool.raw_legacy_schema && version == ProtocolVersion::v2025_11_25) {
            result.emplace("outputSchema", *tool.raw_legacy_schema);
        } else if (tool.legacy_value_envelope &&
                   version == ProtocolVersion::v2026_07_28) {
            auto projected = schema.at("properties").at("value");
            if (projected.is_boolean()) {
                projected = projected.get<bool>()
                                ? Json::object()
                                : Json{{"not", Json::object()}};
            }
            if (schema.contains("$defs")) {
                projected.get_ref<Json::object_t &>().insert_or_assign(
                    "$defs", schema.at("$defs"));
            }
            result.emplace("outputSchema", std::move(projected));
        } else {
            result.emplace("outputSchema", schema);
        }
    }

    auto annotations = Json::object();
    const auto &hints = tool.annotations;
    if (hints.title) {
        annotations.emplace("title", *hints.title);
    }
    if (hints.read_only) {
        annotations.emplace("readOnlyHint", *hints.read_only);
    }
    if (hints.destructive) {
        annotations.emplace("destructiveHint", *hints.destructive);
    }
    if (hints.idempotent) {
        annotations.emplace("idempotentHint", *hints.idempotent);
    }
    if (hints.open_world) {
        annotations.emplace("openWorldHint", *hints.open_world);
    }
    if (!annotations.empty()) {
        result.emplace("annotations", std::move(annotations));
    }
    return result;
}

struct ListToolsRequest {
    std::optional<std::string_view> cursor;
};

inline std::optional<ListToolsRequest> read_list_tools(const Json &params) {
    if (!params.contains("cursor")) {
        return ListToolsRequest{};
    }
    if (const auto *cursor = read_string(params, "cursor")) {
        return ListToolsRequest{*cursor};
    }
    return std::nullopt;
}

inline Json write_params(const ListToolsRequest &request) {
    if (request.cursor) {
        return {{"cursor", *request.cursor}};
    }
    return Json::object();
}

struct ListedTool {
    std::string_view name;
    // This view borrows the parsed message for the duration of dispatch.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members)
    const Json &descriptor;
};

inline std::optional<ListedTool> read_listed_tool(const Json &descriptor) {
    const auto *name = read_string(descriptor, "name");
    const auto input = descriptor.find("inputSchema");
    const auto output = descriptor.find("outputSchema");
    if ((name == nullptr) || input == descriptor.end() || !input->is_object() ||
        (output != descriptor.end() && !output->is_object()) ||
        (descriptor.contains("title") &&
         (read_string(descriptor, "title") == nullptr)) ||
        (descriptor.contains("description") &&
         (read_string(descriptor, "description") == nullptr)) ||
        !optional_object_member(descriptor, "annotations") ||
        !optional_object_member(descriptor, "_meta")) {
        return std::nullopt;
    }
    return ListedTool{.name = *name, .descriptor = descriptor};
}

struct ListToolsPageView {
    // This view borrows the parsed message for the duration of dispatch.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members)
    const Json &tools;
    std::optional<std::string_view> next_cursor;
};

inline std::optional<ListToolsPageView>
read_list_tools_result(const Json &result) {
    const auto tools = result.find("tools");
    const auto *next = read_string(result, "nextCursor");
    if (tools == result.end() || !tools->is_array() ||
        (result.contains("nextCursor") && (next == nullptr)) ||
        !optional_object_member(result, "_meta")) {
        return std::nullopt;
    }
    return ListToolsPageView{
        .tools = *tools,
        .next_cursor = (next != nullptr)
                           ? std::optional<std::string_view>(*next)
                           : std::nullopt,
    };
}

struct ListToolsResult {
    std::vector<std::reference_wrapper<const ToolDescriptor>> tools;
};

inline Json write_result(const ListToolsResult &result,
                         ProtocolVersion version = default_protocol_version) {
    auto tools = Json::array();
    for (const auto &tool : result.tools) {
        tools.push_back(write_tool(tool.get(), version));
    }
    return {{"tools", std::move(tools)}};
}

inline constexpr std::size_t max_completion_values = 100;

inline Json write_params(const CompletionRequest &request) {
    const auto ref = std::visit(
        [](const auto &reference) -> Json {
            if constexpr (std::is_same_v<std::decay_t<decltype(reference)>,
                                         PromptReference>) {
                return {{"type", "ref/prompt"}, {"name", reference.name}};
            } else {
                return {{"type", "ref/resource"}, {"uri", reference.uri}};
            }
        },
        request.reference);
    Json params{
        {"ref", ref},
        {"argument", {{"name", request.argument}, {"value", request.value}}}};
    if (!request.context.empty()) {
        params["context"] = {{"arguments", request.context}};
    }
    return params;
}

inline std::optional<CompletionRequest>
read_completion_request(const Json &params) {
    const auto ref = params.find("ref");
    const auto argument = params.find("argument");
    if (ref == params.end() || argument == params.end() ||
        !optional_object_member(params, "context") ||
        !optional_object_member(params, "_meta")) {
        return std::nullopt;
    }
    const auto *type = read_string(*ref, "type");
    const auto *name = read_string(*argument, "name");
    const auto *value = read_string(*argument, "value");
    if (!type || !name || name->empty() || !value) {
        return std::nullopt;
    }
    CompletionReference reference;
    if (*type == "ref/prompt") {
        const auto *target = read_string(*ref, "name");
        if (!target || target->empty()) {
            return std::nullopt;
        }
        reference = PromptReference{*target};
    } else if (*type == "ref/resource") {
        const auto *target = read_string(*ref, "uri");
        if (!target || target->empty()) {
            return std::nullopt;
        }
        reference = ResourceTemplateReference{*target};
    } else {
        return std::nullopt;
    }
    CompletionRequest result{std::move(reference), *name, *value, {}};
    if (const auto context = params.find("context"); context != params.end()) {
        if (const auto arguments = context->find("arguments");
            arguments != context->end()) {
            if (!arguments->is_object()) {
                return std::nullopt;
            }
            for (const auto &[key, item] : arguments->items()) {
                if (!item.is_string()) {
                    return std::nullopt;
                }
                result.context.emplace(key,
                                       item.get_ref<const std::string &>());
            }
        }
    }
    return result;
}

inline Json write_completion_result(CompletionResult result) {
    const auto count = result.values.size();
    if (result.total && *result.total < count) {
        throw std::invalid_argument(
            "Completion total is smaller than the result");
    }
    if (count > max_completion_values) {
        result.values.resize(max_completion_values);
        result.total = result.total.value_or(count);
        result.has_more = true;
    }
    Json response{{"values", std::move(result.values)}};
    if (result.total) {
        response["total"] = *result.total;
    }
    if (result.has_more) {
        response["hasMore"] = *result.has_more;
    }
    return {{"completion", std::move(response)}};
}

inline std::optional<CompletionResult>
read_completion_result(const Json &result) {
    const auto completion = result.find("completion");
    if (completion == result.end() || !completion->is_object()) {
        return std::nullopt;
    }
    const auto values = completion->find("values");
    if (values == completion->end() || !values->is_array() ||
        values->size() > max_completion_values ||
        !std::ranges::all_of(
            *values, [](const Json &value) { return value.is_string(); })) {
        return std::nullopt;
    }
    CompletionResult parsed{.values = values->get<std::vector<std::string>>()};
    if (const auto total = completion->find("total");
        total != completion->end()) {
        if (!total->is_number_integer() ||
            (!total->is_number_unsigned() && total->get<std::int64_t>() < 0) ||
            total->get<std::uint64_t>() < values->size() ||
            total->get<std::uint64_t>() >
                std::numeric_limits<std::size_t>::max()) {
            return std::nullopt;
        }
        parsed.total = total->get<std::size_t>();
    }
    if (const auto more = completion->find("hasMore");
        more != completion->end()) {
        if (!more->is_boolean()) {
            return std::nullopt;
        }
        parsed.has_more = more->get<bool>();
    }
    return parsed;
}

inline void write_meta(Json &object, const std::optional<Json> &meta) {
    if (!meta) {
        return;
    }
    if (!meta->is_object()) {
        throw std::invalid_argument("Content _meta must be an object");
    }
    object.emplace("_meta", *meta);
}

inline Json with_content_metadata(Json object,
                                  const ContentMetadata &metadata) {
    write_meta(object, metadata.meta);
    if (metadata.annotations) {
        const auto &annotations = *metadata.annotations;
        auto fields = Json::object();
        if (annotations.audience) {
            auto audience = Json::array();
            for (auto role : *annotations.audience) {
                audience.push_back(role == ContentRole::user ? "user"
                                                             : "assistant");
            }
            fields.emplace("audience", std::move(audience));
        }
        if (annotations.priority) {
            const auto value = *annotations.priority;
            if (!std::isfinite(value) || value < 0 || value > 1) {
                throw std::invalid_argument(
                    "Content priority must be between 0 and 1");
            }
            fields.emplace("priority", value);
        }
        if (annotations.last_modified) {
            fields.emplace("lastModified", *annotations.last_modified);
        }
        object.emplace("annotations", std::move(fields));
    }
    return object;
}

inline Json write_content(const TextContent &content) {
    return with_content_metadata({{"type", "text"}, {"text", content.text}},
                                 content.metadata);
}

inline Json write_content(const ImageContent &content) {
    return with_content_metadata(
        {
            {"type", "image"},
            {"data", content.data},
            {"mimeType", content.mime_type},
        },
        content.metadata);
}

inline Json write_content(const AudioContent &content) {
    return with_content_metadata(
        {
            {"type", "audio"},
            {"data", content.data},
            {"mimeType", content.mime_type},
        },
        content.metadata);
}

inline Json write_content(const ResourceLink &link) {
    Json result{
        {"type", "resource_link"},
        {"uri", link.uri},
        {"name", link.name},
    };
    if (link.title) {
        result.emplace("title", *link.title);
    }
    if (link.description) {
        result.emplace("description", *link.description);
    }
    if (link.mime_type) {
        result.emplace("mimeType", *link.mime_type);
    }
    if (link.size) {
        result.emplace("size", *link.size);
    }
    if (link.icons) {
        result.emplace("icons", write_icons(*link.icons));
    }
    return with_content_metadata(std::move(result), link.metadata);
}

inline Json write_resource_contents(const ResourceContents &contents) {
    return std::visit(
        [](const auto &content) {
            Json result{{"uri", content.uri}};
            if constexpr (std::is_same_v<std::decay_t<decltype(content)>,
                                         TextResourceContents>) {
                result.emplace("text", content.text);
            } else {
                result.emplace("blob", content.blob);
            }
            if (content.mime_type) {
                result.emplace("mimeType", *content.mime_type);
            }
            write_meta(result, content.meta);
            return result;
        },
        contents);
}

inline Json write_content(const EmbeddedResource &embedded) {
    auto resource = write_resource_contents(embedded.resource);
    return with_content_metadata(
        {{"type", "resource"}, {"resource", std::move(resource)}},
        embedded.metadata);
}

inline Json write_content(const Content &content) {
    return std::visit([](const auto &value) { return write_content(value); },
                      content);
}

struct CallToolRequest {
    std::string_view name;
    // This view borrows the parsed message for the duration of dispatch.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members)
    const Json &arguments;
    const Json *metadata;
};

inline std::optional<CallToolRequest> read_call_tool(const Json &params) {
    const auto *name = read_string(params, "name");
    const auto args = params.find("arguments");
    const auto meta = params.find("_meta");
    if ((name == nullptr) || (meta != params.end() && !meta->is_object()) ||
        (args != params.end() && !args->is_object())) {
        return std::nullopt;
    }
    return CallToolRequest{
        .name = *name,
        .arguments = args == params.end() ? empty_object() : *args,
        .metadata = meta == params.end() ? nullptr : &*meta,
    };
}

struct ToolCallSuccess {};
struct ToolCallFailure {
    std::string_view message;
};
enum class InvalidToolCallResult : unsigned char { envelope, content };
using CallToolResult =
    std::variant<ToolCallSuccess, ToolCallFailure, InvalidToolCallResult>;

inline bool valid_non_text_content(const Json &item, std::string_view type) {
    if (type == "image" || type == "audio") {
        return (read_string(item, "data") != nullptr) &&
               (read_string(item, "mimeType") != nullptr);
    }
    if (type == "resource_link") {
        return (read_string(item, "uri") != nullptr) &&
               (read_string(item, "name") != nullptr);
    }
    if (type == "resource") {
        const auto resource = item.find("resource");
        return resource != item.end() && resource->is_object() &&
               (read_string(*resource, "uri") != nullptr) &&
               optional_object_member(*resource, "_meta") &&
               (!resource->contains("mimeType") ||
                (read_string(*resource, "mimeType") != nullptr)) &&
               ((read_string(*resource, "text") != nullptr) ||
                (read_string(*resource, "blob") != nullptr));
    }
    return true; // Unknown content types remain available to dynamic clients.
}

inline CallToolResult
read_call_tool_result(const Json &result,
                      ProtocolVersion version = default_protocol_version) {
    const auto content = result.find("content");
    const auto failure = result.find("isError");
    const auto structured = result.find("structuredContent");
    if (content == result.end() || !content->is_array() ||
        !optional_object_member(result, "_meta") ||
        (failure != result.end() && !failure->is_boolean()) ||
        (version == ProtocolVersion::v2025_11_25 &&
         structured != result.end() && !structured->is_object())) {
        return InvalidToolCallResult::envelope;
    }

    std::optional<std::string_view> error_text;
    const bool failed = failure != result.end() && failure->get<bool>();
    for (const auto &item : *content) {
        const auto *type = read_string(item, "type");
        if (type == nullptr) {
            return InvalidToolCallResult::content;
        }
        if ((*type == "text" || *type == "image" || *type == "audio" ||
             *type == "resource_link" || *type == "resource") &&
            (!optional_object_member(item, "_meta") ||
             !optional_object_member(item, "annotations"))) {
            return InvalidToolCallResult::content;
        }

        if (*type != "text" && !valid_non_text_content(item, *type)) {
            return InvalidToolCallResult::content;
        }
        if (*type == "text" || (failed && !error_text)) {
            const auto *text = read_string(item, "text");
            if (*type == "text" && (text == nullptr)) {
                return InvalidToolCallResult::content;
            }
            if ((text != nullptr) && !error_text) {
                error_text = *text;
            }
        }
    }
    if (failed) {
        return ToolCallFailure{error_text.value_or("Remote tool failed")};
    }
    return ToolCallSuccess{};
}

} // namespace mcp::detail::protocol
