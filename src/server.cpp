#include "json_string.hpp"
#include <mcp/apps.hpp>
#include <mcp/protocol.hpp>
#include <mcp/server.hpp>
#include <mcp/tool.hpp>
#include <mcp/types.hpp>
#include <mcp/validation_error.hpp>

#include "protocol_messages.hpp"
#include "trace_context.hpp"
#include "random_id.hpp"
#include "resource_template.hpp"
#include "schema_children.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <functional>
#include <iterator>
#include <limits>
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

bool named_object_schema(const Json &schema) {
    return schema.is_object() && schema.contains("type") &&
           schema.at("type") == "object";
}
// An anonymous schema moves under properties/value in the legacy envelope.
// Fragment-only JSON pointers in that resource follow it. A nested $id starts
// a separate schema resource with its own base for reference resolution.
void rebase_output_references(Json &schema) {
    if (!schema.is_object() || schema.contains("$id")) {
        return;
    }
    for (const auto *keyword : {"$ref", "$dynamicRef", "$recursiveRef"}) {
        const auto reference = schema.find(keyword);
        if (reference == schema.end() || !reference->is_string()) {
            continue;
        }
        auto &uri = reference->get_ref<std::string &>();
        if (uri == "#" || uri.empty()) {
            uri = "#/properties/value";
        } else if (uri.starts_with("#/") || uri.starts_with("#%2f") ||
                   uri.starts_with("#%2F")) {
            uri.insert(1, "/properties/value");
        }
    }
    detail::visit_subschemas(schema,
                             [](Json &child, std::optional<std::string_view>) {
                                 rebase_output_references(child);
                                 return true;
                             });
}

Json legacy_raw_output_schema(Json semantic) {
    Json envelope{
        {"type", "object"},
        {"required", {"value"}},
        {"additionalProperties", false},
    };
    if (semantic.contains("$schema") && !semantic.contains("$id")) {
        envelope.emplace("$schema", std::move(semantic.at("$schema")));
        semantic.erase("$schema");
    }
    rebase_output_references(semantic);
    envelope.emplace("properties", Json{{"value", std::move(semantic)}});
    return envelope;
}

bool valid_tool_name(std::string_view name) {
    constexpr std::size_t max_tool_name_bytes = 128;
    if (name.empty() || name.size() > max_tool_name_bytes) {
        return false;
    }
    return std::ranges::all_of(name, [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
    });
}

std::vector<Content> single_text_content(std::string text) {
    std::vector<Content> content;
    content.emplace_back(TextContent{.text = std::move(text)});
    return content;
}

struct TaskCapabilityRequired : std::exception {};

class MessageDomBuilder {
  public:
    explicit MessageDomBuilder(std::size_t max_depth) : max_depth_(max_depth) {}

    bool null() { return scalar(nullptr); }
    bool boolean(bool value) { return scalar(value); }
    bool number_integer(Json::number_integer_t value) { return scalar(value); }
    bool number_unsigned(Json::number_unsigned_t value) {
        return scalar(value);
    }
    bool number_float(Json::number_float_t value,
                      const Json::string_t & /*unused*/) {
        return scalar(value);
    }
    bool string(Json::string_t &value) { return scalar(std::move(value)); }
    bool binary(Json::binary_t &value) { return scalar(std::move(value)); }

    bool start_object(std::size_t /*unused*/) { return start(Json::object()); }
    bool start_array(std::size_t /*unused*/) { return start(Json::array()); }
    bool end_object() { return end(); }
    bool end_array() { return end(); }

    bool key(Json::string_t &name) {
        check_depth();
        auto &frame = frames_.back();
        auto [entry, inserted] =
            frame.container->emplace(std::move(name), nullptr);
        if (!inserted) {
            throw ParseError("Duplicate JSON object key");
        }
        frame.member = &entry.value();
        return true;
    }

    [[nodiscard]] bool parse_error(std::size_t /*unused*/,
                                   const std::string & /*unused*/,
                                   const Json::exception & /*unused*/) const {
        return false;
    }

    Json finish() && { return std::move(result_); }

  private:
    struct Frame {
        Json *container;
        Json *member = nullptr;
    };

    void check_depth() const {
        if (frames_.size() > max_depth_) {
            throw ParseError("Maximum JSON nesting depth exceeded");
        }
    }

    Json &append(Json value) {
        check_depth();
        if (frames_.empty()) {
            return result_ = std::move(value);
        }
        auto &frame = frames_.back();
        if (frame.container->is_array()) {
            return frame.container->emplace_back(std::move(value));
        }
        return *std::exchange(frame.member, nullptr) = std::move(value);
    }

    bool scalar(Json value) {
        append(std::move(value));
        return true;
    }

    bool start(Json value) {
        auto &container = append(std::move(value));
        // A parent receives no more elements until this container is closed.
        frames_.push_back({.container = &container});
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
struct ProgressState {
    std::mutex mutex;
    Server::NotificationSink sink;
    Json token;
    std::stop_token stop;
    std::optional<double> last;
    std::optional<LogLevel> log_level;

    bool log(LogLevel level, const Json &data, std::string_view logger) {
        std::scoped_lock lock(mutex);
        const auto &log_levels = detail::protocol::log_levels;
        const auto index = static_cast<std::size_t>(level);
        if (!sink || !log_level || stop.stop_requested() ||
            level < *log_level || index >= log_levels.size()) {
            return false;
        }
        auto note = detail::protocol::write_notification("notifications/message");
        auto &params = note["params"];
        params = {{"level", log_levels[index]}, {"data", data}};
        if (!logger.empty()) {
            params["logger"] = logger;
        }
        return sink(note);
    }

    bool report(double progress, std::optional<double> total,
                std::string_view message) {
        std::scoped_lock lock(mutex);
        if (!sink || stop.stop_requested() || !std::isfinite(progress) ||
            (last && progress <= *last) || (total && !std::isfinite(*total))) {
            return false;
        }
        auto note =
            detail::protocol::write_notification("notifications/progress");
        auto &params = note["params"];
        params = {{"progressToken", token}, {"progress", progress}};
        if (total) {
            params["total"] = *total;
        }
        if (!message.empty()) {
            params["message"] = message;
        }
        if (!sink(note)) {
            return false;
        }
        last = progress;
        return true;
    }
};

struct RequestProgress {
    std::shared_ptr<ProgressState> state;

    ~RequestProgress() {
        if (state) {
            std::scoped_lock lock(state->mutex);
            state->sink = {};
        }
    }
};

bool matches_legacy_identity(const Session &session, const AuthContext *auth) {
    if (!session.legacy_identity) {
        return true;
    }
    const auto &identity = *session.legacy_identity;
    return identity.authenticated == (auth != nullptr) &&
           (!auth || (identity.issuer == auth->issuer &&
                      identity.subject == auth->subject));
}

std::optional<CacheOperation> cache_operation(protocol::Method method) {
    switch (method) {
    case protocol::Method::discover: return CacheOperation::discover;
    case protocol::Method::list_tools: return CacheOperation::list_tools;
    case protocol::Method::list_prompts: return CacheOperation::list_prompts;
    case protocol::Method::list_resources: return CacheOperation::list_resources;
    case protocol::Method::list_resource_templates:
        return CacheOperation::list_resource_templates;
    case protocol::Method::read_resource: return CacheOperation::read_resource;
    default: return std::nullopt;
    }
}

CacheHint adjust_cache_hint(CacheHint hint, const AuthContext *auth,
                           const Json &params) {
    if (params.contains("inputResponses") || params.contains("requestState")) {
        return {};
    }
    if (auth && (!auth->issuer.empty() || !auth->subject.empty() ||
                 !auth->scopes.empty() || !auth->claims.empty() ||
                 auth->expires_at)) {
        hint.scope = CacheScope::private_;
        if (auth->expires_at) {
            const auto now = std::chrono::system_clock::now();
            hint.ttl = *auth->expires_at <= now
                           ? std::chrono::milliseconds::zero()
                           : std::min(hint.ttl,
                                      std::chrono::duration_cast<std::chrono::milliseconds>(
                                          *auth->expires_at - now));
        }
    }
    return hint;
}

} // namespace

bool ClientCapabilitiesView::supports_sampling() const {
    return protocol::object_member(capabilities_, "sampling") != nullptr;
}

bool ClientCapabilitiesView::supports_roots() const {
    return protocol::object_member(capabilities_, "roots") != nullptr;
}

bool ClientCapabilitiesView::supports_elicitation() const {
    return supports_form_elicitation() || supports_url_elicitation();
}

bool ClientCapabilitiesView::supports_form_elicitation() const {
    return protocol::supports_elicitation(capabilities_, version_, "form");
}

bool ClientCapabilitiesView::supports_url_elicitation() const {
    return protocol::supports_elicitation(capabilities_, version_, "url");
}

bool ClientCapabilitiesView::supports_tasks() const {
    return version_ == ProtocolVersion::v2026_07_28 && capabilities_ &&
           protocol::supports_tasks(*capabilities_);
}

bool ClientCapabilitiesView::supports_apps() const {
    return capabilities_ && apps::supports(*capabilities_);
}

bool ClientCapabilitiesView::supports_extension(std::string_view id) const {
    return extension(id) != nullptr;
}

const Json *ClientCapabilitiesView::extension(std::string_view id) const {
    return protocol::extension(capabilities_, id);
}

struct ToolResult::State {
    State(std::vector<Content> items, bool error, std::optional<Json> object)
        : content(std::move(items)), is_error(error),
          structured(std::move(object)) {}

    const std::vector<Content> content;
    const bool is_error;
    bool has_supplied_content = false;
    std::optional<Json> structured;
    std::optional<Json> error_details;
    std::optional<Json> task;
    std::optional<Json> input_requests;
    Json input_state;
    std::once_flag wire_once;
    Json wire;
};

ToolResult::ToolResult(std::vector<Content> content, bool is_error,
                       std::optional<Json> structured)
    : state_(std::make_shared<State>(std::move(content), is_error,
                                     std::move(structured))) {}

ToolResult ToolResult::structured(Json object) {
    return structured(std::move(object), default_protocol_version);
}

ToolResult ToolResult::structured(Json value, ProtocolVersion version) {
    if (version == ProtocolVersion::v2025_11_25 && !value.is_object()) {
        throw std::invalid_argument("structuredContent must be an object");
    }
    auto text = value.dump();
    return {single_text_content(std::move(text)), false, std::move(value)};
}

ToolResult ToolResult::deferred(Json snapshot) {
    ToolResult result({}, false, std::nullopt);
    result.state_->task = std::move(snapshot);
    return result;
}

ToolResult ToolResult::text(std::string text) {
    return from_content(single_text_content(std::move(text)));
}

ToolResult ToolResult::error(std::string text) {
    return from_content(single_text_content(std::move(text)), true);
}

ToolResult ToolResult::error(std::string text, ToolErrorDetails details) {
    if (details.code.empty()) {
        throw std::invalid_argument("Tool error code must not be empty");
    }
    Json wire{{"code", std::move(details.code)},
              {"details", std::move(details.details)}};
    if (details.path) {
        wire.emplace("path", std::move(*details.path));
    }
    auto result = error(std::move(text));
    result.state_->error_details = std::move(wire);
    return result;
}

ToolResult ToolResult::from_content(std::vector<Content> content,
                                    bool is_error) {
    return {std::move(content), is_error, std::nullopt};
}

ToolResult ToolResult::from_content(std::vector<Content> content,
                                    Json structured, ProtocolVersion version) {
    if (version == ProtocolVersion::v2025_11_25 && !structured.is_object()) {
        throw std::invalid_argument("structuredContent must be an object");
    }
    ToolResult result(std::move(content), false, std::move(structured));
    result.state_->has_supplied_content = true;
    return result;
}

ToolResult ToolResult::input_required(InputRequired request) {
    ToolResult result({}, false, std::nullopt);
    result.state_->input_requests =
        detail::protocol::write_input_requests(request);
    result.state_->input_state = std::move(request.state);
    return result;
}

ToolResult ToolResult::input_required(std::vector<FormElicitation> forms,
                                      Json state) {
    return input_required(InputRequired{std::move(forms), std::move(state)});
}

const std::vector<Content> &ToolResult::content() const noexcept {
    static const std::vector<Content> empty;
    return state_ ? state_->content : empty;
}

bool ToolResult::is_error() const noexcept {
    return state_ && state_->is_error;
}

bool ToolResult::has_structured_content() const noexcept {
    return state_ && state_->structured.has_value();
}

bool ToolResult::is_complete_result() const noexcept {
    return state_ && !state_->task && !state_->input_requests;
}

Json ToolResult::wire_content() const {
    if (!state_) {
        return nullptr;
    }
    auto items = Json::array();
    for (const auto &item : content()) {
        items.push_back(protocol::write_content(item));
    }
    Json result{{"content", std::move(items)}, {"isError", is_error()}};
    if (state_->error_details) {
        result["_meta"] = {{protocol::tool_error_details_key,
                            *state_->error_details}};
    }
    return result;
}

Json ToolResult::to_wire() const & {
    auto result = wire_content();
    if (state_ && state_->structured) {
        result.emplace("structuredContent", *state_->structured);
    }
    return result;
}

Json ToolResult::to_wire() && {
    auto result = wire_content();
    if (state_ && state_->structured) {
        // Only the dispatcher consumes its local result. A copy retained by
        // the callback must keep both its payload and its JSON projection.
        if (state_.use_count() == 1) {
            result.emplace("structuredContent", std::move(*state_->structured));
        } else {
            result.emplace("structuredContent", *state_->structured);
        }
    }
    return result;
}

const Json &ToolResult::json() const {
    static const Json empty;
    if (!state_) {
        return empty;
    }
    std::call_once(state_->wire_once, [this] { state_->wire = to_wire(); });
    return state_->wire;
}

Json rpc_error(Json id, int code, std::string message) {
    return {
        {"jsonrpc", "2.0"},
        {"id", std::move(id)},
        {"error", {{"code", code}, {"message", std::move(message)}}},
    };
}

Json parse_message(std::string_view bytes, std::size_t max_depth) {
    try {
        MessageDomBuilder builder(max_depth);
        if (Json::sax_parse(bytes.begin(), bytes.end(), &builder)) {
            return std::move(builder).finish();
        }
    } catch (const Json::exception &) {
        throw ParseError("Invalid JSON message");
    }
    throw ParseError("Invalid JSON message");
}

struct detail::SubscriptionStream {
    SubscriptionOptions limits;
    Json id;
    Json filter;
    std::optional<std::chrono::system_clock::time_point> expires;
    std::mutex mutex;
    std::condition_variable_any changed;
    std::deque<std::pair<Json, std::size_t>> pending;
    std::size_t pending_bytes = 0;
    std::vector<std::string> legacy_uris;
    std::size_t filter_bytes = 0;
    bool closed = false;
    bool overflowed = false;

