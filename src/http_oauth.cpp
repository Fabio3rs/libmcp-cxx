#include <mcp/http_oauth.hpp>

#include "http_wire.hpp"
#include "random_id.hpp"

#ifdef MCP_HTTP_MTLS
#include <openssl/evp.h>
#endif

#include <array>
#include <charconv>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <utility>

namespace mcp {
namespace {

struct HttpsUrl {
    std::string_view origin;
    std::string_view path;
};

HttpsUrl https_url(std::string_view value, bool allow_query,
                   bool allow_loopback_http = false) {
    const bool loopback_http =
        allow_loopback_http && value.starts_with("http://");
    const std::string_view scheme = loopback_http ? "http://" : "https://";
    constexpr std::string_view url_chars =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
        "-._~:/?[]@!$&'()*+,;=%";
    if (!value.starts_with(scheme) ||
        value.find_first_not_of(url_chars) != std::string_view::npos ||
        (!allow_query && value.contains('?'))) {
        throw std::invalid_argument("Invalid OAuth HTTPS URL");
    }
    const auto end = value.find_first_of("/?", scheme.size());
    const auto origin = value.substr(0, end);
    const auto path = end == std::string_view::npos
                          ? std::string_view{}
                          : value.substr(end, value.find('?', end) - end);
    const auto authority = origin.substr(scheme.size());
    if (!detail::http_wire::valid_host(authority) ||
        (loopback_http && authority != "127.0.0.1" &&
         !authority.starts_with("127.0.0.1:") && authority != "[::1]" &&
         !authority.starts_with("[::1]:")) ||
        path.contains("//") || path.contains("/./") || path.contains("/../") ||
        path.ends_with("/.") || path.ends_with("/..")) {
        throw std::invalid_argument(
            "Invalid OAuth HTTPS URL authority or path");
    }
    constexpr std::string_view digits = "0123456789abcdefABCDEF";
    for (std::size_t offset = value.find('%'); offset != std::string_view::npos;
         offset = value.find('%', offset + 3)) {
        const auto escape = value.substr(offset + 1, 2);
        if (escape.size() != 2 ||
            escape.find_first_not_of(digits) != std::string_view::npos) {
            throw std::invalid_argument("Invalid OAuth URL escape");
        }
        if (offset < origin.size() + path.size()) {
            const auto code = detail::http_wire::lower(std::string(escape));
            if (code == "2e" || code == "2f" || code == "5c" || code == "25") {
                throw std::invalid_argument("Ambiguous OAuth URL path escape");
            }
        }
    }
    return {origin, path};
}

void permit_url(std::string_view url,
                const std::function<bool(std::string_view)> &allow) {
    (void)https_url(url, true);
    if (!allow(url)) {
        throw std::runtime_error("OAuth URL blocked by network policy");
    }
}

Json read_oauth_json(const OAuthDiscoveryResponse &response,
                     std::size_t max_bytes) {
    if (response.body.size() > max_bytes) {
        throw std::runtime_error("OAuth document exceeds byte limit");
    }
    const auto content_type = std::string_view(response.content_type);
    if (detail::http_wire::lower(std::string(detail::http_wire::trim(
            content_type.substr(0, content_type.find(';'))))) !=
        "application/json") {
        throw std::runtime_error("OAuth discovery requires a JSON document");
    }
    auto document = parse_message(response.body, detail::default_json_depth);
    if (!document.is_object()) {
        throw std::runtime_error("OAuth discovery requires a JSON object");
    }
    if (document.contains("signed_metadata")) {
        throw std::runtime_error(
            "Signed OAuth metadata requires signature validation");
    }
    return document;
}

std::optional<Json> fetch_document(std::string_view url,
                                   const OAuthDiscoveryOptions &options) {
    permit_url(url, options.allow_url);
    const auto response = options.get(url, options.max_document_bytes);
    if (response.body.size() > options.max_document_bytes) {
        throw std::runtime_error("OAuth discovery document exceeds byte limit");
    }
    if (response.status == 404 || response.status == 410) {
        return std::nullopt;
    }
    if (response.status != 200) {
        throw std::runtime_error(
            "OAuth discovery returned an unexpected HTTP status");
    }
    return read_oauth_json(response, options.max_document_bytes);
}

void validate_options(const OAuthDiscoveryOptions &options) {
    if (!options.allow_url || !options.get || options.max_document_bytes == 0) {
        throw std::invalid_argument("OAuth discovery requires a URL policy, "
                                    "GET adapter and byte limit");
    }
}

std::string required_string(const Json &document, std::string_view name) {
    const auto field = document.find(name);
    if (field == document.end() || !field->is_string() ||
        field->get_ref<const std::string &>().empty()) {
        throw std::runtime_error(
            "OAuth discovery is missing a required string");
    }
    return field->get<std::string>();
}

std::vector<std::string> string_list(const Json &document,
                                     std::string_view name) {
    const auto field = document.find(name);
    if (field == document.end()) {
        return {};
    }
    if (!field->is_array() ||
        !std::ranges::all_of(*field, [](const Json &member) {
            return member.is_string() &&
                   !member.get_ref<const std::string &>().empty();
        })) {
        throw std::runtime_error(
            "OAuth discovery contains an invalid string list");
    }
    return field->get<std::vector<std::string>>();
}

bool metadata_flag(const Json &document, std::string_view name) {
    const auto field = document.find(name);
    if (field == document.end()) {
        return false;
    }
    if (!field->is_boolean()) {
        throw std::runtime_error("Invalid OAuth authorization server flag");
    }
    return field->get<bool>();
}

std::string encode_form(const httplib::Params &fields) {
    std::string result;
    for (const auto &[name, value] : fields) {
        if (!result.empty()) {
            result += '&';
        }
        result += httplib::encode_uri_component(name);
        result += '=';
        result += httplib::encode_uri_component(value);
    }
    return result;
}

std::string decode_form_component(std::string_view encoded) {
    std::string result;
    result.reserve(encoded.size());
    while (!encoded.empty()) {
        unsigned char value = static_cast<unsigned char>(encoded.front());
        encoded.remove_prefix(1);
        if (value == '%') {
            unsigned decoded{};
            const auto digits = encoded.substr(0, 2);
            const auto [end, error] = std::from_chars(
                digits.data(), digits.data() + digits.size(), decoded, 16);
            if (digits.size() != 2 || error != std::errc{} ||
                end != digits.data() + digits.size()) {
                throw std::invalid_argument("Invalid OAuth query escape");
            }
            value = static_cast<unsigned char>(decoded);
            encoded.remove_prefix(2);
        } else if (value == '+') {
            value = ' ';
        }
        if (value < 0x20 || value == 0x7f) {
            throw std::invalid_argument("Invalid control character in OAuth query");
        }
        result.push_back(static_cast<char>(value));
    }
    return result;
}

std::array<unsigned char, 32> pkce_digest(std::string_view verifier,
                                          const OAuthCodeOptions &options) {
    if (options.sha256) {
        return options.sha256(verifier);
    }
#ifdef MCP_HTTP_MTLS
    std::array<unsigned char, 32> output{};
    unsigned int length = 0;
    if (EVP_Digest(verifier.data(), verifier.size(), output.data(), &length,
                   EVP_sha256(), nullptr) != 1 ||
        length != output.size()) {
        throw std::runtime_error("Could not compute the OAuth PKCE challenge");
    }
    return output;
#else
    throw std::invalid_argument("OAuth PKCE requires a SHA-256 provider");
#endif
}

std::string code_challenge(std::string_view verifier,
                           const OAuthCodeOptions &options) {
    const auto digest = pkce_digest(verifier, options);
    auto encoded = httplib::detail::base64_encode(
        std::string(digest.begin(), digest.end()));
    std::ranges::replace(encoded, '+', '-');
    std::ranges::replace(encoded, '/', '_');
    encoded.resize(encoded.find('='));
    return encoded;
}

std::vector<std::string> token_scopes(const Json &document,
                                      std::vector<std::string> requested) {
    if (!document.contains("scope")) {
        return requested;
    }
    const auto scope = required_string(document, "scope");
    requested.clear();
    for (auto remaining = std::string_view(scope);;) {
        const auto space = remaining.find(' ');
        const auto value = remaining.substr(0, space);
        if (!detail::http_wire::valid_oauth_scope(value)) {
            throw std::runtime_error("Invalid OAuth token scope");
        }
        requested.emplace_back(value);
        if (space == std::string_view::npos) {
            return requested;
        }
        remaining.remove_prefix(space + 1);
    }
}

std::string prepare_token_exchange(std::string_view endpoint,
                                   std::string_view issuer,
                                   std::string_view client_id,
                                   httplib::Params &fields,
                                   const OAuthTokenExchangeOptions &options) {
    const auto &credential = options.client_secret;
    const bool basic =
        credential && credential->method == OAuthTokenClientSecret::Method::Basic;
    if (!options.allow_url || options.max_document_bytes == 0 ||
        (basic ? !options.post_with_authorization : !options.post)) {
        throw std::invalid_argument("OAuth exchange requires a URL policy, "
                                    "POST adapter and byte limit");
    }
    permit_url(endpoint, options.allow_url);
    if (!credential) {
        return {};
    }
    if (credential->issuer != issuer || credential->client_id != client_id ||
        credential->token_endpoint != endpoint || credential->secret.empty()) {
        throw std::invalid_argument("OAuth client secret does not match this token exchange");
    }
    if (credential->expires_at &&
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()) >=
            *credential->expires_at) {
        throw std::invalid_argument("OAuth client secret has expired");
    }
    if (basic) {
        const auto encode_component = [](const std::string &value) {
            auto encoded = httplib::encode_uri_component(value);
            for (auto pos = encoded.find("%20"); pos != encoded.npos;
                 pos = encoded.find("%20", pos + 1)) {
                encoded.replace(pos, 3, "+");
            }
            return encoded;
        };
        fields.erase("client_id");
        return "Basic " + httplib::detail::base64_encode(
                              encode_component(credential->client_id) + ':' +
                              encode_component(credential->secret));
    }
    if (credential->method != OAuthTokenClientSecret::Method::Post) {
        throw std::invalid_argument("Unsupported OAuth client secret method");
    }
    fields.emplace("client_secret", credential->secret);
    return {};
}

OAuthTokens request_tokens(std::string_view endpoint, std::string_view body,
                           std::string_view authorization,
                           std::vector<std::string> fallback_scopes,
                           const OAuthTokenExchangeOptions &options) {
    OAuthDiscoveryResponse token_response{};
    try {
        token_response = authorization.empty()
            ? options.post(endpoint, body, options.max_document_bytes)
            : options.post_with_authorization(endpoint, body, authorization,
                                              options.max_document_bytes);
    } catch (...) {
        throw std::runtime_error("OAuth token POST failed");
    }
    if (token_response.status != 200) {
        bool invalid_grant = false;
        if (token_response.status == 400) {
            try {
                const auto document =
                    read_oauth_json(token_response, options.max_document_bytes);
                const auto error = document.find("error");
                invalid_grant =
                    error != document.end() && *error == "invalid_grant";
            } catch (const std::exception &) {
                // Expose the HTTP status even if the error document is invalid.
            }
        }
        throw OAuthTokenError(token_response.status, invalid_grant);
    }
    const auto document =
        read_oauth_json(token_response, options.max_document_bytes);
    auto access_token = required_string(document, "access_token");
    if (detail::http_wire::lower(required_string(document, "token_type")) !=
        "bearer") {
        throw std::runtime_error(
            "OAuth token endpoint did not issue a Bearer token");
    }
    if (!detail::http_wire::valid_bearer_token(access_token)) {
        throw std::runtime_error(
            "OAuth access token is not a valid Bearer credential");
    }
    OAuthTokens tokens{
        .access_token = std::move(access_token),
        .refresh_token = std::nullopt,
        .expires_in = std::nullopt,
        .scopes = token_scopes(document, std::move(fallback_scopes)),
    };
    if (document.contains("refresh_token")) {
        tokens.refresh_token = required_string(document, "refresh_token");
    }
    if (const auto expiry = document.find("expires_in");
        expiry != document.end()) {
        if (!expiry->is_number_integer() ||
            (!expiry->is_number_unsigned() &&
             expiry->get<std::int64_t>() < 0) ||
            expiry->get<std::uint64_t>() >
                static_cast<std::uint64_t>(
                    std::chrono::seconds::max().count())) {
            throw std::runtime_error("Invalid OAuth token lifetime");
        }
        tokens.expires_in =
            std::chrono::seconds(expiry->get<std::chrono::seconds::rep>());
    }
    return tokens;
}

void validate_redirects(const std::vector<std::string> &redirects) {
    if (redirects.empty()) {
        throw std::invalid_argument(
            "OAuth client requires at least one redirect URI");
    }
    for (const auto &uri : redirects) {
        (void)https_url(uri, true, true);
    }
}

Json public_client_metadata(const OAuthPublicClientMetadata &metadata) {
    if (metadata.client_name.empty()) {
        throw std::invalid_argument("OAuth client metadata requires a name");
    }
    validate_redirects(metadata.redirect_uris);
    auto grants = Json::array({"authorization_code"});
    if (metadata.request_refresh) {
        grants.emplace_back("refresh_token");
    }
    return {{"client_name", metadata.client_name},
            {"redirect_uris", metadata.redirect_uris},
            {"application_type",
             metadata.application_type ==
                     OAuthPublicClientMetadata::ApplicationType::Native
                 ? "native"
                 : "web"},
            {"grant_types", std::move(grants)},
            {"response_types", {"code"}},
            {"token_endpoint_auth_method", "none"}};
}

OAuthCodeOptions registered_code_options(const OAuthAuthorizationServer &server,
                                         const OAuthRegisteredClient &client,
                                         const OAuthCodeOptions &options) {
    if (client.issuer != server.issuer || client.client_id.empty() ||
        (!options.client_id.empty() && options.client_id != client.client_id) ||
        std::ranges::find(client.redirect_uris, options.redirect_uri) ==
            client.redirect_uris.end()) {
        throw std::invalid_argument("OAuth client registration does not match "
                                    "the issuer or redirect URI");
    }
    auto bound = options;
    bound.client_id = client.client_id;
    return bound;
}

} // namespace

