#pragma once

#include <mcp/api.hpp>
#include <mcp/prompts.hpp>
#include <mcp/tasks.hpp>

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace mcp {

namespace detail {
struct SubscriptionStream;
namespace protocol {
struct Notification;
}

struct LegacyClientState {
    Json info;
    Json capabilities;
};
}

struct Session {
    enum class Phase { fresh, initialized, ready };
    Phase phase = Phase::fresh;
    ProtocolVersion version = default_protocol_version;
    // Transport support for a long-lived response and an optional host policy
    // for individual URIs in the subscription filter.
    bool can_listen = false;
    std::function<bool(std::string_view)> authorize_subscription_resource{};
    std::optional<LogLevel> log_level{};
    std::shared_ptr<detail::SubscriptionStream> legacy_subscriptions{};
    // Published together by initialize and shared by in-flight session copies.
    std::shared_ptr<const detail::LegacyClientState> legacy_client{};
    std::function<std::optional<Json>(std::string_view, const Json &,
                                     std::stop_token)> legacy_input_exchange{};
    // Optional host policy refreshed before each subscription event.
    std::function<bool()> authorize_subscription{};
    // Bound by a successful legacy initialize. Scopes are checked per request.
    struct LegacyIdentity {
        bool authenticated = false;
        std::string issuer;
        std::string subject;
    };
    std::optional<LegacyIdentity> legacy_identity{};
    // Optional identity revalidation, including while a modern stream is idle.
    std::function<bool()> subscription_identity_active{};
};

class MCP_CORE_API ParseError : public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;
};

MCP_CORE_API Json rpc_error(Json id, int code, std::string message);
MCP_CORE_API Json parse_message(
    std::string_view bytes, std::size_t max_depth = detail::default_json_depth);

struct ResourceTemplate {
    std::string uri_template;
    std::string name;
    std::optional<std::string> title{};
    std::optional<std::string> description{};
    std::optional<std::string> mime_type{};
};

enum class ToolRegistration : unsigned char { before_serving, while_serving };

enum class ServerInfoPublication : unsigned char {
    every_result,
    // Only the server/discover result carries serverInfo; useful when large
    // icons would otherwise be repeated in every response.
    discovery_only,
};

// Optional presentation data published with the required name and version.
// Absent fields are omitted from the wire; empty strings and an empty icon
// array are sent as explicit values. The server owns copies of every value.
struct ServerMetadata {
    std::optional<std::string> title{};
    std::optional<std::string> description{};
    // Must be nonempty when present. URI syntax is the host's responsibility.
    std::optional<std::string> website_url{};
    // Each icon src must be nonempty. Icons are repeated in the serverInfo
    // metadata of every MCP 2026-07-28 response unless serverInfo is
    // published at discovery only; prefer URLs to large data URIs.
    std::optional<std::vector<Icon>> icons{};
    // Sent only in InitializeResult (2025-11-25) and DiscoverResult
    // (2026-07-28). Clients decide whether to show them to a model.
    std::optional<std::string> instructions{};
    // Application _meta of InitializeResult and DiscoverResult. Must be an
    // object without keys reserved by MCP (io.modelcontextprotocol/...,
    // progressToken and the trace context keys).
    std::optional<Json> meta{};
    // MCP 2026-07-28 servers SHOULD send serverInfo in the _meta of every
    // result unless configured otherwise. Legacy initialize always has it.
    ServerInfoPublication server_info_publication =
        ServerInfoPublication::every_result;
};

template <class Modifier>
concept ServerMetadataModifier =
    ConfigurationModifier<Modifier, ServerMetadata>;

// Modifiers apply in argument order; repeating one keeps the last value.
// Applications may pass their own callables taking ServerMetadata &.
namespace server_args {

struct Title : detail::PresentationText<detail::TitleField> {
    using PresentationText::PresentationText;
};

struct Description : detail::PresentationText<detail::DescriptionField> {
    using PresentationText::PresentationText;
};

struct WebsiteUrl : detail::PresentationText<detail::WebsiteUrlField> {
    using PresentationText::PresentationText;
};

struct Instructions : detail::PresentationText<detail::InstructionsField> {
    using PresentationText::PresentationText;
};

// Same modifier as tool_args::Icons. Icons{} publishes an empty array.
using Icons = tool_args::Icons;

// Application _meta for InitializeResult and DiscoverResult.
struct Metadata {
    Json value;
    void operator()(ServerMetadata &metadata) const & { metadata.meta = value; }
    void operator()(ServerMetadata &metadata) && {
        metadata.meta = std::move(value);
    }
};

struct PublishServerInfo {
    ServerInfoPublication value;
    void operator()(ServerMetadata &metadata) const noexcept {
        metadata.server_info_publication = value;
    }
};

} // namespace server_args