    void close() {
        closed = true;
        pending.clear();
        pending_bytes = 0;
        changed.notify_all();
    }

    void close_legacy() {
        close();
        legacy_uris.clear();
        filter_bytes = 0;
    }

    void push(std::string_view method,
              std::optional<std::string_view> uri) {
        std::scoped_lock lock(mutex);
        if (closed) {
            return;
        }
        auto note = protocol::write_notification(method);
        auto &params = note["params"];
        if (!id.is_null()) {
            params["_meta"] = {{protocol::subscription_id_key, id}};
        }
        if (uri) {
            params["uri"] = *uri;
        }
        const auto bytes = note.dump().size();
        if (pending.size() == limits.max_pending_events ||
            bytes > limits.max_pending_bytes - pending_bytes) {
            overflowed = true;
            close();
            return;
        }
        pending.emplace_back(std::move(note), bytes);
        pending_bytes += bytes;
        changed.notify_one();
    }

    bool overflow() {
        std::scoped_lock lock(mutex);
        return overflowed;
    }

    std::optional<Json> next(std::stop_token stop,
                             const std::function<bool()> &identity_active) {
        std::unique_lock lock(mutex);
        const auto ready = [&] { return closed || !pending.empty(); };
        const auto expired = [&] {
            return expires && *expires <= std::chrono::system_clock::now();
        };
        if (identity_active) {
            using namespace std::chrono;
            do {
                lock.unlock();
                bool valid = false;
                try {
                    valid = identity_active();
                } catch (...) {
                    // Provider errors invalidate the stream.
                }
                lock.lock();
                if (!valid || expired() || stop.stop_requested()) {
                    return std::nullopt;
                }
                if (ready()) {
                    break;
                }
                constexpr auto interval = seconds(1);
                if (expires) {
                    changed.wait_until(lock, stop,
                        std::min(*expires, system_clock::now() + interval), ready);
                } else {
                    changed.wait_for(lock, stop, interval, ready);
                }
            } while (!closed);
        } else if (expires) {
            changed.wait_until(lock, stop, *expires, ready);
        } else {
            changed.wait(lock, stop, ready);
        }
        if (closed || stop.stop_requested() || pending.empty() || expired()) {
            return std::nullopt;
        }
        auto frame = std::move(pending.front());
        pending.pop_front();
        pending_bytes -= frame.second;
        return std::move(frame.first);
    }
};

struct Server::Impl {
    struct Entry {
        const protocol::ToolDescriptor descriptor;
        ToolDefinition::ContextHandler handler;
        const ToolExecution execution;
        const std::vector<std::string> required_scopes;
        const std::vector<std::string> required_client_capabilities;
        const std::vector<std::string> required_client_extensions;
        std::mutex mutex;
        Entry(protocol::ToolDescriptor tool, ToolDefinition::ContextHandler fn,
              ToolExecution policy, std::vector<std::string> scopes,
              std::vector<std::string> required_capabilities,
              std::vector<std::string> required_extensions)
            : descriptor(std::move(tool)), handler(std::move(fn)),
              execution(policy), required_scopes(std::move(scopes)),
              required_client_capabilities(std::move(required_capabilities)),
              required_client_extensions(std::move(required_extensions)) {}

        bool permits(const AuthContext *auth) const {
            return detail::permits_scopes(auth, required_scopes);
        }

        ToolResult invoke(const RequestContext &context,
                          const Json &arguments) {
            std::unique_lock lock(mutex, std::defer_lock);
            if (execution != ToolExecution::Concurrent) {
                // Serialized callbacks cannot recursively call their own tool.
                lock.lock();
            }
            if (context.stop_token.stop_requested()) {
                return ToolResult::error("Request cancelled");
            }
            return handler(context, arguments);
        }
    };
    using Completers = std::map<std::string, CompletionHandler, std::less<>>;
    bool has_completions = false;
    bool logging = false;
    RequestObserver request_observer;
    InitializedObserver initialized_observer;
    std::map<CacheOperation, CacheHint> cache_hints;
    struct Prompt {
        Completers completions;
        Json descriptor;
        std::map<std::string, bool, std::less<>> required_arguments;
        InteractivePromptHandler render;
        std::vector<std::string> required_scopes;
        std::mutex mutex;

        [[nodiscard]] bool accepts(const Json &arguments) const {
            for (const auto &[key, value] : arguments.items()) {
                if (!value.is_string() || !required_arguments.contains(key)) {
                    return false;
                }
            }
            return std::ranges::all_of(
                required_arguments, [&](const auto &entry) {
                    return !entry.second || arguments.contains(entry.first);
                });
        }
    };
    std::map<std::string, std::unique_ptr<Prompt>, std::less<>> prompts;
    struct Resource {
        Json descriptor;
        InteractiveResourceReader read;
        std::vector<std::string> required_scopes;
        std::mutex mutex;
        Resource(Json info, InteractiveResourceReader reader)
            : descriptor(std::move(info)), read(std::move(reader)) {}
    };
    std::map<std::string, std::unique_ptr<Resource>, std::less<>> resources;
    struct TemplateResource {
        Completers completions;
        Json descriptor;
        detail::UriTemplate pattern;
        InteractiveResourceTemplateReader read;
        std::vector<std::string> required_scopes;
        std::mutex mutex;

        TemplateResource(Json info, std::string_view uri_template,
                         InteractiveResourceTemplateReader reader,
                         std::vector<std::string> scopes)
            : descriptor(std::move(info)), pattern(uri_template),
              read(std::move(reader)), required_scopes(std::move(scopes)) {}
    };
    std::map<std::string, std::unique_ptr<TemplateResource>, std::less<>>
        resource_templates;

    bool has_resources() const {
        return !resources.empty() || !resource_templates.empty();
    }
    std::string name, version;
    ServerMetadata metadata;
    // Rebuilt by set_metadata and copied into each modern response.
    Json server_info;
    protocol::Implementation implementation() const {
        const auto text = [](const std::optional<std::string> &value)
            -> std::optional<std::string_view> {
            if (value) {
                return *value;
            }
            return std::nullopt;
        };
        return {.name = name,
                .version = version,
                .title = text(metadata.title),
                .description = text(metadata.description),
                .website_url = text(metadata.website_url),
                .icons = metadata.icons ? &*metadata.icons : nullptr};
    }
    std::optional<std::string_view> instructions() const {
        if (metadata.instructions) {
            return *metadata.instructions;
        }
        return std::nullopt;
    }
    const Json *result_meta() const {
        return metadata.meta ? &*metadata.meta : nullptr;
    }
    std::shared_ptr<TaskStorage> tasks;
    const ToolRegistration registration;
    std::atomic<bool> serving = false;
    mutable std::shared_mutex registry_mutex;
    std::map<std::string, std::unique_ptr<Entry>, std::less<>> tools;
    Entry *find_tool(std::string_view name) const {
        std::shared_lock lock(registry_mutex, std::defer_lock);
        if (!sealed.load(std::memory_order_acquire)) {
            lock.lock();
        }
        const auto it = tools.find(name);
        return it == tools.end() ? nullptr : it->second.get();
    }
    using Subscription = detail::SubscriptionStream;
    std::optional<SubscriptionOptions> subscriptions_options;
    Json extensions = Json::object();
    mutable std::mutex subscriptions_mutex;
    mutable std::vector<std::shared_ptr<Subscription>> subscriptions;
    mutable std::vector<std::weak_ptr<Subscription>> legacy_subscriptions;
    mutable bool subscriptions_closed = false;

    // Caller holds subscriptions_mutex, which protects legacy membership.
    bool subscription_capacity_available(std::size_t limit) const {
        std::erase_if(legacy_subscriptions, [](const auto &entry) {
            const auto stream = entry.lock();
            return !stream || stream->closed || stream->legacy_uris.empty();
        });
        return subscriptions.size() < limit &&
               legacy_subscriptions.size() < limit - subscriptions.size();
    }

    struct SubscriptionRegistration {
        const Impl &server;
        std::shared_ptr<Subscription> stream;
        ~SubscriptionRegistration() {
            std::scoped_lock lock(server.subscriptions_mutex);
            std::erase(server.subscriptions, stream);
        }
    };

    bool can_read_subscription_resource(std::string_view uri,
                                        const AuthContext *auth) const {
        if (const auto exact = resources.find(uri); exact != resources.end()) {
            return detail::permits_scopes(auth, exact->second->required_scopes);
        }
        auto matching = 0;
        for (const auto &[name, resource] : resource_templates) {
            if (detail::permits_scopes(auth, resource->required_scopes) &&
                resource->pattern.match(uri)) {
                ++matching;
                if (matching > 1) {
                    return false;
                }
            }
        }
        return matching == 1;
    }

    Json subscription_filter(const Json &requested, const Session &session,
                             const AuthContext *auth) const {
        auto accepted = Json::object();
        const auto flag = [&](const char *name, bool supported) {
            if (supported && requested.value(name, false)) {
                accepted[name] = true;
            }
        };
        flag("toolsListChanged", true);
        flag("promptsListChanged", !prompts.empty());
        flag("resourcesListChanged", has_resources());
        if (const auto uris = requested.find("resourceSubscriptions");
            uris != requested.end()) {
            auto allowed = Json::array();
            for (const auto &value : *uris) {
                const auto &uri = value.get_ref<const std::string &>();
                if (can_read_subscription_resource(uri, auth) &&
                    (!session.authorize_subscription_resource ||
                     session.authorize_subscription_resource(uri)) &&
                    std::ranges::find(allowed, value) == allowed.end()) {
                    allowed.push_back(value);
                }
            }
            if (!allowed.empty()) {
                accepted["resourceSubscriptions"] = std::move(allowed);
            }
        }
        return accepted;
    }

    void publish_subscription(std::string_view method, const char *flag,
                              std::optional<std::string_view> uri = {}) const {
        std::scoped_lock lock(subscriptions_mutex);
        for (const auto &stream : subscriptions) {
            if (const auto entry = stream->filter.find(flag);
                entry != stream->filter.end() &&
                (!uri || std::ranges::any_of(*entry, [&](const Json &value) {
                    return detail::json_string_equals(value, *uri);
                }))) {
                stream->push(method, uri);
            }
        }
        if (uri) {
            std::erase_if(legacy_subscriptions, [&](const auto &entry) {
                const auto stream = entry.lock();
                if (!stream) {
                    return true;
                }
                if (std::ranges::find(stream->legacy_uris, *uri) !=
                    stream->legacy_uris.end()) {
                    stream->push(method, uri);
                }
                return false;
            });
        }
    }

    using Principal = std::optional<std::pair<std::string, std::string>>;
    struct InputRound {
        protocol::Method method;
        std::string operation;
        std::string arguments;
        std::string application_metadata;
        Principal principal;
        Json requests;
        Json state;
        Json answers = Json::object();
        std::chrono::steady_clock::time_point created{};
        std::size_t number;
        std::size_t fixed_bytes = 0;
        std::size_t answer_bytes = 2; // Serialized empty JSON object.

