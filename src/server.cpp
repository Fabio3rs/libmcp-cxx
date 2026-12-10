#include <mcp/server.hpp>

#include "protocol_messages.hpp"

#include <map>
#include <mutex>
#include <shared_mutex>
#include <unordered_set>
#include <vector>

namespace mcp {
namespace {
namespace protocol = detail::protocol;

Json success(const protocol::RequestId& id, Json value) {
    return {{"jsonrpc", "2.0"}, {"id", protocol::write_id(id)}, {"result", std::move(value)}};
}
bool named_object_schema(const Json& schema) {
    return schema.is_object() && schema.contains("type") && schema["type"] == "object";
}
bool valid_tool_name(std::string_view name) {
    if (name.empty() || name.size() > 128) return false;
    for (const unsigned char c : name) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) return false;
    }
    return true;
}
}

ToolResult ToolResult::structured(Json object) {
    if (!object.is_object()) throw std::invalid_argument("structuredContent must be an object");
    auto text = object.dump();
    return ToolResult(Json{{"content", Json::array({{{"type", "text"}, {"text", std::move(text)}}})},
                           {"structuredContent", std::move(object)}, {"isError", false}});
}
ToolResult ToolResult::text(std::string text) {
    return ToolResult(Json{{"content", Json::array({{{"type", "text"}, {"text", std::move(text)}}})},
                           {"isError", false}});
}
ToolResult ToolResult::error(std::string text) {
    return ToolResult(Json{{"content", Json::array({{{"type", "text"}, {"text", std::move(text)}}})},
                           {"isError", true}});
}
Json rpc_error(Json id, int code, std::string message) {
    return {{"jsonrpc", "2.0"}, {"id", std::move(id)},
            {"error", {{"code", code}, {"message", std::move(message)}}}};
}

Json parse_message(std::string_view bytes, std::size_t max_depth) {
    std::vector<std::unordered_set<std::string>> objects;
    auto callback = [&](int depth, Json::parse_event_t event, Json& parsed) {
        if (depth < 0 || static_cast<std::size_t>(depth) > max_depth)
            throw ParseError("Maximum JSON nesting depth exceeded");
        if (event == Json::parse_event_t::object_start) objects.emplace_back();
        else if (event == Json::parse_event_t::object_end) objects.pop_back();
        else if (event == Json::parse_event_t::key && !objects.back().insert(parsed.get<std::string>()).second)
            throw ParseError("Duplicate JSON object key");
        return true;
    };
    try {
        return Json::parse(bytes.begin(), bytes.end(), callback);
    } catch (const Json::exception&) {
        throw ParseError("Invalid JSON message");
    }
}

struct Server::Impl {
    struct Entry {
        Json metadata;
        Handler handler;
        std::mutex mutex;
        Entry(Json meta, Handler fn) : metadata(std::move(meta)), handler(std::move(fn)) {}
    };
    std::string name, version;
    mutable std::shared_mutex registry_mutex;
    std::map<std::string, std::shared_ptr<Entry>, std::less<>> tools;
    mutable bool sealed = false;
    Impl(std::string n, std::string v) : name(std::move(n)), version(std::move(v)) {}
};

Server::Server(std::string name, std::string version)
    : impl_(std::make_unique<Impl>(std::move(name), std::move(version))) {
    if (impl_->name.empty() || impl_->version.empty())
        throw std::invalid_argument("Server name and version cannot be empty");
}
Server::~Server() = default;
Server::Server(Server&&) noexcept = default;
Server& Server::operator=(Server&&) noexcept = default;

Server& Server::add_raw_tool(std::string name, std::string description, Json input,
                              Handler handler, std::optional<Json> output) {
    return add_tool(ToolDefinition(std::move(name), std::move(input), std::move(handler), std::move(output))
                        .description(std::move(description)));
}

Server& Server::add_tool(ToolDefinition tool) {
    return register_tools(std::span(&tool, 1));
}

Server& Server::add_tools(ToolGroup group) {
    return register_tools(group.tools_);
}

