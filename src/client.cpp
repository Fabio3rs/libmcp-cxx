#include <mcp/client.hpp>
#include <mcp/protocol.hpp>
#include <mcp/server.hpp>
#include <mcp/types.hpp>

#include "protocol_messages.hpp"
#include "schema_compatibility.hpp"

#include <cstdint>
#include <exception>
#include <functional>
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
    send(protocol::write_request(id, method, std::move(params)));
    for (;;) {
        const auto message = receive();
        const auto envelope = protocol::read_envelope(message);
        if (std::holds_alternative<protocol::Notification>(envelope)) continue;
        if (const auto* request = std::get_if<protocol::Request>(&envelope)) {
            if (request->operation.method == protocol::Method::ping && request->operation.params.is_object())
                send(protocol::write_success(request->id, Json::object()));
            else
                send(rpc_error(protocol::write_id(request->id), -32601, "Unsupported server request"));
            continue;
        }
        const auto* response = std::get_if<protocol::Response>(&envelope);
        if (!response || !protocol::matches_numeric_id(response->id, id) ||
            std::holds_alternative<protocol::InvalidResponse>(response->payload)) {
            failed_ = true;
            throw CallError(CallError::Kind::protocol, "Invalid or mismatched MCP response", {}, message);
        }
        if (const auto* error = std::get_if<protocol::RemoteRpcError>(&response->payload))
            throw CallError(CallError::Kind::rpc, std::string(error->message), error->code,
                            error->data ? *error->data : Json(nullptr));
        return std::get<std::reference_wrapper<const Json>>(response->payload).get();
    }
}

Json Client::initialize(std::string name, std::string version) {
    if (version_) throw std::logic_error("MCP client already initialized");
    auto result = exchange("initialize", protocol::write_params(protocol::InitializeRequest{
        protocol_version, {protocol::empty_object()}, {name, version}}));
    const auto negotiated = protocol::read_initialize_result(result);
    if (!negotiated) {
        failed_ = true;
        throw CallError(CallError::Kind::protocol, "Invalid or unsupported initialize result", {}, std::move(result));
    }
    version_ = negotiated->version;
    send(protocol::write_notification("notifications/initialized"));
    tools_ = negotiated->capabilities.tools ? ToolsState::available : ToolsState::unavailable;
    return result;
}

void Client::ping() { (void)exchange("ping", Json::object()); }

void Client::require_tools() const {
    if (tools_ == ToolsState::not_initialized) throw std::logic_error("Initialize the MCP client first");
    if (tools_ == ToolsState::unavailable)
        throw CallError(CallError::Kind::protocol, "MCP server did not advertise the tools capability");
}

ToolListPage Client::list_tools(std::optional<std::string> cursor) {
    require_tools();
    auto result = exchange("tools/list", protocol::write_params({cursor}));
    const auto listing = protocol::read_list_tools_result(result);
    if (!listing)
        throw CallError(CallError::Kind::invalid_result, "Invalid tools/list result", {}, std::move(result));
    ToolListPage page;
    if (listing->next_cursor) page.next_cursor.emplace(*listing->next_cursor);
    page.tools.reserve(listing->tools.size());
    for (const auto& tool : listing->tools) {
        const auto decoded = protocol::read_listed_tool(tool);
        if (!decoded)
            throw CallError(CallError::Kind::invalid_result, "Invalid tool descriptor", {}, std::move(result));
        page.tools.push_back({std::string(decoded->name), decoded->descriptor});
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
    require_tools();
    if (name.empty() || !arguments.is_object()) throw std::invalid_argument("Tool calls require a name and object arguments");
    auto result = exchange("tools/call", {{"name", name}, {"arguments", std::move(arguments)}});
    const auto decoded = protocol::read_call_tool_result(result);
    if (const auto* invalid = std::get_if<protocol::InvalidToolCallResult>(&decoded)) {
        const auto* message = *invalid == protocol::InvalidToolCallResult::content
            ? "Invalid tool content" : "Invalid tools/call result";
        throw CallError(CallError::Kind::invalid_result, message, {}, std::move(result));
    }
    if (const auto* failure = std::get_if<protocol::ToolCallFailure>(&decoded)) {
        // Copy the borrowed message before moving the result into the exception.
        auto message = std::string(failure->message);
        throw CallError(CallError::Kind::tool, std::move(message), {}, std::move(result));
    }
    return result;
}

} // namespace mcp
