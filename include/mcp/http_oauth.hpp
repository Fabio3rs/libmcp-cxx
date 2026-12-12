#pragma once

#include <mcp/http.hpp>

#include <array>

namespace mcp {

struct OAuthDiscoveryResponse {
    int status;
    std::string content_type;
    std::string body;
};

struct OAuthDiscoveryOptions {
    // Called for each eligible URL before any I/O. The HTTP adapter must also
    // enforce the application's policy on resolved addresses and the actual
    // peer.
    std::function<bool(std::string_view url)> allow_url;
    // Perform one unauthenticated GET with certificate and hostname
    // verification. Do not follow redirects. Enforce max_bytes while receiving
    // the response.
    std::function<OAuthDiscoveryResponse(std::string_view url,
                                         std::size_t max_bytes)>
        get;
    std::size_t max_document_bytes = 64 * 1024;
};

struct OAuthProtectedResource {
    std::string resource;
    std::vector<std::string> authorization_servers;
    std::vector<std::string> scopes;
};

struct OAuthAuthorizationServer {
    std::string issuer;
    std::string authorization_endpoint;
    std::string token_endpoint;
    std::optional<std::string> registration_endpoint;
    std::vector<std::string> code_challenge_methods_supported;
    bool client_id_metadata_document_supported = false;
    bool authorization_response_iss_parameter_supported = false;
    std::vector<std::string> scopes_supported{};
};

struct OAuthPublicClientMetadata {
    enum class ApplicationType { Native, Web };
    std::string client_name;
    std::vector<std::string> redirect_uris;
    ApplicationType application_type = ApplicationType::Native;
    bool request_refresh = false;
};

struct OAuthRegisteredClient {
    std::string issuer;
    std::string client_id;
    std::vector<std::string> redirect_uris;
};

struct OAuthClientRegistrationOptions {
    std::optional<OAuthRegisteredClient> preregistered;
    std::optional<std::string> metadata_document_url;
    std::function<bool(std::string_view url)> allow_url;
    // Providing this adapter opts into legacy dynamic registration. Send one
    // application/json POST with TLS and peer policy enforced, without
    // redirects or retries. Bound the response while receiving it.
    std::function<OAuthDiscoveryResponse(
        std::string_view url, std::string_view body, std::size_t max_bytes)>
        post_json;
    std::size_t max_document_bytes = 64 * 1024;
};

[[nodiscard]] MCP_HTTP_API Json make_oauth_client_metadata_document(
    std::string_view document_url, const OAuthPublicClientMetadata &metadata);

[[nodiscard]] MCP_HTTP_API std::optional<OAuthRegisteredClient>
resolve_oauth_public_client(
    const OAuthProtectedResource &resource,
    const OAuthAuthorizationServer &authorization_server,
    const OAuthPublicClientMetadata &metadata,
    const OAuthClientRegistrationOptions &options);

struct OAuthCodeOptions {
    std::string client_id;
    std::string redirect_uri;
    std::function<bool(std::string_view url)> allow_url;
    // Supply a cryptographic SHA-256 implementation when OpenSSL is absent.
    std::function<std::array<unsigned char, 32>(std::string_view)> sha256;
    bool request_offline_access = false;
};

struct OAuthCodeResponse {
    std::string code;
    std::string state;
    std::optional<std::string> issuer;
};

// Parse the raw query component after checking the callback destination.
// Throws std::invalid_argument for errors or malformed authorization responses.
[[nodiscard]] MCP_HTTP_API OAuthCodeResponse
parse_oauth_code_response(std::string_view query);

struct OAuthTokenClientSecret {
    enum class Method { Basic, Post };
    std::string issuer;
    std::string client_id;
    std::string token_endpoint;
    std::string secret;
    Method method = Method::Basic;
    // UNIX time in seconds, when supplied by the registration endpoint.
    std::optional<std::chrono::seconds> expires_at{};
};

struct OAuthConfidentialRegistration {
    OAuthRegisteredClient client;
    OAuthTokenClientSecret token_auth;
};

// Explicit legacy Dynamic Client Registration for a confidential client.
[[nodiscard]] MCP_HTTP_API OAuthConfidentialRegistration
register_oauth_confidential_client(
    const OAuthProtectedResource &resource,
    const OAuthAuthorizationServer &authorization_server,
    const OAuthPublicClientMetadata &metadata, OAuthTokenClientSecret::Method method,
    const OAuthClientRegistrationOptions &options);

struct OAuthTokenExchangeOptions {
    std::function<bool(std::string_view url)> allow_url;
    // Send an application/x-www-form-urlencoded POST. Verify TLS, enforce
    // the network policy against the actual peer, and do not follow redirects.
    // Limit the response while receiving it. The body contains credentials.
    std::function<OAuthDiscoveryResponse(
        std::string_view url, std::string_view body, std::size_t max_bytes)>
        post;
    std::size_t max_document_bytes = 64 * 1024;
    // Select the registered method explicitly. Keep the secret in the host's
    // credential store and supply it only for the corresponding exchange.
    std::optional<OAuthTokenClientSecret> client_secret;
    // Like post, with a sensitive Authorization header for HTTP Basic.
    std::function<OAuthDiscoveryResponse(
        std::string_view url, std::string_view body,
        std::string_view authorization, std::size_t max_bytes)>
        post_with_authorization;
};

struct OAuthTokens {
    std::string access_token;
    std::optional<std::string> refresh_token;
    std::optional<std::chrono::seconds> expires_in;
    std::vector<std::string> scopes;
};

class MCP_HTTP_API OAuthTokenError : public std::runtime_error {
  public:
    OAuthTokenError(int status, bool invalid_grant);
    [[nodiscard]] int status() const noexcept { return status_; }
    [[nodiscard]] bool invalid_grant() const noexcept { return invalid_grant_; }

