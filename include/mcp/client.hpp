#pragma once

#include <mcp/api.hpp>
#include <mcp/configuration.hpp>
#include <mcp/detail/move_only_function.hpp>
#include <mcp/expected_traits.hpp>
#include <mcp/protocol.hpp>
#include <mcp/tool.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace mcp {
namespace detail {
class DeadlineScheduler;
}


// Return true after accepting work. A rejected submission must not run it.
// Accepted work may run inline or be queued by the host.
using ClientExecutor = std::function<bool(std::function<void()>)>;

template <class Result>
using CallOutcome = std::variant<Result, std::exception_ptr>;

#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
// Consume a completion without scheduling work or rethrowing its exception.
template <class Result>
    requires std::constructible_from<Result, Result &&>
[[nodiscard]] std::expected<Result, std::exception_ptr>
call_outcome_as_expected(CallOutcome<Result> &&outcome) {
    if (auto *value = std::get_if<0>(&outcome)) {
        return std::expected<Result, std::exception_ptr>(
            std::in_place, std::move(*value));
    }
    return std::unexpected(std::get<1>(std::move(outcome)));
}
#endif

struct SubscriptionFilter {
    bool tools_list_changed = false;
    bool prompts_list_changed = false;
    bool resources_list_changed = false;
    std::vector<std::string> resource_subscriptions{};
};

struct SubscriptionAcknowledged {
    SubscriptionFilter honored;
};
struct ToolsListChanged {};
struct PromptsListChanged {};
struct ResourcesListChanged {};
struct ResourceUpdated {
    std::string uri;
};

using SubscriptionEvent =
    std::variant<SubscriptionAcknowledged, ToolsListChanged, PromptsListChanged,
                 ResourcesListChanged, ResourceUpdated>;
using SubscriptionCallback = std::function<void(const SubscriptionEvent &)>;
using ResourceUpdateCallback = std::function<void(const ResourceUpdated &)>;
enum class SubscriptionEnd { complete, stopped };

struct ProgressUpdate {
    double progress;
    std::optional<double> total;
    std::optional<std::string> message;
};

using ProgressCallback = std::function<void(const ProgressUpdate &)>;
using NotificationCallback = std::function<void(const Json &)>;

struct LogMessage {
    LogLevel level;
    Json data;
    std::optional<std::string> logger{};
};

using LogCallback = std::function<void(const LogMessage &)>;

using ElicitationCallback =
    std::function<ElicitationAnswer(const FormElicitation &)>;

using UrlElicitationCallback =
    std::function<ElicitationAnswer::Action(const UrlElicitation &)>;
using RootsCallback = std::function<std::vector<Root>(const RootsRequest &)>;
using SamplingCallback = std::function<Json(const SamplingRequest &)>;

struct LegacyInputHandlers {
    ElicitationCallback on_elicitation{};
    RootsCallback on_roots{};
    SamplingCallback on_sampling{};
    bool sampling_tools = false;
    bool sampling_context = false;
};

struct CallOptions {
    std::optional<std::chrono::milliseconds> timeout;
    std::stop_token stop_token{};
    std::optional<std::chrono::steady_clock::time_point> deadline;
    ProgressCallback on_progress{};
    ElicitationCallback on_elicitation{};
    std::size_t max_input_rounds = 10;
    UrlElicitationCallback on_url_elicitation{};
    LogCallback on_log{};
    std::optional<LogLevel> log_level{};
    RootsCallback on_roots{};
    SamplingCallback on_sampling{};
    bool sampling_tools = false;
    bool sampling_context = false;
    std::optional<Json> metadata{};
    NotificationCallback on_notification{};
    std::optional<std::size_t> max_response_bytes{};
    // Replaces the client's default capability set for a modern operation.
    std::optional<Json> request_capabilities{};
    std::optional<TraceContext> trace{};
};

template <class Modifier>
concept CallModifier = ConfigurationModifier<Modifier, CallOptions>;

namespace call_args {

struct Timeout {
    std::chrono::milliseconds value;
    void operator()(CallOptions &options) const { options.timeout = value; }
};

struct Deadline {
    std::chrono::steady_clock::time_point value;
    void operator()(CallOptions &options) const { options.deadline = value; }
};

struct StopToken {
    std::stop_token value;
    void operator()(CallOptions &options) const { options.stop_token = value; }
};

struct MaxResponseSize {
    std::size_t bytes;
    void operator()(CallOptions &options) const { options.max_response_bytes = bytes; }
};

struct Metadata {
    Json value;
    void operator()(CallOptions &options) const & { options.metadata = value; }
    void operator()(CallOptions &options) && { options.metadata = std::move(value); }
};

struct Trace {
    TraceContext value;
    void operator()(CallOptions &options) const & { options.trace = value; }
    void operator()(CallOptions &options) && { options.trace = std::move(value); }
};

struct RequestCapabilities {
    Json value;
    void operator()(CallOptions &options) const & { options.request_capabilities = value; }
    void operator()(CallOptions &options) && {
        options.request_capabilities = std::move(value);
    }
};

struct OnNotification {
    NotificationCallback callback;
    void operator()(CallOptions &options) const & {
        options.on_notification = callback;
    }
    void operator()(CallOptions &options) && {
        options.on_notification = std::move(callback);
    }
};

struct OnProgress {
    ProgressCallback callback;
    void operator()(CallOptions &options) const & {
        options.on_progress = callback;
    }
    void operator()(CallOptions &options) && {
        options.on_progress = std::move(callback);
    }
};

struct LogLevel {
    std::optional<mcp::LogLevel> value;
    void operator()(CallOptions &options) const { options.log_level = value; }
};

struct OnLog {
    LogCallback callback;
    std::optional<mcp::LogLevel> level{};
    void operator()(CallOptions &options) const & {
        options.on_log = callback;
        if (level) {
            options.log_level = level;
        }
    }
    void operator()(CallOptions &options) && {
        options.on_log = std::move(callback);
        if (level) {
            options.log_level = level;
        }
    }
};

struct OnElicitation {
    ElicitationCallback callback;
    std::size_t max_rounds = 10;
    void operator()(CallOptions &options) const & {
        options.on_elicitation = callback;
        options.max_input_rounds = max_rounds;
    }
    void operator()(CallOptions &options) && {
        options.on_elicitation = std::move(callback);
        options.max_input_rounds = max_rounds;
    }
};

struct OnUrlElicitation {
    UrlElicitationCallback callback;
    std::size_t max_rounds = 10;
    void operator()(CallOptions &options) const & {
        options.on_url_elicitation = callback;
        options.max_input_rounds = max_rounds;
    }
    void operator()(CallOptions &options) && {
        options.on_url_elicitation = std::move(callback);
        options.max_input_rounds = max_rounds;
    }
};

struct OnRoots {
    RootsCallback callback;
    void operator()(CallOptions &options) const & { options.on_roots = callback; }
    void operator()(CallOptions &options) && { options.on_roots = std::move(callback); }
};

struct OnSampling {
    SamplingCallback callback;
    bool tools = false;
    bool context = false;
    void operator()(CallOptions &options) const & {
        options.on_sampling = callback;
        options.sampling_tools = tools;
        options.sampling_context = context;
    }
    void operator()(CallOptions &options) && {
        options.on_sampling = std::move(callback);
        options.sampling_tools = tools;
        options.sampling_context = context;
    }
};

} // namespace call_args

