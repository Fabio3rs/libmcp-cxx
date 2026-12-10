#include <mcp/server.hpp>
#include <mcp/protocol.hpp>
#include <mcp/tool.hpp>
#include <mcp/types.hpp>
#include <mcp/validation_error.hpp>

#include "protocol_messages.hpp"

#include <atomic>
#include <cstddef>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace mcp {
namespace {
namespace protocol = detail::protocol;

Json success(const RequestId& id, Json value) {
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

std::vector<Content> single_text_content(std::string text) {
    std::vector<Content> content;
    content.emplace_back(TextContent{std::move(text)});
    return content;
}

class MessageDomBuilder {
public:
    explicit MessageDomBuilder(std::size_t max_depth) : max_depth_(max_depth) {}

    bool null() { return scalar(nullptr); }
    bool boolean(bool value) { return scalar(value); }
    bool number_integer(Json::number_integer_t value) { return scalar(value); }
    bool number_unsigned(Json::number_unsigned_t value) { return scalar(value); }
    bool number_float(Json::number_float_t value, const Json::string_t&) { return scalar(value); }
    bool string(Json::string_t& value) { return scalar(std::move(value)); }
    bool binary(Json::binary_t& value) { return scalar(std::move(value)); }

    bool start_object(std::size_t) { return start(Json::object()); }
    bool start_array(std::size_t) { return start(Json::array()); }
    bool end_object() { return end(); }
    bool end_array() { return end(); }

    bool key(Json::string_t& name) {
        check_depth();
        auto& frame = frames_.back();
        auto [entry, inserted] = frame.container->emplace(std::move(name), nullptr);
        if (!inserted) throw ParseError("Duplicate JSON object key");
        frame.member = &entry.value();
        return true;
    }

    bool parse_error(std::size_t, const std::string&, const Json::exception&) const { return false; }

    Json finish() && { return std::move(result_); }

private:
    struct Frame {
        Json* container;
        Json* member = nullptr;
    };

    void check_depth() const {
        if (frames_.size() > max_depth_) throw ParseError("Maximum JSON nesting depth exceeded");
    }

    Json& append(Json value) {
        check_depth();
        if (frames_.empty()) return result_ = std::move(value);
        auto& frame = frames_.back();
        if (frame.container->is_array()) return frame.container->emplace_back(std::move(value));
        return *std::exchange(frame.member, nullptr) = std::move(value);
    }

    bool scalar(Json value) {
        append(std::move(value));
        return true;
    }

    bool start(Json value) {
        auto& container = append(std::move(value));
        // A parent receives no more elements until this container is closed.
        frames_.push_back({&container});
        return true;
    }

    bool end() {
        frames_.pop_back();
        return true;
    }

    Json result_;
    std::vector<Frame> frames_;
    std::size_t max_depth_;
};
}

struct ToolResult::State {
    State(std::vector<Content> items, bool error, std::optional<Json> object)
        : content(std::move(items)), is_error(error), structured(std::move(object)) {}

    const std::vector<Content> content;
    const bool is_error;
    std::optional<Json> structured;
    std::once_flag wire_once;
    Json wire;
};

ToolResult::ToolResult(std::vector<Content> content, bool is_error, std::optional<Json> structured)
    : state_(std::make_shared<State>(std::move(content), is_error, std::move(structured))) {}

ToolResult ToolResult::structured(Json object) {
    if (!object.is_object()) throw std::invalid_argument("structuredContent must be an object");
    auto text = object.dump();
    return ToolResult(single_text_content(std::move(text)), false, std::move(object));
}

ToolResult ToolResult::text(std::string text) {
    return from_content(single_text_content(std::move(text)));
}

ToolResult ToolResult::error(std::string text) {
    return from_content(single_text_content(std::move(text)), true);
}

ToolResult ToolResult::from_content(std::vector<Content> content, bool is_error) {
    return ToolResult(std::move(content), is_error, std::nullopt);
}

const std::vector<Content>& ToolResult::content() const noexcept {
    static const std::vector<Content> empty;
    return state_ ? state_->content : empty;
}

bool ToolResult::is_error() const noexcept {
    return state_ && state_->is_error;
}

bool ToolResult::has_structured_content() const noexcept {
    return state_ && state_->structured.has_value();
}

Json ToolResult::wire_content() const {
    if (!state_) return nullptr;
    auto items = Json::array();
    for (const auto& item : content()) {
        items.push_back(std::visit([](const auto& value) { return protocol::write_content(value); }, item));
    }
    return {{"content", std::move(items)}, {"isError", is_error()}};
}

Json ToolResult::to_wire() const & {
    auto result = wire_content();
    if (has_structured_content()) result["structuredContent"] = *state_->structured;
    return result;
}

Json ToolResult::to_wire() && {
    auto result = wire_content();
    if (has_structured_content()) {
        // Only the dispatcher consumes its local result. A copy retained by
        // the callback must keep both its payload and its JSON projection.
        if (state_.use_count() == 1) result["structuredContent"] = std::move(*state_->structured);
        else result["structuredContent"] = *state_->structured;
    }
    return result;
}

const Json& ToolResult::json() const {
    static const Json empty;
    if (!state_) return empty;
    std::call_once(state_->wire_once, [this] { state_->wire = to_wire(); });
    return state_->wire;
}

Json rpc_error(Json id, int code, std::string message) {
    return {{"jsonrpc", "2.0"}, {"id", std::move(id)},
            {"error", {{"code", code}, {"message", std::move(message)}}}};
}

Json parse_message(std::string_view bytes, std::size_t max_depth) {
    try {
        MessageDomBuilder builder(max_depth);
        if (Json::sax_parse(bytes.begin(), bytes.end(), &builder)) return std::move(builder).finish();
    } catch (const Json::exception&) {
        throw ParseError("Invalid JSON message");
    }
    throw ParseError("Invalid JSON message");
}

struct Server::Impl {
    struct Entry {
        const protocol::ToolDescriptor descriptor;
        ToolDefinition::ContextHandler handler;
        const ToolExecution execution;
        std::mutex mutex;
        Entry(protocol::ToolDescriptor tool, ToolDefinition::ContextHandler fn, ToolExecution policy)
            : descriptor(std::move(tool)), handler(std::move(fn)), execution(policy) {}

