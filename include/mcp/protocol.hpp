#pragma once

#include <mcp/api.hpp>
#include <mcp/types.hpp>

#include <algorithm>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace mcp {

enum class ProtocolVersion { v2025_11_25, v2026_07_28 };

[[nodiscard]] constexpr std::string_view
protocol_version_name(ProtocolVersion version) noexcept {
    switch (version) {
    case ProtocolVersion::v2026_07_28:
        return "2026-07-28";
    case ProtocolVersion::v2025_11_25:
        return "2025-11-25";
    }
    return {};
}

inline constexpr auto default_protocol_version = ProtocolVersion::v2025_11_25;
inline constexpr auto protocol_version =
    protocol_version_name(default_protocol_version);

[[nodiscard]] constexpr std::optional<ProtocolVersion>
parse_protocol_version(std::string_view name) noexcept {
    if (name == protocol_version_name(ProtocolVersion::v2025_11_25)) {
        return ProtocolVersion::v2025_11_25;
    }
    if (name == protocol_version_name(ProtocolVersion::v2026_07_28)) {
        return ProtocolVersion::v2026_07_28;
    }
    return std::nullopt;
}

enum class CacheScope { private_, public_ };

struct CacheHint {
    std::chrono::milliseconds ttl{};
    CacheScope scope = CacheScope::private_;
};

// Returns no hint for legacy, incomplete, or malformed results.
[[nodiscard]] MCP_CORE_API std::optional<CacheHint> read_cache_hint(const Json &result);

struct PromptReference {
    std::string name;
};

struct ResourceTemplateReference {
    std::string uri;
};

using CompletionReference =
    std::variant<PromptReference, ResourceTemplateReference>;
using CompletionArguments = std::map<std::string, std::string, std::less<>>;

struct CompletionRequest {
    CompletionReference reference;
    std::string argument;
    std::string value;
    CompletionArguments context;
};

struct CompletionResult {
    std::vector<std::string> values;
    std::optional<std::size_t> total{};
    std::optional<bool> has_more{};
};

using RequestId = std::variant<std::int64_t, std::uint64_t, std::string_view>;

struct AuthContext {
    std::string subject;
    std::string issuer;
    std::vector<std::string> scopes;
    Json claims = Json::object();
    std::optional<std::chrono::system_clock::time_point> expires_at;
};

namespace detail {
inline bool identity_expired(const AuthContext *auth) {
    return auth && auth->expires_at &&
           *auth->expires_at <= std::chrono::system_clock::now();
}

inline bool permits_scopes(const AuthContext *auth,
                           std::span<const std::string> required) {
    return std::ranges::all_of(required, [auth](const auto &scope) {
        return auth &&
               std::ranges::find(auth->scopes, scope) != auth->scopes.end();
    });
}
} // namespace detail

struct FormElicitation {
    std::string key;
    std::string message;
    Json schema;
};

struct UrlElicitation {
    std::string key;
    std::string message;
    std::string url;
};

struct Root {
    std::string uri;
    std::optional<std::string> name{};
};

struct RootsRequest {
    std::string key;
};

struct SamplingRequest {
    std::string key;
    Json params;
};

struct InputRequired {
    std::vector<FormElicitation> forms;
    Json state = Json::object();
    std::vector<UrlElicitation> urls{};
    std::vector<RootsRequest> roots{};
    std::vector<SamplingRequest> sampling{};
};

template <class Result>
using InteractiveResult = std::variant<Result, InputRequired>;

struct ElicitationAnswer {
    enum class Action { Accept, Decline, Cancel };
    Action action;
    std::optional<Json> content{};
};

enum class LogLevel { Debug, Info, Notice, Warning, Error, Critical, Alert, Emergency };

struct TraceContext {
    std::optional<std::string> traceparent{};
    std::optional<std::string> tracestate{};
    std::optional<std::string> baggage{};
};

enum class IconTheme { light, dark };

struct Icon {
    std::string src;
    std::optional<std::string> mime_type{};
    std::optional<std::vector<std::string>> sizes{};
    std::optional<IconTheme> theme{};
};