namespace detail {
template <class Object, class Member, std::size_t N>
concept BindableMember =
    std::is_member_function_pointer_v<Member> &&
    MatchingArity<function_traits<Member>, N> &&
    std::constructible_from<std::decay_t<Object>, Object> &&
    accepts_decoded_args<Member, std::decay_t<Object> &>(
        typename function_traits<Member>::parameter_types{}) &&
    supports_tool_arguments(
        typename function_traits<Member>::parameter_types{}) &&
    supports_tool_result<typename function_traits<Member>::result_type>();
} // namespace detail

template <class Modifier>
concept OperationScopeModifier =
    ConfigurationModifier<Modifier, std::vector<std::string>>;

template <class Modifier, class Descriptor>
concept OperationModifier = OperationScopeModifier<Modifier> ||
    ConfigurationModifier<Modifier, Descriptor>;

namespace detail {
template <class Descriptor, OperationModifier<Descriptor>... Modifiers>
std::vector<std::string> apply_operation_modifiers(
    Descriptor &descriptor, Modifiers &&...modifiers) {
    std::vector<std::string> scopes;
    auto apply = [&]<class Modifier>(Modifier &&modifier) {
        if constexpr (OperationScopeModifier<Modifier>) {
            std::forward<Modifier>(modifier)(scopes);
        } else {
            std::forward<Modifier>(modifier)(descriptor);
        }
    };
    (apply(std::forward<Modifiers>(modifiers)), ...);
    return scopes;
}
} // namespace detail

struct SubscriptionOptions {
    std::size_t max_active = 32;
    std::size_t max_pending_events = 32;
    std::size_t max_pending_bytes = 256 * 1024;
    std::size_t max_resource_uris = 128;
};

template <class Modifier>
concept SubscriptionModifier = ConfigurationModifier<Modifier, SubscriptionOptions>;

namespace subscription_args {

struct MaxActive {
    std::size_t value;
    void operator()(SubscriptionOptions &options) const {
        options.max_active = value;
    }
};

struct MaxPendingEvents {
    std::size_t value;
    void operator()(SubscriptionOptions &options) const {
        options.max_pending_events = value;
    }
};

struct MaxPendingBytes {
    std::size_t value;
    void operator()(SubscriptionOptions &options) const {
        options.max_pending_bytes = value;
    }
};

struct MaxResourceUris {
    std::size_t value;
    void operator()(SubscriptionOptions &options) const {
        options.max_resource_uris = value;
    }
};

} // namespace subscription_args

struct CatalogLimits {
    std::size_t max_items_per_page = 100;
    // UTF-8 JSON response bytes, including its envelope and continuation.
    std::size_t max_bytes_per_page = detail::default_message_bytes;
};

template <class Modifier>
concept CatalogModifier = ConfigurationModifier<Modifier, CatalogLimits>;

namespace catalog_args {

struct MaxItemsPerPage {
    std::size_t value;
    void operator()(CatalogLimits &limits) const {
        limits.max_items_per_page = value;
    }
};

struct MaxBytesPerPage {
    std::size_t value;
    void operator()(CatalogLimits &limits) const {
        limits.max_bytes_per_page = value;
    }
};

} // namespace catalog_args

struct InputContinuationLimits {
    std::size_t capacity = 128;
    std::chrono::milliseconds ttl = std::chrono::minutes(5);
    std::size_t max_continuation_bytes = detail::default_message_bytes;
    std::size_t max_stored_bytes = 128 * detail::default_message_bytes;
    // Zero leaves the corresponding count limited only by other budgets.
    std::size_t max_inputs_per_round = 0;
    std::size_t max_rounds = 0;
};

enum class CacheOperation {
    discover,
    list_tools,
    list_prompts,
    list_resources,
    list_resource_templates,
    read_resource,
};

