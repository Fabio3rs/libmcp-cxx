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

inline std::optional<RequestId> read_id(const Json& value) {
    if (value.is_string()) return value.get_ref<const std::string&>();
    if (value.is_number_unsigned()) return value.get<std::uint64_t>();
    if (value.is_number_integer()) return value.get<std::int64_t>();
    return std::nullopt;
}

inline Json write_id(const RequestId& id) {
    return std::visit([](auto value) { return Json(value); }, id);
}

inline bool matches_numeric_id(const RequestId& id, std::uint64_t expected) {
    return std::visit([expected](auto value) {
        if constexpr (std::is_integral_v<decltype(value)>) return std::cmp_equal(value, expected);
        else return false;
    }, id);
}

inline Json write_request(const RequestId& id, std::string_view method, Json params) {
    return {{"jsonrpc", "2.0"}, {"id", write_id(id)}, {"method", method}, {"params", std::move(params)}};
}

inline Json write_notification(std::string_view method) {
    return {{"jsonrpc", "2.0"}, {"method", method}};
}

inline Json write_success(const RequestId& id, Json result) {
    return {{"jsonrpc", "2.0"}, {"id", write_id(id)}, {"result", std::move(result)}};
}

struct SerializedResponse {
    std::string text;
    bool fallback = false;
};

inline SerializedResponse serialize_response(const Json& response) {
    try {
        return {response.dump()};
    } catch (const Json::type_error&) {
        // Request IDs come from validated wire messages. Retain the ID and
        // keep the serializer diagnostic out of the response.
        return {rpc_error(response.at("id"), -32603, "Could not serialize MCP response").dump(), true};
    }
}

enum class Method { ping, initialize, initialized, list_tools, call_tool, unknown };

inline Method read_method(std::string_view name) {
    if (name == "ping") return Method::ping;
    if (name == "initialize") return Method::initialize;
    if (name == "notifications/initialized") return Method::initialized;
    if (name == "tools/list") return Method::list_tools;
    if (name == "tools/call") return Method::call_tool;
    return Method::unknown;
}

struct Operation {
    Method method;
    std::string_view name;
    const Json& params;
};

struct Request { RequestId id; Operation operation; };
struct Notification { Operation operation; };
struct RemoteRpcError { std::int64_t code; std::string_view message; const Json* data; };
struct InvalidResponse {};
struct Response {
    RequestId id;
    std::variant<std::reference_wrapper<const Json>, RemoteRpcError, InvalidResponse> payload;
};
struct RpcError { std::optional<RequestId> id; int code; std::string_view message; };

using Incoming = std::variant<Request, Notification, Response, RpcError>;

inline const Json& empty_object() {
    static const Json value = Json::object();
    return value;
}

inline const std::string* read_string(const Json& object, std::string_view key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) return nullptr;
    return &it->get_ref<const std::string&>();
}

inline Response read_response(const RequestId& id, const Json& payload, bool is_error) {
    if (!payload.is_object()) return {id, InvalidResponse{}};
    if (!is_error) return {id, std::cref(payload)};

    const auto* message = read_string(payload, "message");
    const auto code = payload.find("code");
    if (!message || code == payload.end() || !code->is_number_integer() ||
        (code->is_number_unsigned() && code->get<std::uint64_t>() >
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())))
        return {id, InvalidResponse{}};
    const auto data = payload.find("data");
    return {id, RemoteRpcError{code->get<std::int64_t>(), *message, data == payload.end() ? nullptr : &*data}};
}

// Views borrow from the parsed envelope for the duration of dispatch.
inline Incoming read_envelope(const Json& wire) {
    const bool has_id = wire.contains("id");
    const auto id = has_id ? read_id(wire["id"]) : std::nullopt;
    if (!wire.is_object() || !wire.contains("jsonrpc") || wire["jsonrpc"] != "2.0")
        return RpcError{id, -32600, "Invalid JSON-RPC envelope"};

    const bool has_result = wire.contains("result");
    const bool has_error = wire.contains("error");
    if (!wire.contains("method") && id && has_result != has_error)
        return read_response(*id, wire[has_error ? "error" : "result"], has_error);
    if (!wire.contains("method") || !wire["method"].is_string() ||
        (has_id && !id) || has_result || has_error)
        return RpcError{id, -32600, "Invalid JSON-RPC request"};

    const std::string_view name = wire["method"].get_ref<const std::string&>();
    const Operation operation{read_method(name), name, wire.contains("params") ? wire["params"] : empty_object()};
    if (id) return Request{*id, operation};
    return Notification{operation};
}