Json make_oauth_client_metadata_document(
    std::string_view document_url, const OAuthPublicClientMetadata &metadata) {
    const auto url = https_url(document_url, false);
    if (url.path.empty() || url.path == "/") {
        throw std::invalid_argument(
            "OAuth client metadata document requires a URL path");
    }
    auto document = public_client_metadata(metadata);
    document.emplace("client_id", document_url);
    return document;
}

namespace {

Json post_registration(std::string_view endpoint, const Json &document,
                       const OAuthClientRegistrationOptions &options) {
    if (!options.allow_url || !options.post_json || options.max_document_bytes == 0) {
        throw std::invalid_argument(
            "OAuth registration requires a URL policy, POST adapter and byte limit");
    }
    permit_url(endpoint, options.allow_url);
    const auto body = document.dump();
    OAuthDiscoveryResponse response{};
    try {
        response = options.post_json(endpoint, body, options.max_document_bytes);
    } catch (...) {
        throw std::runtime_error("OAuth client registration POST failed");
    }
    if (response.status != 201) {
        throw std::runtime_error(
            "OAuth client registration rejected with HTTP status " +
            std::to_string(response.status));
    }
    return read_oauth_json(response, options.max_document_bytes);
}

OAuthRegisteredClient read_registration(const Json &document,
                                        const OAuthAuthorizationServer &server,
                                        const OAuthPublicClientMetadata &metadata) {
    auto redirects = string_list(document, "redirect_uris");
    if (!std::ranges::is_permutation(redirects, metadata.redirect_uris)) {
        throw std::runtime_error("OAuth registration changed the redirect URIs");
    }
    return {server.issuer, required_string(document, "client_id"),
            std::move(redirects)};
}

} // namespace

