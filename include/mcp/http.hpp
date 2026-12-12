#pragma once

#include <httplib.h>
#include <mcp/api.hpp>
#include <mcp/client.hpp>
#include <mcp/server.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace mcp {

// The host allocates httplib::Server and passes it across the library boundary.
// Use this exact header version AND the same cpp-httplib feature/configuration
// macros in both builds. Linking the exported mcp::http target propagates the
// selected dependency's include paths and interface compile definitions.
static_assert(
    std::string_view(CPPHTTPLIB_VERSION) == "0.65.0",
    "mcp::http prototype requires cpp-httplib 0.65.0 in SDK and host");

struct OAuthResourceMetadata {
    // Public HTTPS URL of the mounted MCP endpoint.
    std::string resource;
    std::vector<std::string> authorization_servers;
    std::vector<std::string> scopes_supported;
    std::vector<std::string> initial_scopes;
};

struct OAuthTokenClaims {
    AuthContext identity;
    std::vector<std::string> audiences;
    std::optional<std::chrono::system_clock::time_point> not_before;
};

struct OAuthValidationCache {
    std::chrono::milliseconds ttl{0};
    std::size_t max_entries = 128;
    // Use a cryptographic digest such as SHA-256 or HMAC-SHA-256 over the
    // complete token. The callback must be safe for concurrent calls.
    using Fingerprint = std::array<unsigned char, 32>;
    std::function<Fingerprint(std::string_view)> fingerprint;
};

struct HttpOptions {
    enum class Access { LocalOnly, Remote, InsecureLocalDevelopment };
    enum class TlsDeployment { none, direct, trusted_proxy };
    Access access = Access::LocalOnly;
    TlsDeployment tls = TlsDeployment::none;
    std::vector<std::string> allowed_hosts;
    std::vector<std::string> trusted_proxy_peers;
    // The host must leave cpp-httplib forwarded peer rewriting disabled.
    std::function<std::optional<AuthContext>(const httplib::Request &)>
        authenticate;
    std::function<bool(const AuthContext &, const Json &)> authorize;
    // An absent Origin is permitted; a present Origin requires an exact match.
    std::vector<std::string> allowed_origins;
    static constexpr std::size_t default_max_sessions = 128;
    std::size_t max_sessions = default_max_sessions;
    std::size_t max_body_bytes = detail::default_message_bytes;
    // Idle time after the last POST completes. An active call does not expire.
    static constexpr auto default_session_ttl = std::chrono::minutes(30);
    std::chrono::seconds session_ttl{default_session_ttl};
    // Optional host-provided CSPRNG. IDs must be unique, unguessable visible
    // ASCII. Defaults use OS random bytes on Windows and Apple platforms, and a
    // nondeterministic std::random_device on other hosts.
    std::function<std::string()> session_id_generator;
    // Discovery for a Bearer token provider supplied in authenticate.
    std::optional<OAuthResourceMetadata> oauth_resource;
    // Return the complete scope set for a POST operation. Evaluated after
    // authorize, when present. Scope names can be disclosed to the caller.
    std::function<std::vector<std::string>(const AuthContext &, const Json &)>
        oauth_required_scopes;
    // Verify token authenticity and active status using a trusted provider.
    // Return normalized claims with an expiry, or nullopt on failure. The
    // borrowed token is valid only during the callback. Use instead of
    // authenticate for an OAuth endpoint.
    std::function<std::optional<OAuthTokenClaims>(std::string_view)>
        oauth_verify_token;
    // Opt-in positive cache per transport. The TTL limits how long provider
    // revocation and claim changes may take to take effect.
    std::optional<OAuthValidationCache> oauth_validation_cache;
    // Positive timeout enables request-scoped reverse RPC on legacy POST SSE.
    std::chrono::milliseconds legacy_input_timeout{};
    std::size_t max_legacy_input_streams = 4;
    // Maximum JSON-RPC body or SSE frame (including framing).
    // Defaults to max_body_bytes when absent.
    std::optional<std::size_t> max_response_bytes{};
    // Concurrent POST operations per transport, including active POST SSE.
    std::size_t max_in_flight_requests = 64;
    std::size_t max_json_depth = detail::default_json_depth;
    // Reserve this many POST slots for requests other than subscriptions.
    std::optional<std::size_t> reserved_non_subscription_requests;
    // Return false when the identity captured by a stream is no longer valid.
    // Called on stream threads and may run concurrently across streams.
    std::function<bool(const AuthContext &)> subscription_identity_active;
};