        ToolResult invoke(const RequestContext& context, const Json& arguments) {
            if (execution == ToolExecution::Concurrent) return handler(context, arguments);
            // Serialized callbacks cannot recursively call their own tool.
            std::lock_guard lock(mutex);
            return handler(context, arguments);
        }
    };
    std::string name, version;
    mutable std::shared_mutex registry_mutex;
    std::map<std::string, std::unique_ptr<Entry>, std::less<>> tools;
    // Published under registry_mutex after the last possible insertion.
    mutable std::atomic<bool> sealed = false;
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

        protocol::ToolDescriptor descriptor{tool.name_, std::move(tool.description_), std::move(tool.title_),
                                            std::move(tool.input_), std::move(tool.output_),
                                            std::move(tool.annotations_)};
        prepared.emplace(std::move(tool.name_),
                         std::make_unique<Impl::Entry>(std::move(descriptor), std::move(tool.handler_), tool.execution_));
    }

    std::unique_lock lock(impl_->registry_mutex);
    if (impl_->sealed.load(std::memory_order_relaxed)) throw std::logic_error("Register tools before serving requests");
    for (const auto& entry : prepared) {
        if (impl_->tools.contains(entry.first)) throw std::invalid_argument("Duplicate tool name: " + entry.first);
    }
    impl_->tools.merge(prepared);
    return *this;
}

void Server::seal() const {
    if (impl_->sealed.load(std::memory_order_acquire)) return;
    std::unique_lock lock(impl_->registry_mutex);
    impl_->sealed.store(true, std::memory_order_release);
}

Json Server::list_tools() const {
    protocol::ListToolsResult result;
    {
        std::shared_lock lock(impl_->registry_mutex, std::defer_lock);
        if (!impl_->sealed.load(std::memory_order_acquire)) lock.lock();
        result.tools.reserve(impl_->tools.size());
        for (const auto& [name, entry] : impl_->tools) result.tools.emplace_back(entry->descriptor);
    }
    // Entries are immutable and registration only inserts new entries.
    return protocol::write_result(result);
}

std::optional<Json> Server::dispatch(Session& session, const Json& request) const {
    return dispatch(session, request, {});
}

std::optional<Json> Server::dispatch(Session& session, const Json& request, std::stop_token stop_token) const {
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
        const auto initialize = protocol::read_initialize(params);
        if (!initialize)
            return fail(-32602, "initialize requires protocolVersion, capabilities and clientInfo");
        const auto version = parse_protocol_version(initialize->requested_version).value_or(default_protocol_version);
        auto reply = success(id, protocol::write_result(protocol::InitializeResult{
            version, {protocol::ToolsCapability{false}}, {impl_->name, impl_->version}}));
        session.version = version;
        session.phase = Session::Phase::initialized;
        return reply;
    }
    if (session.phase != Session::Phase::ready)
        return fail(-32002, "Complete initialize and notifications/initialized first");
    if (method == protocol::Method::list_tools) {
        const auto listing = protocol::read_list_tools(params);
        if (!listing || listing->cursor)
            return fail(-32602, "This prototype does not issue pagination cursors");
        return success(id, list_tools());
    }
    if (method == protocol::Method::call_tool) {
        const auto invocation = protocol::read_call_tool(params);
        if (!invocation)
            return fail(-32602, "tools/call requires name and optional object arguments and _meta; tasks unsupported");
        // seal() publishes the registry and prevents further modification.
        const auto it = impl_->tools.find(invocation->name);
        if (it == impl_->tools.end()) return fail(-32602, "Unknown tool: " + std::string(invocation->name));
        auto& entry = *it->second;
        try {
            auto result = entry.invoke({id, session.version, invocation->metadata, std::move(stop_token)},
                                       invocation->arguments);
            if (entry.descriptor.output_schema && !result.is_error() &&
                !result.has_structured_content())
                throw std::runtime_error("Missing structured result");
            return success(id, std::move(result).to_wire());
        } catch (const ValidationError& e) {
            return success(id, ToolResult::error(e.what()).to_wire());
        } catch (const ToolError& e) {
            return success(id, ToolResult::error(e.what()).to_wire());
        } catch (const std::exception&) {
            return success(id, ToolResult::error("Tool execution failed").to_wire());
        } catch (...) {
            return success(id, ToolResult::error("Tool execution failed").to_wire());
        }
    }
    return fail(-32601, "Method not found: " + std::string(method_name));
}

} // namespace mcp