std::optional<OAuthRegisteredClient>
resolve_oauth_public_client(const OAuthProtectedResource &resource,
                            const OAuthAuthorizationServer &server,
                            const OAuthPublicClientMetadata &metadata,
                            const OAuthClientRegistrationOptions &options) {
    (void)https_url(server.issuer, false);
    if (std::ranges::find(resource.authorization_servers, server.issuer) ==
        resource.authorization_servers.end()) {
        throw std::invalid_argument(
            "OAuth registration issuer is not advertised by the resource");
    }
    if (options.preregistered &&
        options.preregistered->issuer == server.issuer) {
        if (options.preregistered->client_id.empty()) {
            throw std::invalid_argument(
                "OAuth pre-registration requires a client ID");
        }
        validate_redirects(options.preregistered->redirect_uris);
        return options.preregistered;
    }
    if (options.metadata_document_url &&
        server.client_id_metadata_document_supported) {
        (void)make_oauth_client_metadata_document(
            *options.metadata_document_url, metadata);
        return OAuthRegisteredClient{server.issuer,
                                     *options.metadata_document_url,
                                     metadata.redirect_uris};
    }
    if (!options.post_json || !server.registration_endpoint) {
        return std::nullopt;
    }
    const auto document = post_registration(*server.registration_endpoint,
                                            public_client_metadata(metadata),
                                            options);
    const auto method = document.find("token_endpoint_auth_method");
    if ((method != document.end() && *method != "none") ||
        (method == document.end() && document.contains("client_secret"))) {
        throw std::runtime_error(
            "OAuth registration did not confirm a public client");
    }
    return read_registration(document, server, metadata);
}