        std::size_t stored_bytes() const noexcept {
            return fixed_bytes + answer_bytes;
        }
    };
    struct ResumedInput {
        Json pending;
        Json state;
        Json answers;
        Json missing_capabilities = Json::object();
        std::size_t round_number = 0;
    };
    InputContinuationLimits input_limits;
    mutable std::mutex input_mutex;
    mutable std::map<std::string, InputRound, std::less<>> input_rounds;
    mutable std::size_t input_bytes = 0;

    static Principal input_principal(const AuthContext *auth) {
        if (auth) {
            return std::pair{auth->issuer, auth->subject};
        }
        return std::nullopt;
    }

    std::optional<std::string>
    start_input_round(protocol::Method method, std::string_view operation,
                      const Json &arguments, const Json &application_metadata,
                      const AuthContext *auth, const Json &requests,
                      const Json &state, std::size_t previous_round) const {
        if (previous_round == std::numeric_limits<std::size_t>::max() ||
            (input_limits.max_rounds && previous_round >= input_limits.max_rounds) ||
            (input_limits.max_inputs_per_round &&
             requests.size() > input_limits.max_inputs_per_round)) {
            return std::nullopt;
        }
        InputRound round{.method = method,
                         .operation = std::string(operation),
                         .arguments = arguments.dump(),
                         .application_metadata = application_metadata.dump(),
                         .principal = input_principal(auth),
                         .requests = requests,
                         .state = state,
                         .number = previous_round + 1};
        const auto principal_size =
            auth ? auth->issuer.size() + auth->subject.size() : 0;
        round.fixed_bytes = round.operation.size() + round.arguments.size() +
                            round.application_metadata.size() + requests.dump().size() + state.dump().size() +
                            principal_size;
        if (round.fixed_bytes > input_limits.max_continuation_bytes - round.answer_bytes) {
            return std::nullopt;
        }
        std::scoped_lock lock(input_mutex);
        const auto now = std::chrono::steady_clock::now();
        std::erase_if(input_rounds, [&](const auto &entry) {
            if (std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - entry.second.created) < input_limits.ttl) {
                return false;
            }
            input_bytes -= entry.second.stored_bytes();
            return true;
        });
        const auto bytes = round.stored_bytes();
        if (input_rounds.size() >= input_limits.capacity ||
            bytes > input_limits.max_stored_bytes - input_bytes) {
            return std::nullopt;
        }
        auto token = detail::random_id();
        round.created = now;
        if (!input_rounds.emplace(token, std::move(round)).second) {
            return std::nullopt;
        }
        input_bytes += bytes;
        return token;
    }

    std::optional<ResumedInput>
    resume_input_round(std::string_view token, protocol::Method method,
                       std::string_view operation, const Json &arguments,
                       const Json &application_metadata, const AuthContext *auth,
                       const Json &answers, const Json *capabilities) const {
        const auto encoded_args = arguments.dump();
        const auto encoded_metadata = application_metadata.dump();
        const auto principal = input_principal(auth);
        std::scoped_lock lock(input_mutex);
        const auto found = input_rounds.find(token);
        if (found == input_rounds.end()) {
            return std::nullopt;
        }
        auto &round = found->second;
        if (std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - round.created) >=
            input_limits.ttl) {
            input_bytes -= round.stored_bytes();
            input_rounds.erase(found);
            return std::nullopt;
        }
        if (round.method != method || round.operation != operation ||
            round.arguments != encoded_args ||
            round.application_metadata != encoded_metadata || round.principal != principal) {
            return std::nullopt;
        }
        auto missing = protocol::missing_input_capabilities(
            round.requests, capabilities, ProtocolVersion::v2026_07_28);
        if (!missing.empty()) {
            return ResumedInput{nullptr, nullptr, nullptr, std::move(missing)};
        }
        auto received = round.answers;
        for (const auto &[key, answer] : answers.items()) {
            const auto request = round.requests.find(key);
            if (request == round.requests.end() || received.contains(key)) {
                continue;
            }
            if (!protocol::valid_input_answer(*request, answer)) {
                return std::nullopt;
            }
            received[key] = answer;
        }
        const auto answer_bytes = received.dump().size();
        if (answer_bytes > input_limits.max_continuation_bytes - round.fixed_bytes) {
            return std::nullopt;
        }
        if (received.size() < round.requests.size()) {
            const auto additional_bytes = answer_bytes - round.answer_bytes;
            if (additional_bytes > input_limits.max_stored_bytes - input_bytes) {
                return std::nullopt;
            }
            auto pending = Json::object();
            for (const auto &[key, request] : round.requests.items()) {
                if (!received.contains(key)) {
                    pending[key] = request;
                }
            }
            round.answers = std::move(received);
            round.answer_bytes = answer_bytes;
            input_bytes += additional_bytes;
            return ResumedInput{std::move(pending), nullptr, nullptr};
        }
        ResumedInput result{Json::object(), std::move(round.state),
                            std::move(received)};
        result.round_number = round.number;
        input_bytes -= round.stored_bytes();
        input_rounds.erase(found);
        return result;
    }

    struct CatalogCursor {
        std::string last_key;
        std::size_t generation;
        std::string partition;
        std::chrono::steady_clock::time_point expires;

        std::size_t stored_bytes() const noexcept {
            return last_key.size() + partition.size();
        }
    };
    CatalogLimits catalog_limits;
    mutable std::mutex cursor_mutex;
    mutable std::map<std::string, CatalogCursor, std::less<>> cursors;
    mutable std::size_t cursor_bytes = 0;

    void configure_catalog(std::size_t items,
                           std::optional<std::size_t> bytes = std::nullopt) {
        if (items == 0 || (bytes && *bytes == 0)) {
            throw std::invalid_argument("Catalog page limits must be positive");
        }
        std::unique_lock lock(registry_mutex);
        if (serving.load() || sealed.load()) {
            throw std::logic_error(
                "Configure catalog pagination before serving requests");
        }
        catalog_limits.max_items_per_page = items;
        if (bytes) {
            catalog_limits.max_bytes_per_page = *bytes;
        }
    }

    template <class Catalog, class Select, class Success,
              class Visible = std::nullptr_t>
    Json catalog_page(std::string_view field, const Catalog &catalog,
                      const Json &params, ProtocolVersion wire_version,
                      const AuthContext *auth, const RequestId &id,
                      std::string_view cursor_error, Select select,
                      const Success &success, const Json *capabilities,
                      Visible visible = nullptr) const {
        const auto invalid_cursor = [&] {
            return rpc_error(protocol::write_id(id),
                             protocol::error_code::invalid_params,
                             std::string(cursor_error));
        };
        const auto over_budget = [&] {
            return rpc_error(
                protocol::write_id(id), protocol::error_code::internal_error,
                "Catalog response exceeds the configured page byte limit");
        };
        const auto serialization_error = [&] {
            return rpc_error(protocol::write_id(id),
                             protocol::error_code::internal_error,
                             "Could not serialize MCP response");
        };
        const auto size_of =
            [](const Json &value) -> std::optional<std::size_t> {
            try {
                return value.dump().size();
            } catch (const Json::type_error &) {
                return std::nullopt;
            }
        };
        const auto listing = protocol::read_list_tools(params);
        if (!listing || !protocol::optional_object_member(params, "_meta")) {
            return invalid_cursor();
        }
        auto scopes = auth ? auth->scopes : std::vector<std::string>{};
        std::ranges::sort(scopes);
        scopes.erase(std::unique(scopes.begin(), scopes.end()), scopes.end());
        auto metadata = protocol::catalog_metadata(
            params.value("_meta", Json::object()));
        metadata.erase(std::string(protocol::capabilities_key));
        std::string partition;
        try {
            partition = Json::array(
                {field, protocol_version_name(wire_version), auth != nullptr,
                 auth ? auth->issuer : "", auth ? auth->subject : "", scopes,
                 capabilities ? *capabilities : Json::object(), std::move(metadata)})
                            .dump();
        } catch (const Json::type_error &) {
            return invalid_cursor();
        }
        const auto now = std::chrono::steady_clock::now();
        const auto outgoing_expiry = now + std::chrono::minutes(5);
        std::optional<std::chrono::steady_clock::time_point> incoming_expiry;
        auto item = catalog.begin();
        if (listing->cursor) {
            std::scoped_lock lock(cursor_mutex);
            const auto found = cursors.find(*listing->cursor);
            if (found == cursors.end() || found->second.expires <= now ||
                found->second.generation != catalog.size() ||
                found->second.partition != partition) {
                return invalid_cursor();
            }
            item = catalog.upper_bound(found->second.last_key);
            incoming_expiry = found->second.expires;
        }
        const auto wrap_page = [&](Json page) {
            auto expiry = incoming_expiry;
            if (page.contains("nextCursor")) {
                expiry = expiry ? std::min(*expiry, outgoing_expiry)
                                : outgoing_expiry;
            }
            std::optional<std::chrono::milliseconds> ttl_limit;
            if (expiry) {
                ttl_limit = std::max(
                    std::chrono::milliseconds::zero(),
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        *expiry - std::chrono::steady_clock::now()));
            }
            return success(std::move(page), "complete", ttl_limit);
        };
        Json result{{std::string(field), Json::array()}};
        const auto budget = catalog_limits.max_bytes_per_page;
        const auto final_overhead = size_of(wrap_page(result));
        if (!final_overhead) {
            return serialization_error();
        }
        if (*final_overhead > budget) {
            return over_budget();
        }
        result["nextCursor"] = std::string(detail::random_id_hex_size, '0');
        const auto continued_overhead = size_of(wrap_page(result));
        if (!continued_overhead) {
            return serialization_error();
        }
        result.erase("nextCursor");
        auto &entries = result.at(std::string(field));
        std::size_t entries_bytes = 0;
        // Try to finish without a cursor, and keep the prefix that fits one.
        std::size_t continued_count = 0;
        std::string last_key;
        const auto next_visible = [&](auto first) {
            return std::find_if(
                first, catalog.end(), [&](const auto &candidate) {
                    if constexpr (!std::is_same_v<Visible, std::nullptr_t>) {
                        if (!visible(candidate.second->descriptor)) {
                            return false;
                        }
                    }
                    return detail::permits_scopes(
                        auth, candidate.second->required_scopes);
                });
        };
        item = next_visible(item);
        while (item != catalog.end() &&
               entries.size() < catalog_limits.max_items_per_page) {
            const auto next = next_visible(std::next(item));
            auto descriptor = select(item->second->descriptor);
            const auto bytes = size_of(descriptor);
            if (!bytes) {
                return serialization_error();
            }
            const std::size_t comma = entries.empty() ? 0 : 1;
            const auto remaining = budget - *final_overhead - entries_bytes;
            if (comma > remaining || *bytes > remaining - comma) {
                break;
            }
            entries.push_back(std::move(descriptor));
            entries_bytes += comma + *bytes;
            if (*continued_overhead <= budget &&
                entries_bytes <= budget - *continued_overhead) {
                continued_count = entries.size();
                last_key = item->first;
            }
            item = next;
        }
        if (item != catalog.end()) {
            if (continued_count == 0) {
                return over_budget();
            }
            auto &array = entries.get_ref<Json::array_t &>();
            array.resize(continued_count);
            CatalogCursor cursor{std::move(last_key), catalog.size(),
                                 std::move(partition),
                                 outgoing_expiry};
            constexpr std::size_t max_cursors = 1024;
            constexpr std::size_t max_cursor_bytes = 16 * detail::default_message_bytes;
            const auto bytes = cursor.stored_bytes();
            if (bytes > max_cursor_bytes) {
                return rpc_error(protocol::write_id(id),
                                 protocol::error_code::invalid_params,
                                 "Catalog cursor context exceeds the byte limit");
            }
            std::scoped_lock lock(cursor_mutex);
            std::erase_if(cursors, [&](const auto &entry) {
                if (entry.second.expires > now) {
                    return false;
                }
                cursor_bytes -= entry.second.stored_bytes();
                return true;
            });
            while (cursors.size() == max_cursors ||
                   bytes > max_cursor_bytes - cursor_bytes) {
                const auto oldest = std::ranges::min_element(
                    cursors, {},
                    [](const auto &entry) { return entry.second.expires; });
                cursor_bytes -= oldest->second.stored_bytes();
                cursors.erase(oldest);
            }
            const auto token = detail::random_id();
            if (!cursors.emplace(token, std::move(cursor)).second) {
                throw std::runtime_error("Catalog cursor collision");
            }
            cursor_bytes += bytes;
            result["nextCursor"] = token;
        }
        return wrap_page(std::move(result));
    }

    // Published under registry_mutex after the last possible insertion.
    mutable std::atomic<bool> sealed = false;
    Impl(std::string n, std::string v, ToolRegistration policy)
        : name(std::move(n)), version(std::move(v)), registration(policy) {
        server_info = protocol::write_implementation(implementation());
    }
};