struct Implementation { std::string_view name; std::string_view version; };
struct ClientCapabilities { const Json& advertised; };
struct ToolsCapability { std::optional<bool> list_changed; };
struct ServerCapabilities { std::optional<ToolsCapability> tools; };
struct InitializeRequest {
    std::string_view requested_version;
    ClientCapabilities capabilities;
    Implementation client;
};

inline std::optional<Implementation> read_implementation(const Json& object) {
    const auto* name = read_string(object, "name");
    const auto* version = read_string(object, "version");
    if (!name || !version) return std::nullopt;
    return Implementation{*name, *version};
}

inline Json write_implementation(const Implementation& implementation) {
    return {{"name", implementation.name}, {"version", implementation.version}};
}

inline std::optional<InitializeRequest> read_initialize(const Json& params) {
    const auto* version = read_string(params, "protocolVersion");
    const auto capabilities = params.find("capabilities");
    const auto client = params.find("clientInfo");
    if (!version || capabilities == params.end() || !capabilities->is_object() ||
        client == params.end() || !client->is_object()) return std::nullopt;
    const auto implementation = read_implementation(*client);
    if (!implementation) return std::nullopt;
    return InitializeRequest{*version, {*capabilities}, *implementation};
}

inline Json write_params(const InitializeRequest& request) {
    return {{"protocolVersion", request.requested_version},
            {"capabilities", request.capabilities.advertised},
            {"clientInfo", write_implementation(request.client)}};
}

struct InitializeResult {
    ProtocolVersion version;
    ServerCapabilities capabilities;
    Implementation server;
};

inline std::optional<InitializeResult> read_initialize_result(const Json& wire) {
    const auto* advertised = read_string(wire, "protocolVersion");
    const auto version = advertised ? parse_protocol_version(*advertised) : std::nullopt;
    const auto capabilities = wire.find("capabilities");
    const auto server = wire.find("serverInfo");
    if (!version || capabilities == wire.end() || !capabilities->is_object() || server == wire.end())
        return std::nullopt;
    const auto implementation = read_implementation(*server);
    if (!implementation) return std::nullopt;

    const auto tools = capabilities->find("tools");
    if (tools == capabilities->end()) return InitializeResult{*version, {}, *implementation};
    if (!tools->is_object()) return std::nullopt;

    const auto changed = tools->find("listChanged");
    if (changed == tools->end()) return InitializeResult{*version, {ToolsCapability{}}, *implementation};
    if (!changed->is_boolean()) return std::nullopt;
    return InitializeResult{*version, {ToolsCapability{changed->get<bool>()}}, *implementation};
}

inline Json write_result(const InitializeResult& result) {
    auto capabilities = Json::object();
    if (const auto& tools = result.capabilities.tools) {
        auto advertised = Json::object();
        if (tools->list_changed) advertised["listChanged"] = *tools->list_changed;
        capabilities["tools"] = std::move(advertised);
    }
    return {{"protocolVersion", protocol_version_name(result.version)},
            {"capabilities", std::move(capabilities)},
            {"serverInfo", write_implementation(result.server)}};
}

struct ToolDescriptor {
    std::string name;
    std::string description;
    std::optional<std::string> title;
    Json input_schema;
    std::optional<Json> output_schema;
    ToolAnnotations annotations;
};

inline Json write_tool(const ToolDescriptor& tool) {
    Json result{{"name", tool.name}, {"description", tool.description}, {"inputSchema", tool.input_schema}};
    if (tool.title) result["title"] = *tool.title;
    if (tool.output_schema) result["outputSchema"] = *tool.output_schema;

    auto annotations = Json::object();
    const auto& hints = tool.annotations;
    if (hints.title) annotations["title"] = *hints.title;
    if (hints.read_only) annotations["readOnlyHint"] = *hints.read_only;
    if (hints.destructive) annotations["destructiveHint"] = *hints.destructive;
    if (hints.idempotent) annotations["idempotentHint"] = *hints.idempotent;
    if (hints.open_world) annotations["openWorldHint"] = *hints.open_world;
    if (!annotations.empty()) result["annotations"] = std::move(annotations);
    return result;
}

