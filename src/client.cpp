#include <mcp/client.hpp>
#include <mcp/protocol.hpp>
#include <mcp/server.hpp>
#include <mcp/types.hpp>

#include "protocol_messages.hpp"
#include "schema_compatibility.hpp"

#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>

namespace mcp {
namespace {

namespace protocol = detail::protocol;

bool object_member(const Json& object, std::string_view key) {
    const auto item = object.find(key);
    return item != object.end() && item->is_object();
}

} // namespace

CallError::CallError(Kind kind, std::string message, std::optional<std::int64_t> code, Json data)
    : std::runtime_error(std::move(message)), kind_(kind), code_(code), data_(std::move(data)) {}

Client::Client(ClientTransport transport) : transport_(std::move(transport)) {
    if (!transport_.send || !transport_.receive) throw std::invalid_argument("Incomplete MCP client transport");
}

void Client::send(const Json& message) {
    try {
        transport_.send(message, version_);
    } catch (const std::exception& error) {
        failed_ = true;
        throw CallError(CallError::Kind::transport, error.what());
    }
}

Json Client::receive() {
    try {
        auto message = transport_.receive();
        if (message) return std::move(*message);
        throw std::runtime_error("MCP server closed the transport");
    } catch (const std::exception& error) {
        failed_ = true;
        throw CallError(CallError::Kind::transport, error.what());
    }
}

Json Client::exchange(std::string_view method, Json params) {
    if (failed_) throw std::logic_error("MCP client transport is no longer usable");
    if (next_id_ == std::numeric_limits<std::uint64_t>::max())
        throw std::overflow_error("MCP request ID space exhausted");
    const auto id = next_id_++;
    send({{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", std::move(params)}});
    for (;;) {
        const auto message = receive();
        const auto envelope = protocol::read_envelope(message);
        if (std::holds_alternative<protocol::Notification>(envelope)) continue;
        if (const auto* request = std::get_if<protocol::Request>(&envelope)) {
            auto request_id = protocol::write_id(request->id);
            if (request->operation.method == protocol::Method::ping && request->operation.params.is_object())
                send({{"jsonrpc", "2.0"}, {"id", std::move(request_id)}, {"result", Json::object()}});
            else
                send(rpc_error(std::move(request_id), -32601, "Unsupported server request"));
            continue;
        }
        const auto* response = std::get_if<protocol::Response>(&envelope);
        if (!response || protocol::write_id(response->id) != Json(id) || !response->payload.is_object()) {
            failed_ = true;
            throw CallError(CallError::Kind::protocol, "Invalid or mismatched MCP response", {}, message);
        }
        if (!response->is_error) return response->payload;

        const auto& error = response->payload;
        const auto* detail = protocol::read_string(error, "message");
        const auto code = error.find("code");
        if (!detail || code == error.end() || !code->is_number_integer() ||
            (code->is_number_unsigned() && code->get<std::uint64_t>() >
                static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))) {
            failed_ = true;
            throw CallError(CallError::Kind::protocol, "Invalid MCP error response", {}, message);
        }
        const auto data = error.find("data");
        throw CallError(CallError::Kind::rpc, *detail, code->get<std::int64_t>(),
                        data == error.end() ? Json(nullptr) : *data);
    }
}

Json Client::initialize(std::string name, std::string version) {
    if (version_) throw std::logic_error("MCP client already initialized");
    auto result = exchange("initialize", {
        {"protocolVersion", protocol_version}, {"capabilities", Json::object()},
        {"clientInfo", {{"name", std::move(name)}, {"version", std::move(version)}}},
    });
    const auto* advertised = protocol::read_string(result, "protocolVersion");
    const auto negotiated = advertised ? parse_protocol_version(*advertised) : std::nullopt;
    if (!negotiated || !object_member(result, "capabilities") || !object_member(result, "serverInfo") ||
        !protocol::read_string(result["serverInfo"], "name") ||
        !protocol::read_string(result["serverInfo"], "version")) {
        failed_ = true;
        throw CallError(CallError::Kind::protocol, "Invalid or unsupported initialize result", {}, std::move(result));
    }
    version_ = *negotiated;
    send({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
    ready_ = true;
    return result;
}

void Client::ping() { (void)exchange("ping", Json::object()); }

void Client::require_ready() const {
    if (!ready_) throw std::logic_error("Initialize the MCP client first");
}

ToolListPage Client::list_tools(std::optional<std::string> cursor) {
    require_ready();
    auto params = Json::object();
    if (cursor) params["cursor"] = std::move(*cursor);
    auto result = exchange("tools/list", std::move(params));
    const auto tools = result.find("tools");
    const auto next = protocol::read_string(result, "nextCursor");
    if (tools == result.end() || !tools->is_array() || (result.contains("nextCursor") && !next))
        throw CallError(CallError::Kind::invalid_result, "Invalid tools/list result", {}, std::move(result));
    ToolListPage page;
    if (next) page.next_cursor = *next;
    page.tools.reserve(tools->size());
    for (const auto& tool : *tools) {
        const auto* name = protocol::read_string(tool, "name");
        if (!name || !object_member(tool, "inputSchema") ||
            (tool.contains("outputSchema") && !object_member(tool, "outputSchema")))
            throw CallError(CallError::Kind::invalid_result, "Invalid tool descriptor", {}, std::move(result));
        page.tools.push_back({*name, tool});
    }
    page.response = std::move(result);
    return page;
}

RemoteTool Client::find_tool(std::string_view name) {
    if (name.empty()) throw std::invalid_argument("Binding requires a tool name");
    std::optional<std::string> cursor;
    std::unordered_set<std::string> seen;
    do {
        auto page = list_tools(std::move(cursor));
        for (auto& tool : page.tools) {
            if (tool.name == name) return std::move(tool);
        }
        cursor = std::move(page.next_cursor);
        if (cursor && !seen.insert(*cursor).second)
            throw CallError(CallError::Kind::protocol, "tools/list repeated a pagination cursor");
    } while (cursor);
    throw CallError(CallError::Kind::binding, "Remote tool not found: " + std::string(name));
}

ToolCompatibility Client::compare_contract(const RemoteTool& tool, const Json& input,
                                            const std::optional<Json>& output) {
    ToolCompatibility result{
        detail::compare_schema_subset(input, tool.descriptor.at("inputSchema")),
        {Compatibility::unknown, "Remote or local output schema is absent"},
    };
    if (output && tool.descriptor.contains("outputSchema"))
        result.output = detail::compare_schema_subset(tool.descriptor["outputSchema"], *output);
    if (result.input.status == Compatibility::incompatible)
        throw CallError(CallError::Kind::binding, "Input schema: " + result.input.reason);
    if (result.output.status == Compatibility::incompatible)
        throw CallError(CallError::Kind::binding, "Output schema: " + result.output.reason);
    return result;
}

Json Client::call_dynamic(std::string_view name, Json arguments) {
    require_ready();
    if (name.empty() || !arguments.is_object()) throw std::invalid_argument("Tool calls require a name and object arguments");
    auto result = exchange("tools/call", {{"name", name}, {"arguments", std::move(arguments)}});
    const auto content = result.find("content");
    const auto failure = result.find("isError");
    if (content == result.end() || !content->is_array() ||
        (failure != result.end() && !failure->is_boolean()) ||
        (result.contains("structuredContent") && !object_member(result, "structuredContent")))
        throw CallError(CallError::Kind::invalid_result, "Invalid tools/call result", {}, std::move(result));
    for (const auto& item : *content) {
        const auto* type = protocol::read_string(item, "type");
        if (!type || (*type == "text" && !protocol::read_string(item, "text")))
            throw CallError(CallError::Kind::invalid_result, "Invalid tool content", {}, std::move(result));
    }
    if (failure != result.end() && failure->get<bool>()) {
        auto message = std::string("Remote tool failed");
        for (const auto& item : *content) {
            if (const auto* text = protocol::read_string(item, "text")) {
                message = *text;
                break;
            }
        }
        throw CallError(CallError::Kind::tool, std::move(message), {}, std::move(result));
    }
    return result;
}

} // namespace mcp