OAuthConfidentialRegistration register_oauth_confidential_client(
    const OAuthProtectedResource &resource, const OAuthAuthorizationServer &server,
    const OAuthPublicClientMetadata &metadata, OAuthTokenClientSecret::Method method,
    const OAuthClientRegistrationOptions &options) {
    using Method = OAuthTokenClientSecret::Method;
    (void)https_url(server.issuer, false);
    if (!server.registration_endpoint || !options.allow_url ||
        std::ranges::find(resource.authorization_servers, server.issuer) ==
            resource.authorization_servers.end() ||
        (method != Method::Basic && method != Method::Post)) {
        throw std::invalid_argument(
            "OAuth confidential registration requires an advertised issuer and registration endpoint");
    }
    permit_url(server.token_endpoint, options.allow_url);
    const std::string method_name =
        method == Method::Basic ? "client_secret_basic" : "client_secret_post";
    auto request = public_client_metadata(metadata);
    request["token_endpoint_auth_method"] = method_name;
    const auto response = post_registration(*server.registration_endpoint,
                                            request, options);
    if (response.value("token_endpoint_auth_method", Json("client_secret_basic")) !=
        method_name) {
        throw std::runtime_error("OAuth registration changed the client authentication method");
    }
    auto client = read_registration(response, server, metadata);
    OAuthTokenClientSecret secret{server.issuer, client.client_id,
                                  server.token_endpoint,
                                  required_string(response, "client_secret"), method};
    if (const auto expiry = response.find("client_secret_expires_at");
        expiry != response.end()) {
        if (!expiry->is_number_integer() ||
            expiry->get<std::uint64_t>() >
                static_cast<std::uint64_t>(std::chrono::seconds::max().count())) {
            throw std::runtime_error("Invalid OAuth client secret expiration");
        }
        const auto seconds = expiry->get<std::chrono::seconds::rep>();
        if (seconds != 0) {
            secret.expires_at = std::chrono::seconds(seconds);
        }
    }
    return {std::move(client), std::move(secret)};
}