template <class Modifier>
concept HttpModifier = ConfigurationModifier<Modifier, HttpOptions>;

namespace http_args {

struct LocalOnly {
    void operator()(HttpOptions &options) const {
        options.access = HttpOptions::Access::LocalOnly;
    }
};

struct Remote {
    void operator()(HttpOptions &options) const {
        options.access = HttpOptions::Access::Remote;
    }
};

struct InsecureLocalDevelopment {
    void operator()(HttpOptions &options) const {
        options.access = HttpOptions::Access::InsecureLocalDevelopment;
    }
};

struct AllowedHosts {
    std::vector<std::string> values;
    AllowedHosts(std::initializer_list<std::string> hosts) : values(hosts) {}
    void operator()(HttpOptions &options) const & {
        options.allowed_hosts = values;
    }
    void operator()(HttpOptions &options) && {
        options.allowed_hosts = std::move(values);
    }
};

struct AllowedOrigins {
    std::vector<std::string> values;
    AllowedOrigins(std::initializer_list<std::string> origins) : values(origins) {}
    void operator()(HttpOptions &options) const & {
        options.allowed_origins = values;
    }
    void operator()(HttpOptions &options) && {
        options.allowed_origins = std::move(values);
    }
};

struct Authenticate {
    decltype(HttpOptions::authenticate) provider;
    void operator()(HttpOptions &options) const & {
        options.authenticate = provider;
    }
    void operator()(HttpOptions &options) && {
        options.authenticate = std::move(provider);
    }
};

struct Authorize {
    decltype(HttpOptions::authorize) policy;
    void operator()(HttpOptions &options) const & {
        options.authorize = policy;
    }
    void operator()(HttpOptions &options) && {
        options.authorize = std::move(policy);
    }
};

struct ProtectedResource {
    OAuthResourceMetadata value;
    void operator()(HttpOptions &options) const & {
        options.oauth_resource = value;
    }
    void operator()(HttpOptions &options) && {
        options.oauth_resource = std::move(value);
    }
};

struct VerifyAccessToken {
    decltype(HttpOptions::oauth_verify_token) value;
    void operator()(HttpOptions &options) const & {
        options.oauth_verify_token = value;
    }
    void operator()(HttpOptions &options) && {
        options.oauth_verify_token = std::move(value);
    }
};

struct RequiredOAuthScopes {
    decltype(HttpOptions::oauth_required_scopes) value;
    void operator()(HttpOptions &options) const & {
        options.oauth_required_scopes = value;
    }
    void operator()(HttpOptions &options) && {
        options.oauth_required_scopes = std::move(value);
    }
};

struct ValidationCache {
    OAuthValidationCache value;
    void operator()(HttpOptions &options) const & {
        options.oauth_validation_cache = value;
    }
    void operator()(HttpOptions &options) && {
        options.oauth_validation_cache = std::move(value);
    }
};

struct MaxBodyBytes {
    std::size_t value;
    void operator()(HttpOptions &options) const {
        options.max_body_bytes = value;
    }
};

struct MaxSessions {
    std::size_t value;
    void operator()(HttpOptions &options) const {
        options.max_sessions = value;
    }
};

struct SessionTtl {
    std::chrono::seconds value;
    void operator()(HttpOptions &options) const {
        options.session_ttl = value;
    }
};

struct MaxResponseBytes {
    std::size_t value;
    void operator()(HttpOptions &options) const {
        options.max_response_bytes = value;
    }
};

struct MaxJsonDepth {
    std::size_t value;
    void operator()(HttpOptions &options) const {
        options.max_json_depth = value;
    }
};

struct ReservedNonSubscriptionRequests {
    std::size_t value;
    void operator()(HttpOptions &options) const {
        options.reserved_non_subscription_requests = value;
    }
};

struct SubscriptionIdentityActive {
    std::function<bool(const AuthContext &)> value;
    void operator()(HttpOptions &options) && {
        options.subscription_identity_active = std::move(value);
    }
    void operator()(HttpOptions &options) const & {
        options.subscription_identity_active = value;
    }
};

struct MaxInFlightRequests {
    std::size_t value;
    void operator()(HttpOptions &options) const {
        options.max_in_flight_requests = value;
    }
};

struct DirectTls {
    void operator()(HttpOptions &options) const {
        options.tls = HttpOptions::TlsDeployment::direct;
        options.trusted_proxy_peers.clear();
    }
};

struct TrustedProxy {
    std::vector<std::string> peers;
    TrustedProxy(std::initializer_list<std::string> addresses)
        : peers(addresses) {}
    void operator()(HttpOptions &options) const {
        options.tls = HttpOptions::TlsDeployment::trusted_proxy;
        options.trusted_proxy_peers = peers;
    }
};

} // namespace http_args

