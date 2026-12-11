#pragma once

#include <mcp/types.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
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
inline bool permits_scopes(const AuthContext *auth,
                           std::span<const std::string> required) {
    return std::ranges::all_of(required, [auth](const auto &scope) {
        return auth &&
               std::ranges::find(auth->scopes, scope) != auth->scopes.end();
    });
}
} // namespace detail

struct RequestContext {
    RequestId id;
    ProtocolVersion version;
    const Json *metadata = nullptr;
    std::stop_token stop_token{};
    const Json *client_capabilities = nullptr;
    const Json *client_info = nullptr;
    const AuthContext *auth = nullptr;
};

} // namespace mcp