enum class RequestOutcome {
    complete,
    tool_error,
    protocol_error,
    input_required,
    task,
    no_response,
    internal_error,
};

struct RequestObservation {
    // Borrowed for the callback. Fixed protocol method name, or "unknown".
    std::string_view method;
    ProtocolVersion version;
    std::chrono::nanoseconds elapsed;
    RequestOutcome outcome;
    std::optional<std::int64_t> rpc_error_code{};
    bool stop_requested = false;
};

using RequestObserver = std::function<void(const RequestObservation &)>;

// Borrowed for the initialized callback. Retain client().snapshot() for later.
struct SessionContext {
    ProtocolVersion version = default_protocol_version;
    const Json *client_info = nullptr;
    const Json *client_capabilities = nullptr;

    [[nodiscard]] ClientInfoView client() const noexcept MCP_LIFETIME_BOUND {
        return ClientInfoView{client_info};
    }

    [[nodiscard]] ClientCapabilitiesView
    capabilities() const noexcept MCP_LIFETIME_BOUND {
        return {client_capabilities, version};
    }
};

using InitializedObserver = std::function<void(const SessionContext &)>;

class MCP_CORE_API Server {
  public:
    using Handler = ToolDefinition::Handler;

    Server(std::string name, std::string version);
    Server(std::string name, std::string version,
           ToolRegistration registration);

    // Server{"name", "1.0", server_args::Title{"Name"}, ...}. The modifiers
    // compose a fresh ServerMetadata; an exception from a modifier or from
    // validation aborts the construction.
    template <ServerMetadataModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    Server(std::string name, std::string version, Modifiers &&...modifiers)
        : Server(std::move(name), std::move(version),
                 ToolRegistration::before_serving,
                 std::forward<Modifiers>(modifiers)...) {}

    template <ServerMetadataModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    Server(std::string name, std::string version, ToolRegistration registration,
           Modifiers &&...modifiers)
        : Server(std::move(name), std::move(version), registration) {
        set_metadata(detail::compose_configuration<ServerMetadata>(
            std::forward<Modifiers>(modifiers)...));
    }

    ~Server();
    Server(Server &&) noexcept;
    Server &operator=(Server &&) noexcept;
    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;

    // Server metadata is configured before serving, like the registry. Each
    // call throws std::logic_error after seal() or the first dispatch, and
    // std::invalid_argument for an invalid final configuration; on either
    // error the previous metadata is preserved.
    [[nodiscard]] ServerMetadata metadata() const;
    Server &set_metadata(ServerMetadata metadata);
    // Copies the text. Raw string literals such as R"md(...)md" keep Markdown
    // readable without escapes.
    Server &set_instructions(std::string_view text);

    // Applies the modifiers to a copy of the current metadata and publishes
    // the result. A throwing modifier leaves the server unchanged. Configure
    // from one thread: concurrent configure calls may overwrite each other.
    template <ServerMetadataModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    Server &configure(Modifiers &&...modifiers) {
        auto configured = metadata();
        detail::apply_modifiers(configured,
                                std::forward<Modifiers>(modifiers)...);
        return set_metadata(std::move(configured));
    }

    // The raw handler owns validation of its custom schema and return value.
    Server &add_raw_tool(std::string name, std::string description,
                         Json input_schema, Handler handler,
                         std::optional<Json> output_schema = std::nullopt);

    // Configure one task store for each server authorization domain before
    // dispatch.
    void enable_tasks(std::shared_ptr<TaskStore> store);
    void enable_task_storage(std::shared_ptr<TaskStorage> storage);
    void set_catalog_page_size(std::size_t size);
    void set_catalog_limits(CatalogLimits limits);
    template <CatalogModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    void set_catalog_limits(Modifiers &&...modifiers) {
        set_catalog_limits(detail::compose_configuration<CatalogLimits>(
            std::forward<Modifiers>(modifiers)...));
    }

    // Modern cache hints are disabled by default. Configure before serving.
    // Shared hints apply only to anonymous requests.
    void set_cache_hint(CacheOperation operation, CacheHint hint);