std::pair<std::string, std::string>
detail::http_wire::oauth_resource_target(std::string_view resource) {
    const auto url = https_url(resource, true);
    auto path = std::string(resource.substr(url.origin.size()));
    if (path.empty() || path.starts_with('?')) {
        path.insert(0, "/");
    }
    return {std::string(url.origin), std::move(path)};
}

OAuthTokenError::OAuthTokenError(int status, bool invalid_grant)
    : std::runtime_error(invalid_grant
                             ? "OAuth grant is invalid"
                             : "OAuth token endpoint rejected the exchange"),
      status_(status), invalid_grant_(invalid_grant) {}

OAuthCodeResponse parse_oauth_code_response(std::string_view query) {
    if (query.empty() || query.size() > 64 * 1024 ||
        query.find_first_of("?#; ") != query.npos) {
        throw std::invalid_argument("Invalid OAuth callback query");
    }
    std::map<std::string, std::string, std::less<>> fields;
    for (;;) {
        const auto delimiter = query.find('&');
        const auto field = query.substr(0, delimiter);
        const auto equals = field.find('=');
        if (equals == field.npos || equals == 0 ||
            !fields.emplace(decode_form_component(field.substr(0, equals)),
                            decode_form_component(field.substr(equals + 1))).second) {
            throw std::invalid_argument("Invalid or duplicate OAuth callback field");
        }
        if (delimiter == query.npos) {
            break;
        }
        query.remove_prefix(delimiter + 1);
    }
    const auto code = fields.find("code");
    const auto state = fields.find("state");
    const auto issuer = fields.find("iss");
    if (fields.contains("error") || code == fields.end() || code->second.empty() ||
        state == fields.end() || state->second.empty() ||
        (issuer != fields.end() && issuer->second.empty())) {
        throw std::invalid_argument("OAuth callback does not contain a valid authorization code response");
    }
    return {std::move(code->second), std::move(state->second),
            issuer == fields.end() ? std::nullopt
                                   : std::optional(std::move(issuer->second))};
}