Server::Server(std::string name, std::string version)
    : Server(std::move(name), std::move(version),
             ToolRegistration::before_serving) {}

Server::Server(std::string name, std::string version,
               ToolRegistration registration)
    : impl_(std::make_unique<Impl>(std::move(name), std::move(version),
                                   registration)) {
    if (impl_->name.empty() || impl_->version.empty()) {
        throw std::invalid_argument("Server name and version cannot be empty");
    }
}
Server::~Server() = default;

ServerMetadata Server::metadata() const {
    std::shared_lock lock(impl_->registry_mutex);
    return impl_->metadata;
}

Server &Server::set_metadata(ServerMetadata metadata) {
    if ((metadata.website_url && metadata.website_url->empty()) ||
        (metadata.icons &&
         std::ranges::any_of(*metadata.icons, [](const Icon &icon) {
             return icon.src.empty();
         }))) {
        throw std::invalid_argument(
            "Server websiteUrl and icon sources cannot be empty");
    }
    if (metadata.meta) {
        if (!metadata.meta->is_object()) {
            throw std::invalid_argument(
                "Server result metadata must be an object");
        }
        for (const auto &[key, value] : metadata.meta->items()) {
            if (protocol::reserved_meta_key(key)) {
                throw std::invalid_argument(
                    "Reserved MCP server result metadata key");
            }
        }
    }
    if (metadata.server_info_publication !=
            ServerInfoPublication::every_result &&
        metadata.server_info_publication !=
            ServerInfoPublication::discovery_only) {
        throw std::invalid_argument("Invalid serverInfo publication");
    }
    std::unique_lock lock(impl_->registry_mutex);
    if (impl_->serving.load() || impl_->sealed.load()) {
        throw std::logic_error("Configure server metadata before serving");
    }
    // implementation() reads the stored metadata: swap it in, build the
    // serverInfo object, and restore the previous value if that throws.
    std::swap(impl_->metadata, metadata);
    try {
        impl_->server_info =
            protocol::write_implementation(impl_->implementation());
    } catch (...) {
        std::swap(impl_->metadata, metadata);
        throw;
    }
    lock.unlock();
    return *this;
}

Server &Server::set_instructions(std::string_view text) {
    std::string owned{text};
    std::unique_lock lock(impl_->registry_mutex);
    if (impl_->serving.load() || impl_->sealed.load()) {
        throw std::logic_error("Configure server metadata before serving");
    }
    impl_->metadata.instructions = std::move(owned);
    return *this;
}
Server::Server(Server &&) noexcept = default;
Server &Server::operator=(Server &&) noexcept = default;

void Server::set_catalog_page_size(std::size_t size) {
    impl_->configure_catalog(size);
}

void Server::set_catalog_limits(CatalogLimits limits) {
    impl_->configure_catalog(limits.max_items_per_page,
                             limits.max_bytes_per_page);
}

void Server::set_input_continuation_limits(InputContinuationLimits limits) {
    if (!limits.capacity || limits.ttl <= std::chrono::milliseconds::zero() ||
        limits.max_continuation_bytes < 2 || !limits.max_stored_bytes) {
        throw std::invalid_argument("Invalid input continuation limits");
    }
    std::unique_lock lock(impl_->registry_mutex);
    if (impl_->serving.load() || impl_->sealed.load()) {
        throw std::logic_error("Configure input continuations before serving");
    }
    impl_->input_limits = limits;
}

void Server::enable_tasks(std::shared_ptr<TaskStore> store) {
    enable_task_storage(std::move(store));
}

void Server::enable_task_storage(std::shared_ptr<TaskStorage> store) {
    if (!store) {
        throw std::invalid_argument("A task store is required");
    }
    std::unique_lock lock(impl_->registry_mutex);
    if (impl_->tasks || impl_->serving.load() || impl_->sealed.load()) {
        throw std::logic_error(
            "Configure the task store once before serving requests");
    }
    impl_->tasks = std::move(store);
}

void Server::enable_subscriptions(SubscriptionOptions options) {
    if (!options.max_active || !options.max_pending_events ||
        !options.max_pending_bytes || !options.max_resource_uris) {
        throw std::invalid_argument("Subscription limits must be positive");
    }
    std::unique_lock lock(impl_->registry_mutex);
    if (impl_->serving.load() || impl_->sealed.load()) {
        throw std::logic_error("Configure subscriptions before serving");
    }
    impl_->subscriptions_options = options;
}

void Server::register_extension(std::string id, Json settings) {
    if (id.empty() || id == protocol::tasks_extension || !settings.is_object()) {
        throw std::invalid_argument("Invalid server extension ID or settings");
    }
    std::unique_lock lock(impl_->registry_mutex);
    if (impl_->serving.load() || impl_->sealed.load()) {
        throw std::logic_error("Register extensions before serving");
    }
    if (!impl_->extensions.emplace(std::move(id), std::move(settings)).second) {
        throw std::invalid_argument("Server extension is already registered");
    }
}

void Server::enable_logging() {
    std::unique_lock lock(impl_->registry_mutex);
    if (impl_->serving.load() || impl_->sealed.load()) {
        throw std::logic_error("Configure logging before serving");
    }
    impl_->logging = true;
}

void Server::set_cache_hint(CacheOperation operation, CacheHint hint) {
    if (hint.ttl.count() < 0 ||
        (hint.scope != CacheScope::private_ && hint.scope != CacheScope::public_) ||
        operation < CacheOperation::discover || operation > CacheOperation::read_resource) {
        throw std::invalid_argument("Invalid MCP cache hint");
    }
    std::unique_lock lock(impl_->registry_mutex);
    if (impl_->serving.load() || impl_->sealed.load()) {
        throw std::logic_error("Configure cache hints before serving");
    }
    impl_->cache_hints.insert_or_assign(operation, hint);
}

void Server::set_request_observer(RequestObserver observer) {
    std::unique_lock lock(impl_->registry_mutex);
    if (impl_->serving.load() || impl_->sealed.load()) {
        throw std::logic_error("Configure the request observer before serving");
    }
    impl_->request_observer.swap(observer);
    // An old callback can release host-owned state outside the registry lock.
    lock.unlock();
}

Server &Server::on_initialized(InitializedObserver observer) {
    std::unique_lock lock(impl_->registry_mutex);
    if (impl_->serving.load() || impl_->sealed.load()) {
        throw std::logic_error("Configure the initialized observer before serving");
    }
    impl_->initialized_observer.swap(observer);
    return *this;
}

bool Server::accept_initialized(Session &session,
                                const protocol::Notification &notification,
                                const AuthContext *auth) const {
    const auto &params = notification.operation.params;
    if (notification.operation.method != protocol::Method::initialized ||
        session.phase != Session::Phase::initialized ||
        session.version != ProtocolVersion::v2025_11_25 ||
        !params.is_object() || detail::identity_expired(auth) ||
        !matches_legacy_identity(session, auth)) {
        return false;
    }
    if (const auto meta = params.find("_meta");
        meta != params.end() &&
        (!meta->is_object() || meta->contains(protocol::version_key))) {
        return false;
    }
    session.phase = Session::Phase::ready;
    return true;
}

void Server::observe_initialized(const Session &session) const noexcept {
    if (!impl_->initialized_observer) {
        return;
    }
    const auto client = session.legacy_client;
    try {
        impl_->initialized_observer({
            .version = session.version,
            .client_info = client ? &client->info : nullptr,
            .client_capabilities = client ? &client->capabilities : nullptr,
        });
    } catch (...) {
        // Observers cannot roll back a completed handshake.
    }
}

void Server::notify_tools_changed() const {
    impl_->publish_subscription("notifications/tools/list_changed",
                                "toolsListChanged");
}

void Server::notify_prompts_changed() const {
    impl_->publish_subscription("notifications/prompts/list_changed",
                                "promptsListChanged");
}

void Server::notify_resources_changed() const {
    impl_->publish_subscription("notifications/resources/list_changed",
                                "resourcesListChanged");
}

void Server::notify_resource_updated(std::string_view uri) const {
    impl_->publish_subscription("notifications/resources/updated",
                                "resourceSubscriptions", uri);
}

void Server::prepare_legacy_subscriptions(Session &session) const {
    if (impl_->subscriptions_options && impl_->has_resources()) {
        auto stream = std::make_shared<Impl::Subscription>();
        stream->limits = *impl_->subscriptions_options;
        session.legacy_subscriptions = std::move(stream);
    }
}

void Server::close_legacy_subscriptions(const Session &session) const {
    const auto &stream = session.legacy_subscriptions;
    if (!stream) {
        return;
    }
    std::scoped_lock lock(impl_->subscriptions_mutex, stream->mutex);
    stream->close_legacy();
    std::erase_if(impl_->legacy_subscriptions, [&](const auto &entry) {
        const auto active = entry.lock();
        return !active || active == stream;
    });
}

bool Server::take_legacy_notification(const Session &session, Json &notification,
                                      const AuthContext *auth) const {
    bool overflow = false;
    return take_legacy_notification(session, notification, auth, overflow);
}

bool Server::take_legacy_notification(const Session &session, Json &notification,
                                      const AuthContext *auth, bool &overflow) const {
    overflow = false;
    notification = nullptr;
    if (detail::identity_expired(auth) || !matches_legacy_identity(session, auth)) {
        return false;
    }
    const auto &stream = session.legacy_subscriptions;
    if (!stream) {
        return false;
    }
    std::scoped_lock lock(impl_->subscriptions_mutex, stream->mutex);
    if (impl_->subscriptions_closed || stream->closed) {
        overflow = stream->overflowed;
        return false;
    }
    while (!stream->pending.empty()) {
        auto [note, bytes] = std::move(stream->pending.front());
        stream->pending.pop_front();
        stream->pending_bytes -= bytes;
        const auto &uri = note.at("params").at("uri").get_ref<const std::string &>();
        if (impl_->can_read_subscription_resource(uri, auth)) {
            notification = std::move(note);
            break;
        }
    }
    return true;
}

void Server::close_subscriptions() const {
    std::scoped_lock lock(impl_->subscriptions_mutex);
    impl_->subscriptions_closed = true;
    for (const auto &stream : impl_->subscriptions) {
        std::scoped_lock stream_lock(stream->mutex);
        stream->close();
    }
    for (const auto &entry : impl_->legacy_subscriptions) {
        if (const auto stream = entry.lock()) {
            std::scoped_lock stream_lock(stream->mutex);
            stream->close_legacy();
        }
    }
    impl_->legacy_subscriptions.clear();
}

Server &Server::add_task_tool(ToolDefinition tool, TaskStarter start,
                              std::optional<std::chrono::milliseconds> ttl) {
    return register_dynamic_task_tool(std::move(tool), {}, std::move(start), {}, ttl);
}

Server &Server::add_task_tool(std::string name, std::string description,
                              Json input_schema, TaskStarter start,
                              std::vector<std::string> required_scopes,
                              ToolDefinition::ContextHandler fallback,
                              std::optional<std::chrono::milliseconds> ttl) {
    return add_interactive_task_tool(
        std::move(name), std::move(description), std::move(input_schema),
        {}, std::move(start), std::move(required_scopes), std::move(fallback), ttl);
}

Server &Server::add_interactive_task_tool(
    std::string name, std::string description, Json input_schema,
    TaskInput input_stage, TaskStarter start,
    std::vector<std::string> required_scopes,
    ToolDefinition::ContextHandler fallback,
    std::optional<std::chrono::milliseconds> ttl) {
    auto tool = ToolDefinition::contextual(
        std::move(name), std::move(input_schema), std::move(fallback));
    tool.description(std::move(description));
    return register_dynamic_task_tool(std::move(tool), std::move(input_stage),
                                      std::move(start), std::move(required_scopes), ttl);
}

Server &Server::register_dynamic_task_tool(
    ToolDefinition tool, TaskInput input_stage, TaskStarter start,
    std::vector<std::string> required_scopes,
    std::optional<std::chrono::milliseconds> ttl) {
    if (!start) {
        throw std::invalid_argument("Missing task starter");
    }
    auto prepare = [start = std::move(start), input_stage = std::move(input_stage)](
                       const RequestContext &context, const Json &arguments)
                       mutable -> TaskPreparation {
        if (input_stage) {
            if (auto request = input_stage(context, arguments)) {
                return std::move(*request);
            }
        }
        return PreparedTask{[&start, &arguments](TaskHandle task, const RequestContext &ctx) {
            start(std::move(task), ctx, arguments);
        }};
    };
    return register_task_tool(std::move(tool), std::move(prepare),
                              std::move(required_scopes), ttl);
}