    // Configure modern input continuation storage before serving.
    void set_input_continuation_limits(InputContinuationLimits limits);
    template <ConfigurationModifier<InputContinuationLimits>... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    void set_input_continuation_limits(Modifiers &&...modifiers) {
        set_input_continuation_limits(
            compose_configuration<InputContinuationLimits>(
                std::forward<Modifiers>(modifiers)...));
    }

    void enable_subscriptions(SubscriptionOptions options = {});

    template <SubscriptionModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    void enable_subscriptions(Modifiers &&...modifiers) {
        enable_subscriptions(detail::compose_configuration<SubscriptionOptions>(
            std::forward<Modifiers>(modifiers)...));
    }
    void enable_logging();
    // Advertise an extension implemented by the host. Configure before serving.
    void register_extension(std::string id, Json settings = Json::object());
    // Configure before serving. Invoked inline, potentially concurrently.
    // Exceptions from the observer do not affect the request.
    void set_request_observer(RequestObserver observer);
    // Replace or clear before serving. Runs inline once per legacy transition
    // to ready, possibly concurrently across sessions. Exceptions are isolated.
    Server &on_initialized(InitializedObserver observer);
    // Transport hooks for a legacy session with an independent event stream.
    void prepare_legacy_subscriptions(Session &session) const;
    void close_legacy_subscriptions(const Session &session) const;
    bool take_legacy_notification(const Session &session, Json &notification,
                                  const AuthContext *auth) const;
    bool take_legacy_notification(const Session &session, Json &notification,
                                  const AuthContext *auth, bool &overflow) const;
    // These methods may be called by application workers while serving.
    void notify_tools_changed() const;
    void notify_prompts_changed() const;
    void notify_resources_changed() const;
    void notify_resource_updated(std::string_view uri) const;
    void close_subscriptions() const;

    using TaskStarter = detail::move_only_function<void(
        TaskHandle, const RequestContext &, const Json &)>;
    // The definition's handler is the immediate fallback. The starter may
    // retain the handle and must own any arguments it uses after returning.
    Server &add_task_tool(ToolDefinition tool, TaskStarter start,
                          std::optional<std::chrono::milliseconds> ttl = {});
    Server &
    add_task_tool(std::string name, std::string description, Json input_schema,
                  TaskStarter start,
                  std::vector<std::string> required_scopes = {},
                  ToolDefinition::ContextHandler fallback = {},
                  std::optional<std::chrono::milliseconds> ttl = std::nullopt);

    // Run the input stage before allocating a Task. An empty result starts
    // the Task and passes the completed MRTR round to the starter.
    using TaskInput = detail::move_only_function<std::optional<InputRequired>(
        const RequestContext &, const Json &)>;
    Server &add_interactive_task_tool(
        std::string name, std::string description, Json input_schema,
        TaskInput input, TaskStarter start,
        std::vector<std::string> required_scopes = {},
        ToolDefinition::ContextHandler fallback = {},
        std::optional<std::chrono::milliseconds> ttl = {});

