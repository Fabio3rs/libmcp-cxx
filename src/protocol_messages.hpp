#pragma once

#include <mcp/server.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace mcp::detail::protocol {

using RequestId = std::variant<std::int64_t, std::uint64_t, std::string_view>;

inline std::optional<RequestId> read_id(const Json& value) {
    if (value.is_string()) return value.get_ref<const std::string&>();
    if (value.is_number_unsigned()) return value.get<std::uint64_t>();
    if (value.is_number_integer()) return value.get<std::int64_t>();
    return std::nullopt;
}

inline Json write_id(const RequestId& id) {
    return std::visit([](auto value) { return Json(value); }, id);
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
struct Response { RequestId id; bool is_error; const Json& payload; };
struct RpcError { std::optional<RequestId> id; int code; std::string_view message; };

using Incoming = std::variant<Request, Notification, Response, RpcError>;

inline const Json& empty_object() {
    static const Json value = Json::object();
    return value;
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
        return Response{*id, has_error, wire[has_error ? "error" : "result"]};
    if (!wire.contains("method") || !wire["method"].is_string() ||
        (has_id && !id) || has_result || has_error)
        return RpcError{id, -32600, "Invalid JSON-RPC request"};

    const std::string_view name = wire["method"].get_ref<const std::string&>();
    const Operation operation{read_method(name), name, wire.contains("params") ? wire["params"] : empty_object()};
    if (id) return Request{*id, operation};
    return Notification{operation};
}

struct ProtocolVersion { std::string_view value; };
struct Implementation { std::string_view name; std::string_view version; };
struct ClientCapabilities { const Json& advertised; };
struct ServerCapabilities { bool tool_list_changed; };
struct InitializeRequest {
    ProtocolVersion version;
    ClientCapabilities capabilities;
    Implementation client;
};

inline const std::string* read_string(const Json& object, std::string_view key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) return nullptr;
    return &it->get_ref<const std::string&>();
}

inline std::optional<InitializeRequest> read_initialize(const Json& params) {
    const auto* version = read_string(params, "protocolVersion");
    const auto capabilities = params.find("capabilities");
    const auto client = params.find("clientInfo");
    if (!version || capabilities == params.end() || !capabilities->is_object() ||
        client == params.end() || !client->is_object()) return std::nullopt;
    const auto* name = read_string(*client, "name");
    const auto* release = read_string(*client, "version");
    if (!name || !release) return std::nullopt;
    return InitializeRequest{{*version}, {*capabilities}, {*name, *release}};
}

struct InitializeResult {
    ProtocolVersion version;
    ServerCapabilities capabilities;
    Implementation server;
};

inline Json write_result(const InitializeResult& result) {
    return {{"protocolVersion", result.version.value},
            {"capabilities", {{"tools", {{"listChanged", result.capabilities.tool_list_changed}}}}},
            {"serverInfo", {{"name", result.server.name}, {"version", result.server.version}}}};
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

struct ListToolsResult { std::vector<std::reference_wrapper<const ToolDescriptor>> tools; };

inline Json write_result(const ListToolsResult& result) {
    auto tools = Json::array();
    for (const auto& tool : result.tools) tools.push_back(write_tool(tool.get()));
    return {{"tools", std::move(tools)}};
}

inline Json write_content(const TextContent& content) {
    return {{"type", "text"}, {"text", content.text}};
}

inline Json write_content(const ImageContent& content) {
    return {{"type", "image"}, {"data", content.data}, {"mimeType", content.mime_type}};
}

inline Json write_content(const AudioContent& content) {
    return {{"type", "audio"}, {"data", content.data}, {"mimeType", content.mime_type}};
}

struct CallToolRequest { std::string_view name; const Json& arguments; };

inline std::optional<CallToolRequest> read_call_tool(const Json& params) {
    const auto* name = read_string(params, "name");
    const auto args = params.find("arguments");
    if (!name || (args != params.end() && !args->is_object()) || params.contains("task"))
        return std::nullopt;
    return CallToolRequest{*name, args == params.end() ? empty_object() : *args};
}

} // namespace mcp::detail::protocol