namespace detail {

template <CallModifier... Modifiers>
CallOptions call_options(Modifiers &&...modifiers) {
    return compose_configuration<CallOptions>(
        std::forward<Modifiers>(modifiers)...);
}

} // namespace detail

// Synchronous message transport. Implementations own framing and timeouts.
// receive returns nullopt at EOF. The version is absent before negotiation.
struct ClientTransport {
    struct CallControl {
        std::optional<std::chrono::steady_clock::time_point> deadline;
        std::stop_token stop_token;
        // Optional synchronous delivery for transports which consume messages
        // while sending. Delivered notifications are not queued for receive().
        std::function<void(const Json &)> on_notification{};
        std::function<Json(const Json &)> on_legacy_request{};
        // Shared by all exchanges in the call, including concurrent HTTP SSE.
        std::atomic<std::size_t> *response_budget = nullptr;

        [[nodiscard]] std::size_t remaining_response_bytes() const noexcept {
            return response_budget ? response_budget->load(std::memory_order_relaxed)
                                   : std::numeric_limits<std::size_t>::max();
        }

        [[nodiscard]] bool consume_response_bytes(std::size_t bytes) const noexcept {
            if (!response_budget) {
                return true;
            }
            auto remaining = remaining_response_bytes();
            while (bytes <= remaining) {
                if (response_budget->compare_exchange_weak(
                        remaining, remaining - bytes, std::memory_order_relaxed)) {
                    return true;
                }
            }
            return false;
        }
    };
    enum class Kind : unsigned char { message_stream, streamable_http };
    detail::move_only_function<void(const Json &,
                                    std::optional<ProtocolVersion>)>
        send;
    detail::move_only_function<std::optional<Json>()> receive;
    Kind kind = Kind::message_stream;
    // A positive deadline enables a legacy handshake on silence. Such streams
    // must support sending a frame while the calling thread waits for input.
    std::chrono::milliseconds discovery_timeout{};
    // Transports that mirror schema annotations can request a tool lookup
    // before its first invocation. list_tools populates their descriptor cache.
    detail::move_only_function<bool(std::string_view)> needs_tool_schema{};
    // Interruptible I/O. For transports with synchronous exchange submission,
    // send_controlled includes receiving the reply. Stream transports supply
    // both hooks; interruption retires the stream to avoid stale responses.
    detail::move_only_function<void(
        const Json &, std::optional<ProtocolVersion>, const CallControl &)>
        send_controlled{};
    detail::move_only_function<std::optional<Json>(const CallControl &)>
        receive_controlled{};
    std::function<ClientTransport()> fork_exchange{};
    detail::move_only_function<void(const CallControl &)> close_exchange{};
    std::size_t max_async_requests = 0;
    // Snapshot an independent exchange on the coordinator. The returned
    // factory can run later on a host executor without using the parent.
    std::function<std::function<ClientTransport()>()> prepare_fork_exchange{};
    bool supports_legacy_reverse_requests = false;
    // Set when the transport consumes CallControl's budget as it reads bytes.
    bool accounts_response_bytes = false;
    // Open the independent notification stream of a negotiated legacy session.
    detail::move_only_function<void(const CallControl &)>
        listen_legacy_notifications{};
    // Inspect the effective modern request metadata before a tool call.
    // The subsequent catalog lookup uses that same metadata.
    detail::move_only_function<bool(std::string_view, const Json &)>
        needs_tool_schema_for_request{};
};

class MCP_CORE_API CallError : public std::runtime_error {
  public:
    enum class Kind {
        transport,
        protocol,
        rpc,
        tool,
        invalid_result,
        binding,
        legacy_endpoint,
        cancelled,
        timeout,
        authentication,
        authorization,
        response_too_large,
        unavailable, // HTTP 429 or 503, with the status in code().
    };
    CallError(Kind kind, std::string message,
              std::optional<std::int64_t> code = {}, Json data = nullptr);
    CallError(Kind kind, std::string message,
              std::optional<std::int64_t> code, Json data, std::string path);

    [[nodiscard]] Kind kind() const noexcept { return kind_; }
    [[nodiscard]] std::optional<std::int64_t> code() const noexcept {
        return code_;
    }
    // Structured domain error details explicitly published by the peer.
    [[nodiscard]] std::optional<ToolErrorDetails> tool_error_details() const;
    // Codec diagnostic or peer-supplied domain path, using the original notation.
    [[nodiscard]] std::optional<std::string> error_path() const;
    [[nodiscard]] const Json &data() const noexcept MCP_LIFETIME_BOUND {
        return data_;
    }

  private:
    Kind kind_;
    std::optional<std::int64_t> code_;
    Json data_;
    std::string path_;
};

