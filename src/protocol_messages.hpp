#pragma once

#include <mcp/server.hpp>

#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace mcp::detail::protocol {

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

inline SerializedResponse serialize_response(const Json &response) {
    try {
        return {.text = response.dump()};
    } catch (const Json::type_error &) {
        // Request IDs come from validated wire messages. Retain the ID and
        // keep the serializer diagnostic out of the response.
        return {
            .text = rpc_error(response.at("id"), error_code::internal_error,
                              "Could not serialize MCP response")
                        .dump(),
            .fallback = true,
        };
    }
}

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
    unknown,
};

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

struct Implementation {
    std::string_view name;
    std::string_view version;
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
};
struct InitializeRequest {
    std::string_view requested_version;
    ClientCapabilities capabilities;
    Implementation client;
};

inline std::optional<Implementation> read_implementation(const Json &object) {
    const auto *name = read_string(object, "name");
    const auto *version = read_string(object, "version");
    if ((name == nullptr) || (version == nullptr)) {
        return std::nullopt;
    }
    return Implementation{.name = *name, .version = *version};
}

inline Json write_implementation(const Implementation &implementation) {
    return {{"name", implementation.name}, {"version", implementation.version}};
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

inline bool supports_tasks(const Json &capabilities) {
    const auto extensions = capabilities.find("extensions");
    return extensions != capabilities.end() && extensions->is_object() &&
           extensions->contains(tasks_extension) &&
           extensions->at(tasks_extension).is_object();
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

inline bool reserved_meta_key(std::string_view key) {
    if (key == "progressToken") {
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
};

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
    if (!implementation) {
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
    ServerCapabilities offered{
        .tools = std::nullopt,
        .resources = resources != capabilities->end(),
        .prompts = prompts != capabilities->end(),
        .completions = completions != capabilities->end(),
    };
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
    return InitializeResult{
        .version = *version,
        .capabilities = offered,
        .server = *implementation,
    };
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
        capabilities.emplace("resources", Json::object());
    }
    if (const auto &tools = result.capabilities.tools) {
        auto advertised = Json::object();
        if (tools->list_changed) {
            advertised.emplace("listChanged", *tools->list_changed);
        }
        capabilities.emplace("tools", std::move(advertised));
    }
    return {
        {"protocolVersion", protocol_version_name(result.version)},
        {"capabilities", std::move(capabilities)},
        {"serverInfo", write_implementation(result.server)},
    };
}

struct ToolDescriptor {
    std::string name;
    std::string description;
    std::optional<std::string> title;
    Json input_schema;
    std::optional<Json> output_schema;
    ToolAnnotations annotations;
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

inline bool optional_object_member(const Json &object, std::string_view key) {
    const auto member = object.find(key);
    return member == object.end() || member->is_object();
}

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
        auto icons = Json::array();
        for (const auto &icon : *link.icons) {
            icons.push_back(write_icon(icon));
        }
        result.emplace("icons", std::move(icons));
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
        (args != params.end() && !args->is_object()) ||
        params.contains("task")) {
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