OAuthProtectedResource
discover_oauth_resource(std::string_view resource,
                        const OAuthDiscoveryOptions &options,
                        const OAuthBearerChallenge &challenge) {
    validate_options(options);
    const auto url = https_url(resource, true);
    const auto root =
        std::string(url.origin) + "/.well-known/oauth-protected-resource";
    std::optional<Json> metadata;
    if (challenge.resource_metadata) {
        metadata = fetch_document(*challenge.resource_metadata, options);
    } else {
        if (!url.path.empty() && url.path != "/") {
            metadata = fetch_document(root + std::string(url.path), options);
        }
        if (!metadata) {
            metadata = fetch_document(root, options);
        }
    }
    if (!metadata || required_string(*metadata, "resource") != resource) {
        throw std::runtime_error(
            "OAuth metadata does not identify the requested resource");
    }
    auto servers = string_list(*metadata, "authorization_servers");
    if (servers.empty()) {
        throw std::runtime_error(
            "OAuth resource advertises no authorization server");
    }
    for (const auto &server : servers) {
        (void)https_url(server, false);
    }
    auto scopes = string_list(*metadata, "scopes_supported");
    if (!challenge.scopes.empty()) {
        scopes = challenge.scopes;
    }
    if (!std::ranges::all_of(scopes, detail::http_wire::valid_oauth_scope)) {
        throw std::runtime_error(
            "OAuth resource metadata contains an invalid scope");
    }
    return {std::string(resource), std::move(servers), std::move(scopes)};
}

OAuthAuthorizationServer
discover_oauth_authorization_server(const OAuthProtectedResource &resource,
                                    std::string_view issuer,
                                    const OAuthDiscoveryOptions &options) {
    validate_options(options);
    if (std::ranges::find(resource.authorization_servers, issuer) ==
        resource.authorization_servers.end()) {
        throw std::invalid_argument(
            "OAuth issuer is not advertised by the resource");
    }
    auto url = https_url(issuer, false);
    if (url.path.ends_with('/')) {
        url.path.remove_suffix(1);
    }
    const auto origin = std::string(url.origin);
    const auto path = std::string(url.path);
    const std::array candidates{
        origin + "/.well-known/oauth-authorization-server" + path,
        origin + "/.well-known/openid-configuration" + path,
        origin + path + "/.well-known/openid-configuration",
    };
    std::optional<Json> metadata;
    const auto count = path.empty() ? candidates.size() - 1 : candidates.size();
    for (std::size_t index = 0; index < count; ++index) {
        metadata = fetch_document(candidates[index], options);
        if (metadata) {
            break;
        }
    }
    if (!metadata || required_string(*metadata, "issuer") != issuer) {
        throw std::runtime_error(
            "OAuth authorization server issuer does not match discovery");
    }
    OAuthAuthorizationServer result{
        .issuer = std::string(issuer),
        .authorization_endpoint =
            required_string(*metadata, "authorization_endpoint"),
        .token_endpoint = required_string(*metadata, "token_endpoint"),
        .registration_endpoint = std::nullopt,
        .code_challenge_methods_supported =
            string_list(*metadata, "code_challenge_methods_supported"),
    };
    permit_url(result.authorization_endpoint, options.allow_url);
    permit_url(result.token_endpoint, options.allow_url);
    if (metadata->contains("registration_endpoint")) {
        result.registration_endpoint =
            required_string(*metadata, "registration_endpoint");
        permit_url(*result.registration_endpoint, options.allow_url);
    }
    result.client_id_metadata_document_supported =
        metadata_flag(*metadata, "client_id_metadata_document_supported");
    result.authorization_response_iss_parameter_supported = metadata_flag(
        *metadata, "authorization_response_iss_parameter_supported");
    result.scopes_supported = string_list(*metadata, "scopes_supported");
    if (!std::ranges::all_of(result.scopes_supported,
                             detail::http_wire::valid_oauth_scope)) {
        throw std::runtime_error("OAuth authorization server advertised an invalid scope");
    }
    return result;
}