struct RemoteTool {
    std::string name;
    Json descriptor;
};

struct ToolListPage {
    std::vector<RemoteTool> tools;
    std::optional<std::string> next_cursor;
    Json response;
    std::optional<CacheHint> cache_hint{};
};

struct ResourceReadResult {
    std::vector<ResourceContents> contents;
    Json response;
};

struct RemotePromptMessage {
    ContentRole role;
    // Unknown content types are available at the same index in response.
    std::optional<Content> content;
};

struct PromptReadResult {
    std::vector<RemotePromptMessage> messages;
    std::optional<std::string> description;
    Json response;
};

template <class T> struct TypedCallResult {
    T value;
    Json response;

    // Unknown block types return nullopt. The original block remains in response.
    [[nodiscard]] std::optional<Content> content_at(std::size_t index) const {
        return decode_content(response.at("content").at(index));
    }
};

template <> struct TypedCallResult<void> {
    Json response;

    [[nodiscard]] std::optional<Content> content_at(std::size_t index) const {
        return decode_content(response.at("content").at(index));
    }
};

struct RemoteTask {
    std::string id;
    Json response;
};

template <class T>
using TypedTaskCall = std::variant<TypedCallResult<T>, RemoteTask>;

template <class T> struct TypedTaskSnapshot {
    std::optional<TypedCallResult<T>> result;
    Json response;
};

enum class Compatibility { compatible, incompatible, unknown };

struct SchemaCompatibility {
    Compatibility status;
    std::string reason;
};

struct ToolCompatibility {
    SchemaCompatibility input;
    SchemaCompatibility output;
};

namespace detail {

template <class Input, class Output>
concept ClientToolTypes =
    JsonWritableContract<SchemaDirection::Input, Input> &&
    !std::same_as<std::remove_cvref_t<Output>, ToolResult> &&
    JsonReadableContract<SchemaDirection::Output, Output>;

} // namespace detail

class Client;