struct ListToolsRequest { std::optional<std::string_view> cursor; };

inline std::optional<ListToolsRequest> read_list_tools(const Json& params) {
    if (!params.contains("cursor")) return ListToolsRequest{};
    if (const auto* cursor = read_string(params, "cursor")) return ListToolsRequest{*cursor};
    return std::nullopt;
}

inline Json write_params(const ListToolsRequest& request) {
    if (request.cursor) return {{"cursor", *request.cursor}};
    return Json::object();
}

struct ListedTool {
    std::string_view name;
    const Json& descriptor;
};

inline bool optional_object_member(const Json& object, std::string_view key) {
    const auto member = object.find(key);
    return member == object.end() || member->is_object();
}

inline std::optional<ListedTool> read_listed_tool(const Json& descriptor) {
    const auto* name = read_string(descriptor, "name");
    const auto input = descriptor.find("inputSchema");
    const auto output = descriptor.find("outputSchema");
    if (!name || input == descriptor.end() || !input->is_object() ||
        (output != descriptor.end() && !output->is_object()) ||
        (descriptor.contains("title") && !read_string(descriptor, "title")) ||
        (descriptor.contains("description") && !read_string(descriptor, "description")) ||
        !optional_object_member(descriptor, "annotations") ||
        !optional_object_member(descriptor, "_meta")) return std::nullopt;
    return ListedTool{*name, descriptor};
}

struct ListToolsPageView {
    const Json& tools;
    std::optional<std::string_view> next_cursor;
};

inline std::optional<ListToolsPageView> read_list_tools_result(const Json& result) {
    const auto tools = result.find("tools");
    const auto* next = read_string(result, "nextCursor");
    if (tools == result.end() || !tools->is_array() || (result.contains("nextCursor") && !next) ||
        !optional_object_member(result, "_meta"))
        return std::nullopt;
    return ListToolsPageView{*tools, next ? std::optional<std::string_view>(*next) : std::nullopt};
}

struct ListToolsResult { std::vector<std::reference_wrapper<const ToolDescriptor>> tools; };

inline Json write_result(const ListToolsResult& result) {
    auto tools = Json::array();
    for (const auto& tool : result.tools) tools.push_back(write_tool(tool.get()));
    return {{"tools", std::move(tools)}};
}

inline void write_meta(Json& object, const std::optional<Json>& meta) {
    if (!meta) return;
    if (!meta->is_object()) throw std::invalid_argument("Content _meta must be an object");
    object["_meta"] = *meta;
}

inline Json with_content_metadata(Json object, const ContentMetadata& metadata) {
    write_meta(object, metadata.meta);
    if (metadata.annotations) {
        const auto& annotations = *metadata.annotations;
        auto fields = Json::object();
        if (annotations.audience) {
            auto audience = Json::array();
            for (auto role : *annotations.audience)
                audience.push_back(role == ContentRole::user ? "user" : "assistant");
            fields["audience"] = std::move(audience);
        }
        if (annotations.priority) {
            const auto value = *annotations.priority;
            if (!std::isfinite(value) || value < 0 || value > 1)
                throw std::invalid_argument("Content priority must be between 0 and 1");
            fields["priority"] = value;
        }
        if (annotations.last_modified) fields["lastModified"] = *annotations.last_modified;
        object["annotations"] = std::move(fields);
    }
    return object;
}

inline Json write_content(const TextContent& content) {
    return with_content_metadata({{"type", "text"}, {"text", content.text}}, content.metadata);
}

inline Json write_content(const ImageContent& content) {
    return with_content_metadata(
        {{"type", "image"}, {"data", content.data}, {"mimeType", content.mime_type}}, content.metadata);
}

inline Json write_content(const AudioContent& content) {
    return with_content_metadata(
        {{"type", "audio"}, {"data", content.data}, {"mimeType", content.mime_type}}, content.metadata);
}

inline Json write_icon(const Icon& icon) {
    Json result{{"src", icon.src}};
    if (icon.mime_type) result["mimeType"] = *icon.mime_type;
    if (icon.sizes) result["sizes"] = *icon.sizes;
    if (icon.theme) result["theme"] = *icon.theme == IconTheme::light ? "light" : "dark";
    return result;
}