Server& Server::register_tools(std::span<ToolDefinition> tools) {
    decltype(impl_->tools) prepared;
    for (auto& tool : tools) {
        if (!valid_tool_name(tool.name_)) throw std::invalid_argument("Invalid tool name");
        if (!tool.handler_) throw std::invalid_argument("Empty tool handler");
        if (!named_object_schema(tool.input_)) throw std::invalid_argument("inputSchema must describe an object");
        if (tool.output_ && !named_object_schema(*tool.output_)) {
            throw std::invalid_argument("outputSchema must describe an object");
        }
        if (prepared.contains(tool.name_)) throw std::invalid_argument("Duplicate tool name: " + tool.name_);

        Json metadata{{"name", tool.name_}, {"description", std::move(tool.description_)},
                      {"inputSchema", std::move(tool.input_)}};
        if (tool.title_) metadata["title"] = std::move(*tool.title_);
        if (tool.output_) metadata["outputSchema"] = std::move(*tool.output_);

        auto annotations = Json::object();
        auto& hints = tool.annotations_;
        if (hints.title) annotations["title"] = std::move(*hints.title);
        if (hints.read_only) annotations["readOnlyHint"] = *hints.read_only;
        if (hints.destructive) annotations["destructiveHint"] = *hints.destructive;
        if (hints.idempotent) annotations["idempotentHint"] = *hints.idempotent;
        if (hints.open_world) annotations["openWorldHint"] = *hints.open_world;
        if (!annotations.empty()) metadata["annotations"] = std::move(annotations);

        prepared.emplace(std::move(tool.name_),
                         std::make_shared<Impl::Entry>(std::move(metadata), std::move(tool.handler_)));
    }

    std::unique_lock lock(impl_->registry_mutex);
    if (impl_->sealed) throw std::logic_error("Register tools before serving requests");
    for (const auto& entry : prepared) {
        if (impl_->tools.contains(entry.first)) throw std::invalid_argument("Duplicate tool name: " + entry.first);
    }
    impl_->tools.merge(prepared);
    return *this;
}

void Server::seal() const {
    std::unique_lock lock(impl_->registry_mutex);
    impl_->sealed = true;
}

Json Server::list_tools() const {
    Json tools = Json::array();
    std::shared_lock lock(impl_->registry_mutex);
    for (const auto& [name, entry] : impl_->tools) tools.push_back(entry->metadata);
    return {{"tools", std::move(tools)}};
}

std::optional<Json> Server::dispatch(Session& session, const Json& request) const {
    seal();
    const auto message = protocol::read_envelope(request);
    if (const auto* error = std::get_if<protocol::RpcError>(&message))
        return rpc_error(error->id ? protocol::write_id(*error->id) : Json(nullptr),
                         error->code, std::string(error->message));
    if (const auto* notification = std::get_if<protocol::Notification>(&message)) {
        if (notification->operation.method == protocol::Method::initialized &&
            notification->operation.params.is_object() && session.phase == Session::Phase::initialized)
            session.phase = Session::Phase::ready;
        return std::nullopt;
    }
    const auto* call = std::get_if<protocol::Request>(&message);
    if (!call) return std::nullopt; // The server does not issue requests yet.

    const auto& [method, method_name, params] = call->operation;
    const auto& id = call->id;
    const auto fail = [&id](int code, std::string message) {
        return rpc_error(protocol::write_id(id), code, std::move(message));
    };
    if (!params.is_object()) return fail(-32602, "params must be an object");
    if (method == protocol::Method::ping) return success(id, Json::object());
    if (method == protocol::Method::initialize) {
        if (session.phase != Session::Phase::fresh) return fail(-32600, "Session already initialized");
        if (!protocol::read_initialize(params))
            return fail(-32602, "initialize requires protocolVersion, capabilities and clientInfo");
        session.phase = Session::Phase::initialized;
        return success(id, protocol::write_result({
            {protocol_version}, {false}, {impl_->name, impl_->version}}));
    }
    if (session.phase != Session::Phase::ready)
        return fail(-32002, "Complete initialize and notifications/initialized first");
    if (method == protocol::Method::list_tools) {
        if (params.contains("cursor")) return fail(-32602, "This prototype does not issue pagination cursors");
        return success(id, list_tools());
    }
    if (method == protocol::Method::call_tool) {
        const auto invocation = protocol::read_call_tool(params);
        if (!invocation)
            return fail(-32602, "tools/call requires name and optional object arguments; tasks unsupported");
        std::shared_ptr<Impl::Entry> entry;
        {
            std::shared_lock lock(impl_->registry_mutex);
            const auto it = impl_->tools.find(invocation->name);
            if (it == impl_->tools.end()) return fail(-32602, "Unknown tool: " + std::string(invocation->name));
            entry = it->second;
        }
        try {
            // Mutable callbacks are serialized per tool across HTTP sessions.
            // Callbacks must not recursively invoke that same registered tool.
            std::lock_guard lock(entry->mutex);
            auto result = entry->handler(invocation->arguments);
            if (entry->metadata.contains("outputSchema") && !result.json().value("isError", false) &&
                !result.json().contains("structuredContent"))
                throw std::runtime_error("Missing structured result");
            return success(id, result.json());
        } catch (const ValidationError& e) {
            return success(id, ToolResult::error(e.what()).json());
        } catch (const ToolError& e) {
            return success(id, ToolResult::error(e.what()).json());
        } catch (const std::exception&) {
            return success(id, ToolResult::error("Tool execution failed").json());
        } catch (...) {
            return success(id, ToolResult::error("Tool execution failed").json());
        }
    }
    return fail(-32601, "Method not found: " + std::string(method_name));
}

} // namespace mcp