template <class Input, class Output> class BoundTool {
  public:
    [[nodiscard]] const ToolCompatibility &
    compatibility() const noexcept MCP_LIFETIME_BOUND {
        return compatibility_;
    }

    template <class Args = Input>
        requires(!std::is_void_v<Args> && std::same_as<Args, Input>)
    [[nodiscard]] TypedCallResult<Output>
    operator()(const Args &args, const CallOptions &options = {}) const;

    [[nodiscard]] TypedCallResult<Output>
    operator()(const CallOptions &options = {}) const
        requires std::is_void_v<Input>;

    template <class Args = Input, CallModifier... Modifiers>
        requires(!std::is_void_v<Args> && std::same_as<Args, Input> &&
                 sizeof...(Modifiers) > 0)
    [[nodiscard]] TypedCallResult<Output>
    operator()(const Args &args, Modifiers &&...modifiers) const {
        return (*this)(
            args, detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    template <CallModifier... Modifiers>
        requires(std::is_void_v<Input> && sizeof...(Modifiers) > 0)
    [[nodiscard]] TypedCallResult<Output>
    operator()(Modifiers &&...modifiers) const {
        return (*this)(
            detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

  private:
    friend class Client;
    BoundTool(Client &client, RemoteTool tool, ToolCompatibility compatibility)
        : client_(client), tool_(std::move(tool)),
          compatibility_(std::move(compatibility)) {}

    // Bound tools borrow their original client for every invocation.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members)
    Client &client_;
    RemoteTool tool_;
    ToolCompatibility compatibility_;
};

// Optional clientInfo fields announced with the name and version passed to
// connect: in initialize (2025-11-25) and in the clientInfo metadata of
// every MCP 2026-07-28 request. Absent fields are omitted; empty strings and
// an empty icon array are sent as explicit values.
struct ClientMetadata {
    std::optional<std::string> title{};
    std::optional<std::string> description{};
    // Must be nonempty when present.
    std::optional<std::string> website_url{};
    // Each icon src must be nonempty. Modern requests repeat them; prefer
    // URLs to large data URIs.
    std::optional<std::vector<Icon>> icons{};
};

template <class Modifier>
concept ClientMetadataModifier =
    ConfigurationModifier<Modifier, ClientMetadata>;

// Modifiers apply in argument order; repeating one keeps the last value.
namespace client_args {

struct Title : detail::PresentationText<detail::TitleField> {
    using PresentationText::PresentationText;
};

struct Description : detail::PresentationText<detail::DescriptionField> {
    using PresentationText::PresentationText;
};

struct WebsiteUrl : detail::PresentationText<detail::WebsiteUrlField> {
    using PresentationText::PresentationText;
};

using Icons = tool_args::Icons;

} // namespace client_args

class MCP_CORE_API Client {
  public:
    explicit Client(ClientTransport transport);
    Client(ClientTransport transport, ClientExecutor executor);
    ~Client() = default;
    Client(Client &&) = delete;
    Client &operator=(Client &&) = delete;
    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;

    // Stop parallel calls, await their cleanup and close the transport.
    // Returns false on deadline expiration. The client stops accepting calls
    // immediately; close may be retried to finish draining.
    [[nodiscard]] bool
    close(std::chrono::milliseconds timeout = std::chrono::seconds(5));

    // One in-flight request per client. Initialize before discovering or
    // calling tools.
    [[nodiscard]] Json initialize(std::string name, std::string version);
    [[nodiscard]] Json connect(ProtocolVersion version, std::string name,
                               std::string client_version);
    [[nodiscard]] Json connect_auto(std::string name,
                                    std::string client_version);
    // Server identity and instructions recorded by the last successful
    // connection: serverInfo of initialize (2025-11-25) or the serverInfo
    // metadata and instructions of server/discover (2026-07-28). Empty before
    // connecting and after a failed attempt. The client owns the data; views
    // stay valid until the Client is destroyed. Do not call concurrently
    // with a connection method. serverInfo is self-reported: use it for
    // display and diagnostics, not for authorization.
    [[nodiscard]] ServerInfoView
    server_info() const noexcept MCP_LIFETIME_BOUND;
    [[nodiscard]] std::optional<std::string_view>
    instructions() const noexcept MCP_LIFETIME_BOUND;
    // Configure before connecting; std::logic_error afterwards. An invalid
    // configuration throws std::invalid_argument and a throwing modifier
    // leaves the previous metadata in place.
    [[nodiscard]] ClientMetadata metadata() const;
    Client &set_metadata(ClientMetadata metadata);

    template <ClientMetadataModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    Client &configure(Modifiers &&...modifiers) {
        auto configured = metadata();
        detail::apply_modifiers(configured,
                                std::forward<Modifiers>(modifiers)...);
        return set_metadata(std::move(configured));
    }

    // Configure before connecting. Advertised in initialize or, for modern
    // peers, in the default capabilities on each request.
    void set_client_extensions(Json extensions);
    // Applied to subsequent modern requests. Task negotiation is managed by
    // call_with_tasks and the task operations.
    void set_request_capabilities(Json capabilities);
    void ping();
    void set_log_level(LogLevel level);
    // Install before connecting. With HTTP GET listening enabled, callbacks
    // may run on the listener thread and must not re-enter this Client.
    void set_legacy_input_handlers(LegacyInputHandlers handlers);
    [[nodiscard]] Json
    list_resources(const std::optional<std::string> &cursor = {});
    [[nodiscard]] Json read_resource(std::string_view uri);
    [[nodiscard]] Json
    list_resource_templates(const std::optional<std::string> &cursor = {});
    [[nodiscard]] Json
    list_prompts(const std::optional<std::string> &cursor = {});
    [[nodiscard]] CompletionResult complete(const CompletionRequest &request);
    [[nodiscard]] Json get_prompt(std::string_view name,
                                  Json arguments = Json::object());
    [[nodiscard]] ToolListPage
    list_tools(std::optional<std::string> cursor = {});
    [[nodiscard]] Json call_with_tasks(std::string_view name,
                                       Json arguments = Json::object());
    [[nodiscard]] Json get_task(std::string_view id);
    void update_task(std::string_view id, Json input_responses);
    void cancel_task(std::string_view id);
    [[nodiscard]] ToolListPage list_tools(std::optional<std::string> cursor,
                                          const CallOptions &options);

    template <CallModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    [[nodiscard]] ToolListPage list_tools(std::optional<std::string> cursor,
                                          Modifiers &&...modifiers) {
        return list_tools(
            std::move(cursor),
            detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    [[nodiscard]] Json list_resources(const std::optional<std::string> &cursor,
                                      const CallOptions &options);

    template <CallModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    [[nodiscard]] Json list_resources(const std::optional<std::string> &cursor,
                                      Modifiers &&...modifiers) {
        return list_resources(
            cursor,
            detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    [[nodiscard]] Json
    list_resource_templates(const std::optional<std::string> &cursor,
                            const CallOptions &options);

    template <CallModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    [[nodiscard]] Json
    list_resource_templates(const std::optional<std::string> &cursor,
                            Modifiers &&...modifiers) {
        return list_resource_templates(
            cursor,
            detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    [[nodiscard]] Json read_resource(std::string_view uri,
                                     const CallOptions &options);

    template <CallModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    [[nodiscard]] Json read_resource(std::string_view uri,
                                     Modifiers &&...modifiers) {
        return read_resource(
            uri, detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    [[nodiscard]] ResourceReadResult
    read_resource_typed(std::string_view uri, const CallOptions &options = {});

    template <CallModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    [[nodiscard]] ResourceReadResult
    read_resource_typed(std::string_view uri, Modifiers &&...modifiers) {
        return read_resource_typed(
            uri, detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    [[nodiscard]] CompletionResult complete(const CompletionRequest &request,
                                            const CallOptions &options);

    template <CallModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    [[nodiscard]] CompletionResult complete(const CompletionRequest &request,
                                            Modifiers &&...modifiers) {
        return complete(request, detail::call_options(
                                     std::forward<Modifiers>(modifiers)...));
    }

    [[nodiscard]] Json list_prompts(const std::optional<std::string> &cursor,
                                    const CallOptions &options);

    template <CallModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    [[nodiscard]] Json list_prompts(const std::optional<std::string> &cursor,
                                    Modifiers &&...modifiers) {
        return list_prompts(cursor, detail::call_options(
                                        std::forward<Modifiers>(modifiers)...));
    }

    [[nodiscard]] Json get_prompt(std::string_view name, Json arguments,
                                  const CallOptions &options);

    template <CallModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    [[nodiscard]] Json get_prompt(std::string_view name, Json arguments,
                                  Modifiers &&...modifiers) {
        return get_prompt(
            name, std::move(arguments),
            detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    [[nodiscard]] PromptReadResult
    get_prompt_typed(std::string_view name, Json arguments = Json::object(),
                     const CallOptions &options = {});

    template <CallModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    [[nodiscard]] PromptReadResult
    get_prompt_typed(std::string_view name, Json arguments, Modifiers &&...modifiers) {
        return get_prompt_typed(
            name, std::move(arguments),
            detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    [[nodiscard]] Json call_with_tasks(std::string_view name, Json arguments,
                                       const CallOptions &options);

    template <CallModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    [[nodiscard]] Json call_with_tasks(std::string_view name, Json arguments,
                                       Modifiers &&...modifiers) {
        return call_with_tasks(
            name, std::move(arguments),
            detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    template <ToolContract Contract>
        requires(!std::is_void_v<typename Contract::Input> &&
                 detail::ClientToolTypes<typename Contract::Input,
                                         typename Contract::Output>)
    [[nodiscard]] TypedTaskCall<typename Contract::Output>
    call_with_tasks(const Contract::Input &arguments,
                    const CallOptions &options = {}) {
        return decode_task_call<typename Contract::Output>(
            call_with_tasks(std::string_view(Contract::name),
                            mcp::encode_input(arguments), options));
    }

    template <ToolContract Contract>
        requires(std::is_void_v<typename Contract::Input> &&
                 detail::ClientToolTypes<typename Contract::Input,
                                         typename Contract::Output>)
    [[nodiscard]] TypedTaskCall<typename Contract::Output>
    call_with_tasks(const CallOptions &options = {}) {
        return decode_task_call<typename Contract::Output>(call_with_tasks(
            std::string_view(Contract::name), Json::object(), options));
    }

    template <ToolContract Contract, CallModifier... Modifiers>
        requires(!std::is_void_v<typename Contract::Input> &&
                 detail::ClientToolTypes<typename Contract::Input,
                                         typename Contract::Output> &&
                 sizeof...(Modifiers) > 0)
    [[nodiscard]] TypedTaskCall<typename Contract::Output>
    call_with_tasks(const Contract::Input &arguments,
                    Modifiers &&...modifiers) {
        return call_with_tasks<Contract>(
            arguments,
            detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    template <ToolContract Contract, CallModifier... Modifiers>
        requires(std::is_void_v<typename Contract::Input> &&
                 detail::ClientToolTypes<typename Contract::Input,
                                         typename Contract::Output> &&
                 sizeof...(Modifiers) > 0)
    [[nodiscard]] TypedTaskCall<typename Contract::Output>
    call_with_tasks(Modifiers &&...modifiers) {
        return call_with_tasks<Contract>(
            detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    [[nodiscard]] Json get_task(std::string_view id,
                                const CallOptions &options);

    template <CallModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    [[nodiscard]] Json get_task(std::string_view id, Modifiers &&...modifiers) {
        return get_task(
            id, detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    // Preserve the task status, input requests, and protocol errors in
    // response. A completed tool error is reported as CallError::Kind::tool.
    template <ToolContract Contract>
        requires detail::ClientToolTypes<typename Contract::Input,
                                         typename Contract::Output>
    [[nodiscard]] TypedTaskSnapshot<typename Contract::Output>
    get_task(std::string_view id, const CallOptions &options = {}) {
        auto response = get_task(id, options);
        std::optional<TypedCallResult<typename Contract::Output>> result;
        if (response.at("status") == "completed") {
            result.emplace(decode_typed<typename Contract::Output>(
                validate_tool_result(response.at("result"), *version_),
                *version_));
        }
        return {std::move(result), std::move(response)};
    }

    template <ToolContract Contract, CallModifier... Modifiers>
        requires detail::ClientToolTypes<typename Contract::Input,
                                         typename Contract::Output> &&
                 (sizeof...(Modifiers) > 0)
    [[nodiscard]] TypedTaskSnapshot<typename Contract::Output>
    get_task(std::string_view id, Modifiers &&...modifiers) {
        return get_task<Contract>(
            id, detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    void update_task(std::string_view id, Json input_responses,
                     const CallOptions &options);

    template <CallModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    void update_task(std::string_view id, Json input_responses,
                     Modifiers &&...modifiers) {
        return update_task(
            id, std::move(input_responses),
            detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    // Answer the outstanding inputs in one caller-selected snapshot.
    // No polling or retry is performed. Returns false when no input is pending.
    [[nodiscard]] bool answer_task_inputs(const Json &snapshot,
                                          const CallOptions &options = {});

    template <CallModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    [[nodiscard]] bool answer_task_inputs(const Json &snapshot,
                                          Modifiers &&...modifiers) {
        return answer_task_inputs(
            snapshot, detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    void cancel_task(std::string_view id, const CallOptions &options);

    template <CallModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    void cancel_task(std::string_view id, Modifiers &&...modifiers) {
        return cancel_task(
            id, detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    [[nodiscard]] Json call_dynamic(std::string_view name,
                                    Json arguments = Json::object());
    [[nodiscard]] Json call_dynamic(std::string_view name, Json arguments,
                                    const CallOptions &options);

    // Legacy resource subscriptions belong to the initialized HTTP session.
    void subscribe_resource(std::string_view uri, const CallOptions &options = {});
    void unsubscribe_resource(std::string_view uri, const CallOptions &options = {});

    template <CallModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    void subscribe_resource(std::string_view uri, Modifiers &&...modifiers) {
        subscribe_resource(uri, detail::call_options(
                                    std::forward<Modifiers>(modifiers)...));
    }

    template <CallModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    void unsubscribe_resource(std::string_view uri, Modifiers &&...modifiers) {
        unsubscribe_resource(uri, detail::call_options(
                                      std::forward<Modifiers>(modifiers)...));
    }

    // Cancel from another thread using CallOptions::stop_token.
    [[nodiscard]] SubscriptionEnd
    listen_resource_updates(ResourceUpdateCallback on_update,
                            const CallOptions &options = {});

    template <CallModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    [[nodiscard]] SubscriptionEnd
    listen_resource_updates(ResourceUpdateCallback on_update,
                            Modifiers &&...modifiers) {
        return listen_resource_updates(
            std::move(on_update),
            detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    // Blocks on a dedicated modern HTTP connection. Callbacks run inline
    // on this thread. Cancel with CallOptions::stop_token from another thread.
    [[nodiscard]] SubscriptionEnd listen(const SubscriptionFilter &filter,
                                         SubscriptionCallback on_event,
                                         const CallOptions &options = {});

    template <CallModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    [[nodiscard]] SubscriptionEnd listen(const SubscriptionFilter &filter,
                                         SubscriptionCallback on_event,
                                         Modifiers &&...modifiers) {
        return listen(
            filter, std::move(on_event),
            detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    // Start one call on an independent exchange. This client still has a
    // single coordinating caller. Keep futures until their calls finish.
    [[nodiscard]] std::future<Json> call_async(std::string name,
                                               Json arguments = Json::object(),
                                               CallOptions options = {});

    // Requires a host executor. Completion can run inline, on an executor
    // worker, or on the thread cancelling a queued operation. The callback
    // must not reenter the coordinating Client. Exceptions it throws are
    // contained. Errors before submission are thrown to the caller.
    template <class Complete>
        requires std::invocable<Complete &, CallOutcome<Json>>
    void call_async_then(std::string name, Json arguments, Complete &&complete,
                         CallOptions options = {}) {
        launch_callback(
            std::move(name), std::move(arguments), std::move(options),
            [](Json result, ProtocolVersion) { return result; },
            std::forward<Complete>(complete));
    }

    template <ToolContract Contract, class Complete>
        requires(!std::is_void_v<typename Contract::Input> &&
                 detail::ClientToolTypes<typename Contract::Input,
                                         typename Contract::Output> &&
                 std::invocable<
                     Complete &,
                     CallOutcome<TypedCallResult<typename Contract::Output>>>)
    void call_async_then(const Contract::Input &arguments, Complete &&complete,
                         CallOptions options = {}) {
        launch_callback(std::string(Contract::name),
                        mcp::encode_input(arguments), std::move(options),
                        decode_typed<typename Contract::Output>,
                        std::forward<Complete>(complete));
    }

    template <ToolContract Contract, class Complete>
        requires(std::is_void_v<typename Contract::Input> &&
                 detail::ClientToolTypes<typename Contract::Input,
                                         typename Contract::Output> &&
                 std::invocable<
                     Complete &,
                     CallOutcome<TypedCallResult<typename Contract::Output>>>)
    void call_async_then(Complete &&complete, CallOptions options = {}) {
        launch_callback(std::string(Contract::name), Json::object(),
                        std::move(options),
                        decode_typed<typename Contract::Output>,
                        std::forward<Complete>(complete));
    }

    template <class Complete, class... Modifiers>
        requires(sizeof...(Modifiers) > 0 &&
                 std::invocable<Complete &, CallOutcome<Json>> &&
                 (CallModifier<Modifiers> && ...))
    void call_async_then(std::string name, Json arguments, Complete &&complete,
                         Modifiers &&...modifiers) {
        call_async_then(
            std::move(name), std::move(arguments),
            std::forward<Complete>(complete),
            detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    template <ToolContract Contract, class Complete, class... Modifiers>
        requires(sizeof...(Modifiers) > 0 &&
                 !std::is_void_v<typename Contract::Input> &&
                 detail::ClientToolTypes<typename Contract::Input,
                                         typename Contract::Output> &&
                 std::invocable<
                     Complete &,
                     CallOutcome<TypedCallResult<typename Contract::Output>>> &&
                 (CallModifier<Modifiers> && ...))
    void call_async_then(const Contract::Input &arguments, Complete &&complete,
                         Modifiers &&...modifiers) {
        call_async_then<Contract>(
            arguments, std::forward<Complete>(complete),
            detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    template <ToolContract Contract, class Complete, class... Modifiers>
        requires(sizeof...(Modifiers) > 0 &&
                 std::is_void_v<typename Contract::Input> &&
                 detail::ClientToolTypes<typename Contract::Input,
                                         typename Contract::Output> &&
                 std::invocable<
                     Complete &,
                     CallOutcome<TypedCallResult<typename Contract::Output>>> &&
                 (CallModifier<Modifiers> && ...))
    void call_async_then(Complete &&complete, Modifiers &&...modifiers) {
        call_async_then<Contract>(
            std::forward<Complete>(complete),
            detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    template <CallModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    [[nodiscard]] Json call_dynamic(std::string_view name, Json arguments,
                                    Modifiers &&...modifiers) {
        return call_dynamic(
            name, std::move(arguments),
            detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    template <CallModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    [[nodiscard]] std::future<Json> call_async(std::string name, Json arguments,
                                               Modifiers &&...modifiers) {
        return call_async(
            std::move(name), std::move(arguments),
            detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    template <ToolContract Contract>
        requires(!std::is_void_v<typename Contract::Input> &&
                 detail::ClientToolTypes<typename Contract::Input,
                                         typename Contract::Output>)
    [[nodiscard]] std::future<TypedCallResult<typename Contract::Output>>
    call_async(const Contract::Input &arguments, CallOptions options = {}) {
        return launch_call(std::string(Contract::name),
                           mcp::encode_input(arguments), std::move(options),
                           decode_typed<typename Contract::Output>);
    }

    template <ToolContract Contract>
        requires(std::is_void_v<typename Contract::Input> &&
                 detail::ClientToolTypes<typename Contract::Input,
                                         typename Contract::Output>)
    [[nodiscard]] std::future<TypedCallResult<typename Contract::Output>>
    call_async(CallOptions options = {}) {
        return launch_call(std::string(Contract::name), Json::object(),
                           std::move(options),
                           decode_typed<typename Contract::Output>);
    }

    template <ToolContract Contract, CallModifier... Modifiers>
        requires(!std::is_void_v<typename Contract::Input> &&
                 detail::ClientToolTypes<typename Contract::Input,
                                         typename Contract::Output> &&
                 sizeof...(Modifiers) > 0)
    [[nodiscard]] std::future<TypedCallResult<typename Contract::Output>>
    call_async(const Contract::Input &arguments, Modifiers &&...modifiers) {
        return call_async<Contract>(
            arguments,
            detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    template <ToolContract Contract, CallModifier... Modifiers>
        requires(std::is_void_v<typename Contract::Input> &&
                 detail::ClientToolTypes<typename Contract::Input,
                                         typename Contract::Output> &&
                 sizeof...(Modifiers) > 0)
    [[nodiscard]] std::future<TypedCallResult<typename Contract::Output>>
    call_async(Modifiers &&...modifiers) {
        return call_async<Contract>(
            detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    template <ToolContract Contract>
        requires(!std::is_void_v<typename Contract::Input> &&
                 detail::ClientToolTypes<typename Contract::Input,
                                         typename Contract::Output>)
    [[nodiscard]] TypedCallResult<typename Contract::Output>
    call(const Contract::Input &arguments, const CallOptions &options = {}) {
        return call_as<typename Contract::Output>(
            std::string_view(Contract::name), mcp::encode_input(arguments),
            options);
    }

    template <ToolContract Contract>
        requires(std::is_void_v<typename Contract::Input> &&
                 detail::ClientToolTypes<typename Contract::Input,
                                         typename Contract::Output>)
    [[nodiscard]] TypedCallResult<typename Contract::Output>
    call(const CallOptions &options = {}) {
        return call_as<typename Contract::Output>(
            std::string_view(Contract::name), Json::object(), options);
    }

    template <ToolContract Contract, CallModifier... Modifiers>
        requires(!std::is_void_v<typename Contract::Input> &&
                 detail::ClientToolTypes<typename Contract::Input,
                                         typename Contract::Output> &&
                 sizeof...(Modifiers) > 0)
    [[nodiscard]] TypedCallResult<typename Contract::Output>
    call(const Contract::Input &arguments, Modifiers &&...modifiers) {
        return call<Contract>(
            arguments,
            detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    template <ToolContract Contract, CallModifier... Modifiers>
        requires(std::is_void_v<typename Contract::Input> &&
                 detail::ClientToolTypes<typename Contract::Input,
                                         typename Contract::Output> &&
                 sizeof...(Modifiers) > 0)
    [[nodiscard]] TypedCallResult<typename Contract::Output>
    call(Modifiers &&...modifiers) {
        return call<Contract>(
            detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

    template <class Input, class Output>
        requires detail::ClientToolTypes<Input, Output>
    [[nodiscard]] BoundTool<Input, Output>
    bind(std::string_view name, const CallOptions &options = {}) & MCP_LIFETIME_BOUND {
        const auto input = [] {
            if constexpr (std::is_void_v<Input>) {
                return mcp::arguments().schema();
            } else {
                return mcp::schema<Input>(SchemaDirection::Input);
            }
        }();
        auto tool = find_tool(name, options);
        auto comparison = compare_contract(
            tool, input, detail::result_contract<Output>(*version_).schema);
        return BoundTool<Input, Output>(*this, std::move(tool),
                                        std::move(comparison));
    }

    template <class Input, class Output, CallModifier... Modifiers>
        requires(detail::ClientToolTypes<Input, Output> && sizeof...(Modifiers) > 0)
    [[nodiscard]] BoundTool<Input, Output>
    bind(std::string_view name, Modifiers &&...modifiers) & MCP_LIFETIME_BOUND {
        return bind<Input, Output>(
            name, detail::call_options(std::forward<Modifiers>(modifiers)...));
    }

  private:
    template <class, class> friend class BoundTool;

    class ScopedCallControl {
      public:
        ScopedCallControl(Client &client, const CallOptions &options);
        ~ScopedCallControl() {
            client_.call_control_ = previous_;
            client_.call_options_ = previous_options_;
        }
        ScopedCallControl(const ScopedCallControl &) = delete;
        ScopedCallControl &operator=(const ScopedCallControl &) = delete;

      private:
        Client &client_;
        const ClientTransport::CallControl *previous_;
        const CallOptions *previous_options_;
        std::atomic<std::size_t> response_budget_{0};
        ClientTransport::CallControl control_;
    };

    [[nodiscard]] ToolListPage list_tools_page(std::optional<std::string> cursor,
                                                const Json *metadata = nullptr);
    [[nodiscard]] RemoteTool find_tool(std::string_view name,
                                       const Json *metadata = nullptr);
    [[nodiscard]] RemoteTool find_tool(std::string_view name,
                                       const CallOptions &options);
    [[nodiscard]] static ToolCompatibility
    compare_contract(const RemoteTool &tool, const Json &input,
                     const std::optional<Json> &output);

    template <class Output>
    TypedCallResult<Output> call_as(std::string_view name, Json arguments,
                                    const CallOptions &options) {
        auto response = call_dynamic(name, std::move(arguments), options);
        return decode_typed<Output>(std::move(response), *version_);
    }

    static Json validate_tool_result(Json result, ProtocolVersion version);

    template <class Output>
    TypedTaskCall<Output> decode_task_call(Json result) {
        if (result.at("resultType") == "task") {
            return RemoteTask{result.at("taskId").get<std::string>(),
                              std::move(result)};
        }
        return decode_typed<Output>(std::move(result), *version_);
    }

    template <class Output>
    static TypedCallResult<Output> decode_typed(Json response,
                                                ProtocolVersion version) {
        try {
            const auto value = response.find("structuredContent");
            if (value == response.end()) {
                throw ValidationError("$", "missing structuredContent");
            }
            if constexpr (std::is_void_v<Output>) {
                if (!value->is_object() || !value->empty()) {
                    throw ValidationError("$.structuredContent",
                                          "expected an empty object");
                }
                return {std::move(response)};
            } else {
                static const bool legacy_wrap =
                    detail::result_contract<Output>().wrap;
                const bool wrap =
                    version == ProtocolVersion::v2025_11_25 && legacy_wrap;
                if (wrap && (value->size() != 1 || !value->contains("value"))) {
                    throw ValidationError(
                        "$.structuredContent",
                        "expected exactly one field named 'value'");
                }
                auto decoded =
                    wrap ? mcp::decode_output<Output>(
                               value->at("value"), "$.structuredContent.value")
                         : mcp::decode_output<Output>(*value,
                                                      "$.structuredContent");
                return {std::move(decoded), std::move(response)};
            }
        } catch (const ValidationError &error) {
            throw CallError(CallError::Kind::invalid_result, error.what(), {},
                            std::move(response), error.path());
        } catch (const Json::exception &error) {
            throw CallError(CallError::Kind::invalid_result, error.what(), {},
                            std::move(response));
        }
    }

    struct AsyncExchange;
    [[nodiscard]] std::shared_ptr<AsyncExchange> prepare_async_exchange();
    static Json run_async_exchange(AsyncExchange &exchange,
                                   std::string_view name, Json arguments,
                                   CallOptions options);

    template <class Decode>
    auto prepare_async_call(std::string name, Json arguments,
                            CallOptions options, Decode decode) {
        auto exchange = prepare_async_exchange();
        return [exchange = std::move(exchange), version = *version_,
                name = std::move(name), arguments = std::move(arguments),
                options = std::move(options),
                decode](std::exception_ptr failure) mutable {
            auto operation = std::move(exchange);
            if (failure) {
                std::rethrow_exception(failure);
            }
            return decode(run_async_exchange(*operation, name,
                                             std::move(arguments),
                                             std::move(options)),
                          version);
        };
    }

    template <class Decode>
    auto launch_call(std::string name, Json arguments, CallOptions options,
                     Decode decode) {
        const auto stop_token = options.stop_token;
        const auto deadline = options.deadline;
        auto run = prepare_async_call(std::move(name), std::move(arguments),
                                      std::move(options), decode);
        if (!executor_) {
            return std::async(std::launch::async, std::move(run),
                              std::exception_ptr{});
        }
        using Result = std::invoke_result_t<decltype(run), std::exception_ptr>;
        auto task =
            std::make_shared<std::packaged_task<Result(std::exception_ptr)>>(
                std::move(run));
        auto future = task->get_future();
        submit_async(
            [task = std::move(task)](std::exception_ptr failure) {
                (*task)(std::move(failure));
            },
            stop_token, deadline);
        return future;
    }

    template <class Decode, class Complete>
    void launch_callback(std::string name, Json arguments, CallOptions options,
                         Decode decode, Complete &&complete) {
        if (!executor_) {
            throw std::logic_error("MCP completion requires a client executor");
        }
        const auto stop_token = options.stop_token;
        const auto deadline = options.deadline;
        auto run = prepare_async_call(std::move(name), std::move(arguments),
                                      std::move(options), decode);
        using Result = std::invoke_result_t<decltype(run), std::exception_ptr>;
        auto shared_callback = std::make_shared<std::decay_t<Complete>>(
            std::forward<Complete>(complete));
        submit_async(
            [run = std::move(run), complete = std::move(shared_callback)](
                std::exception_ptr failure) mutable {
                auto outcome = [&]() -> CallOutcome<Result> {
                    try {
                        return CallOutcome<Result>(std::in_place_index<0>,
                                                   run(std::move(failure)));
                    } catch (...) {
                        return CallOutcome<Result>(std::in_place_index<1>,
                                                   std::current_exception());
                    }
                }();
                try {
                    std::invoke(*complete, std::move(outcome));
                } catch (...) {
                    // Completion belongs to the host, not the executor.
                }
            },
            stop_token, deadline);
    }

    void submit_async(std::function<void(std::exception_ptr)> work,
                      std::stop_token caller_stop,
                      std::optional<std::chrono::steady_clock::time_point> deadline);

    using NotificationObserver =
        std::function<void(std::uint64_t, const Json &)>;
    [[nodiscard]] Json exchange(std::string_view method, Json params,
                                bool tasks = false,
                                const NotificationObserver &observer = {});
    [[nodiscard]] Json exchange_interactive(std::string_view method,
                                            Json params, bool tasks = false);
    void submit_task_responses(std::string_view id, Json responses);
    Json call_tool(std::string_view name, Json arguments, bool tasks);
    void send(const Json &message,
              const ClientTransport::CallControl *exchange_control = nullptr);
    [[nodiscard]] Json receive_response(
        const std::stop_token &legacy_handshake = {},
        const std::function<void(const Json &)> &on_notification = {});
    Json decode_response(const Json &message, std::uint64_t id);
    std::uint64_t request_id();
    void prepare_discovery(std::string_view name, std::string_view version);
    Json accept_discovery(Json result);
    Json accept_initialize(Json result);
    void require_legacy_resource_subscriptions() const;
    void change_resource_subscription(std::string_view method, std::string_view uri,
                                      const CallOptions &options);
    Json probe_stream(std::string_view name, std::string_view version);
    Json legacy_input_capabilities() const;
    Json answer_legacy_input(const RequestId &id, std::string_view method,
                             const Json &params) const;
    [[nodiscard]] ProtocolVersion require_tools() const;

    enum class ToolsState : unsigned char {
        not_initialized,
        unavailable,
        available,
    };
    ClientTransport transport_;
    ClientExecutor executor_;
    CallOptions legacy_input_options_;
    const ClientTransport::CallControl *call_control_ = nullptr;
    const CallOptions *call_options_ = nullptr;
    std::shared_ptr<std::atomic_uint64_t> next_id_ =
        std::make_shared<std::atomic_uint64_t>(1);
    struct AsyncState {
        std::mutex mutex;
        std::condition_variable changed;
        std::stop_source stop;
        std::size_t active = 0;
        std::shared_ptr<detail::DeadlineScheduler> deadlines;
        void release();
    };
    std::shared_ptr<AsyncState> async_ = std::make_shared<AsyncState>();
    bool transport_closed_ = false;
    std::optional<std::uint64_t> abandoned_probe_;
    std::optional<ProtocolVersion> version_;
    ToolsState tools_ = ToolsState::not_initialized;
    Json request_metadata_;
    Json client_extensions_ = Json::object();
    ClientMetadata metadata_;
    // Published only after the corresponding result is accepted.
    Json server_info_;
    std::optional<std::string> instructions_;
    bool resources_ = false;
    bool legacy_resource_subscriptions_ = false;
    bool prompts_ = false;
    bool completions_ = false;
    bool logging_ = false;
    bool tasks_ = false;
    bool failed_ = false;
};

template <class Input, class Output>
template <class Args>
    requires(!std::is_void_v<Args> && std::same_as<Args, Input>)
TypedCallResult<Output>
BoundTool<Input, Output>::operator()(const Args &args,
                                     const CallOptions &options) const {
    return client_.call_as<Output>(tool_.name, mcp::encode_input(args),
                                   options);
}

template <class Input, class Output>
TypedCallResult<Output>
BoundTool<Input, Output>::operator()(const CallOptions &options) const
    requires std::is_void_v<Input>
{
    return client_.call_as<Output>(tool_.name, Json::object(), options);
}

} // namespace mcp