struct OAuthCodeFlow::State {
    std::string url;
    std::string state;
    std::string verifier;
    std::string issuer;
    std::string endpoint;
    std::string resource;
    std::string redirect;
    std::string client_id;
    std::vector<std::string> scopes;
    std::string token_request_scope;
    bool require_issuer;
};

OAuthCodeFlow::OAuthCodeFlow(const OAuthProtectedResource &resource,
                             const OAuthAuthorizationServer &server,
                             const OAuthCodeOptions &options) {
    if (!options.allow_url || options.client_id.empty() ||
        std::ranges::find(resource.authorization_servers, server.issuer) ==
            resource.authorization_servers.end() ||
        std::ranges::find(server.code_challenge_methods_supported, "S256") ==
            server.code_challenge_methods_supported.end()) {
        throw std::invalid_argument(
            "OAuth authorization requires an advertised issuer, S256, client "
            "ID and URL policy");
    }
    (void)https_url(resource.resource, true);
    (void)https_url(server.issuer, false);
    (void)https_url(options.redirect_uri, true, true);
    permit_url(server.authorization_endpoint, options.allow_url);
    permit_url(server.token_endpoint, options.allow_url);

    auto state = detail::random_id();
    auto verifier = detail::random_id();
    httplib::Params fields{
        {"response_type", "code"},
        {"client_id", options.client_id},
        {"redirect_uri", options.redirect_uri},
        {"resource", resource.resource},
        {"state", state},
        {"code_challenge_method", "S256"},
        {"code_challenge", code_challenge(verifier, options)}};
    auto requested_scopes = resource.scopes;
    std::erase(requested_scopes, "offline_access");
    const bool offline_access = options.request_offline_access &&
        std::ranges::find(server.scopes_supported, "offline_access") !=
            server.scopes_supported.end();
    if (offline_access) {
        requested_scopes.emplace_back("offline_access");
    }
    std::string scopes;
    for (const auto &scope : requested_scopes) {
        if (!detail::http_wire::valid_oauth_scope(scope)) {
            throw std::invalid_argument("Invalid OAuth requested scope");
        }
        if (!scopes.empty()) {
            scopes += ' ';
        }
        scopes += scope;
    }
    auto url = server.authorization_endpoint;
    const auto query = url.find('?');
    if (query != std::string::npos) {
        if (std::string_view(url).substr(query + 1).contains(';')) {
            throw std::invalid_argument(
                "OAuth authorization endpoint has an ambiguous query");
        }
        httplib::Params existing;
        httplib::detail::parse_query_text(url.substr(query + 1), existing);
        if (std::ranges::any_of(existing, [&](const auto &field) {
                return fields.find(field.first) != fields.end() ||
                       field.first == "scope";
            })) {
            throw std::invalid_argument(
                "OAuth authorization endpoint predefines a request parameter");
        }
    }
    if (!scopes.empty()) {
        fields.emplace("scope", scopes);
    }
    url += query == std::string::npos ? '?' : '&';
    url += encode_form(fields);
    state_ = std::make_unique<State>(
        State{std::move(url), std::move(state), std::move(verifier),
              server.issuer, server.token_endpoint, resource.resource,
              options.redirect_uri, options.client_id, std::move(requested_scopes),
              offline_access ? std::move(scopes) : std::string{},
              server.authorization_response_iss_parameter_supported});
}

OAuthCodeFlow::OAuthCodeFlow(const OAuthProtectedResource &resource,
                             const OAuthAuthorizationServer &server,
                             const OAuthRegisteredClient &client,
                             const OAuthCodeOptions &options)
    : OAuthCodeFlow(resource, server,
                    registered_code_options(server, client, options)) {}

OAuthCodeFlow::~OAuthCodeFlow() = default;
OAuthCodeFlow::OAuthCodeFlow(OAuthCodeFlow &&) noexcept = default;
OAuthCodeFlow &OAuthCodeFlow::operator=(OAuthCodeFlow &&) noexcept = default;

std::string OAuthCodeFlow::authorization_url() const {
    if (!state_) {
        throw std::logic_error("OAuth authorization attempt is consumed");
    }
    return state_->url;
}

OAuthTokens OAuthCodeFlow::exchange(const OAuthCodeResponse &response,
                                    const OAuthTokenExchangeOptions &options) {
    return exchange_credentials(response, options).tokens;
}