    // Prepare typed arguments before allocating a task. The starter may
    // retain its handle for completion by an external worker.
    template <ToolContract Contract, class Start,
              class Fallback = std::nullptr_t, class InputStage = std::nullptr_t>
        requires ToolInput<typename Contract::Input> &&
                 (detail::supports_tool_result<typename Contract::Output>()) &&
                 std::constructible_from<std::decay_t<Start>, Start> &&
                 ((std::is_void_v<typename Contract::Input> &&
                   std::invocable<std::decay_t<Start> &,
                                  TypedTaskHandle<typename Contract::Output>,
                                  const RequestContext &>) ||
                  std::invocable<std::decay_t<Start> &,
                                 TypedTaskHandle<typename Contract::Output>,
                                 const RequestContext &,
                                 typename Contract::Input>) &&
                 (std::is_null_pointer_v<std::decay_t<Fallback>> ||
                  ToolImplementation<std::decay_t<Fallback>, Contract>) &&
                 std::constructible_from<std::decay_t<InputStage>, InputStage> &&
                 (std::is_null_pointer_v<std::decay_t<InputStage>> ||
                  (std::is_void_v<typename Contract::Input> &&
                   std::is_invocable_r_v<std::optional<InputRequired>,
                                         std::decay_t<InputStage> &,
                                         const RequestContext &>) ||
                  std::is_invocable_r_v<
                      std::optional<InputRequired>, std::decay_t<InputStage> &,
                      const RequestContext &,
                      std::add_lvalue_reference_t<const typename Contract::Input>>)
    Server &add_task_tool(Start &&start, Fallback &&fallback = nullptr,
                          std::vector<std::string> required_scopes = {},
                          std::optional<std::chrono::milliseconds> ttl = {},
                          InputStage &&input_stage = nullptr) {
        using Input = typename Contract::Input;
        using Output = typename Contract::Output;
        detail::require_tool_callback(start);
        if constexpr (!std::is_null_pointer_v<std::decay_t<InputStage>>) {
            detail::require_tool_callback(input_stage);
        }
        auto tool = [&] {
            if constexpr (!std::is_null_pointer_v<std::decay_t<Fallback>>) {
                return mcp::make_tool<Contract>(
                    std::forward<Fallback>(fallback));
            } else {
                auto input = [] {
                    if constexpr (std::is_void_v<Input>) {
                        return mcp::arguments().schema();
                    } else {
                        return mcp::schema<Input>(SchemaDirection::Input);
                    }
                }();
                auto output = detail::result_contract<Output>();
                return ToolDefinition::contextual(
                           std::string(std::string_view(Contract::name)),
                           std::move(input), {}, std::move(output.schema),
                           output.wrap)
                    .description(
                        std::string(std::string_view(Contract::description)));
            }
        }();
        auto prepare = [
            start = std::decay_t<Start>(std::forward<Start>(start)),
            stage = std::decay_t<InputStage>(std::forward<InputStage>(input_stage))](
                const RequestContext &context, const Json &arguments)
                mutable -> TaskPreparation {
            if constexpr (std::is_void_v<Input>) {
                if (!arguments.empty()) {
                    throw ValidationError("$.arguments", "expected no arguments");
                }
                if constexpr (!std::is_null_pointer_v<std::decay_t<InputStage>>) {
                    if (std::optional<InputRequired> request = std::invoke(stage, context)) {
                        return std::move(*request);
                    }
                }
                return PreparedTask{[&start](TaskHandle task, const RequestContext &ctx) {
                    std::invoke(start, TypedTaskHandle<Output>(std::move(task)), ctx);
                }};
            } else {
                auto input = mcp::decode<Input>(arguments, "$.arguments");
                if constexpr (!std::is_null_pointer_v<std::decay_t<InputStage>>) {
                    if (std::optional<InputRequired> request =
                            std::invoke(stage, context, std::as_const(input))) {
                        return std::move(*request);
                    }
                }
                return PreparedTask{[&start, input = std::move(input)](
                    TaskHandle task, const RequestContext &ctx) mutable {
                    std::invoke(start, TypedTaskHandle<Output>(std::move(task)),
                                ctx, std::move(input));
                }};
            }
        };
        return register_task_tool(std::move(tool), std::move(prepare),
                                  std::move(required_scopes), ttl);
    }

    using PromptHandler = detail::move_only_function<PromptResult(
        const RequestContext &, const Json &)>;
    Server &add_raw_prompt(PromptDescriptor descriptor, PromptHandler render,
                           std::vector<std::string> required_scopes = {});

    using InteractivePromptHandler =
        detail::move_only_function<InteractiveResult<PromptResult>(
            const RequestContext &, const Json &)>;
    Server &
    add_interactive_prompt(PromptDescriptor descriptor,
                           InteractivePromptHandler render,
                           std::vector<std::string> required_scopes = {});

    template <std::size_t N, class F>
        requires detail::PromptCallback<F, N>
    Server &prompt(std::string name, std::string description,
                   argument_names<N> names, F &&callback,
                   std::vector<std::string> required_scopes = {}) {
        return prompt(
            PromptDescriptor{.name = std::move(name),
                             .description = std::move(description)},
            std::move(names), std::forward<F>(callback),
            std::move(required_scopes));
    }

  private:
    template <std::size_t N, class F>
        requires detail::PromptCallback<F, N>
    Server &prompt(PromptDescriptor descriptor, argument_names<N> names,
                   F &&callback, std::vector<std::string> required_scopes) {
        if constexpr (detail::nullable_prompt_callback<
                          std::remove_cvref_t<F>>) {
            if (!callback) {
                throw std::invalid_argument("Prompt requires a handler");
            }
        }
        auto handler = detail::bind_prompt(descriptor, std::move(names),
                                           std::forward<F>(callback),
                                           std::make_index_sequence<N>{});
        return add_raw_prompt(std::move(descriptor), std::move(handler),
                              std::move(required_scopes));
    }