Server &
Server::register_task_tool(ToolDefinition tool, PrepareTask prepare,
                           std::vector<std::string> required_scopes,
                           std::optional<std::chrono::milliseconds> ttl) {
    std::shared_ptr<TaskStorage> store;
    {
        std::shared_lock lock(impl_->registry_mutex);
        store = impl_->tasks;
    }
    if (!store) {
        throw std::logic_error(
            "Configure a task store before registering task tools");
    }
    if (ttl && dynamic_cast<TaskStore *>(store.get())) {
        TaskStore::validate_ttl(*ttl);
    }
    for (auto &scope : required_scopes) {
        tool.require_scope(std::move(scope));
    }
    tool.handler_ =
        [store, ttl, scopes = tool.required_scopes_, prepare = std::move(prepare),
         requires_structured_result = tool.output_.has_value(),
         fallback = std::move(tool.handler_)](const RequestContext &context,
                                              const Json &arguments) mutable {
            if (!context.capabilities().supports_tasks()) {
                if (fallback) {
                    return fallback(context, arguments);
                }
                throw TaskCapabilityRequired{};
            }
            if (context.stop_requested()) {
                throw std::runtime_error("Task start cancelled");
            }
            auto preparation = prepare(context, arguments);
            if (auto *request = std::get_if<InputRequired>(&preparation)) {
                return ToolResult::input_required(std::move(*request));
            }
            if (context.stop_requested()) {
                throw std::runtime_error("Task start cancelled");
            }
            auto task = store->create(context.auth, scopes, ttl);
            task.requires_structured_result_ = requires_structured_result;
            auto seed = task.snapshot();
            if (!protocol::valid_task(seed, false)) {
                throw std::runtime_error("Task provider returned an invalid snapshot");
            }
            // A provider may block in create() or snapshot(). Recheck both
            // lifetimes before handing domain work to the application.
            if (seed.at("status") != "working" ||
                task.stop_token().stop_requested()) {
                throw std::runtime_error("Task is no longer available");
            }
            if (context.stop_requested()) {
                (void)store->cancel(
                    seed.at("taskId").get_ref<const std::string &>(),
                    context.auth);
                throw std::runtime_error("Task start cancelled");
            }
            try {
                auto task_context = context;
                task_context.progress_reporter = {};
                std::get<PreparedTask>(preparation)(task, task_context);
            } catch (const ToolError &error) {
                (void)task.complete(ToolResult::error(error.what()));
            } catch (...) {
                (void)task.fail(detail::protocol::error_code::internal_error,
                                "Task starter failed");
            }
            return ToolResult::deferred(std::move(seed));
        };
    return add_tool(std::move(tool));
}

Server &Server::add_raw_prompt(PromptDescriptor descriptor,
                               PromptHandler render,
                               std::vector<std::string> required_scopes) {
    if (!render) {
        throw std::invalid_argument("Prompt requires a handler");
    }
    return add_interactive_prompt(
        std::move(descriptor),
        [render = std::move(render)](const RequestContext &context,
                                     const Json &arguments) mutable {
            return render(context, arguments);
        },
        std::move(required_scopes));
}

Server &
Server::add_interactive_prompt(PromptDescriptor descriptor,
                               InteractivePromptHandler render,
                               std::vector<std::string> required_scopes) {
    if (descriptor.name.empty() || !render) {
        throw std::invalid_argument("Prompt requires a name and handler");
    }
    auto prompt = std::make_unique<Impl::Prompt>();
    prompt->render = std::move(render);
    prompt->required_scopes = std::move(required_scopes);
    auto &info = prompt->descriptor;
    info = {{"name", descriptor.name}};
    if (descriptor.title) {
        info.emplace("title", *descriptor.title);
    }
    if (descriptor.description) {
        info.emplace("description", *descriptor.description);
    }
    auto arguments = Json::array();
    for (const auto &argument : descriptor.arguments) {
        if (argument.name.empty() ||
            !prompt->required_arguments
                 .emplace(argument.name, argument.required)
                 .second) {
            throw std::invalid_argument(
                "Prompt argument names must be nonempty and unique");
        }
        Json field{{"name", argument.name}, {"required", argument.required}};
        if (argument.description) {
            field.emplace("description", *argument.description);
        }
        if (argument.title) {
            field.emplace("title", *argument.title);
        }
        arguments.push_back(std::move(field));
    }
    info.emplace("arguments", std::move(arguments));
    if (!descriptor.icons.empty()) {
        info.emplace("icons", protocol::write_icons(descriptor.icons));
    }
    std::unique_lock lock(impl_->registry_mutex);
    if (impl_->serving.load() || impl_->sealed.load()) {
        throw std::logic_error("Register prompts before serving requests");
    }
    if (!impl_->prompts
             .try_emplace(std::move(descriptor.name), std::move(prompt))
             .second) {
        throw std::invalid_argument("Duplicate prompt name");
    }
    return *this;
}

Server &Server::add_resource(ResourceLink descriptor, ResourceReader read,
                             std::vector<std::string> required_scopes) {
    if (!read) {
        throw std::invalid_argument("Resource requires a reader");
    }
    return add_interactive_resource(
        std::move(descriptor),
        [read = std::move(read)](const RequestContext &context) mutable {
            return read(context);
        },
        std::move(required_scopes));
}

Server &
Server::add_interactive_resource(ResourceLink descriptor,
                                 InteractiveResourceReader read,
                                 std::vector<std::string> required_scopes) {
    if (descriptor.name.empty() || descriptor.uri.empty() || !read) {
        throw std::invalid_argument("Resource requires a name, URI and reader");
    }
    auto info = protocol::write_content(descriptor);
    info.erase("type");
    auto resource =
        std::make_unique<Impl::Resource>(std::move(info), std::move(read));
    resource->required_scopes = std::move(required_scopes);
    std::unique_lock lock(impl_->registry_mutex);
    if (impl_->serving.load(std::memory_order_relaxed) ||
        impl_->sealed.load(std::memory_order_relaxed)) {
        throw std::logic_error("Register resources before serving requests");
    }
    if (!impl_->resources
             .try_emplace(std::move(descriptor.uri), std::move(resource))
             .second) {
        throw std::invalid_argument("Duplicate resource URI");
    }
    return *this;
}

Server &
Server::add_resource_template(ResourceTemplate descriptor,
                              ResourceTemplateReader read,
                              std::vector<std::string> required_scopes) {
    if (!read) {
        throw std::invalid_argument("Resource template requires a reader");
    }
    return add_interactive_resource_template(
        std::move(descriptor),
        [read = std::move(read)](const RequestContext &context,
                                 std::string_view uri,
                                 const Json &arguments) mutable {
            return read(context, uri, arguments);
        },
        std::move(required_scopes));
}

Server &Server::add_interactive_resource_template(
    ResourceTemplate descriptor, InteractiveResourceTemplateReader read,
    std::vector<std::string> required_scopes) {
    if (descriptor.name.empty() || !read) {
        throw std::invalid_argument(
            "Resource template requires a name and reader");
    }
    Json info{{"name", descriptor.name},
              {"uriTemplate", descriptor.uri_template}};
    if (descriptor.title) {
        info.emplace("title", *descriptor.title);
    }
    if (descriptor.description) {
        info.emplace("description", *descriptor.description);
    }
    if (descriptor.mime_type) {
        info.emplace("mimeType", *descriptor.mime_type);
    }
    auto entry = std::make_unique<Impl::TemplateResource>(
        std::move(info), descriptor.uri_template, std::move(read),
        std::move(required_scopes));
    std::unique_lock lock(impl_->registry_mutex);
    if (impl_->serving.load() || impl_->sealed.load()) {
        throw std::logic_error(
            "Register resource templates before serving requests");
    }
    if (!impl_->resource_templates
             .try_emplace(std::move(descriptor.uri_template), std::move(entry))
             .second) {
        throw std::invalid_argument("Duplicate resource template URI");
    }
    return *this;
}

Server &Server::add_completion(CompletionReference reference,
                               std::string argument,
                               CompletionHandler complete) {
    if (!complete || argument.empty()) {
        throw std::invalid_argument(
            "Completion requires an argument and handler");
    }
    std::unique_lock lock(impl_->registry_mutex);
    if (impl_->serving.load() || impl_->sealed.load()) {
        throw std::logic_error("Register completions before serving requests");
    }
    auto &handlers = std::visit(
        [&](const auto &target) -> Impl::Completers & {
            if constexpr (std::is_same_v<std::decay_t<decltype(target)>,
                                         PromptReference>) {
                const auto entry = impl_->prompts.find(target.name);
                if (entry != impl_->prompts.end() &&
                    entry->second->required_arguments.contains(argument)) {
                    return entry->second->completions;
                }
            } else {
                const auto entry = impl_->resource_templates.find(target.uri);
                if (entry != impl_->resource_templates.end() &&
                    entry->second->pattern.has_variable(argument)) {
                    return entry->second->completions;
                }
            }
            throw std::invalid_argument(
                "Unknown completion target or argument");
        },
        reference);
    if (!handlers.try_emplace(std::move(argument), std::move(complete))
             .second) {
        throw std::invalid_argument("Duplicate completion handler");
    }
    impl_->has_completions = true;
    return *this;
}

Server &Server::add_raw_tool(std::string name, std::string description,
                             Json input, Handler handler,
                             std::optional<Json> output) {
    return add_tool(ToolDefinition(std::move(name), std::move(input),
                                   std::move(handler), std::move(output))
                        .description(std::move(description)));
}

Server &Server::add_tool(ToolDefinition tool) {
    return register_tools(std::span(&tool, 1));
}

Server &Server::add_tools(ToolGroup group) {
    return register_tools(group.tools_);
}

Server &Server::register_tools(std::span<ToolDefinition> tools) {
    decltype(impl_->tools) prepared;
    for (auto &tool : tools) {
        if (!valid_tool_name(tool.name_)) {
            throw std::invalid_argument("Invalid tool name");
        }
        if (!tool.handler_) {
            throw std::invalid_argument("Empty tool handler");
        }
        if (!named_object_schema(tool.input_)) {
            throw std::invalid_argument("inputSchema must describe an object");
        }
        if (tool.output_) {
            ToolDefinition::validate_output_schema(*tool.output_);
        }
        if (tool.legacy_value_envelope_ &&
            (!tool.output_ || !named_object_schema(*tool.output_) ||
             !tool.output_->contains("properties") ||
             !tool.output_->at("properties").contains("value"))) {
            throw std::invalid_argument(
                "Expected the legacy value envelope schema");
        }
        std::optional<Json> raw_legacy_schema;
        if (tool.output_ && !named_object_schema(*tool.output_)) {
            raw_legacy_schema = legacy_raw_output_schema(*tool.output_);
        }
        if (prepared.contains(tool.name_)) {
            throw std::invalid_argument("Duplicate tool name: " + tool.name_);
        }

        protocol::ToolDescriptor descriptor{
            .name = tool.name_,
            .description = std::move(tool.description_),
            .title = std::move(tool.title_),
            .input_schema = std::move(tool.input_),
            .output_schema = std::move(tool.output_),
            .annotations = std::move(tool.annotations_),
            .icons = std::move(tool.icons_),
            .metadata = std::move(tool.metadata_),
            .legacy_value_envelope = tool.legacy_value_envelope_,
            .raw_legacy_schema = std::move(raw_legacy_schema),
        };
        prepared.emplace(std::move(tool.name_),
                         std::make_unique<Impl::Entry>(
                             std::move(descriptor), std::move(tool.handler_),
                             tool.execution_,
                             std::move(tool.required_scopes_),
                             std::move(tool.required_client_capabilities_),
                             std::move(tool.required_client_extensions_)));
    }

    std::unique_lock lock(impl_->registry_mutex);
    if (impl_->sealed.load(std::memory_order_relaxed)) {
        throw std::logic_error("Register tools before serving requests");
    }
    for (const auto &entry : prepared) {
        if (impl_->tools.contains(entry.first)) {
            throw std::invalid_argument("Duplicate tool name: " + entry.first);
        }
    }
    impl_->tools.merge(prepared);
    return *this;
}

void Server::seal() const {
    if (impl_->sealed.load(std::memory_order_acquire)) {
        return;
    }
    std::unique_lock lock(impl_->registry_mutex);
    impl_->sealed.store(true, std::memory_order_release);
}

void Server::begin_serving() const {
    if (impl_->registration == ToolRegistration::before_serving) {
        seal();
    } else if (!impl_->serving.load(std::memory_order_acquire)) {
        std::unique_lock lock(impl_->registry_mutex);
        impl_->serving.store(true, std::memory_order_release);
    }
}

const Json *Server::tool_input_schema(std::string_view name) const {
    return tool_input_schema(name, nullptr);
}

const Json *Server::tool_input_schema(std::string_view name,
                                      const AuthContext *auth) const {
    const auto *entry = impl_->find_tool(name);
    return (entry && entry->permits(auth)) ? &entry->descriptor.input_schema
                                           : nullptr;
}