OAuthCredentials
OAuthCodeFlow::exchange_credentials(const OAuthCodeResponse &response,
                                    const OAuthTokenExchangeOptions &options) {
    if (!state_) {
        throw std::logic_error("OAuth authorization attempt is consumed");
    }
    if (response.code.empty() || response.state != state_->state ||
        (response.issuer ? *response.issuer != state_->issuer
                         : state_->require_issuer)) {
        throw std::invalid_argument(
            "OAuth authorization response does not match the attempt");
    }
    httplib::Params fields{{"grant_type", "authorization_code"},
                          {"code", response.code},
                          {"code_verifier", state_->verifier},
                          {"client_id", state_->client_id},
                          {"redirect_uri", state_->redirect},
                          {"resource", state_->resource}};
    if (!state_->token_request_scope.empty()) {
        fields.emplace("scope", state_->token_request_scope);
    }
    const auto authorization = prepare_token_exchange(
        state_->endpoint, state_->issuer, state_->client_id, fields, options);
    auto attempt = std::move(state_);
    const auto body = encode_form(fields);
    const auto obtained_at = std::chrono::system_clock::now();
    auto tokens =
        request_tokens(attempt->endpoint, body, authorization, attempt->scopes,
                       options);
    return {{std::move(attempt->issuer), std::move(attempt->resource),
             std::move(attempt->client_id)},
            std::move(attempt->endpoint),
            std::move(tokens),
            obtained_at,
            std::move(attempt->scopes)};
}

OAuthProtectedResource oauth_step_up_resource(
    const OAuthProtectedResource &resource, const OAuthCredentials &current,
    const OAuthBearerChallenge &challenge) {
    if (challenge.error != "insufficient_scope" || challenge.scopes.empty() ||
        current.key.resource != resource.resource ||
        std::ranges::find(resource.authorization_servers, current.key.issuer) ==
            resource.authorization_servers.end()) {
        throw std::invalid_argument(
            "OAuth step-up requires a scope challenge for the current resource and issuer");
    }
    auto result = resource;
    result.authorization_servers = {current.key.issuer};
    result.scopes.clear();
    const auto append = [&](const std::vector<std::string> &scopes) {
        for (const auto &scope : scopes) {
            if (!detail::http_wire::valid_oauth_scope(scope)) {
                throw std::invalid_argument("Invalid OAuth step-up scope");
            }
            if (std::ranges::find(result.scopes, scope) == result.scopes.end()) {
                result.scopes.push_back(scope);
            }
        }
    };
    append(current.requested_scopes);
    append(challenge.scopes);
    return result;
}

OAuthCredentials
refresh_oauth_credentials(const OAuthCredentials &current,
                          const OAuthProtectedResource &resource,
                          const OAuthAuthorizationServer &authorization_server,
                          const OAuthTokenExchangeOptions &options) {
    if (!current.tokens.refresh_token ||
        current.tokens.refresh_token->empty() ||
        current.key.client_id.empty() ||
        current.key.resource != resource.resource ||
        current.key.issuer != authorization_server.issuer ||
        current.token_endpoint != authorization_server.token_endpoint ||
        std::ranges::find(resource.authorization_servers, current.key.issuer) ==
            resource.authorization_servers.end()) {
        throw std::invalid_argument(
            "OAuth refresh credentials do not match the resource and issuer");
    }
    (void)https_url(current.key.resource, true);
    (void)https_url(current.key.issuer, false);
    httplib::Params fields{{"grant_type", "refresh_token"},
                          {"refresh_token", *current.tokens.refresh_token},
                          {"client_id", current.key.client_id},
                          {"resource", current.key.resource}};
    const auto authorization = prepare_token_exchange(
        current.token_endpoint, current.key.issuer, current.key.client_id,
        fields, options);
    const auto body = encode_form(fields);
    const auto obtained_at = std::chrono::system_clock::now();
    auto tokens = request_tokens(current.token_endpoint, body, authorization,
                                 current.tokens.scopes, options);
    if (!tokens.refresh_token) {
        tokens.refresh_token = current.tokens.refresh_token;
    }
    return {current.key, current.token_endpoint, std::move(tokens), obtained_at,
            current.requested_scopes};
}

} // namespace mcp