inline Json write_content(const ResourceLink& link) {
    Json result{{"type", "resource_link"}, {"uri", link.uri}, {"name", link.name}};
    if (link.title) result["title"] = *link.title;
    if (link.description) result["description"] = *link.description;
    if (link.mime_type) result["mimeType"] = *link.mime_type;
    if (link.size) result["size"] = *link.size;
    if (link.icons) {
        auto icons = Json::array();
        for (const auto& icon : *link.icons) icons.push_back(write_icon(icon));
        result["icons"] = std::move(icons);
    }
    return with_content_metadata(std::move(result), link.metadata);
}

inline Json write_content(const EmbeddedResource& embedded) {
    auto resource = std::visit([](const auto& content) {
        Json result{{"uri", content.uri}};
        if constexpr (std::is_same_v<std::decay_t<decltype(content)>, TextResourceContents>)
            result["text"] = content.text;
        else
            result["blob"] = content.blob;
        if (content.mime_type) result["mimeType"] = *content.mime_type;
        write_meta(result, content.meta);
        return result;
    }, embedded.resource);
    return with_content_metadata({{"type", "resource"}, {"resource", std::move(resource)}}, embedded.metadata);
}

struct CallToolRequest {
    std::string_view name;
    const Json& arguments;
    const Json* metadata;
};

inline std::optional<CallToolRequest> read_call_tool(const Json& params) {
    const auto* name = read_string(params, "name");
    const auto args = params.find("arguments");
    const auto meta = params.find("_meta");
    if (!name || (meta != params.end() && !meta->is_object()) || (args != params.end() && !args->is_object()) || params.contains("task"))
        return std::nullopt;
    return CallToolRequest{*name, args == params.end() ? empty_object() : *args,
                           meta == params.end() ? nullptr : &*meta};
}

struct ToolCallSuccess {};
struct ToolCallFailure { std::string_view message; };
enum class InvalidToolCallResult { envelope, content };
using CallToolResult = std::variant<ToolCallSuccess, ToolCallFailure, InvalidToolCallResult>;

inline bool valid_non_text_content(const Json& item, std::string_view type) {
    if (type == "image" || type == "audio")
        return read_string(item, "data") && read_string(item, "mimeType");
    if (type == "resource_link")
        return read_string(item, "uri") && read_string(item, "name");
    if (type == "resource") {
        const auto resource = item.find("resource");
        return resource != item.end() && resource->is_object() && read_string(*resource, "uri") &&
               optional_object_member(*resource, "_meta") &&
               (!resource->contains("mimeType") || read_string(*resource, "mimeType")) &&
               (read_string(*resource, "text") || read_string(*resource, "blob"));
    }
    return true; // Unknown content types remain available to dynamic clients.
}

inline CallToolResult read_call_tool_result(const Json& result) {
    const auto content = result.find("content");
    const auto failure = result.find("isError");
    const auto structured = result.find("structuredContent");
    if (content == result.end() || !content->is_array() || !optional_object_member(result, "_meta") ||
        (failure != result.end() && !failure->is_boolean()) ||
        (structured != result.end() && !structured->is_object()))
        return InvalidToolCallResult::envelope;

    std::optional<std::string_view> error_text;
    const bool failed = failure != result.end() && failure->get<bool>();
    for (const auto& item : *content) {
        const auto* type = read_string(item, "type");
        if (!type) return InvalidToolCallResult::content;
        if (*type == "text" || *type == "image" || *type == "audio" ||
            *type == "resource_link" || *type == "resource") {
            if (!optional_object_member(item, "_meta") || !optional_object_member(item, "annotations"))
                return InvalidToolCallResult::content;
        }
        if (*type != "text" && !valid_non_text_content(item, *type)) return InvalidToolCallResult::content;
        if (*type == "text" || (failed && !error_text)) {
            const auto* text = read_string(item, "text");
            if (*type == "text" && !text) return InvalidToolCallResult::content;
            if (text && !error_text) error_text = *text;
        }
    }
    if (failed) return ToolCallFailure{error_text.value_or("Remote tool failed")};
    return ToolCallSuccess{};
}

} // namespace mcp::detail::protocol