Json Server::list_tools() const { return list_tools(default_protocol_version); }

Json Server::list_tools(ProtocolVersion version) const {
    return list_tools(version, nullptr);
}

Json Server::list_tools(ProtocolVersion version,
                        const AuthContext *auth) const {
    protocol::ListToolsResult result;
    {
        std::shared_lock lock(impl_->registry_mutex, std::defer_lock);
        if (!impl_->sealed.load(std::memory_order_acquire)) {
            lock.lock();
        }
        result.tools.reserve(impl_->tools.size());
        for (const auto &[name, entry] : impl_->tools) {
            if (entry->permits(auth)) {
                result.tools.emplace_back(entry->descriptor);
            }
        }
    }
    // Entries are immutable and registration only inserts new entries.
    return protocol::write_result(result, version);
}

std::optional<Json> Server::dispatch(Session &session,
                                     const Json &request) const {
    return dispatch(session, request, {});
}

std::optional<Json> Server::dispatch(Session &session, const Json &request,
                                     std::stop_token stop_token) const {
    return dispatch(session, request, std::move(stop_token), nullptr);
}

std::optional<Json> Server::dispatch(Session &session, const Json &request,
                                     std::stop_token stop_token,
                                     const AuthContext *auth) const {
    return dispatch(session, request, std::move(stop_token), auth, {});
}

std::optional<Json> Server::dispatch(Session &session, const Json &request,
                                     std::stop_token stop_token,
                                     const AuthContext *auth,
                                     NotificationSink notify) const {
    begin_serving();
    if (!impl_->request_observer) {
        return dispatch_message(session, request, std::move(stop_token), auth,
                                std::move(notify));
    }
    const auto envelope = protocol::read_envelope(request);
    const auto *call = std::get_if<protocol::Request>(&envelope);
    if (!call) {
        return dispatch_message(session, request, std::move(stop_token), auth,
                                std::move(notify));
    }
    const auto &[method, name, params] = call->operation;
    const auto meta = params.find("_meta");
    const bool modern = method == protocol::Method::discover ||
                        (meta != params.end() && meta->contains(protocol::version_key));
    const bool known = method != protocol::Method::unknown ||
                       name == "logging/setLevel" ||
                       name == "resources/subscribe" || name == "resources/unsubscribe";
    RequestObservation event{
        .method = known ? name : "unknown",
        .version = modern ? ProtocolVersion::v2026_07_28 : session.version,
        .elapsed = {},
        .outcome = RequestOutcome::internal_error,
    };
    const auto started = std::chrono::steady_clock::now();
    const auto report = [&] {
        event.elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - started);
        event.stop_requested = stop_token.stop_requested();
        try {
            impl_->request_observer(event);
        } catch (...) {
            // Observability must not alter the protocol exchange.
        }
    };
    std::optional<Json> response;
    try {
        response = dispatch_message(session, request, stop_token, auth,
                                    std::move(notify));
    } catch (...) {
        report();
        throw;
    }
    if (!response) {
        event.outcome = RequestOutcome::no_response;
    } else if (const auto error = response->find("error"); error != response->end()) {
        event.outcome = RequestOutcome::protocol_error;
        event.rpc_error_code = error->at("code").get<std::int64_t>();
    } else {
        const auto &result = response->at("result");
        const auto type = result.find("resultType");
        const auto failed = result.find("isError");
        if (type != result.end() && *type == "input_required") {
            event.outcome = RequestOutcome::input_required;
        } else if (type != result.end() && *type == "task") {
            event.outcome = RequestOutcome::task;
        } else if (failed != result.end() && *failed == true) {
            event.outcome = RequestOutcome::tool_error;
        } else {
            event.outcome = RequestOutcome::complete;
        }
    }
    report();
    return response;
}