namespace detail {
// Text modifier for any metadata struct with the member that Field selects.
// The value is copied once at construction; the rvalue overload moves it.
template <class Field> struct PresentationText {
    std::string value;

    template <class Text>
        requires std::constructible_from<std::string, Text>
    explicit PresentationText(Text &&text) : value(std::forward<Text>(text)) {}

    template <class Metadata>
        requires requires(Metadata &metadata, std::string text) {
            Field::get(metadata) = std::move(text);
        }
    void operator()(Metadata &metadata) const & {
        Field::get(metadata) = value;
    }

    template <class Metadata>
        requires requires(Metadata &metadata, std::string text) {
            Field::get(metadata) = std::move(text);
        }
    void operator()(Metadata &metadata) && {
        Field::get(metadata) = std::move(value);
    }
};

struct TitleField {
    template <class Metadata>
    static auto get(Metadata &metadata) -> decltype((metadata.title)) {
        return metadata.title;
    }
};
struct DescriptionField {
    template <class Metadata>
    static auto get(Metadata &metadata) -> decltype((metadata.description)) {
        return metadata.description;
    }
};
struct WebsiteUrlField {
    template <class Metadata>
    static auto get(Metadata &metadata) -> decltype((metadata.website_url)) {
        return metadata.website_url;
    }
};
struct InstructionsField {
    template <class Metadata>
    static auto get(Metadata &metadata) -> decltype((metadata.instructions)) {
        return metadata.instructions;
    }
};
} // namespace detail

// Client-supplied presentation data. Only AuthContext represents identity.
struct ClientInfo {
    std::string name;
    std::string version;
    std::optional<std::string> title{};
    std::optional<std::string> description{};
    std::optional<std::string> website_url{};
    std::optional<std::vector<Icon>> icons{};
};

// Server-reported presentation data. It is self-reported by the peer and is
// intended for display, logging and debugging, not for authorization.
struct ServerInfo {
    std::string name;
    std::string version;
    std::optional<std::string> title{};
    std::optional<std::string> description{};
    std::optional<std::string> website_url{};
    std::optional<std::vector<Icon>> icons{};
};

// All views and pointers borrow the underlying JSON, even when the view is
// copied.
class MCP_CORE_API ClientInfoView {
  public:
    explicit ClientInfoView(const Json *info MCP_LIFETIME_BOUND) noexcept
        : info_(info) {}

    [[nodiscard]] explicit operator bool() const noexcept {
        return info_ != nullptr;
    }
    [[nodiscard]] const Json *raw() const noexcept { return info_; }
    [[nodiscard]] std::optional<std::string_view> name() const;
    [[nodiscard]] std::optional<std::string_view> version() const;
    [[nodiscard]] std::optional<std::string_view> title() const;
    [[nodiscard]] std::optional<std::string_view> description() const;
    [[nodiscard]] std::optional<std::string_view> website_url() const;
    // First nonempty title or name. The application chooses the fallback.
    [[nodiscard]] std::optional<std::string_view> display_name() const;
    // Owning copy of a well-formed icon array. Missing or malformed: nullopt.
    [[nodiscard]] std::optional<std::vector<Icon>> icons() const;

    // Missing or malformed required fields yield nullopt. copy_json preserves
    // unknown fields and returns JSON null when there was no clientInfo.
    [[nodiscard]] std::optional<ClientInfo> snapshot() const;
    [[nodiscard]] Json copy_json() const;

  private:
    [[nodiscard]] std::optional<std::string_view>
    string_field(std::string_view key) const;
    const Json *info_;
};

// Same accessors as ClientInfoView for serverInfo. In MCP 2025-11-25 it
// borrows InitializeResult.serverInfo; in MCP 2026-07-28 it borrows
// _meta["io.modelcontextprotocol/serverInfo"] of the discovery result.
class MCP_CORE_API ServerInfoView {
  public:
    explicit ServerInfoView(const Json *info MCP_LIFETIME_BOUND) noexcept
        : info_(info) {}