  public:
    template <std::size_t N, class F>
        requires detail::InteractivePromptCallback<F, N>
    Server &interactive_prompt(std::string name, std::string description,
                               argument_names<N> names, F &&callback,
                               std::vector<std::string> required_scopes = {}) {
        return interactive_prompt(
            PromptDescriptor{.name = std::move(name),
                             .description = std::move(description)},
            std::move(names), std::forward<F>(callback),
            std::move(required_scopes));
    }

  private:
    template <std::size_t N, class F>
        requires detail::InteractivePromptCallback<F, N>
    Server &interactive_prompt(PromptDescriptor descriptor,
                               argument_names<N> names, F &&callback,
                               std::vector<std::string> required_scopes) {
        if constexpr (detail::nullable_prompt_callback<
                          std::remove_cvref_t<F>>) {
            if (!callback) {
                throw std::invalid_argument("Prompt requires a handler");
            }
        }
        auto handler = detail::bind_prompt<true>(descriptor, std::move(names),
                                                 std::forward<F>(callback),
                                                 std::make_index_sequence<N>{});
        return add_interactive_prompt(std::move(descriptor), std::move(handler),
                                      std::move(required_scopes));
    }

  public:
    using ResourceReader =
        detail::move_only_function<std::vector<ResourceContents>(
            const RequestContext &)>;
    Server &add_resource(ResourceLink descriptor, ResourceReader read,
                         std::vector<std::string> required_scopes = {});

    using ResourceTemplateReader =
        detail::move_only_function<std::vector<ResourceContents>(
            const RequestContext &, std::string_view uri,
            const Json &arguments)>;
    Server &
    add_resource_template(ResourceTemplate descriptor,
                          ResourceTemplateReader read,
                          std::vector<std::string> required_scopes = {});

    using InteractiveResourceReader =
        detail::move_only_function<InteractiveResult<
            std::vector<ResourceContents>>(const RequestContext &)>;
    using InteractiveResourceTemplateReader = detail::move_only_function<
        InteractiveResult<std::vector<ResourceContents>>(
            const RequestContext &, std::string_view uri,
            const Json &arguments)>;
    Server &
    add_interactive_resource(ResourceLink descriptor,
                             InteractiveResourceReader read,
                             std::vector<std::string> required_scopes = {});
    Server &add_interactive_resource_template(
        ResourceTemplate descriptor, InteractiveResourceTemplateReader read,
        std::vector<std::string> required_scopes = {});

    template <OperationModifier<PromptDescriptor>... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    Server &add_raw_prompt(
        PromptDescriptor descriptor, PromptHandler render,
        Modifiers &&...modifiers) {
        auto scopes = detail::apply_operation_modifiers(
            descriptor, std::forward<Modifiers>(modifiers)...);
        return add_raw_prompt(
            std::move(descriptor), std::move(render), std::move(scopes));
    }

    template <OperationModifier<PromptDescriptor>... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    Server &add_interactive_prompt(
        PromptDescriptor descriptor, InteractivePromptHandler render,
        Modifiers &&...modifiers) {
        auto scopes = detail::apply_operation_modifiers(
            descriptor, std::forward<Modifiers>(modifiers)...);
        return add_interactive_prompt(
            std::move(descriptor), std::move(render), std::move(scopes));
    }

    template <OperationModifier<ResourceLink>... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    Server &add_resource(
        ResourceLink descriptor, ResourceReader read,
        Modifiers &&...modifiers) {
        auto scopes = detail::apply_operation_modifiers(
            descriptor, std::forward<Modifiers>(modifiers)...);
        return add_resource(
            std::move(descriptor), std::move(read), std::move(scopes));
    }

    template <OperationModifier<ResourceTemplate>... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    Server &add_resource_template(
        ResourceTemplate descriptor, ResourceTemplateReader read,
        Modifiers &&...modifiers) {
        auto scopes = detail::apply_operation_modifiers(
            descriptor, std::forward<Modifiers>(modifiers)...);
        return add_resource_template(
            std::move(descriptor), std::move(read), std::move(scopes));
    }