// JSON-response Streamable HTTP with legacy sessions and modern stateless POST.
// The host supplies the listener and configures binding and TLS. Direct TLS
// requires an OpenSSL-enabled build and a valid httplib::SSLServer. Register
// operations before mounting. Each installed handler retains
// shared ownership of the RPC server and transport state, so destroying this
// handle is safe.
class MCP_HTTP_API HttpTransport {
  public:
    explicit HttpTransport(std::shared_ptr<const Server> server,
                           HttpOptions options = {});
    template <HttpModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    explicit HttpTransport(std::shared_ptr<const Server> server,
                           Modifiers &&...modifiers)
        : HttpTransport(std::move(server),
                        detail::compose_configuration<HttpOptions>(
                            std::forward<Modifiers>(modifiers)...)) {}
    void mount(httplib::Server &http, const std::string &path = "/mcp") const;

  private:
    struct State;
    std::shared_ptr<State> state_;
};

struct HttpClientOptions {
    std::string path = "/mcp";
    std::size_t max_body_bytes = detail::default_message_bytes;
    std::size_t max_json_depth = detail::default_json_depth;
    std::size_t max_async_requests = 4;
    // Cumulative serialized tool descriptors accepted per catalog traversal.
    std::size_t max_tool_catalog_bytes = 16 * 1024 * 1024;
    // Also listen for reverse requests on a separate legacy GET SSE stream.
    // Requires a factory and a negotiated legacy session.
    bool legacy_input_get_stream = false;
    std::size_t max_legacy_stream_reconnects = 2;
};

struct OAuthCredentialKey;
class OAuthCredentialStore;
struct OAuthHttpClientOptions;
class HttpClientTransport;
MCP_HTTP_API HttpClientTransport make_oauth_http_client_transport(
    OAuthCredentialKey, std::shared_ptr<OAuthCredentialStore>,
    OAuthHttpClientOptions);

struct OAuthBearerChallenge {
    // Untrusted discovery hint. Apply the client's URL and network policy
    // before accessing it.
    std::optional<std::string> resource_metadata;
    std::vector<std::string> scopes;
    std::optional<std::string> error;
};

class MCP_HTTP_API HttpAuthorizationError : public CallError {
  public:
    HttpAuthorizationError(int status,
                           std::vector<OAuthBearerChallenge> challenges);

    [[nodiscard]] const std::vector<OAuthBearerChallenge> &
    challenges() const noexcept MCP_LIFETIME_BOUND {
        return challenges_;
    }

  private:
    std::vector<OAuthBearerChallenge> challenges_;
};

// One synchronous MCP session over a caller-owned HTTP client. Supports JSON
// and finite POST event streams. The HTTP client owns timeouts and TLS policy.
class MCP_HTTP_API HttpClientTransport {
  public:
    // The HTTP client must outlive this adapter and any transport obtained from
    // it.
    explicit HttpClientTransport(httplib::Client &client MCP_LIFETIME_BOUND,
                                 HttpClientOptions options = {});
    // Each factory invocation must return a fresh connection to the same
    // endpoint with the same TLS and credential policy.
    using ClientFactory = std::function<std::unique_ptr<httplib::Client>()>;
    explicit HttpClientTransport(ClientFactory factory,
                                 HttpClientOptions options = {});
    [[nodiscard]] ClientTransport transport() const;
    // May be called from a second thread. This interrupts the underlying
    // httplib client, which should be dedicated to this MCP client.
    void cancel_in_flight();
    void close();

  private:
    friend MCP_HTTP_API HttpClientTransport make_oauth_http_client_transport(
        OAuthCredentialKey, std::shared_ptr<OAuthCredentialStore>,
        OAuthHttpClientOptions);
    struct State;
    std::shared_ptr<State> state_;
};

} // namespace mcp