    [[nodiscard]] explicit operator bool() const noexcept {
        return info_ != nullptr;
    }
    [[nodiscard]] const Json *raw() const noexcept { return info_; }
    [[nodiscard]] std::optional<std::string_view> name() const;
    [[nodiscard]] std::optional<std::string_view> version() const;
    [[nodiscard]] std::optional<std::string_view> title() const;
    [[nodiscard]] std::optional<std::string_view> description() const;
    [[nodiscard]] std::optional<std::string_view> website_url() const;
    [[nodiscard]] std::optional<std::string_view> display_name() const;
    [[nodiscard]] std::optional<std::vector<Icon>> icons() const;
    [[nodiscard]] std::optional<ServerInfo> snapshot() const;
    [[nodiscard]] Json copy_json() const;

  private:
    const Json *info_;
};

// Specific queries filter the peer's announcement by SDK support for this
// revision. Host policy and transport availability are separate checks.
class MCP_CORE_API ClientCapabilitiesView {
  public:
    ClientCapabilitiesView(const Json *capabilities MCP_LIFETIME_BOUND,
                           ProtocolVersion version) noexcept
        : capabilities_(capabilities), version_(version) {}

    [[nodiscard]] const Json *raw() const noexcept { return capabilities_; }
    [[nodiscard]] bool supports_sampling() const;
    [[nodiscard]] bool supports_roots() const;
    [[nodiscard]] bool supports_elicitation() const;
    [[nodiscard]] bool supports_form_elicitation() const;
    [[nodiscard]] bool supports_url_elicitation() const;
    [[nodiscard]] bool supports_tasks() const;
    [[nodiscard]] bool supports_apps() const;
    [[nodiscard]] bool supports_extension(std::string_view id) const;
    [[nodiscard]] const Json *extension(std::string_view id) const;

  private:
    const Json *capabilities_;
    ProtocolVersion version_;
};

// The string ID, pointers and views borrow data for the callback only.
// Copying the context does not extend their lifetime.
struct RequestContext {
    RequestId id;
    ProtocolVersion version = default_protocol_version;
    const Json *metadata = nullptr;
    std::stop_token stop_token{};
    const Json *client_capabilities = nullptr;
    const Json *client_info = nullptr;
    const AuthContext *auth = nullptr;
    std::function<bool(double, std::optional<double>, std::string_view)>
        progress_reporter{};
    // Borrowed application state and validated response envelopes on resume.
    const Json *request_state = nullptr;
    const Json *input_responses = nullptr;
    std::function<bool(LogLevel, const Json &, std::string_view)> log_reporter{};
    // Validated tracing metadata supplied by the caller.
    std::optional<TraceContext> trace{};

    [[nodiscard]] ClientInfoView client() const noexcept MCP_LIFETIME_BOUND {
        return ClientInfoView{client_info};
    }

    [[nodiscard]] std::optional<std::string_view>
    client_name() const MCP_LIFETIME_BOUND {
        return client().name();
    }

    [[nodiscard]] std::optional<std::string_view>
    client_version() const MCP_LIFETIME_BOUND {
        return client().version();
    }

    [[nodiscard]] ClientCapabilitiesView
    capabilities() const noexcept MCP_LIFETIME_BOUND {
        return {client_capabilities, version};
    }

    [[nodiscard]] bool can_report_progress() const noexcept {
        return static_cast<bool>(progress_reporter);
    }

    [[nodiscard]] bool can_log() const noexcept {
        return static_cast<bool>(log_reporter);
    }

    [[nodiscard]] bool stop_requested() const noexcept {
        return stop_token.stop_requested();
    }

    bool report_progress(double progress, std::optional<double> total = {},
                         std::string_view message = {}) const {
        return progress_reporter && progress_reporter(progress, total, message);
    }

    // Deduction keeps report_progress(value, {}) on the original overload.
    template <std::convertible_to<std::string_view> Message>
        requires(!std::convertible_to<Message, std::optional<double>>)
    bool report_progress(double progress, Message &&message) const {
        return report_progress(progress, std::nullopt,
                               std::forward<Message>(message));
    }

    bool report_percent(double percent, std::string_view message = {}) const {
        return percent >= 0 && percent <= 100 &&
               report_progress(percent, 100, message);
    }

    bool log(LogLevel level, const Json &data, std::string_view logger = {}) const {
        return log_reporter && log_reporter(level, data, logger);
    }
};

} // namespace mcp
