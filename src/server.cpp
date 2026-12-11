#include <mcp/protocol.hpp>
#include <mcp/server.hpp>
#include <mcp/tool.hpp>
#include <mcp/types.hpp>
#include <mcp/validation_error.hpp>

#include "protocol_messages.hpp"
#include "random_id.hpp"
#include "resource_template.hpp"
#include "schema_children.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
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
} // namespace

struct ToolResult::State {
    State(std::vector<Content> items, bool error, std::optional<Json> object)
        : content(std::move(items)), is_error(error),
          structured(std::move(object)) {}

    const std::vector<Content> content;
    const bool is_error;
    std::optional<Json> structured;
    std::optional<Json> task;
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

ToolResult ToolResult::from_content(std::vector<Content> content,
                                    bool is_error) {
    return {std::move(content), is_error, std::nullopt};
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

Json ToolResult::wire_content() const {
    if (!state_) {
        return nullptr;
    }
    auto items = Json::array();
    for (const auto &item : content()) {
        items.push_back(protocol::write_content(item));
    }
    return {{"content", std::move(items)}, {"isError", is_error()}};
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

struct Server::Impl {
    struct Entry {
        const protocol::ToolDescriptor descriptor;
        ToolDefinition::ContextHandler handler;
        const ToolExecution execution;
        const std::vector<std::string> required_scopes;
        std::mutex mutex;
        Entry(protocol::ToolDescriptor tool, ToolDefinition::ContextHandler fn,
              ToolExecution policy, std::vector<std::string> scopes)
            : descriptor(std::move(tool)), handler(std::move(fn)),
              execution(policy), required_scopes(std::move(scopes)) {}

        bool permits(const AuthContext *auth) const {
            return detail::permits_scopes(auth, required_scopes);
        }

        ToolResult invoke(const RequestContext &context,
                          const Json &arguments) {
            if (execution == ToolExecution::Concurrent) {
                return handler(context, arguments);
            }
            // Serialized callbacks cannot recursively call their own tool.
            std::scoped_lock lock(mutex);
            return handler(context, arguments);
        }
    };
    using Completers = std::map<std::string, CompletionHandler, std::less<>>;
    bool has_completions = false;
    struct Prompt {
        Completers completions;
        Json descriptor;
        std::map<std::string, bool, std::less<>> required_arguments;
        PromptHandler render;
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
        ResourceReader read;
        std::vector<std::string> required_scopes;
        std::mutex mutex;
        Resource(Json info, ResourceReader reader)
            : descriptor(std::move(info)), read(std::move(reader)) {}
    };
    std::map<std::string, std::unique_ptr<Resource>, std::less<>> resources;
    struct TemplateResource {
        Completers completions;
        Json descriptor;
        detail::UriTemplate pattern;
        ResourceTemplateReader read;
        std::vector<std::string> required_scopes;
        std::mutex mutex;

        TemplateResource(Json info, std::string_view uri_template,
                         ResourceTemplateReader reader,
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
    std::shared_ptr<TaskStore> tasks;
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
    struct CatalogCursor {
        std::string last_key;
        std::size_t generation;
        Json partition;
        std::chrono::steady_clock::time_point expires;
    };
    std::size_t page_size = 100;
    mutable std::mutex cursor_mutex;
    mutable std::map<std::string, CatalogCursor, std::less<>> cursors;

    template <class Catalog, class Select>
    std::optional<Json>
    catalog_page(std::string_view field, const Catalog &catalog,
                 const Json &params, ProtocolVersion wire_version,
                 const AuthContext *auth, Select select) const {
        const auto listing = protocol::read_list_tools(params);
        if (!listing || !protocol::optional_object_member(params, "_meta")) {
            return std::nullopt;
        }
        auto scopes = auth ? auth->scopes : std::vector<std::string>{};
        std::ranges::sort(scopes);
        scopes.erase(std::unique(scopes.begin(), scopes.end()), scopes.end());
        const auto partition = Json::array(
            {field, protocol_version_name(wire_version),
             auth ? auth->issuer : "", auth ? auth->subject : "", scopes});
        const auto now = std::chrono::steady_clock::now();
        auto item = catalog.begin();
        if (listing->cursor) {
            std::scoped_lock lock(cursor_mutex);
            const auto found = cursors.find(*listing->cursor);
            if (found == cursors.end() || found->second.expires <= now ||
                found->second.generation != catalog.size() ||
                found->second.partition != partition) {
                return std::nullopt;
            }
            item = catalog.upper_bound(found->second.last_key);
        }
        auto entries = Json::array();
        std::string last_key;
        bool has_more = false;
        for (; item != catalog.end(); ++item) {
            const auto &entry = *item->second;
            if (!detail::permits_scopes(auth, entry.required_scopes)) {
                continue;
            }
            if (entries.size() == page_size) {
                has_more = true;
                break;
            }
            entries.push_back(select(entry.descriptor));
            last_key = item->first;
        }
        Json result{{std::string(field), std::move(entries)}};
        if (has_more) {
            std::scoped_lock lock(cursor_mutex);
            std::erase_if(cursors, [now](const auto &entry) {
                return entry.second.expires <= now;
            });
            constexpr std::size_t max_cursors = 1024;
            if (cursors.size() == max_cursors) {
                const auto oldest = std::ranges::min_element(
                    cursors, {},
                    [](const auto &entry) { return entry.second.expires; });
                cursors.erase(oldest);
            }
            const auto token = detail::random_id();
            if (!cursors
                     .emplace(token,
                              CatalogCursor{std::move(last_key), catalog.size(),
                                            partition,
                                            now + std::chrono::minutes(5)})
                     .second) {
                throw std::runtime_error("Catalog cursor collision");
            }
            result["nextCursor"] = token;
        }
        return result;
    }

    // Published under registry_mutex after the last possible insertion.
    mutable std::atomic<bool> sealed = false;
    Impl(std::string n, std::string v, ToolRegistration policy)
        : name(std::move(n)), version(std::move(v)), registration(policy) {}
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
Server::Server(Server &&) noexcept = default;
Server &Server::operator=(Server &&) noexcept = default;

void Server::set_catalog_page_size(std::size_t size) {
    if (size == 0) {
        throw std::invalid_argument("Catalog page size must be positive");
    }
    std::unique_lock lock(impl_->registry_mutex);
    if (impl_->serving.load() || impl_->sealed.load()) {
        throw std::logic_error(
            "Configure catalog pagination before serving requests");
    }
    impl_->page_size = size;
}

void Server::enable_tasks(std::shared_ptr<TaskStore> store) {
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

Server &Server::add_task_tool(std::string name, std::string description,
                              Json input_schema, TaskStarter start,
                              std::vector<std::string> required_scopes,
                              ToolDefinition::ContextHandler fallback,
                              std::optional<std::chrono::milliseconds> ttl) {
    if (!start) {
        throw std::invalid_argument("Missing task starter");
    }
    std::shared_ptr<TaskStore> store;
    {
        std::shared_lock lock(impl_->registry_mutex);
        store = impl_->tasks;
    }
    if (!store) {
        throw std::logic_error(
            "Configure a task store before registering task tools");
    }
    auto handler =
        [store, ttl, scopes = required_scopes, start = std::move(start),
         fallback = std::move(fallback)](const RequestContext &context,
                                         const Json &arguments) mutable {
            if (!context.client_capabilities ||
                !protocol::supports_tasks(*context.client_capabilities)) {
                if (fallback) {
                    return fallback(context, arguments);
                }
                throw TaskCapabilityRequired{};
            }
            auto task = store->create(context.auth, scopes, ttl);
            auto seed = store->snapshot(task);
            try {
                start(task, context, arguments);
            } catch (const ToolError &error) {
                (void)task.complete(ToolResult::error(error.what()));
            } catch (...) {
                (void)task.fail(detail::protocol::error_code::internal_error,
                                "Task starter failed");
            }
            return ToolResult::deferred(std::move(seed));
        };
    auto tool = ToolDefinition::contextual(
        std::move(name), std::move(input_schema), std::move(handler));
    for (auto &scope : required_scopes) {
        tool.require_scope(std::move(scope));
    }
    return add_tool(std::move(tool).description(std::move(description)));
}

Server &Server::add_raw_prompt(PromptDescriptor descriptor,
                               PromptHandler render,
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
        auto icons = Json::array();
        for (const auto &icon : descriptor.icons) {
            icons.push_back(protocol::write_icon(icon));
        }
        info.emplace("icons", std::move(icons));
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
        if (tool.output_ && !tool.output_->is_object()) {
            throw std::invalid_argument("outputSchema must be a schema object");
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
            .legacy_value_envelope = tool.legacy_value_envelope_,
            .raw_legacy_schema = std::move(raw_legacy_schema),
        };
        prepared.emplace(std::move(tool.name_),
                         std::make_unique<Impl::Entry>(
                             std::move(descriptor), std::move(tool.handler_),
                             tool.execution_,
                             std::move(tool.required_scopes_)));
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
    begin_serving();
    const auto message = protocol::read_envelope(request);
    if (const auto *error = std::get_if<protocol::RpcError>(&message)) {
        return rpc_error(error->id ? protocol::write_id(*error->id)
                                   : Json(nullptr),
                         error->code, std::string(error->message));
    }
    if (const auto *notification =
            std::get_if<protocol::Notification>(&message)) {
        if (notification->operation.method == protocol::Method::initialized &&
            notification->operation.params.is_object() &&
            session.phase == Session::Phase::initialized) {
            session.phase = Session::Phase::ready;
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
    if (!params.is_object()) {
        return fail(detail::protocol::error_code::invalid_params,
                    "params must be an object");
    }
    const auto meta = params.find("_meta");
    const bool modern =
        method == protocol::Method::discover ||
        (meta != params.end() && meta->contains(protocol::version_key));
    const Json *capabilities = nullptr;
    const Json *client_info = nullptr;
    if (modern) {
        if (session.phase != Session::Phase::fresh) {
            return fail(detail::protocol::error_code::invalid_request,
                        "Modern request on an initialized legacy session");
        }
        if (meta == params.end() || !meta->is_object()) {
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
    }
    const auto success = [&](Json result, std::string_view type = "complete") {
        if (modern) {
            if (method == protocol::Method::discover ||
                method == protocol::Method::list_tools ||
                method == protocol::Method::list_prompts ||
                method == protocol::Method::list_resources ||
                method == protocol::Method::list_resource_templates ||
                method == protocol::Method::read_resource) {
                result.emplace("ttlMs", 0);
                result.emplace("cacheScope", "private");
            }
            result.get_ref<Json::object_t &>().insert_or_assign("resultType",
                                                                type);
            auto &meta_object = *result.emplace("_meta", Json::object()).first;
            meta_object.get_ref<Json::object_t &>().insert_or_assign(
                std::string(protocol::server_info_key),
                protocol::write_implementation(
                    {.name = impl_->name, .version = impl_->version}));
        }
        return protocol::write_success(id, std::move(result));
    };
    if (method == protocol::Method::discover) {
        Json advertised{{"tools", Json::object()}};
        if (impl_->tasks) {
            advertised.emplace("extensions",
                               protocol::task_capabilities().at("extensions"));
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
        return success({
            {"supportedVersions", protocol::supported_versions()},
            {"capabilities", std::move(advertised)},
        });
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
        auto reply = protocol::write_success(
            id, protocol::write_result(protocol::InitializeResult{
                    .version = version,
                    .capabilities =
                        {
                            .tools = protocol::ToolsCapability{false},
                            .resources = impl_->has_resources(),
                            .prompts = !impl_->prompts.empty(),
                            .completions = impl_->has_completions,
                        },
                    .server = {.name = impl_->name, .version = impl_->version},
                }));
        session.version = version;
        session.phase = Session::Phase::initialized;
        return reply;
    }
    if (!modern && session.phase != Session::Phase::ready) {
        return fail(detail::protocol::error_code::resource_not_found,
                    "Complete initialize and notifications/initialized first");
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
        if (method == protocol::Method::get_task) {
            if (auto snapshot = impl_->tasks->get(*task_id, auth)) {
                return success(std::move(*snapshot));
            }
        } else if (method == protocol::Method::cancel_task) {
            if (impl_->tasks->cancel(*task_id, auth)) {
                return success(Json::object());
            }
        } else {
            const auto responses = params.find("inputResponses");
            if (responses != params.end() &&
                impl_->tasks->update(*task_id, *responses, auth)) {
                return success(Json::object());
            }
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
        auto page = impl_->catalog_page(
            "tools", impl_->tools, params, wire_version, auth,
            [wire_version](const auto &descriptor) {
                return protocol::write_tool(descriptor, wire_version);
            });
        if (!page) {
            return fail(protocol::error_code::invalid_params,
                        "Invalid tool catalog cursor");
        }
        return success(std::move(*page));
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
    const RequestContext context{
        .id = id,
        .version = modern ? ProtocolVersion::v2026_07_28 : session.version,
        .metadata = visible_meta,
        .stop_token = std::move(stop_token),
        .client_capabilities = capabilities,
        .client_info = client_info,
        .auth = auth,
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
        auto page = impl_->catalog_page("prompts", impl_->prompts, params,
                                        wire_version, auth, std::identity{});
        if (!page) {
            return fail(protocol::error_code::invalid_params,
                        "Invalid prompt catalog cursor");
        }
        return success(std::move(*page));
    }
    if (method == protocol::Method::get_prompt && !impl_->prompts.empty()) {
        const auto *name = protocol::read_string(params, "name");
        if (name == nullptr ||
            !protocol::optional_object_member(params, "_meta") ||
            !protocol::optional_object_member(params, "arguments")) {
            return fail(protocol::error_code::invalid_params,
                        "Invalid prompts/get parameters");
        }
        if (modern && (params.contains("requestState") ||
                       params.contains("inputResponses"))) {
            return fail(
                protocol::error_code::invalid_params,
                "This prompt does not accept multi-round-trip requests");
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
            PromptResult result;
            {
                std::scoped_lock lock(prompt.mutex);
                result = prompt.render(context, arguments);
            }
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
        auto page = impl_->catalog_page("resources", impl_->resources, params,
                                        wire_version, auth, std::identity{});
        if (!page) {
            return fail(protocol::error_code::invalid_params,
                        "Invalid resource catalog cursor");
        }
        return success(std::move(*page));
    }
    if (method == protocol::Method::list_resource_templates &&
        impl_->has_resources()) {
        auto page =
            impl_->catalog_page("resourceTemplates", impl_->resource_templates,
                                params, wire_version, auth, std::identity{});
        if (!page) {
            return fail(protocol::error_code::invalid_params,
                        "Invalid resource template catalog cursor");
        }
        return success(std::move(*page));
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
            auto contents = Json::array();
            std::scoped_lock lock(entry.mutex);
            for (const auto &value : reader()) {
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
        const auto invocation = protocol::read_call_tool(params);
        if (!invocation) {
            return fail(detail::protocol::error_code::invalid_params,
                        "tools/call requires name and optional object "
                        "arguments and _meta; tasks unsupported");
        }
        auto *entry = impl_->find_tool(invocation->name);
        if (entry == nullptr || !entry->permits(auth)) {
            return fail(detail::protocol::error_code::invalid_params,
                        "Unknown tool: " + std::string(invocation->name));
        }
        try {
            auto result = entry->invoke(context, invocation->arguments);
            if (result.state_ && result.state_->task) {
                return success(*result.state_->task, "task");
            }
            if (entry->descriptor.output_schema && !result.is_error() &&
                !result.has_structured_content()) {
                throw std::runtime_error("Missing structured result");
            }
            if (!modern && entry->descriptor.raw_legacy_schema &&
                result.state_ && result.state_->structured) {
                result = ToolResult::structured(
                    Json{{"value", *result.state_->structured}});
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
            return success(ToolResult::error(e.what()).to_wire());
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