std::optional<Json> Server::dispatch_message(Session &session, const Json &request,
                                            std::stop_token stop_token,
                                            const AuthContext *auth,
                                            NotificationSink notify) const {
    const auto message = protocol::read_envelope(request);
    if (const auto *error = std::get_if<protocol::RpcError>(&message)) {
        return rpc_error(error->id ? protocol::write_id(*error->id)
                                   : Json(nullptr),
                         error->code, std::string(error->message));
    }
    if (const auto *notification =
            std::get_if<protocol::Notification>(&message)) {
        if (accept_initialized(session, *notification, auth)) {
            observe_initialized(session);
        }
        return std::nullopt;
    }
    const auto *call = std::get_if<protocol::Request>(&message);
    if (call == nullptr) {
        return std::nullopt; // The server does not issue requests yet.
    }

    const auto &[method, method_name, params] = call->operation;
    const auto &id = call->id;
    const auto fail = [&id](int code, std::string message) {
        return rpc_error(protocol::write_id(id), code, std::move(message));
    };
    if (detail::identity_expired(auth)) {
        return fail(-32000, "MCP identity expired");
    }
    if (!matches_legacy_identity(session, auth)) {
        return fail(-32001, "MCP session identity does not match");
    }
    if (!params.is_object()) {
        return fail(detail::protocol::error_code::invalid_params,
                    "params must be an object");
    }
    const auto meta = params.find("_meta");
    if (meta != params.end() && !meta->is_object()) {
        return fail(protocol::error_code::invalid_params,
                    "_meta must be an object");
    }
    const bool modern =
        method == protocol::Method::discover ||
        (meta != params.end() && meta->contains(protocol::version_key));
    const Json *capabilities = nullptr;
    const Json *client_info = nullptr;
    std::optional<LogLevel> requested_log_level;
    if (modern) {
        if (session.phase != Session::Phase::fresh) {
            return fail(detail::protocol::error_code::invalid_request,
                        "Modern request on an initialized legacy session");
        }
        if (meta == params.end()) {
            return fail(detail::protocol::error_code::invalid_params,
                        "Modern requests require _meta");
        }
        const auto *requested =
            protocol::read_string(*meta, protocol::version_key);
        if (requested == nullptr) {
            return fail(detail::protocol::error_code::invalid_params,
                        "Missing protocol version");
        }
        if (*requested != protocol_version_name(ProtocolVersion::v2026_07_28)) {
            auto reply = fail(detail::protocol::error_code::unsupported_version,
                              "Unsupported protocol version");
            reply.at("error").emplace(
                "data", Json{
                            {"requested", *requested},
                            {"supported", protocol::supported_versions()},
                        });
            return reply;
        }
        const auto caps = meta->find(protocol::capabilities_key);
        if (caps == meta->end() || !caps->is_object()) {
            return fail(detail::protocol::error_code::invalid_params,
                        "clientCapabilities must be an object");
        }
        capabilities = &*caps;
        const auto extensions = caps->find("extensions");
        if (extensions != caps->end() &&
            (!extensions->is_object() ||
             !std::ranges::all_of(*extensions, [](const Json &settings) {
                 return settings.is_object();
             }))) {
            return fail(detail::protocol::error_code::invalid_params,
                        "extensions must map identifiers to settings objects");
        }
        if (const auto info = meta->find(protocol::client_info_key);
            info != meta->end()) {
            if (!protocol::read_implementation(*info)) {
                return fail(detail::protocol::error_code::invalid_params,
                            "Invalid clientInfo");
            }
            client_info = &*info;
        }
        if (const auto level = meta->find(protocol::log_level_key);
            level != meta->end()) {
            if (!level->is_string() ||
                !(requested_log_level =
                      protocol::read_log_level(level->get_ref<const std::string &>()))) {
                return fail(protocol::error_code::invalid_params,
                            "Invalid request logging level");
            }
        }
    }
    const auto operation = modern ? cache_operation(method) : std::nullopt;
    CacheHint hint;
    if (operation) {
        if (const auto configured = impl_->cache_hints.find(*operation);
            configured != impl_->cache_hints.end()) {
            hint = adjust_cache_hint(configured->second, auth, params);
        }
    }
    const auto success = [&](Json result, std::string_view type = "complete",
                             std::optional<std::chrono::milliseconds> ttl_limit =
                                 std::nullopt) {
        if (modern) {
            if (operation && type == "complete") {
                const auto ttl = ttl_limit ? std::min(hint.ttl, *ttl_limit)
                                           : hint.ttl;
                result.emplace("ttlMs", ttl.count());
                result.emplace("cacheScope",
                               hint.scope == CacheScope::public_ ? "public" : "private");
            }
            result.get_ref<Json::object_t &>().insert_or_assign("resultType",
                                                                type);
            if (impl_->metadata.server_info_publication ==
                    ServerInfoPublication::every_result ||
                method == protocol::Method::discover) {
                auto &meta_object =
                    *result.emplace("_meta", Json::object()).first;
                meta_object.get_ref<Json::object_t &>().insert_or_assign(
                    std::string(protocol::server_info_key), impl_->server_info);
            }
        }
        return protocol::write_success(id, std::move(result));
    };
    if (method == protocol::Method::discover) {
        Json advertised{{"tools", Json::object()}};
        if (impl_->logging) {
            advertised.emplace("logging", Json::object());
        }
        if (!impl_->extensions.empty()) {
            advertised.emplace("extensions", impl_->extensions);
        }
        if (impl_->tasks) {
            advertised["extensions"][protocol::tasks_extension] = Json::object();
        }
        if (!impl_->prompts.empty()) {
            advertised.emplace("prompts", Json::object());
        }
        if (impl_->has_completions) {
            advertised.emplace("completions", Json::object());
        }
        if (impl_->has_resources()) {
            advertised.emplace("resources", Json::object());
        }
        if (session.can_listen && impl_->subscriptions_options) {
            advertised["tools"]["listChanged"] = true;
            if (advertised.contains("prompts")) {
                advertised["prompts"]["listChanged"] = true;
            }
            if (advertised.contains("resources")) {
                advertised["resources"] = {{"listChanged", true},
                                           {"subscribe", true}};
            }
        }
        return success(protocol::write_result(protocol::DiscoverResult{
            .capabilities = std::move(advertised),
            .instructions = impl_->instructions(),
            .meta = impl_->result_meta(),
        }));
    }
    if (method == protocol::Method::listen) {
        if (!modern || !session.can_listen || !impl_->subscriptions_options ||
            !notify) {
            return fail(protocol::error_code::method_not_found,
                        "Subscriptions are unavailable on this transport");
        }
        const auto &limits = *impl_->subscriptions_options;
        const auto filter = params.find("notifications");
        if (filter == params.end() || !protocol::valid_subscription_filter(
                                          *filter, limits.max_resource_uris)) {
            return fail(protocol::error_code::invalid_params,
                        "Invalid subscription filter");
        }
        auto stream = std::make_shared<Impl::Subscription>();
        stream->limits = limits;
        stream->id = protocol::write_id(id);
        stream->filter = impl_->subscription_filter(*filter, session, auth);
        stream->expires = auth ? auth->expires_at : std::nullopt;
        auto ack = protocol::write_notification(
            "notifications/subscriptions/acknowledged");
        const Json meta{{protocol::subscription_id_key, stream->id}};
        ack["params"] = {{"_meta", meta}, {"notifications", stream->filter}};
        if (ack.dump().size() > limits.max_pending_bytes) {
            return fail(protocol::error_code::invalid_params,
                        "Subscription acknowledgment exceeds the configured "
                        "byte limit");
        }
        {
            std::scoped_lock lock(impl_->subscriptions_mutex);
            if (impl_->subscriptions_closed) {
                return fail(protocol::error_code::internal_error,
                            "Subscriptions have been closed");
            }
            if (!impl_->subscription_capacity_available(limits.max_active)) {
                return fail(protocol::error_code::internal_error,
                            "Subscription capacity exhausted");
            }
            impl_->subscriptions.push_back(stream);
        }
        const Impl::SubscriptionRegistration registration{*impl_, stream};
        if (stop_token.stop_requested() ||
            (stream->expires &&
             *stream->expires <= std::chrono::system_clock::now())) {
            return std::nullopt;
        }
        if (!notify(ack)) {
            return fail(protocol::error_code::internal_error,
                        "Could not send subscription acknowledgment");
        }
        while (auto note = stream->next(stop_token, session.subscription_identity_active)) {
            if (session.authorize_subscription) {
                try {
                    if (!session.authorize_subscription()) {
                        break;
                    }
                } catch (...) {
                    // Treat provider failure as revocation.
                    break;
                }
            }
            if (const auto *uri = protocol::read_string(note->at("params"), "uri")) {
                try {
                    if (!impl_->can_read_subscription_resource(*uri, auth) ||
                        (session.authorize_subscription_resource &&
                         !session.authorize_subscription_resource(*uri))) {
                        continue;
                    }
                } catch (...) {
                    continue;
                }
            }
            if (stop_token.stop_requested() ||
                (stream->expires &&
                 *stream->expires <= std::chrono::system_clock::now()) ||
                !notify(*note)) {
                return std::nullopt;
            }
        }
        if (stop_token.stop_requested() ||
            (stream->expires &&
             *stream->expires <= std::chrono::system_clock::now())) {
            return std::nullopt;
        }
        if (stream->overflow()) {
            auto error = fail(protocol::error_code::internal_error,
                              "Subscription queue overflow; refresh state and subscribe again");
            error.at("error")["data"] = {{"reason", "subscription_queue_overflow"}};
            return error;
        }
        return success({{"_meta", meta}});
    }
    if (!modern && method == protocol::Method::ping) {
        return protocol::write_success(id, Json::object());
    }
    if (!modern && method == protocol::Method::initialize) {
        if (session.phase != Session::Phase::fresh) {
            return fail(detail::protocol::error_code::invalid_request,
                        "Session already initialized");
        }
        const auto initialize = protocol::read_initialize(params);
        if (!initialize) {
            return fail(detail::protocol::error_code::invalid_params,
                        "initialize requires protocolVersion, "
                        "capabilities and clientInfo");
        }
        const auto version = ProtocolVersion::v2025_11_25;
        auto result = protocol::write_result(protocol::InitializeResult{
            .version = version,
            .capabilities = {
                .tools = protocol::ToolsCapability{false},
                .resources = impl_->has_resources(),
                .prompts = !impl_->prompts.empty(),
                .completions = impl_->has_completions,
                .logging = impl_->logging,
                .resource_subscriptions = static_cast<bool>(session.legacy_subscriptions),
            },
            .server = impl_->implementation(),
            .instructions = impl_->instructions(),
            .meta = impl_->result_meta(),
        });
        if (!impl_->extensions.empty()) {
            result["capabilities"]["extensions"] = impl_->extensions;
        }
        auto reply = protocol::write_success(id, std::move(result));
        auto client = std::make_shared<const detail::LegacyClientState>(
            params.at("clientInfo"), initialize->capabilities.advertised);
        session.legacy_identity = Session::LegacyIdentity{
            auth != nullptr, auth ? auth->issuer : "", auth ? auth->subject : ""};
        session.legacy_client = std::move(client);
        session.version = version;
        session.phase = Session::Phase::initialized;
        return reply;
    }
    if (!modern && session.phase != Session::Phase::ready) {
        return fail(detail::protocol::error_code::resource_not_found,
                    "Complete initialize and notifications/initialized first");
    }
    if (!modern) {
        if (session.legacy_client) {
            capabilities = &session.legacy_client->capabilities;
            client_info = &session.legacy_client->info;
        } else {
            // Hosts may construct an already-ready Session without a handshake.
            capabilities = &protocol::empty_object();
        }
    }
    if (!modern && session.legacy_subscriptions &&
        (method_name == "resources/subscribe" ||
         method_name == "resources/unsubscribe")) {
        const auto *uri = protocol::read_string(params, "uri");
        if (!uri || uri->empty() ||
            !protocol::optional_object_member(params, "_meta")) {
            return fail(protocol::error_code::invalid_params,
                        "Invalid resource subscription");
        }
        const bool subscribe = method_name == "resources/subscribe";
        if (subscribe &&
            (!impl_->can_read_subscription_resource(*uri, auth) ||
             (session.authorize_subscription_resource &&
              !session.authorize_subscription_resource(*uri)))) {
            return fail(protocol::error_code::resource_not_found,
                        "Resource not found");
        }
        const auto &stream = session.legacy_subscriptions;
        std::scoped_lock lock(impl_->subscriptions_mutex, stream->mutex);
        auto &uris = stream->legacy_uris;
        const auto existing = std::ranges::find(uris, *uri);
        if (!subscribe) {
            if (existing != uris.end()) {
                stream->filter_bytes -= uri->size();
                uris.erase(existing);
                std::erase_if(stream->pending, [&](const auto &frame) {
                    if (!detail::json_string_equals(frame.first.at("params").at("uri"), *uri)) {
                        return false;
                    }
                    stream->pending_bytes -= frame.second;
                    return true;
                });
            }
            return success(Json::object());
        }
        if (impl_->subscriptions_closed || stream->closed) {
            return fail(protocol::error_code::internal_error,
                        "Subscriptions have been closed");
        }
        if (existing == uris.end()) {
            if (uris.size() >= stream->limits.max_resource_uris ||
                uri->size() > stream->limits.max_pending_bytes - stream->filter_bytes) {
                return fail(protocol::error_code::invalid_params,
                            "Resource subscription limit reached");
            }
            if (uris.empty()) {
                if (!impl_->subscription_capacity_available(stream->limits.max_active)) {
                    return fail(protocol::error_code::internal_error,
                                "Subscription capacity exhausted");
                }
                impl_->legacy_subscriptions.push_back(stream);
            }
            uris.emplace_back(*uri);
            stream->filter_bytes += uri->size();
        }
        return success(Json::object());
    }
    if (!modern && impl_->logging && method_name == "logging/setLevel") {
        const auto *level = protocol::read_string(params, "level");
        const auto parsed = level ? protocol::read_log_level(*level) : std::nullopt;
        if (!parsed) {
            return fail(protocol::error_code::invalid_params,
                        "Invalid logging level");
        }
        session.log_level = *parsed;
        return protocol::write_success(id, Json::object());
    }
    const auto missing_tasks = [&] {
        if (!modern) {
            return fail(detail::protocol::error_code::invalid_params,
                        "Tool requires the modern Tasks extension");
        }
        auto error = fail(detail::protocol::error_code::missing_capability,
                          "Missing required client capability");
        error.at("error").emplace(
            "data", Json{
                        {"requiredCapabilities", protocol::task_capabilities()},
                    });
        return error;
    };
    const auto missing_input_capability = [&](Json required) {
        auto error = fail(protocol::error_code::missing_capability,
                          "Missing required client capability");
        error.at("error")["data"] = {
            {"requiredCapabilities", std::move(required)}};
        return error;
    };
    if (modern && impl_->tasks &&
        (method == protocol::Method::get_task ||
         method == protocol::Method::update_task ||
         method == protocol::Method::cancel_task)) {
        if (!protocol::supports_tasks(*capabilities)) {
            return missing_tasks();
        }
        const auto *task_id = protocol::read_string(params, "taskId");
        if (task_id == nullptr) {
            return fail(detail::protocol::error_code::invalid_params,
                        "Missing taskId");
        }
        try {
            if (method == protocol::Method::get_task) {
                if (auto snapshot = impl_->tasks->get(*task_id, auth)) {
                    if (!protocol::valid_task(*snapshot, true) ||
                        snapshot->at("taskId") != *task_id) {
                        return fail(protocol::error_code::internal_error,
                                    "Task provider returned an invalid snapshot");
                    }
                    return success(std::move(*snapshot));
                }
            } else if (method == protocol::Method::cancel_task) {
                if (impl_->tasks->cancel(*task_id, auth)) {
                    return success(Json::object());
                }
            } else {
                const auto responses = params.find("inputResponses");
                if (responses != params.end() && responses->is_object() &&
                    std::ranges::all_of(*responses, [](const Json &response) {
                        return response.is_object();
                    }) &&
                    impl_->tasks->update(*task_id, *responses, auth)) {
                    return success(Json::object());
                }
            }
        } catch (...) {
            return fail(protocol::error_code::internal_error,
                        "Task provider failed");
        }
        return fail(detail::protocol::error_code::invalid_params,
                    "Invalid task request or unknown taskId");
    }
    const auto wire_version =
        modern ? ProtocolVersion::v2026_07_28 : session.version;
    if (method == protocol::Method::list_tools) {
        std::shared_lock lock(impl_->registry_mutex, std::defer_lock);
        if (!impl_->sealed.load(std::memory_order_acquire)) {
            lock.lock();
        }
        const bool apps_supported = capabilities && apps::supports(*capabilities);
        return impl_->catalog_page(
            "tools", impl_->tools, params, wire_version, auth, id,
            "Invalid tool catalog cursor",
            [wire_version, apps_supported](const auto &descriptor) {
                auto tool = protocol::write_tool(descriptor, wire_version);
                if (!apps_supported) {
                    const auto metadata = tool.find("_meta");
                    if (metadata != tool.end() && metadata->erase("ui") &&
                        metadata->empty()) {
                        tool.erase(metadata);
                    }
                }
                return tool;
            },
            success, capabilities, [apps_supported](const auto &descriptor) {
                if (apps_supported || !descriptor.metadata) {
                    return true;
                }
                const auto ui = descriptor.metadata->find("ui");
                if (ui == descriptor.metadata->end()) {
                    return true;
                }
                const auto visibility = ui->find("visibility");
                return visibility == ui->end() || !visibility->is_array() ||
                       std::ranges::any_of(*visibility, [](const Json &entry) {
                           return entry == "model";
                       });
            });
    }
    Json app_meta;
    if (modern && (method == protocol::Method::complete ||
                   method == protocol::Method::read_resource ||
                   method == protocol::Method::get_prompt ||
                   method == protocol::Method::call_tool)) {
        app_meta = protocol::application_metadata(*meta);
    }
    const Json *visible_meta = meta == params.end() ? nullptr : &*meta;
    if (modern) {
        visible_meta = &app_meta;
    }
    RequestProgress progress;
    const auto log_level =
        impl_->logging ? (modern ? requested_log_level : session.log_level)
                       : std::nullopt;
    bool report_progress = false;
    if (notify && meta != params.end() && meta->is_object()) {
        const auto token = meta->find("progressToken");
        if (token != meta->end() && protocol::read_id(*token)) {
            progress.state = std::make_shared<ProgressState>();
            progress.state->token = *token;
            report_progress = true;
        }
    }
    if (notify && log_level && !progress.state) {
        progress.state = std::make_shared<ProgressState>();
    }
    if (progress.state) {
        progress.state->sink = std::move(notify);
        progress.state->stop = stop_token;
        progress.state->log_level = log_level;
    }
    RequestContext context{
        .id = id,
        .version = modern ? ProtocolVersion::v2026_07_28 : session.version,
        .metadata = visible_meta,
        .stop_token = std::move(stop_token),
        .client_capabilities = capabilities,
        .client_info = client_info,
        .auth = auth,
        .trace = meta != params.end() && meta->is_object()
                     ? detail::trace::read(*meta) : std::nullopt,
    };
    if (report_progress) {
        context.progress_reporter =
            [state = std::weak_ptr<ProgressState>(progress.state)](
                double value, std::optional<double> total,
                std::string_view message) {
                if (auto current = state.lock()) {
                    return current->report(value, total, message);
                }
                return false;
            };
    }
    if (progress.state && log_level) {
        context.log_reporter =
            [state = std::weak_ptr<ProgressState>(progress.state)](
                LogLevel level, const Json &data, std::string_view logger) {
                if (auto current = state.lock()) {
                    return current->log(level, data, logger);
                }
                return false;
            };
    }
    std::size_t previous_input_round = 0;
    const auto resume_input =
        [&](std::string_view name, const Json &arguments,
            std::optional<Impl::ResumedInput> &resumed) -> std::optional<Json> {
        const auto token = params.find("requestState");
        const auto answers = params.find("inputResponses");
        if (token != params.end() || answers != params.end()) {
            if (!modern || token == params.end() || !token->is_string() ||
                token->get_ref<const std::string &>().size() !=
                    detail::random_id_hex_size ||
                (answers != params.end() && !answers->is_object())) {
                return fail(protocol::error_code::invalid_params,
                            "Invalid input continuation");
            }
            if (context.stop_token.stop_requested()) {
                return fail(protocol::error_code::internal_error,
                            "Request cancelled");
            }
            resumed = impl_->resume_input_round(
                token->get_ref<const std::string &>(), method, name, arguments,
                app_meta, auth,
                answers == params.end() ? protocol::empty_object() : *answers,
                capabilities);
            if (!resumed) {
                return fail(protocol::error_code::invalid_params,
                            "Invalid input continuation");
            }
            if (!resumed->missing_capabilities.empty()) {
                return missing_input_capability(std::move(resumed->missing_capabilities));
            }
            if (!resumed->pending.empty()) {
                return success({{"requestState", *token},
                                {"inputRequests", std::move(resumed->pending)}},
                               "input_required");
            }
            context.request_state = &resumed->state;
            context.input_responses = &resumed->answers;
            previous_input_round = resumed->round_number;
        }
        return std::nullopt;
    };
    const auto publish_input = [&](std::string_view name, const Json &arguments,
                                   Json requests, const Json &state) {
        if (!modern) {
            return fail(protocol::error_code::invalid_params,
                        "Operation requires modern elicitation");
        }
        auto missing = protocol::missing_input_capabilities(
            requests, capabilities, context.version);
        if (!missing.empty()) {
            return missing_input_capability(std::move(missing));
        }
        if (context.stop_token.stop_requested()) {
            return fail(protocol::error_code::internal_error,
                        "Request cancelled");
        }
        const auto next = impl_->start_input_round(method, name, arguments,
                                                   app_meta, auth, requests, state,
                                                   previous_input_round);
        if (!next) {
            return fail(protocol::error_code::internal_error,
                        "Could not store input continuation");
        }
        return success(
            {{"requestState", *next}, {"inputRequests", std::move(requests)}},
            "input_required");
    };
    if (method == protocol::Method::complete && impl_->has_completions) {
        const auto request = protocol::read_completion_request(params);
        if (!request) {
            return fail(protocol::error_code::invalid_params,
                        "Invalid completion parameters");
        }
        const auto unknown_reference = [&] {
            return fail(protocol::error_code::invalid_params,
                        "Unknown completion reference");
        };
        const auto complete_entry = [&](auto &entry) {
            if (!detail::permits_scopes(auth, entry.required_scopes)) {
                return unknown_reference();
            }
            const auto handler = entry.completions.find(request->argument);
            if (handler == entry.completions.end()) {
                return success(protocol::write_completion_result({}));
            }
            std::scoped_lock lock(entry.mutex);
            if (context.stop_token.stop_requested()) {
                return fail(protocol::error_code::internal_error,
                            "Request cancelled");
            }
            return success(protocol::write_completion_result(
                handler->second(context, request->value, request->context)));
        };
        try {
            if (const auto *prompt =
                    std::get_if<PromptReference>(&request->reference)) {
                const auto entry = impl_->prompts.find(prompt->name);
                return entry == impl_->prompts.end()
                           ? unknown_reference()
                           : complete_entry(*entry->second);
            }
            const auto &uri =
                std::get<ResourceTemplateReference>(request->reference).uri;
            if (const auto entry = impl_->resource_templates.find(uri);
                entry != impl_->resource_templates.end()) {
                return complete_entry(*entry->second);
            }
            if (const auto entry = impl_->resources.find(uri);
                entry != impl_->resources.end() &&
                detail::permits_scopes(auth, entry->second->required_scopes)) {
                return success(protocol::write_completion_result({}));
            }
            return unknown_reference();
        } catch (...) {
            return fail(protocol::error_code::internal_error,
                        "Completion failed");
        }
    }
    if (method == protocol::Method::list_prompts && !impl_->prompts.empty()) {
        return impl_->catalog_page(
            "prompts", impl_->prompts, params, wire_version, auth, id,
            "Invalid prompt catalog cursor", std::identity{}, success, capabilities);
    }
    if (method == protocol::Method::get_prompt && !impl_->prompts.empty()) {
        const auto *name = protocol::read_string(params, "name");
        if (name == nullptr ||
            !protocol::optional_object_member(params, "_meta") ||
            !protocol::optional_object_member(params, "arguments")) {
            return fail(protocol::error_code::invalid_params,
                        "Invalid prompts/get parameters");
        }
        const auto entry = impl_->prompts.find(*name);
        if (entry == impl_->prompts.end() ||
            !detail::permits_scopes(auth, entry->second->required_scopes)) {
            return fail(protocol::error_code::invalid_params,
                        "Unknown prompt: " + *name);
        }
        const auto args = params.find("arguments");
        const auto &arguments =
            args == params.end() ? protocol::empty_object() : *args;
        auto &prompt = *entry->second;
        if (!prompt.accepts(arguments)) {
            return fail(protocol::error_code::invalid_params,
                        "Expected named string arguments matching the prompt "
                        "descriptor");
        }
        try {
            std::optional<Impl::ResumedInput> resumed;
            if (auto response = resume_input(*name, arguments, resumed)) {
                return response;
            }
            InteractiveResult<PromptResult> rendered;
            {
                std::scoped_lock lock(prompt.mutex);
                if (context.stop_token.stop_requested()) {
                    return fail(protocol::error_code::internal_error,
                                "Request cancelled");
                }
                rendered = prompt.render(context, arguments);
            }
            if (auto *required = std::get_if<InputRequired>(&rendered)) {
                return publish_input(
                    *name, arguments,
                    protocol::write_input_requests(*required),
                    required->state);
            }
            auto &result = std::get<PromptResult>(rendered);
            auto messages = Json::array();
            for (const auto &message : result.messages) {
                const auto *role =
                    message.role == ContentRole::user ? "user" : "assistant";
                messages.push_back({
                    {"role", role},
                    {"content", protocol::write_content(message.content)},
                });
            }
            Json wire{{"messages", std::move(messages)}};
            if (result.description) {
                wire.emplace("description", *result.description);
            } else if (prompt.descriptor.contains("description")) {
                wire.emplace("description",
                             prompt.descriptor.at("description"));
            }
            return success(std::move(wire));
        } catch (...) {
            return fail(protocol::error_code::internal_error,
                        "Prompt rendering failed");
        }
    }
    if (method == protocol::Method::list_resources && impl_->has_resources()) {
        return impl_->catalog_page(
            "resources", impl_->resources, params, wire_version, auth, id,
            "Invalid resource catalog cursor", std::identity{}, success, capabilities);
    }
    if (method == protocol::Method::list_resource_templates &&
        impl_->has_resources()) {
        return impl_->catalog_page(
            "resourceTemplates", impl_->resource_templates, params,
            wire_version, auth, id, "Invalid resource template catalog cursor",
            std::identity{}, success, capabilities);
    }
    if (method == protocol::Method::read_resource && impl_->has_resources()) {
        const auto *uri = protocol::read_string(params, "uri");
        if ((uri == nullptr) ||
            !protocol::optional_object_member(params, "_meta")) {
            return fail(detail::protocol::error_code::invalid_params,
                        "Invalid resource request");
        }
        const auto missing = [&] {
            auto error =
                fail(modern ? detail::protocol::error_code::invalid_params
                            : detail::protocol::error_code::resource_not_found,
                     "Resource not found");
            error.at("error").emplace("data", Json{{"uri", *uri}});
            return error;
        };
        const auto render = [&](auto &entry, auto &&reader) {
            const auto &arguments = protocol::empty_object();
            std::optional<Impl::ResumedInput> resumed;
            if (auto response = resume_input(*uri, arguments, resumed)) {
                return *response;
            }
            InteractiveResult<std::vector<ResourceContents>> rendered;
            {
                std::scoped_lock lock(entry.mutex);
                if (context.stop_token.stop_requested()) {
                    return fail(protocol::error_code::internal_error,
                                "Request cancelled");
                }
                rendered = reader();
            }
            if (auto *required = std::get_if<InputRequired>(&rendered)) {
                return publish_input(
                    *uri, arguments,
                    protocol::write_input_requests(*required),
                    required->state);
            }
            auto contents = Json::array();
            for (const auto &value :
                 std::get<std::vector<ResourceContents>>(rendered)) {
                contents.push_back(protocol::write_resource_contents(value));
            }
            return success({{"contents", std::move(contents)}});
        };
        try {
            if (const auto found = impl_->resources.find(*uri);
                found != impl_->resources.end()) {
                auto &entry = *found->second;
                if (!detail::permits_scopes(auth, entry.required_scopes)) {
                    return missing();
                }
                return render(entry, [&] { return entry.read(context); });
            }
            Impl::TemplateResource *selected = nullptr;
            Json arguments;
            for (const auto &item : impl_->resource_templates) {
                auto &entry = *item.second;
                if (!detail::permits_scopes(auth, entry.required_scopes)) {
                    continue;
                }
                if (auto match = entry.pattern.match(*uri)) {
                    if (selected) {
                        return fail(protocol::error_code::invalid_params,
                                    "Resource URI matches multiple templates");
                    }
                    selected = &entry;
                    arguments = std::move(*match);
                }
            }
            if (!selected) {
                return missing();
            }
            return render(*selected, [&] {
                return selected->read(context, *uri, arguments);
            });
        } catch (...) {
            return fail(detail::protocol::error_code::internal_error,
                        "Resource read failed");
        }
    }
    if (method == protocol::Method::call_tool) {
        if (!modern && params.contains("task")) {
            return fail(detail::protocol::error_code::invalid_params,
                        "Legacy task parameters are unsupported");
        }
        const auto invocation = protocol::read_call_tool(params);
        if (!invocation) {
            return fail(detail::protocol::error_code::invalid_params,
                        "tools/call requires name and optional object "
                        "arguments and _meta");
        }
        auto *entry = impl_->find_tool(invocation->name);
        if (entry == nullptr || !entry->permits(auth)) {
            return fail(detail::protocol::error_code::invalid_params,
                        "Unknown tool: " + std::string(invocation->name));
        }
        if (!entry->required_client_capabilities.empty() && !modern) {
            return fail(protocol::error_code::invalid_params,
                        "Tool requires per-request client capabilities");
        }
        if (!entry->required_client_capabilities.empty() ||
            !entry->required_client_extensions.empty()) {
            auto missing = Json::object();
            for (const auto &required : entry->required_client_capabilities) {
                if (!protocol::object_member(capabilities, required)) {
                    missing.emplace(required, Json::object());
                }
            }
            for (const auto &id : entry->required_client_extensions) {
                if (!context.capabilities().supports_extension(id)) {
                    missing["extensions"][id] = Json::object();
                }
            }
            if (!missing.empty()) {
                auto error = fail(modern ? protocol::error_code::missing_capability
                                         : protocol::error_code::invalid_params,
                                  "Missing required client capability");
                error.at("error")["data"] =
                    {{"requiredCapabilities", std::move(missing)}};
                return error;
            }
        }
        try {
            std::optional<Impl::ResumedInput> resumed;
            if (auto response = resume_input(invocation->name,
                                             invocation->arguments, resumed)) {
                return response;
            }
            auto result = entry->invoke(context, invocation->arguments);
            Json legacy_answers;
            Json legacy_state;
            for (unsigned round = 0;
                 !modern && session.legacy_input_exchange && result.state_ &&
                 result.state_->input_requests; ++round) {
                const auto &requests = *result.state_->input_requests;
                if (round >= 10 || context.stop_token.stop_requested() ||
                    !protocol::missing_input_capabilities(
                         requests, capabilities, ProtocolVersion::v2025_11_25)
                         .empty()) {
                    return success(
                        ToolResult::error("Legacy client input is unavailable")
                            .to_wire());
                }
                auto answers = Json::object();
                for (const auto &[key, request] : requests.items()) {
                    const auto &method = request.at("method").get_ref<const std::string &>();
                    const auto params = request.find("params");
                    auto answer = session.legacy_input_exchange(
                        method, params == request.end() ? protocol::empty_object()
                                                        : *params,
                        context.stop_token);
                    if (!answer || !protocol::valid_input_answer(request, *answer)) {
                        return success(ToolResult::error(
                            "Legacy client input did not complete").to_wire());
                    }
                    answers.emplace(key, std::move(*answer));
                }
                legacy_answers = std::move(answers);
                legacy_state = std::move(result.state_->input_state);
                context.input_responses = &legacy_answers;
                context.request_state = &legacy_state;
                if (context.stop_token.stop_requested()) {
                    return success(ToolResult::error("Request cancelled").to_wire());
                }
                result = entry->invoke(context, invocation->arguments);
            }
            if (result.state_ && result.state_->input_requests) {
                return publish_input(invocation->name, invocation->arguments,
                                     *result.state_->input_requests,
                                     result.state_->input_state);
            }
            if (result.state_ && result.state_->task) {
                return success(*result.state_->task, "task");
            }
            if (entry->descriptor.output_schema && result.missing_structured_result()) {
                throw std::runtime_error("Missing structured result");
            }
            if (!modern && entry->descriptor.raw_legacy_schema &&
                result.state_ && result.state_->structured) {
                Json wrapped{{"value", *result.state_->structured}};
                if (result.state_->has_supplied_content) {
                    auto content = result.content();
                    content.emplace_back(TextContent{wrapped.dump()});
                    result = ToolResult::from_content(
                        std::move(content), std::move(wrapped), wire_version);
                } else {
                    result = ToolResult::structured(std::move(wrapped));
                }
            }
            auto wire = std::move(result).to_wire();
            if (!modern && wire.contains("structuredContent") &&
                !wire.at("structuredContent").is_object()) {
                throw std::runtime_error(
                    "Legacy structuredContent requires an object");
            }
            return success(std::move(wire));
        } catch (const TaskCapabilityRequired &) {
            return missing_tasks();
        } catch (const ValidationError &e) {
            ToolErrorDetails details{.code = "validation_error"};
            if (!e.path().empty()) {
                details.path = e.path();
            }
            return success(ToolResult::error(e.what(), std::move(details)).to_wire());
        } catch (const ToolError &e) {
            return success(ToolResult::error(e.what()).to_wire());
        } catch (const std::exception &) {
            return success(
                ToolResult::error("Tool execution failed").to_wire());
        } catch (...) {
            return success(
                ToolResult::error("Tool execution failed").to_wire());
        }
    }
    return fail(detail::protocol::error_code::method_not_found,
                "Method not found: " + std::string(method_name));
}

} // namespace mcp