    template <OperationModifier<ResourceLink>... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    Server &add_interactive_resource(
        ResourceLink descriptor, InteractiveResourceReader read,
        Modifiers &&...modifiers) {
        auto scopes = detail::apply_operation_modifiers(
            descriptor, std::forward<Modifiers>(modifiers)...);
        return add_interactive_resource(
            std::move(descriptor), std::move(read), std::move(scopes));
    }

    template <OperationModifier<ResourceTemplate>... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    Server &add_interactive_resource_template(
        ResourceTemplate descriptor, InteractiveResourceTemplateReader read,
        Modifiers &&...modifiers) {
        auto scopes = detail::apply_operation_modifiers(
            descriptor, std::forward<Modifiers>(modifiers)...);
        return add_interactive_resource_template(
            std::move(descriptor), std::move(read), std::move(scopes));
    }

    template <std::size_t N, class F,
              OperationModifier<PromptDescriptor>... Modifiers>
        requires(detail::PromptCallback<F, N> && sizeof...(Modifiers) > 0)
    Server &prompt(std::string name, std::string description,
                   argument_names<N> names, F &&callback, Modifiers &&...modifiers) {
        PromptDescriptor descriptor{.name = std::move(name),
                                    .description = std::move(description)};
        auto scopes = detail::apply_operation_modifiers(
            descriptor, std::forward<Modifiers>(modifiers)...);
        return prompt(std::move(descriptor), std::move(names),
                      std::forward<F>(callback), std::move(scopes));
    }

    template <std::size_t N, class F,
              OperationModifier<PromptDescriptor>... Modifiers>
        requires(detail::InteractivePromptCallback<F, N> && sizeof...(Modifiers) > 0)
    Server &interactive_prompt(std::string name, std::string description,
                   argument_names<N> names, F &&callback, Modifiers &&...modifiers) {
        PromptDescriptor descriptor{.name = std::move(name),
                                    .description = std::move(description)};
        auto scopes = detail::apply_operation_modifiers(
            descriptor, std::forward<Modifiers>(modifiers)...);
        return interactive_prompt(std::move(descriptor), std::move(names),
                                  std::forward<F>(callback), std::move(scopes));
    }

    using CompletionHandler = detail::move_only_function<CompletionResult(
        const RequestContext &, std::string_view prefix,
        const CompletionArguments &)>;
    Server &add_completion(CompletionReference reference, std::string argument,
                           CompletionHandler complete);

    Server &add_tool(ToolDefinition tool);
    Server &add_tools(ToolGroup group);

    template <ToolModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    Server &add_tool(ToolDefinition tool, Modifiers &&...modifiers) {
        detail::apply_modifiers(tool, std::forward<Modifiers>(modifiers)...);
        return add_tool(std::move(tool));
    }

    template <class Contract = void, class F>
        requires ToolImplementation<
                     std::decay_t<F>,
                     detail::resolved_tool_contract_t<Contract, F>> &&
                 std::constructible_from<std::decay_t<F>, F>
    Server &add_tool(F &&callback) {
        return add_tool(mcp::make_tool<Contract>(std::forward<F>(callback)));
    }

    template <class Args, class F>
        requires(!std::is_void_v<Args>) &&
                detail::ToolCallback<std::decay_t<F>, Args>
    Server &add_tool(std::string name, std::string description, F &&callback) {
        return add_tool(
            mcp::make_tool<Args>(std::move(name), std::forward<F>(callback))
                .description(std::move(description)));
    }

    template <class... D, class F>
        requires detail::ToolCallback<std::decay_t<F>,
                                      typename D::value_type...>
    Server &add_tool(std::string name, std::string description,
                     argument_pack<D...> args, F &&callback) {
        return add_tool(mcp::make_tool(std::move(name), std::move(args),
                                       std::forward<F>(callback))
                            .description(std::move(description)));
    }

    template <std::size_t N, class F>
        requires detail::InferableCallable<F, N>
    Server &tool(std::string name, std::string description,
                 const argument_names<N> &names, F &&callback) {
        return add_tool(
            mcp::make_tool(std::move(name), names, std::forward<F>(callback))
                .description(std::move(description)));
    }