  private:
    int status_;
    bool invalid_grant_;
};

struct OAuthCredentialKey {
    std::string issuer;
    std::string resource;
    std::string client_id;

    bool operator==(const OAuthCredentialKey &) const = default;
};

struct OAuthCredentials {
    OAuthCredentialKey key;
    std::string token_endpoint;
    OAuthTokens tokens;
    std::chrono::system_clock::time_point obtained_at;
    std::vector<std::string> requested_scopes{};
};

// Prepare an explicit reauthorization for a challenge from this resource.
// The caller controls user approval and any retry of the original operation.
[[nodiscard]] MCP_HTTP_API OAuthProtectedResource oauth_step_up_resource(
    const OAuthProtectedResource &resource, const OAuthCredentials &current,
    const OAuthBearerChallenge &challenge);

// Supply an account-scoped store backed by the application's credential
// storage. The application coordinates refresh and stores rotated tokens.
class OAuthCredentialStore {
  public:
    virtual ~OAuthCredentialStore() = default;
    [[nodiscard]] virtual std::optional<OAuthCredentials>
    load(const OAuthCredentialKey &key) = 0;
    virtual void save(const OAuthCredentials &credentials) = 0;
    virtual void erase(const OAuthCredentialKey &key) = 0;
};

struct OAuthHttpClientOptions {
    // The credential's resource URL supplies the origin and default path.
    HttpClientOptions transport;
    // Optional CA file for a private PKI.
    std::string ca_certificate;
    // Explicit HTTPS endpoint for an origin-wide resource on the same origin.
    std::optional<std::string> endpoint{};
};

template <class Modifier>
concept OAuthHttpClientModifier =
    ConfigurationModifier<Modifier, OAuthHttpClientOptions>;

namespace oauth_http_args {

struct Transport {
    HttpClientOptions value;
    void operator()(OAuthHttpClientOptions &options) const {
        options.transport = value;
    }
};

struct CaCertificate {
    std::string path;
    void operator()(OAuthHttpClientOptions &options) const & {
        options.ca_certificate = path;
    }
    void operator()(OAuthHttpClientOptions &options) && {
        options.ca_certificate = std::move(path);
    }
};

struct Endpoint {
    std::string url;
    void operator()(OAuthHttpClientOptions &options) const & {
        options.endpoint = url;
    }
    void operator()(OAuthHttpClientOptions &options) && {
        options.endpoint = std::move(url);
    }
};

} // namespace oauth_http_args

// Use a trusted resource URL and a store scoped to the account. The store may
// be read by parallel calls. Each request loads the current credentials.
[[nodiscard]] MCP_HTTP_API HttpClientTransport make_oauth_http_client_transport(
    OAuthCredentialKey key, std::shared_ptr<OAuthCredentialStore> store,
    OAuthHttpClientOptions options = {});

template <OAuthHttpClientModifier... Modifiers>
    requires(sizeof...(Modifiers) > 0)
[[nodiscard]] HttpClientTransport make_oauth_http_client_transport(
    OAuthCredentialKey key, std::shared_ptr<OAuthCredentialStore> store,
    Modifiers &&...modifiers) {
    return make_oauth_http_client_transport(
        std::move(key), std::move(store),
        detail::compose_configuration<OAuthHttpClientOptions>(
            std::forward<Modifiers>(modifiers)...));
}

[[nodiscard]] MCP_HTTP_API OAuthCredentials refresh_oauth_credentials(
    const OAuthCredentials &current, const OAuthProtectedResource &resource,
    const OAuthAuthorizationServer &authorization_server,
    const OAuthTokenExchangeOptions &options);

class MCP_HTTP_API OAuthCodeFlow {
  public:
    OAuthCodeFlow(const OAuthProtectedResource &resource,
                  const OAuthAuthorizationServer &authorization_server,
                  const OAuthCodeOptions &options);
    OAuthCodeFlow(const OAuthProtectedResource &resource,
                  const OAuthAuthorizationServer &authorization_server,
                  const OAuthRegisteredClient &client,
                  const OAuthCodeOptions &options);
    ~OAuthCodeFlow();
    OAuthCodeFlow(OAuthCodeFlow &&) noexcept;
    OAuthCodeFlow &operator=(OAuthCodeFlow &&) noexcept;
    OAuthCodeFlow(const OAuthCodeFlow &) = delete;
    OAuthCodeFlow &operator=(const OAuthCodeFlow &) = delete;

    [[nodiscard]] std::string authorization_url() const;
    // The host receives the callback at the registered redirect URI.
    // A matching response consumes the attempt
    // before the token request is sent.
    [[nodiscard]] OAuthTokens
    exchange(const OAuthCodeResponse &response,
             const OAuthTokenExchangeOptions &options);
    [[nodiscard]] OAuthCredentials
    exchange_credentials(const OAuthCodeResponse &response,
                         const OAuthTokenExchangeOptions &options);

  private:
    struct State;
    std::unique_ptr<State> state_;
};

[[nodiscard]] MCP_HTTP_API OAuthProtectedResource discover_oauth_resource(
    std::string_view resource, const OAuthDiscoveryOptions &options,
    const OAuthBearerChallenge &challenge = {});

[[nodiscard]] MCP_HTTP_API OAuthAuthorizationServer
discover_oauth_authorization_server(const OAuthProtectedResource &resource,
                                    std::string_view issuer,
                                    const OAuthDiscoveryOptions &options);

} // namespace mcp
