#include <mcp/server.hpp>

#include <map>
#include <mutex>
#include <shared_mutex>
#include <unordered_set>
#include <vector>

namespace mcp {
namespace {
bool valid_id(const Json& id) { return id.is_string() || id.is_number_integer(); }
Json success(const Json& id, Json value) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(value)}};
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
    const bool has_id = request.is_object() && request.contains("id");
    const Json id = has_id && valid_id(request["id"]) ? request["id"] : Json(nullptr);
    if (!request.is_object() || !request.contains("jsonrpc") || request["jsonrpc"] != "2.0")
        return rpc_error(id, -32600, "Invalid JSON-RPC envelope");
    // There are no server-initiated requests in this prototype. Valid responses
    // can be accepted without generating a response-to-a-response.
    if (!request.contains("method") && has_id && valid_id(request["id"]) &&
        (request.contains("result") != request.contains("error"))) return std::nullopt;
    if (!request.contains("method") || !request["method"].is_string() ||
        (has_id && !valid_id(request["id"])) || request.contains("result") || request.contains("error"))
        return rpc_error(id, -32600, "Invalid JSON-RPC request");
    const auto method = request["method"].get<std::string>();
    const Json params = request.contains("params") ? request["params"] : Json::object();
    if (!has_id) {
        if (method == "notifications/initialized" && params.is_object() &&
            session.phase == Session::Phase::initialized) session.phase = Session::Phase::ready;
        // A tool call without id is never executed as a notification.
        // Cancellation is intentionally unsupported by this synchronous prototype.
        return std::nullopt;
    }
    if (!params.is_object()) return rpc_error(id, -32602, "params must be an object");
    if (method == "ping") return success(id, Json::object());
    if (method == "initialize") {
        if (session.phase != Session::Phase::fresh) return rpc_error(id, -32600, "Session already initialized");
        if (!params.contains("protocolVersion") || !params["protocolVersion"].is_string() ||
            !params.contains("capabilities") || !params["capabilities"].is_object() ||
            !params.contains("clientInfo") || !params["clientInfo"].is_object() ||
            !params["clientInfo"].contains("name") || !params["clientInfo"]["name"].is_string() ||
            !params["clientInfo"].contains("version") || !params["clientInfo"]["version"].is_string())
            return rpc_error(id, -32602, "initialize requires protocolVersion, capabilities and clientInfo");
        session.phase = Session::Phase::initialized;
        return success(id, Json{{"protocolVersion", protocol_version},
            {"capabilities", {{"tools", {{"listChanged", false}}}}},
            {"serverInfo", {{"name", impl_->name}, {"version", impl_->version}}}});
    }
    if (session.phase != Session::Phase::ready)
        return rpc_error(id, -32002, "Complete initialize and notifications/initialized first");
    if (method == "tools/list") {
        if (params.contains("cursor")) return rpc_error(id, -32602, "This prototype does not issue pagination cursors");
        return success(id, list_tools());
    }
    if (method == "tools/call") {
        if (!params.contains("name") || !params["name"].is_string() ||
            (params.contains("arguments") && !params["arguments"].is_object()) || params.contains("task"))
            return rpc_error(id, -32602, "tools/call requires name and optional object arguments; tasks unsupported");
        const auto name = params["name"].get<std::string>();
        std::shared_ptr<Impl::Entry> entry;
        {
            std::shared_lock lock(impl_->registry_mutex);
            const auto it = impl_->tools.find(name);
            if (it == impl_->tools.end()) return rpc_error(id, -32602, "Unknown tool: " + name);
            entry = it->second;
        }
        const Json args = params.contains("arguments") ? params["arguments"] : Json::object();
        try {
            // Mutable callbacks are serialized per tool across HTTP sessions.
            // Callbacks must not recursively invoke that same registered tool.
            std::lock_guard lock(entry->mutex);
            auto result = entry->handler(args);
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
    return rpc_error(id, -32601, "Method not found: " + method);
}

} // namespace mcp