    template <std::size_t N, class F>
        requires detail::InferableCallable<F, N>
    Server &tool(std::string name, const argument_names<N> &names,
                 F &&callback) {
        return tool(std::move(name), {}, names, std::forward<F>(callback));
    }

    template <std::size_t N, class Object, class Member>
        requires detail::BindableMember<Object, Member, N>
    Server &
    tool(std::string name, std::string description,
         // The init-capture forwards the receiver into the bound handler.
         // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward)
         const argument_names<N> &names, Object &&receiver, Member member) {
        detail::require_tool_callback(member);
        using Owner = function_traits<Member>::class_type;
        if constexpr (!std::is_base_of_v<Owner, std::decay_t<Object>> &&
                      requires {
                          { receiver == nullptr } -> std::convertible_to<bool>;
                      }) {
            if (receiver == nullptr) {
                throw std::invalid_argument("tool receiver must not be null");
            }
        }
        auto inferred = detail::inferred_arguments<function_traits<Member>>(
            names, std::make_index_sequence<N>{});
        auto bound =
            [owner = std::decay_t<Object>(std::forward<Object>(receiver)),
             // The invocation forwards each decoded argument to the member.
             // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward)
             member]<class... A>(A &&...args) mutable -> decltype(auto)
            requires std::invocable<Member &, std::decay_t<Object> &, A...>
        { return std::invoke(member, owner, std::forward<A>(args)...); };
        return add_tool(std::move(name), std::move(description),
                        std::move(inferred), std::move(bound));
    }

    // Default registration freezes at first dispatch. Session is caller-owned
    // and must be protected by the transport when requests share that session.
    void seal() const;
    void begin_serving() const;
    // Registered descriptors are immutable for the lifetime of the registry.
    [[nodiscard]] const Json *
    tool_input_schema(std::string_view name) const MCP_LIFETIME_BOUND;
    [[nodiscard]] const Json *
    tool_input_schema(std::string_view name,
                      const AuthContext *auth) const MCP_LIFETIME_BOUND;
    [[nodiscard]] Json list_tools() const;
    [[nodiscard]] Json list_tools(ProtocolVersion version) const;
    std::optional<Json> dispatch(Session &session, const Json &request) const;
    std::optional<Json> dispatch(Session &session, const Json &request,
                                 std::stop_token stop_token) const;
    std::optional<Json> dispatch(Session &session, const Json &request,
                                 std::stop_token stop_token,
                                 const AuthContext *auth) const;

    // The sink synchronously writes a request-scoped notification and returns
    // whether it was sent. It must not reenter the same request.
    using NotificationSink = std::function<bool(const Json &)>;
    std::optional<Json> dispatch(Session &session, const Json &request,
                                 std::stop_token stop_token,
                                 const AuthContext *auth,
                                 NotificationSink notify) const;

  private:
    // HTTP must publish the transition under its session lock and deliver the
    // event after unlocking. Both transports use the same acceptance rules.
    friend class HttpTransport;
    [[nodiscard]] bool accept_initialized(
        Session &session, const detail::protocol::Notification &notification,
        const AuthContext *auth) const;
    void observe_initialized(const Session &session) const noexcept;

    std::optional<Json> dispatch_message(Session &session, const Json &request,
                                         std::stop_token stop_token,
                                         const AuthContext *auth,
                                         NotificationSink notify) const;

    [[nodiscard]] Json list_tools(ProtocolVersion version,
                                  const AuthContext *auth) const;
    Server &register_tools(std::span<ToolDefinition> tools);

    using PreparedTask =
        detail::move_only_function<void(TaskHandle, const RequestContext &)>;
    using TaskPreparation = std::variant<InputRequired, PreparedTask>;
    using PrepareTask = detail::move_only_function<TaskPreparation(
        const RequestContext &, const Json &)>;
    Server &register_dynamic_task_tool(
        ToolDefinition tool, TaskInput input, TaskStarter start,
        std::vector<std::string> required_scopes,
        std::optional<std::chrono::milliseconds> ttl);
    Server &register_task_tool(ToolDefinition tool, PrepareTask prepare,
                               std::vector<std::string> required_scopes,
                               std::optional<std::chrono::milliseconds> ttl);

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mcp
