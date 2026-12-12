#pragma once

#include <mcp/api.hpp>
#include <mcp/types.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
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

// The ID's string and metadata borrow from the request. Copy their contents
// if they are needed after the callback returns.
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

struct RequestContext {
    RequestId id;
    ProtocolVersion version;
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

    bool report_progress(double progress, std::optional<double> total = {},
                         std::string_view message = {}) const {
        return progress_reporter && progress_reporter(progress, total, message);
    }

    bool log(LogLevel level, const Json &data, std::string_view logger = {}) const {
        return log_reporter && log_reporter(level, data, logger);
    }
};

} // namespace mcp
