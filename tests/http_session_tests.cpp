#include <mcp/http.hpp>
#include <mcp/http_oauth.hpp>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <future>
#include <iostream>
#include <memory>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

struct AsyncInput {
    int value;
};

template <> struct mcp::reflect<AsyncInput> {
    inline static const auto fields =
        std::tuple{mcp::field<&AsyncInput::value>("value")};
};

namespace {

void test_oauth_client_registration() {
    const std::string issuer = "https://id.example.test/tenant";
    const std::string callback = "http://127.0.0.1:8140/callback";
    const std::string document_url =
        "https://client.example.test/metadata.json";
    const mcp::OAuthProtectedResource resource{
        .resource = "https://mcp.example.test/mcp",
        .authorization_servers = {issuer},
        .scopes = {}};
    mcp::OAuthAuthorizationServer server{
        .issuer = issuer,
        .authorization_endpoint = issuer + "/authorize",
        .token_endpoint = issuer + "/token",
        .registration_endpoint = issuer + "/register",
        .code_challenge_methods_supported = {"S256"},
        .client_id_metadata_document_supported = true};
    const mcp::OAuthPublicClientMetadata client{.client_name = "Public client",
                                                .redirect_uris = {callback},
                                                .request_refresh = true};
    auto document =
        mcp::make_oauth_client_metadata_document(document_url, client);
    if (document.at("client_id") != document_url ||
        document.at("redirect_uris") != mcp::Json::array({callback}) ||
        document.at("grant_types") !=
            mcp::Json::array({"authorization_code", "refresh_token"}) ||
        document.at("token_endpoint_auth_method") != "none") {
        throw std::runtime_error(
            "Client ID metadata document lost required fields");
    }
    try {
        (void)mcp::make_oauth_client_metadata_document(
            "https://client.example.test", client);
        throw std::runtime_error(
            "Client ID metadata document accepted a pathless URL");
    } catch (const std::invalid_argument &) {
    }
    unsigned registrations = 0;
    auto returned_callback = callback;
    mcp::OAuthClientRegistrationOptions options{
        .preregistered =
            mcp::OAuthRegisteredClient{issuer, "known", {callback}},
        .metadata_document_url = document_url,
        .allow_url =
            [&](std::string_view url) {
                return url == *server.registration_endpoint;
            },
        .post_json =
            [&](std::string_view url, std::string_view body,
                std::size_t limit) {
                ++registrations;
                auto expected = document;
                expected.erase("client_id");
                if (url != *server.registration_endpoint || limit != 4096 ||
                    mcp::Json::parse(body) != expected ||
                    expected.at("application_type") != "native") {
                    throw std::runtime_error(
                        "Dynamic registration sent incorrect metadata");
                }
                return mcp::OAuthDiscoveryResponse{
                    201, "application/json",
                    mcp::Json{{"client_id", "registered"},
                              {"redirect_uris", {returned_callback}},
                              {"token_endpoint_auth_method", "none"}}
                        .dump()};
            },
        .max_document_bytes = 4096,
    };
    const auto known =
        mcp::resolve_oauth_public_client(resource, server, client, options);
    options.preregistered->issuer = "https://old.example.test";
    const auto cimd =
        mcp::resolve_oauth_public_client(resource, server, client, options);
    if (!known || known->client_id != "known" || !cimd ||
        cimd->client_id != document_url || cimd->issuer != issuer ||
        registrations != 0) {
        throw std::runtime_error(
            "Client registration ignored priority or issuer binding");
    }
    server.client_id_metadata_document_supported = false;
    const auto registered =
        mcp::resolve_oauth_public_client(resource, server, client, options);
    if (!registered || registered->issuer != issuer ||
        registered->client_id != "registered" ||
        registered->redirect_uris != client.redirect_uris ||
        registrations != 1) {
        throw std::runtime_error(
            "Dynamic registration did not bind the new public client");
    }
    returned_callback = "https://other.example.test/callback";
    bool rejected_redirect = false;
    try {
        (void)mcp::resolve_oauth_public_client(resource, server, client,
                                               options);
    } catch (const std::runtime_error &) {
        rejected_redirect = true;
    }
    if (!rejected_redirect || registrations != 2) {
        throw std::runtime_error(
            "Dynamic registration accepted a substituted redirect");
    }
    options.post_json = {};
    if (mcp::resolve_oauth_public_client(resource, server, client, options) ||
        registrations != 2) {
        throw std::runtime_error("Dynamic registration was not opt-in");
    }
    using Method = mcp::OAuthTokenClientSecret::Method;
    options.allow_url = [&](std::string_view url) {
        return url == *server.registration_endpoint || url == server.token_endpoint;
    };
    bool downgrade = false;
    options.post_json = [&](std::string_view, std::string_view body, std::size_t) {
        const auto request = mcp::Json::parse(body);
        if (request.at("token_endpoint_auth_method") != "client_secret_post") {
            throw std::runtime_error("Confidential registration lost the requested method");
        }
        mcp::Json response{{"client_id", "confidential"},
                           {"client_secret", "fixture"},
                           {"client_secret_expires_at", 2150000000LL},
                           {"redirect_uris", {callback}}};
        if (!downgrade) {
            response["token_endpoint_auth_method"] = "client_secret_post";
        }
        return mcp::OAuthDiscoveryResponse{201, "application/json", response.dump()};
    };
    const auto confidential = mcp::register_oauth_confidential_client(
        resource, server, client, Method::Post, options);
    if (confidential.client.client_id != "confidential" ||
        confidential.token_auth.issuer != issuer ||
        confidential.token_auth.client_id != confidential.client.client_id ||
        confidential.token_auth.token_endpoint != server.token_endpoint ||
        confidential.token_auth.method != Method::Post ||
        confidential.token_auth.expires_at != std::chrono::seconds(2150000000LL)) {
        throw std::runtime_error("Confidential registration did not bind its credentials");
    }
    downgrade = true;
    bool rejected_method = false;
    try {
        (void)mcp::register_oauth_confidential_client(
            resource, server, client, Method::Post, options);
    } catch (const std::runtime_error &) {
        rejected_method = true;
    }
    if (!rejected_method) {
        throw std::runtime_error("Confidential registration accepted a changed method");
    }
}

void test_oauth_code_flow() {
    using namespace std::chrono_literals;
    const std::string issuer = "https://id.example.test/tenant";
    const mcp::OAuthProtectedResource resource{
        .resource = "https://mcp.example.test/mcp",
        .authorization_servers = {issuer},
        .scopes = {"read", "write"}};
    const mcp::OAuthAuthorizationServer server{
        .issuer = issuer,
        .authorization_endpoint = issuer + "/authorize?prompt=consent",
        .token_endpoint = issuer + "/token",
        .registration_endpoint = std::nullopt,
        .code_challenge_methods_supported = {"S256"},
        .authorization_response_iss_parameter_supported = true};
    std::string verifier;
    const auto allow = [](std::string_view url) {
        return url.starts_with("https://id.example.test/");
    };
    const mcp::OAuthCodeOptions options{
        .client_id = "public+client",
        .redirect_uri = "http://127.0.0.1:8140/callback",
        .allow_url = allow,
        .sha256 =
            [&](std::string_view input) {
                verifier = input;
                // RFC 7636 Appendix B digest, supplied by this test adapter.
                return std::array<unsigned char, 32>{
                    0x13, 0xd3, 0x1e, 0x96, 0x1a, 0x1a, 0xd8, 0xec,
                    0x2f, 0x16, 0xb1, 0x0c, 0x4c, 0x98, 0x2e, 0x08,
                    0x76, 0xa8, 0x78, 0xad, 0x6d, 0xf1, 0x44, 0x56,
                    0x6e, 0xe1, 0x89, 0x4a, 0xcb, 0x70, 0xf9, 0xc3};
            },
    };
    const auto fields_of = [](const std::string &query) {
        httplib::Params fields;
        httplib::detail::parse_query_text(query, fields);
        return fields;
    };
    const mcp::OAuthRegisteredClient client{
        issuer, options.client_id, {options.redirect_uri}};
    auto flow = mcp::OAuthCodeFlow(resource, server, client, options);
    auto wrong_client = client;
    wrong_client.issuer = "https://other.example.test";
    try {
        (void)mcp::OAuthCodeFlow(resource, server, wrong_client, options);
        throw std::runtime_error(
            "OAuth flow reused a client ID from another issuer");
    } catch (const std::invalid_argument &) {
    }
    const auto url = flow.authorization_url();
    const auto query = fields_of(url.substr(url.find('?') + 1));
    const auto state = query.find("state")->second;
    if (state.empty() || state == verifier || verifier.size() != 64 ||
        url.contains(verifier) || query.find("prompt")->second != "consent" ||
        query.find("client_id")->second != options.client_id ||
        query.find("resource")->second != resource.resource ||
        query.find("redirect_uri")->second != options.redirect_uri ||
        query.find("scope")->second != "read write" ||
        query.find("response_type")->second != "code" ||
        query.find("code_challenge_method")->second != "S256" ||
        query.find("code_challenge")->second !=
            "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM") {
        throw std::runtime_error("OAuth authorization URL did not carry the "
                                 "correct PKCE parameters");
    }
    unsigned posts = 0;
    const mcp::OAuthTokenExchangeOptions exchange{
        .allow_url = allow,
        .post =
            [&](std::string_view endpoint, std::string_view body,
                std::size_t max_bytes) {
                ++posts;
                const auto form = fields_of(std::string(body));
                if (endpoint != server.token_endpoint || max_bytes != 4096 ||
                    form.find("code")->second != "c&code" ||
                    form.find("grant_type")->second != "authorization_code" ||
                    form.find("code_verifier")->second != verifier ||
                    form.find("resource")->second != resource.resource ||
                    form.find("client_id")->second != options.client_id ||
                    form.find("redirect_uri")->second != options.redirect_uri) {
                    throw std::runtime_error(
                        "OAuth token request changed the bound parameters");
                }
                return mcp::OAuthDiscoveryResponse{
                    200, "application/json",
                    R"({"token_type":"Bearer","access_token":"access.fixture","refresh_token":"refresh.fixture","expires_in":60,"scope":"read"})"};
            },
        .max_document_bytes = 4096,
    };
    const auto rejects_response = [&](const mcp::OAuthCodeResponse &response) {
        try {
            (void)flow.exchange(response, exchange);
            return false;
        } catch (const std::invalid_argument &) {
            return true;
        }
    };
    if (!rejects_response({"c&code", "wrong-state", issuer}) ||
        !rejects_response({"c&code", state, "https://wrong.example.test"}) ||
        !rejects_response({"c&code", state, std::nullopt}) || posts != 0) {
        throw std::runtime_error(
            "OAuth sent a code with an invalid state or issuer");
    }
    const std::string callback =
        "code=c%26code&state=" + state +
        "&iss=https%3A%2F%2Fid.example.test%2Ftenant";
    for (const std::string malformed :
         {callback + "&%63ode=duplicate", callback + "&iss=duplicate",
          callback + "&error=access_denied", callback + "&info=%00",
          callback + "&info=%2", callback + "&"}) {
        try {
            (void)mcp::parse_oauth_code_response(malformed);
            throw std::runtime_error("OAuth accepted a malformed callback query");
        } catch (const std::invalid_argument &) {
        }
    }
    const auto valid = mcp::parse_oauth_code_response(callback);
    const auto credentials = flow.exchange_credentials(valid, exchange);
    const auto &tokens = credentials.tokens;
    if (posts != 1 ||
        credentials.key != mcp::OAuthCredentialKey{issuer, resource.resource,
                                                   options.client_id} ||
        credentials.token_endpoint != server.token_endpoint ||
        tokens.access_token != "access.fixture" ||
        tokens.refresh_token != "refresh.fixture" || tokens.expires_in != 60s ||
        tokens.scopes != std::vector<std::string>{"read"} ||
        credentials.requested_scopes != resource.scopes) {
        throw std::runtime_error("OAuth exchange lost a token response field");
    }
    const mcp::OAuthBearerChallenge step_up{
        .scopes = {"read", "admin"}, .error = "insufficient_scope"};
    const auto increased = mcp::oauth_step_up_resource(resource, credentials,
                                                      step_up);
    auto escalation = mcp::OAuthCodeFlow(increased, server, client, options);
    const auto escalation_url = escalation.authorization_url();
    const auto escalation_query =
        fields_of(escalation_url.substr(escalation_url.find('?') + 1));
    if (escalation_query.count("scope") != 1 ||
        escalation_query.find("scope")->second != "read write admin" ||
        increased.authorization_servers != std::vector<std::string>{issuer}) {
        throw std::runtime_error("OAuth step-up lost previously requested scopes");
    }
    auto offline = options;
    offline.request_offline_access = true;
    auto offline_server = server;
    offline_server.scopes_supported = {"offline_access"};
    auto offline_flow = mcp::OAuthCodeFlow(resource, offline_server, client, offline);
    const auto offline_url = offline_flow.authorization_url();
    const auto offline_query =
        fields_of(offline_url.substr(offline_url.find('?') + 1));
    auto offline_exchange = exchange;
    offline_exchange.post = [&](std::string_view, std::string_view body, std::size_t) {
        const auto form = fields_of(std::string(body));
        if (form.count("scope") != 1 ||
            form.find("scope")->second != "read write offline_access") {
            throw std::runtime_error("OAuth token request omitted offline_access");
        }
        return mcp::OAuthDiscoveryResponse{200, "application/json",
            R"({"token_type":"Bearer","access_token":"offline.fixture"})"};
    };
    const auto offline_tokens = offline_flow.exchange(
        {"c&code", offline_query.find("state")->second, issuer}, offline_exchange);
    const auto unsupported_url =
        mcp::OAuthCodeFlow(resource, server, client, offline).authorization_url();
    if (offline_query.count("scope") != 1 ||
        offline_query.find("scope")->second != "read write offline_access" ||
        offline_tokens.refresh_token || unsupported_url.contains("offline_access")) {
        throw std::runtime_error("OAuth negotiated offline_access incorrectly");
    }
    auto mismatched_resource = resource;
    mismatched_resource.resource += "/other";
    try {
        (void)mcp::oauth_step_up_resource(mismatched_resource, credentials, step_up);
        throw std::runtime_error("OAuth step-up reused another resource's scopes");
    } catch (const std::invalid_argument &) {
    }
    try {
        (void)flow.exchange(valid, exchange);
        throw std::runtime_error(
            "OAuth accepted a second exchange of the same code");
    } catch (const std::logic_error &) {
    }
    if (posts != 1) {
        throw std::runtime_error("OAuth repeated an authorization code POST");
    }
    unsigned refresh_posts = 0;
    auto refresh = exchange;
    refresh.post = [&](std::string_view endpoint, std::string_view body,
                       std::size_t max_bytes) {
        const auto form = fields_of(std::string(body));
        const auto expected_token =
            refresh_posts == 0 ? "refresh.fixture" : "rotated.fixture";
        ++refresh_posts;
        if (endpoint != server.token_endpoint || max_bytes != 4096 ||
            form.find("grant_type")->second != "refresh_token" ||
            form.find("refresh_token")->second != expected_token ||
            form.find("client_id")->second != options.client_id ||
            form.find("resource")->second != resource.resource ||
            form.find("scope") != form.end() ||
            form.find("code_verifier") != form.end()) {
            throw std::runtime_error(
                "OAuth refresh changed the credential binding");
        }
        return mcp::OAuthDiscoveryResponse{
            200, "application/json",
            refresh_posts == 1
                ? R"({"token_type":"Bearer","access_token":"refreshed.fixture","refresh_token":"rotated.fixture","expires_in":120})"
                : R"({"token_type":"Bearer","access_token":"next.fixture","scope":"write"})"};
    };
    auto migrated = server;
    migrated.issuer = "https://id.example.test/other";
    auto changed_resource = resource;
    changed_resource.resource += "/other";
    auto changed_endpoint = server;
    changed_endpoint.token_endpoint += "/other";
    auto no_longer_advertised = resource;
    no_longer_advertised.authorization_servers.clear();
    const auto rejects_refresh = [&](const auto &target_resource,
                                     const auto &target_server) {
        try {
            (void)mcp::refresh_oauth_credentials(credentials, target_resource,
                                                 target_server, refresh);
            return false;
        } catch (const std::invalid_argument &) {
            return true;
        }
    };
    if (!rejects_refresh(resource, migrated) ||
        !rejects_refresh(changed_resource, server) ||
        !rejects_refresh(resource, changed_endpoint) ||
        !rejects_refresh(no_longer_advertised, server) || refresh_posts != 0) {
        throw std::runtime_error(
            "OAuth disclosed a refresh token across credential bindings");
    }
    const auto rotated =
        mcp::refresh_oauth_credentials(credentials, resource, server, refresh);
    const auto next =
        mcp::refresh_oauth_credentials(rotated, resource, server, refresh);
    if (refresh_posts != 2 ||
        credentials.tokens.refresh_token != "refresh.fixture" ||
        rotated.key != credentials.key ||
        rotated.tokens.access_token != "refreshed.fixture" ||
        rotated.tokens.scopes != std::vector<std::string>{"read"} ||
        rotated.tokens.expires_in != 120s ||
        next.tokens.refresh_token != "rotated.fixture" ||
        next.requested_scopes != resource.scopes ||
        next.tokens.scopes != std::vector<std::string>{"write"}) {
        throw std::runtime_error(
            "OAuth refresh lost rotation, lifetime or scope state");
    }
    using Secret = mcp::OAuthTokenClientSecret;
    auto authenticated_refresh = refresh;
    authenticated_refresh.client_secret =
        Secret{issuer, options.client_id, server.token_endpoint, "s:e %"};
    unsigned authenticated_posts = 0;
    authenticated_refresh.post_with_authorization =
        [&](std::string_view, std::string_view body,
            std::string_view authorization, std::size_t) {
            ++authenticated_posts;
            const auto fields = fields_of(std::string(body));
            if (fields.count("client_id") != 0 || fields.count("client_secret") != 0 ||
                authorization != "Basic " + httplib::detail::base64_encode(
                                                "public%2Bclient:s%3Ae+%25")) {
                throw std::runtime_error("Invalid OAuth Basic credentials");
            }
            return mcp::OAuthDiscoveryResponse{200, "application/json",
                R"({"token_type":"Bearer","access_token":"basic.fixture"})"};
        };
    auto wrong_secret = authenticated_refresh;
    wrong_secret.client_secret->token_endpoint += "/other";
    try {
        (void)mcp::refresh_oauth_credentials(rotated, resource, server, wrong_secret);
        throw std::runtime_error("OAuth sent a secret to a mismatched endpoint");
    } catch (const std::invalid_argument &) {
    }
    if (authenticated_posts != 0 ||
        mcp::refresh_oauth_credentials(rotated, resource, server,
                                      authenticated_refresh).tokens.access_token !=
            "basic.fixture") {
        throw std::runtime_error("OAuth Basic refresh did not use its credentials");
    }
    authenticated_refresh.client_secret->method = Secret::Method::Post;
    authenticated_refresh.post =
        [&](std::string_view, std::string_view body, std::size_t) {
            ++authenticated_posts;
            const auto fields = fields_of(std::string(body));
            if (fields.count("client_secret") != 1 ||
                fields.find("client_secret")->second != "s:e %" ||
                fields.count("client_id") != 1 ||
                fields.find("client_id")->second != options.client_id) {
                throw std::runtime_error("Invalid OAuth POST credentials");
            }
            return mcp::OAuthDiscoveryResponse{200, "application/json",
                R"({"token_type":"Bearer","access_token":"post.fixture"})"};
        };
    if (mcp::refresh_oauth_credentials(rotated, resource, server,
                                      authenticated_refresh).tokens.access_token !=
            "post.fixture" || authenticated_posts != 2) {
        throw std::runtime_error("OAuth POST refresh did not use its credentials");
    }
    auto rejected_refresh = refresh;
    rejected_refresh.post = [&](std::string_view, std::string_view,
                                std::size_t) {
        ++refresh_posts;
        return mcp::OAuthDiscoveryResponse{
            400, "application/json",
            R"({"error":"invalid_grant","error_description":"sensitive diagnostics"})"};
    };
    try {
        (void)mcp::refresh_oauth_credentials(rotated, resource, server,
                                             rejected_refresh);
        throw std::runtime_error("OAuth accepted a revoked refresh grant");
    } catch (const mcp::OAuthTokenError &error) {
        if (!error.invalid_grant() || error.status() != 400 ||
            refresh_posts != 3 ||
            std::string_view(error.what()).contains("sensitive diagnostics")) {
            throw std::runtime_error(
                "OAuth lost invalid_grant or exposed the error body");
        }
    }
    auto conflicting = server;
    conflicting.authorization_endpoint = issuer + "/authorize?%73tate=override";
    try {
        (void)mcp::OAuthCodeFlow(resource, conflicting, options);
        throw std::runtime_error(
            "OAuth endpoint overrode a generated query parameter");
    } catch (const std::invalid_argument &) {
    }
    auto interrupted = mcp::OAuthCodeFlow(resource, server, options);
    const auto interrupted_url = interrupted.authorization_url();
    const auto interrupted_fields =
        fields_of(interrupted_url.substr(interrupted_url.find('?') + 1));
    const mcp::OAuthCodeResponse once{
        "c&code", interrupted_fields.find("state")->second, issuer};
    auto failed_exchange = exchange;
    failed_exchange.post = [&](std::string_view, std::string_view,
                               std::size_t) -> mcp::OAuthDiscoveryResponse {
        ++posts;
        throw std::runtime_error("fixture credential detail");
    };
    bool failed_safely = false;
    try {
        (void)interrupted.exchange(once, failed_exchange);
    } catch (const std::runtime_error &error) {
        failed_safely =
            std::string_view(error.what()) == "OAuth token POST failed";
    }
    try {
        (void)interrupted.exchange(once, failed_exchange);
        throw std::runtime_error("OAuth retried an interrupted exchange");
    } catch (const std::logic_error &) {
    }
    if (!failed_safely || posts != 2) {
        throw std::runtime_error(
            "OAuth exchange leaked adapter details or repeated a POST");
    }
#ifdef MCP_HTTP_MTLS
    auto builtin = options;
    builtin.sha256 = {};
    const auto openssl_url =
        mcp::OAuthCodeFlow(resource, server, builtin).authorization_url();
    const auto openssl_query =
        fields_of(openssl_url.substr(openssl_url.find('?') + 1));
    if (openssl_query.find("code_challenge")->second.size() != 43) {
        throw std::runtime_error(
            "OpenSSL did not produce a PKCE S256 challenge");
    }
#endif
}

void test_oauth_metadata_discovery() {
    const std::string resource = "https://mcp.example.test/v1/mcp";
    const std::string issuer = "https://id.example.test/tenant";
    const mcp::Json resource_document{{"resource", resource},
                                      {"authorization_servers", {issuer}},
                                      {"scopes_supported", {"read"}}};
    const mcp::Json issuer_document{
        {"issuer", issuer},
        {"authorization_endpoint", issuer + "/authorize"},
        {"token_endpoint", issuer + "/token"},
        {"code_challenge_methods_supported", {"S256"}},
        {"client_id_metadata_document_supported", true},
        {"authorization_response_iss_parameter_supported", true}};
    const auto json_response = [](const mcp::Json &document) {
        return mcp::OAuthDiscoveryResponse{200, "application/json",
                                           document.dump()};
    };
    std::vector<std::string> requests;
    mcp::OAuthDiscoveryOptions options{
        .allow_url =
            [](std::string_view url) {
                return url.starts_with("https://mcp.example.test/") ||
                       url.starts_with("https://id.example.test/");
            },
        .get =
            [&](std::string_view url, std::size_t max_bytes) {
                if (max_bytes != 4096) {
                    throw std::runtime_error(
                        "Discovery GET did not receive its byte limit");
                }
                requests.emplace_back(url);
                if (url == "https://mcp.example.test/.well-known/"
                           "oauth-protected-resource" ||
                    url ==
                        "https://mcp.example.test/metadata?source=challenge") {
                    return json_response(resource_document);
                }
                if (url == issuer + "/.well-known/openid-configuration") {
                    return json_response(issuer_document);
                }
                return mcp::OAuthDiscoveryResponse{404, {}, {}};
            },
        .max_document_bytes = 4096,
    };
    const auto discovered = mcp::discover_oauth_resource(resource, options);
    const auto authorization =
        mcp::discover_oauth_authorization_server(discovered, issuer, options);
    if (discovered.scopes != std::vector<std::string>{"read"} ||
        authorization.issuer != issuer ||
        authorization.token_endpoint != issuer + "/token" ||
        authorization.code_challenge_methods_supported !=
            std::vector<std::string>{"S256"} ||
        !authorization.client_id_metadata_document_supported ||
        !authorization.authorization_response_iss_parameter_supported ||
        requests !=
            std::vector<std::string>{
                "https://mcp.example.test/.well-known/oauth-protected-resource/"
                "v1/mcp",
                "https://mcp.example.test/.well-known/oauth-protected-resource",
                "https://id.example.test/.well-known/"
                "oauth-authorization-server/tenant",
                "https://id.example.test/.well-known/openid-configuration/"
                "tenant",
                "https://id.example.test/tenant/.well-known/"
                "openid-configuration"}) {
        throw std::runtime_error(
            "OAuth well-known discovery order or metadata was incorrect");
    }
    requests.clear();
    const auto hinted = mcp::discover_oauth_resource(
        resource, options,
        {.resource_metadata =
             "https://mcp.example.test/metadata?source=challenge",
         .scopes = {"write"}});
    if (requests !=
            std::vector<std::string>{
                "https://mcp.example.test/metadata?source=challenge"} ||
        hinted.scopes != std::vector<std::string>{"write"}) {
        throw std::runtime_error("OAuth challenge did not take priority");
    }
    const auto rejects = [](auto operation) {
        try {
            operation();
            return false;
        } catch (const std::exception &) {
            return true;
        }
    };
    requests.clear();
    for (const auto *url :
         {"https://127.0.0.1/metadata", "http://mcp.example.test/metadata",
          "https://mcp.example.test@127.0.0.1/metadata",
          "https://mcp.example.test/%2e%2e/metadata"}) {
        if (!rejects([&] {
                (void)mcp::discover_oauth_resource(resource, options,
                                                   {.resource_metadata = url});
            }) ||
            !requests.empty()) {
            throw std::runtime_error(
                "OAuth discovery performed a disallowed GET");
        }
    }
    const auto with_response = [&](mcp::OAuthDiscoveryResponse response) {
        auto custom_options = options;
        custom_options.get = [response = std::move(response),
                              &requests](std::string_view url, std::size_t) {
            requests.emplace_back(url);
            return response;
        };
        return custom_options;
    };
    auto wrong_resource = resource_document;
    wrong_resource["resource"] = "https://mcp.example.test/other";
    auto wrong_issuer = issuer_document;
    wrong_issuer["issuer"] = issuer + "/other";
    auto foreign_endpoint = issuer_document;
    foreign_endpoint["token_endpoint"] = "https://foreign.example.test/token";
    for (const auto &response :
         {json_response(wrong_resource),
          mcp::OAuthDiscoveryResponse{302, {}, {}},
          mcp::OAuthDiscoveryResponse{200, "application/json",
                                      std::string(4097, ' ')}}) {
        requests.clear();
        if (!rejects([&] {
                (void)mcp::discover_oauth_resource(resource,
                                                   with_response(response));
            }) ||
            requests.size() != 1) {
            throw std::runtime_error(
                "Invalid resource metadata was accepted or retried");
        }
    }
    for (const auto &document : {wrong_issuer, foreign_endpoint}) {
        requests.clear();
        if (!rejects([&] {
                (void)mcp::discover_oauth_authorization_server(
                    discovered, issuer, with_response(json_response(document)));
            }) ||
            requests.size() != 1) {
            throw std::runtime_error(
                "Invalid issuer metadata was accepted or retried");
        }
    }
}

struct AsyncNumber {
    using Input = AsyncInput;
    using Output = int;
    using Error = void;
    static constexpr auto name = "async_number";
    static constexpr auto description = "Return a number";
};

struct AsyncWrongOutput : AsyncNumber {
    using Output = std::string;
};

struct AsyncWait {
    using Input = void;
    using Output = int;
    using Error = void;
    static constexpr auto name = "await_parallel";
    static constexpr auto description = "Wait for cancellation";
};

void test_finite_event_stream() {
    using namespace std::chrono_literals;
    httplib::Server http;
    std::atomic_bool acknowledged = false;
    http.Post("/mcp", [&](const httplib::Request &request,
                          httplib::Response &response) {
        const auto message = mcp::parse_message(request.body);
        const auto method = message.value("method", "");
        if (message.contains("result")) {
            acknowledged = message.value("id", "") == "server-ping" &&
                           message["result"].is_object();
        }
        if (method == "notifications/initialized" ||
            message.contains("result")) {
            response.status = 202;
            return;
        }
        mcp::Json result = mcp::Json::object();
        std::string stream;
        const auto event = [&](const mcp::Json &payload) {
            stream += "data: " + payload.dump() + "\r\n\r\n";
        };
        const mcp::Json notification{{"jsonrpc", "2.0"},
                                     {"method", "notifications/message"}};
        event(notification);
        if (method == "initialize") {
            event({{"jsonrpc", "2.0"},
                   {"id", "server-ping"},
                   {"method", "ping"}});
            result = {{"protocolVersion", mcp::protocol_version},
                      {"capabilities", mcp::Json::object()},
                      {"serverInfo", {{"name", "sse-test"}, {"version", "1"}}}};
        }
        const mcp::Json final{{"jsonrpc", "2.0"},
                              {"id", message["id"]},
                              {"result", std::move(result)}};
        if (message["id"] == 3) {
            stream += "data: " +
                      final.dump(); // EOF before the final event terminator.
        } else {
            event(final);
            event(notification);
            if (message["id"] == 4) {
                stream += "data: {\r\n\r\n";
            }
        }
        if (message["id"] == 5) {
            response.set_chunked_content_provider(
                "text/event-stream",
                [stream = "\xef\xbb\xbf" + std::move(stream)](
                    std::size_t offset, httplib::DataSink &sink) {
                    if (offset == stream.size()) {
                        sink.done();
                        return true;
                    }
                    return sink.write(stream.data() + offset, 1);
                });
            return;
        }
        response.set_content(std::move(stream), "text/event-stream");
    });
    const auto port = http.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        throw std::runtime_error("Could not bind the SSE test listener");
    }
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback stop_listener(stop, [&] { http.stop(); });
        http.listen_after_bind();
    });
    httplib::Client connection("127.0.0.1", port);
    connection.set_connection_timeout(3s);
    connection.set_read_timeout(5s);
    mcp::HttpClientTransport remote(connection);
    mcp::Client client(remote.transport());
    (void)client.initialize("sse-client", "1");
    if (!acknowledged) {
        throw std::runtime_error("Client did not answer the server ping");
    }
    client.ping();
    bool incomplete_rejected = false;
    try {
        client.ping();
    } catch (const mcp::CallError &error) {
        incomplete_rejected =
            error.kind() == mcp::CallError::Kind::transport &&
            std::string_view(error.what()) == "MCP server closed the transport";
    }
    if (!incomplete_rejected) {
        throw std::runtime_error(
            "Client accepted an incomplete final SSE event");
    }
    auto wire = remote.transport();
    const auto ping = [](int id) {
        return mcp::Json{{"jsonrpc", "2.0"}, {"id", id}, {"method", "ping"}};
    };
    bool malformed_rejected = false;
    try {
        wire.send(ping(4), std::nullopt);
    } catch (const mcp::ParseError &) {
        malformed_rejected = true;
    }
    if (!malformed_rejected) {
        throw std::runtime_error("Client accepted a malformed SSE event");
    }
    if (wire.receive()) {
        throw std::runtime_error("Malformed SSE response left events queued");
    }
    wire.send(ping(5), std::nullopt);
    (void)wire.receive(); // Notification before the result.
    const auto reply = wire.receive();
    if (!reply || reply->value("id", 0) != 5) {
        throw std::runtime_error(
            "HTTP transport did not deliver the next SSE response");
    }
}

void test_server_response_budget() {
    using namespace std::chrono_literals;
    constexpr std::size_t limit = 384;
    std::atomic_uint initialized_count = 0;
    auto server = std::make_shared<mcp::Server>("response-budget", "1");
    server->on_initialized([&](const mcp::SessionContext &) { ++initialized_count; });
    server->add_tool("large", "", mcp::arguments(),
                     [](const mcp::RequestContext &context) {
                         (void)context.report_progress(1, 2, "Working");
                         return mcp::ToolResult::text(std::string(4096, 'x'));
                     });
    httplib::Server http;
    mcp::HttpTransport(server, mcp::http_args::InsecureLocalDevelopment{},
                       mcp::http_args::MaxResponseBytes{limit}).mount(http);
    mcp::HttpTransport(server, mcp::http_args::InsecureLocalDevelopment{},
                       mcp::http_args::MaxResponseBytes{8}).mount(http, "/tiny");
    mcp::HttpTransport(server, mcp::http_args::InsecureLocalDevelopment{},
                       mcp::http_args::MaxJsonDepth{3}).mount(http, "/shallow");
    const auto port = http.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        throw std::runtime_error("Could not bind response budget fixture");
    }
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback stop_listener(stop, [&] { http.stop(); });
        http.listen_after_bind();
    });
    httplib::Client client("127.0.0.1", port);
    client.set_read_timeout(5s);
    const auto verify = [](const mcp::Json &reply, int id) {
        if (reply.at("id") != id || reply.at("error").at("code") != -32603 ||
            reply.at("error").at("message") != "MCP response exceeds configured byte limit") {
            throw std::runtime_error("The bounded reply lost its request ID or error");
        }
    };

    const std::string init =
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"test","version":"1"}}})";
    httplib::Headers legacy{{"Accept", "application/json, text/event-stream"}};
    auto deep = mcp::parse_message(init);
    deep["params"]["_meta"] = {{"extension", {{"a", 1}}}};
    const auto too_deep = client.Post("/shallow", legacy, deep.dump(), "application/json");
    if (!too_deep || too_deep->status != 400 ||
        too_deep->has_header("Mcp-Session-Id") ||
        mcp::parse_message(too_deep->body).at("error").at("code") != -32700) {
        throw std::runtime_error("Over-depth JSON was not rejected before dispatch");
    }
    const auto shallow = client.Post("/shallow", legacy, init, "application/json");
    if (!shallow || shallow->status != 200 ||
        !shallow->has_header("Mcp-Session-Id")) {
        throw std::runtime_error("The JSON depth limit rejected a valid request");
    }
    const auto tiny = client.Post("/tiny", legacy, init, "application/json");
    if (!tiny || tiny->status != 500 || !tiny->body.empty() ||
        tiny->has_header("Mcp-Session-Id") || initialized_count != 0) {
        throw std::runtime_error("Oversized initialize created a legacy session");
    }
    const auto initialized = client.Post("/mcp", legacy, init, "application/json");
    if (!initialized || initialized->status != 200 ||
        !initialized->has_header("Mcp-Session-Id")) {
        throw std::runtime_error("Could not initialize the response budget session");
    }
    legacy.emplace("Mcp-Session-Id", initialized->get_header_value("Mcp-Session-Id"));
    const auto ready = client.Post(
        "/mcp", legacy, R"({"jsonrpc":"2.0","method":"notifications/initialized"})",
        "application/json");
    if (!ready || ready->status != 202 || initialized_count != 1) {
        throw std::runtime_error("Legacy response budget session is not ready");
    }

    for (const bool modern : {false, true}) {
        auto headers = legacy;
        auto params = mcp::Json{{"name", "large"}};
        if (modern) {
            headers.erase("Mcp-Session-Id");
            headers.emplace("MCP-Protocol-Version", "2026-07-28");
            headers.emplace("Mcp-Method", "tools/call");
            headers.emplace("Mcp-Name", "large");
            params["_meta"] = {
                {"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
                {"io.modelcontextprotocol/clientCapabilities", mcp::Json::object()}};
        }
        mcp::Json request{{"jsonrpc", "2.0"}, {"id", 2},
                          {"method", "tools/call"}, {"params", params}};
        const auto json = client.Post("/mcp", headers, request.dump(), "application/json");
        if (!json || json->status != 200 || json->body.size() > limit ||
            json->get_header_value("Content-Type") != "application/json") {
            throw std::runtime_error("A JSON response exceeded its server budget");
        }
        verify(mcp::parse_message(json->body), 2);

        request["id"] = 3;
        request["params"]["_meta"]["progressToken"] = "observer";
        const auto sse = client.Post("/mcp", headers, request.dump(), "application/json");
        if (!sse || sse->status != 200 ||
            !sse->get_header_value("Content-Type").starts_with("text/event-stream")) {
            throw std::runtime_error("The response budget fixture did not return SSE");
        }
        std::string_view remaining(sse->body);
        const auto take_frame = [&] {
            const auto end = remaining.find("\n\n");
            if (!remaining.starts_with("data: ") || end == std::string_view::npos ||
                end + 2 > limit) {
                throw std::runtime_error("An SSE frame exceeded its server budget");
            }
            auto message = mcp::parse_message(remaining.substr(6, end - 6));
            remaining.remove_prefix(end + 2);
            return message;
        };
        if (take_frame().at("method") != "notifications/progress") {
            throw std::runtime_error("A small progress event was lost");
        }
        verify(take_frame(), 3);
        if (!remaining.empty()) {
            throw std::runtime_error("Unexpected data after the bounded SSE result");
        }
    }
}

void test_http_post_admission() {
    using namespace std::chrono_literals;
    auto server = std::make_shared<mcp::Server>("request-limit", "1");
    std::binary_semaphore started{0};
    std::binary_semaphore finish{0};
    server->add_tool("hold", "", mcp::arguments(),
                     [&](const mcp::RequestContext &context) {
                         (void)context.report_progress(1, 2, "Working");
                         started.release();
                         if (!finish.try_acquire_for(5s)) {
                             throw std::runtime_error("Admission fixture timed out");
                         }
                         return mcp::ToolResult::text("Completed");
                     });
    httplib::Server http;
    mcp::HttpTransport(server, mcp::http_args::InsecureLocalDevelopment{},
                       mcp::http_args::MaxInFlightRequests{1},
                       mcp::http_args::MaxBodyBytes{1024},
                       mcp::http_args::AllowedOrigins{"https://admission.example"},
                       mcp::http_args::Authorize{[](const mcp::AuthContext &,
                                                    const mcp::Json &input) {
                           return input.value("method", "") != "ping";
                       }}).mount(http);
    const auto port = http.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        throw std::runtime_error("Could not bind admission fixture");
    }
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback stop_listener(stop, [&] { http.stop(); });
        http.listen_after_bind();
    });
    httplib::Client probe("127.0.0.1", port);
    probe.set_read_timeout(3s);
    const httplib::Headers accepted{
        {"Accept", "application/json, text/event-stream"},
        {"Origin", "https://admission.example"}};
    const auto oversized = probe.Post("/mcp", accepted, std::string(1025, ' '),
                                      "application/json");
    const auto forbidden = probe.Post(
        "/mcp", accepted, R"({"jsonrpc":"2.0","id":1,"method":"ping"})",
        "application/json");
    if (!oversized || oversized->status != 413 ||
        !forbidden || forbidden->status != 403) {
        throw std::runtime_error("HTTP policy modifiers did not apply");
    }
    const auto initialize = [&] {
        return probe.Post(
            "/mcp", accepted,
            R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"test","version":"1"}}})",
            "application/json");
    };
    mcp::HttpClientTransport probe_transport(probe);
    mcp::Client cpp_probe(probe_transport.transport());
    (void)cpp_probe.connect_auto("admission-probe", "1");
    for (const bool stream : {false, true}) {
        auto active = std::async(std::launch::async, [&] {
            httplib::Client connection("127.0.0.1", port);
            connection.set_read_timeout(6s);
            mcp::HttpClientTransport transport(connection);
            mcp::Client client(transport.transport());
            (void)client.connect_auto("admission-fixture", "1");
            mcp::CallOptions options;
            if (stream) {
                options.on_progress = [](const mcp::ProgressUpdate &) {};
            }
            return client.call_dynamic("hold", mcp::Json::object(), options);
        });
        if (!started.try_acquire_for(3s)) {
            throw std::runtime_error("The first request was not admitted");
        }
        const auto busy = initialize();
        bool unavailable = false;
        try {
            (void)cpp_probe.list_tools({}, mcp::call_args::Timeout{3s});
        } catch (const mcp::CallError &error) {
            unavailable = error.kind() == mcp::CallError::Kind::unavailable &&
                          error.code() == 503;
        }
        finish.release();
        if (active.get().at("content").at(0).at("text") != "Completed" ||
            !busy || busy->status != 503 || busy->has_header("Mcp-Session-Id") ||
            !unavailable) {
            throw std::runtime_error("HTTP admission exceeded its POST limit");
        }
        const auto recovered = initialize();
        if (!recovered || recovered->status != 200 ||
            !recovered->has_header("Mcp-Session-Id") ||
            cpp_probe.list_tools({}, mcp::call_args::Timeout{3s}).tools.size() != 1) {
            throw std::runtime_error("A completed POST kept its admission slot");
        }
    }
}

void test_http_initialized_observer() {
    using namespace std::chrono_literals;
    std::binary_semaphore entered{0}, release{0};
    std::atomic_uint calls = 0;
    std::atomic_bool overlapped = false;
    auto server = std::make_shared<mcp::Server>("ready", "1");
    server->on_initialized([&](const mcp::SessionContext &event) {
        if (++calls == 1) {
            entered.release();
            overlapped = release.try_acquire_for(4s) &&
                         event.client().name() == "editor" &&
                         event.capabilities().supports_roots() &&
                         !event.capabilities().supports_elicitation();
        }
        throw std::runtime_error("ignored observer failure");
    });
    server->tool("test", mcp::args(), [] { return 42; });
    httplib::Server http;
    mcp::HttpTransport(server, mcp::http_args::InsecureLocalDevelopment{})
        .mount(http);
    const auto port = http.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        throw std::runtime_error("Could not bind initialized observer fixture");
    }
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback stop_listener(stop, [&] { http.stop(); });
        http.listen_after_bind();
    });
    httplib::Client first("127.0.0.1", port), other("127.0.0.1", port);
    first.set_read_timeout(6s);
    other.set_read_timeout(2s);
    httplib::Headers headers{{"Accept", "application/json, text/event-stream"}};
    const auto bad_init = first.Post(
        "/mcp", headers,
        R"({"jsonrpc":"2.0","id":0,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"editor","version":"1"},"_meta":[]}})",
        "application/json");
    if (!bad_init || bad_init->has_header("Mcp-Session-Id") ||
        mcp::parse_message(bad_init->body).at("error").at("code") != -32602) {
        throw std::runtime_error(
            "Malformed initialize metadata created an HTTP session");
    }
    const auto init = first.Post(
        "/mcp", headers,
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{"roots":{},"elicitation":{"url":{}}},"clientInfo":{"name":"editor","version":"1"}}})",
        "application/json");
    if (!init || init->status != 200 || calls != 0) {
        throw std::runtime_error("initialize fired the observer prematurely");
    }
    headers.emplace("Mcp-Session-Id", init->get_header_value("Mcp-Session-Id"));
    const auto malformed = first.Post(
        "/mcp", headers,
        R"({"jsonrpc":"2.0","method":"notifications/initialized","params":{"_meta":null}})",
        "application/json");
    if (!malformed || malformed->status != 202 || calls != 0) {
        throw std::runtime_error(
            "Malformed HTTP notification published readiness");
    }
    const std::string note =
        R"({"jsonrpc":"2.0","method":"notifications/initialized"})";
    auto pending = std::async(std::launch::async, [&] {
        return first.Post("/mcp", headers, note, "application/json");
    });
    if (!entered.try_acquire_for(3s)) {
        throw std::runtime_error("HTTP did not observe the ready transition");
    }
    // A second request must see the published state while the observer runs.
    const auto call = other.Post(
        "/mcp", headers,
        R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"test"}})",
        "application/json");
    release.release();
    const auto ready = pending.get();
    const auto duplicate =
        other.Post("/mcp", headers, note, "application/json");
    if (!call || call->status != 200 ||
        !mcp::parse_message(call->body).contains("result") || !ready ||
        ready->status != 202 || !duplicate || duplicate->status != 202 ||
        !overlapped || calls != 1) {
        throw std::runtime_error(
            "HTTP held the session lock or repeated the ready event");
    }
}

void test_http_client_context() {
    using namespace std::chrono_literals;
    std::atomic_uint first_count = 0, second_count = 0, other_count = 0;
    auto server = std::make_shared<mcp::Server>("context", "1");
    server->on_initialized([&](const mcp::SessionContext &event) {
        const auto name = event.client().name();
        if (name == "first") {
            ++first_count;
        } else if (name == "second") {
            ++second_count;
        } else {
            ++other_count;
        }
    });
    server->add_tool(
        "whoami", "", mcp::arguments(), [](const mcp::RequestContext &ctx) {
            return std::string{ctx.client().name().value_or("unknown")};
        });
    httplib::Server http;
    mcp::HttpTransport(server, mcp::http_args::InsecureLocalDevelopment{})
        .mount(http);
    const auto port = http.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        throw std::runtime_error("Could not bind client context fixture");
    }
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback stop_listener(stop, [&] { http.stop(); });
        http.listen_after_bind();
    });
    httplib::Client connection("127.0.0.1", port);
    connection.set_read_timeout(5s);
    mcp::HttpClientTransport one(connection), two(connection),
        modern(connection);
    mcp::Client a(one.transport()), b(two.transport()), c(modern.transport());
    (void)a.initialize("first", "1");
    (void)b.initialize("second", "2");
    (void)c.connect(mcp::ProtocolVersion::v2026_07_28, "modern", "3");
    const auto legacy_name = [](mcp::Client &client) {
        return client.call_dynamic("whoami")
            .at("structuredContent")
            .at("value");
    };
    if (first_count != 1 || second_count != 1 || other_count != 0 ||
        legacy_name(a) != "first" || legacy_name(b) != "second" ||
        c.call_dynamic("whoami").at("structuredContent") != "modern" ||
        legacy_name(a) != "first") {
        throw std::runtime_error(
            "HTTP clientInfo leaked across sessions or revisions");
    }
}

void test_incremental_progress() {
    using namespace std::chrono_literals;
    auto server = std::make_shared<mcp::Server>("progress", "1");
    std::binary_semaphore frame_read{0};
    std::binary_semaphore log_read{0};
    server->enable_logging();
    server->add_tool("emit_log", "", mcp::arguments(),
                     [&](const mcp::RequestContext &context) {
                         (void)context.log(mcp::LogLevel::Debug, "hidden");
                         if (!context.log(mcp::LogLevel::Warning, mcp::Json{{"step", 1}},
                                          "fixture") ||
                             !log_read.try_acquire_for(3s)) {
                             throw mcp::ToolError("Log frame was not delivered");
                         }
                         return 42;
                     });
    server->add_tool("maybe_log", "", mcp::arguments(),
                     [](const mcp::RequestContext &context) {
                         (void)context.log(mcp::LogLevel::Info, "filtered");
                         return context.log(mcp::LogLevel::Warning, "modern");
                     });
    server->add_tool("stream_input", "", mcp::arguments(),
                     [](const mcp::RequestContext &context) {
                         if (!context.input_responses) {
                             (void)context.report_progress(0, 1, "Before input");
                             const mcp::Json schema{
                                 {"type", "object"},
                                 {"properties", {{"ok", {{"type", "boolean"}}}}}};
                             return mcp::ToolResult::input_required(
                                 {mcp::FormElicitation{"confirm", "Continue?", schema}});
                         }
                         return mcp::ToolResult::text("Resumed");
                     });
    std::promise<bool> stopped;
    server->add_tool("measure", "", mcp::arguments(),
                     [&](const mcp::RequestContext &context) {
                         if (context.report_progress(0, 2, "starting")) {
                             if (!frame_read.try_acquire_for(3s)) {
                                 throw mcp::ToolError(
                                     "First frame was buffered");
                             }
                             context.report_progress(2, 2, "finished");
                         }
                         return 42;
                     });
    server->add_tool("cancel_progress", "", mcp::arguments(),
                     [&](const mcp::RequestContext &context) {
                         context.report_progress(0);
                         std::mutex mutex;
                         std::condition_variable_any changed;
                         std::unique_lock lock(mutex);
                         changed.wait_for(lock, context.stop_token, 3s,
                                          [] { return false; });
                         stopped.set_value(
                             context.stop_token.stop_requested() &&
                             !context.report_progress(1));
                         return 0;
                     });

    httplib::Server http;
    mcp::HttpTransport(server, mcp::http_args::InsecureLocalDevelopment{})
        .mount(http);
    const auto port = http.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        throw std::runtime_error("Could not bind the progress fixture");
    }
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback stop_listener(stop, [&] { http.stop(); });
        http.listen_after_bind();
    });
    httplib::Client connection("127.0.0.1", port);
    connection.set_read_timeout(5s);
    mcp::HttpClientTransport log_transport(connection);
    mcp::Client log_client(log_transport.transport());
    (void)log_client.initialize("logging-fixture", "1");
    log_client.set_log_level(mcp::LogLevel::Warning);
    unsigned log_count = 0;
    unsigned notification_count = 0;
    const auto logged = log_client.call_dynamic(
        "emit_log", mcp::Json::object(),
        mcp::call_args::OnLog{[&](const mcp::LogMessage &event) {
            ++log_count;
            if (event.level == mcp::LogLevel::Warning &&
                event.data == mcp::Json{{"step", 1}} &&
                event.logger == "fixture") {
                log_read.release();
            }
        }},
        mcp::call_args::OnNotification{[&](const mcp::Json &note) {
            if (note.value("method", "") == "notifications/message") {
                ++notification_count;
            }
        }});
    if (log_count != 1 || notification_count != 1 ||
        logged.value("isError", false)) {
        throw std::runtime_error("Legacy HTTP client did not stream the typed log");
    }
    mcp::HttpClientTransport modern_log_transport(connection);
    mcp::Client modern_log(modern_log_transport.transport());
    (void)modern_log.connect_auto("modern-logging", "1");
    unsigned modern_logs = 0;
    const auto observe = [&](const mcp::LogMessage &event) {
        if (event.level == mcp::LogLevel::Warning && event.data == "modern") {
            ++modern_logs;
        }
    };
    const auto silent = modern_log.call_dynamic(
        "maybe_log", mcp::Json::object(), mcp::call_args::OnLog{observe});
    const auto audible = modern_log.call_dynamic(
        "maybe_log", mcp::Json::object(),
        mcp::call_args::OnLog{observe, mcp::LogLevel::Warning});
    const auto composed = modern_log.call_dynamic(
        "maybe_log", mcp::Json::object(),
        mcp::call_args::LogLevel{mcp::LogLevel::Warning},
        mcp::call_args::OnLog{observe});
    const auto cleared = modern_log.call_dynamic(
        "maybe_log", mcp::Json::object(),
        mcp::call_args::OnLog{observe, mcp::LogLevel::Warning},
        mcp::call_args::LogLevel{std::nullopt});
    const auto after = modern_log.call_dynamic(
        "maybe_log", mcp::Json::object(), mcp::call_args::OnLog{observe});
    if (modern_logs != 2 || silent.at("structuredContent") != false ||
        audible.at("structuredContent") != true ||
        composed.at("structuredContent") != true ||
        cleared.at("structuredContent") != false ||
        after.at("structuredContent") != false) {
        throw std::runtime_error("Modern HTTP log level escaped its request");
    }
    for (const bool sse : {false, true}) {
        bool limited = false;
        try {
            mcp::CallOptions limit{.max_response_bytes = 1};
            if (sse) {
                limit.log_level = mcp::LogLevel::Warning;
                limit.on_log = [](const mcp::LogMessage &) {};
            }
            (void)modern_log.call_dynamic("maybe_log", mcp::Json::object(), limit);
        } catch (const mcp::CallError &error) {
            limited = error.kind() == mcp::CallError::Kind::response_too_large;
        }
        if (!limited) {
            throw std::runtime_error("HTTP did not enforce the call byte budget");
        }
    }
    const auto within_budget = modern_log.call_dynamic(
        "maybe_log", mcp::Json::object(), mcp::call_args::MaxResponseSize{4096});
    if (within_budget.at("structuredContent") != false) {
        throw std::runtime_error("A limited HTTP response affected the next call");
    }
    std::vector<std::string> exchange_order;
    const auto resumed = modern_log.call_dynamic(
        "stream_input", mcp::Json::object(),
        mcp::call_args::OnProgress{[&](const mcp::ProgressUpdate &event) {
            exchange_order.push_back(event.message.value_or(""));
        }},
        mcp::call_args::OnElicitation{[&](const mcp::FormElicitation &form) {
            exchange_order.push_back(form.key);
            return mcp::ElicitationAnswer{mcp::ElicitationAnswer::Action::Accept,
                                          mcp::Json{{"ok", true}}};
        }});
    if (exchange_order != std::vector<std::string>{"Before input", "confirm"} ||
        resumed.at("content").at(0).at("text") != "Resumed") {
        throw std::runtime_error("SSE progress did not precede the MRTR response");
    }
    const httplib::Headers accept{
        {"Accept", "application/json, text/event-stream"}};
    const auto initialized = connection.Post(
        "/mcp", accept,
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"test","version":"1"}}})",
        "application/json");
    if (!initialized || initialized->status != 200 ||
        !initialized->has_header("Mcp-Session-Id")) {
        throw std::runtime_error(
            "Could not initialize the legacy progress fixture");
    }
    auto legacy = accept;
    legacy.emplace("Mcp-Session-Id",
                   initialized->get_header_value("Mcp-Session-Id"));
    const auto ready = connection.Post(
        "/mcp", legacy,
        R"({"jsonrpc":"2.0","method":"notifications/initialized"})",
        "application/json");
    if (!ready || ready->status != 202) {
        throw std::runtime_error("Could not mark the legacy session ready");
    }

    const auto request = [&](bool modern, std::string_view name,
                             bool progress) {
        httplib::Request request;
        request.method = "POST";
        request.path = "/mcp";
        request.headers = modern ? accept : legacy;
        request.set_header("Content-Type", "application/json");
        auto meta = mcp::Json::object();
        if (modern) {
            request.set_header("MCP-Protocol-Version", "2026-07-28");
            request.set_header("Mcp-Method", "tools/call");
            request.set_header("Mcp-Name", std::string(name));
            meta["io.modelcontextprotocol/protocolVersion"] = "2026-07-28";
            meta["io.modelcontextprotocol/clientCapabilities"] =
                mcp::Json::object();
        }
        if (progress) {
            meta["progressToken"] =
                modern ? mcp::Json("measurement") : mcp::Json(19);
        }
        request.body = mcp::Json{{"jsonrpc", "2.0"},
                                 {"id", 2},
                                 {"method", "tools/call"},
                                 {"params", {{"name", name}, {"_meta", meta}}}}
                           .dump();
        return request;
    };
    for (const bool modern : {false, true}) {
        auto streamed = request(modern, "measure", true);
        std::string pending;
        std::vector<mcp::Json> frames;
        streamed.content_receiver = [&](const char *data, std::size_t size,
                                        std::size_t, std::size_t) {
            pending.append(data, size);
            for (auto end = pending.find("\n\n"); end != std::string::npos;
                 end = pending.find("\n\n")) {
                if (!std::string_view(pending).starts_with("data: ")) {
                    return false;
                }
                frames.push_back(mcp::parse_message(
                    std::string_view(pending).substr(6, end - 6)));
                pending.erase(0, end + 2);
                if (frames.size() == 1) {
                    frame_read.release();
                }
            }
            return true;
        };
        const auto response = connection.send(streamed);
        if (!response || response->status != 200 ||
            !response->get_header_value("Content-Type")
                 .starts_with("text/event-stream") ||
            !pending.empty() || frames.size() != 3 ||
            frames[0].at("params").at("progressToken") !=
                (modern ? mcp::Json("measurement") : mcp::Json(19)) ||
            frames[0].at("params").at("progress") != 0 ||
            frames[1].at("params").at("progress") != 2 ||
            frames[2].at("id") != 2 ||
            frames[2].at("result").at("structuredContent") !=
                (modern ? mcp::Json(42) : mcp::Json{{"value", 42}})) {
            throw std::runtime_error(
                "Progress was not delivered incrementally");
        }
        const auto plain = connection.send(request(modern, "measure", false));
        if (!plain || plain->status != 200 ||
            !plain->get_header_value("Content-Type")
                 .starts_with("application/json")) {
            throw std::runtime_error(
                "A request without a progress token changed transport");
        }
    }

    for (const auto version : {mcp::ProtocolVersion::v2025_11_25,
                               mcp::ProtocolVersion::v2026_07_28}) {
        mcp::HttpClientTransport transport(connection);
        mcp::Client client(transport.transport());
        (void)client.connect(version, "progress-test", "1");
        std::vector<mcp::ProgressUpdate> updates;
        const auto response = client.call_dynamic(
            "measure", mcp::Json::object(),
            mcp::call_args::OnProgress{[&](const mcp::ProgressUpdate &update) {
                updates.push_back(update);
                if (updates.size() == 1) {
                    frame_read.release();
                }
            }});
        if (updates.size() != 2 || updates[0].progress != 0 ||
            updates[0].total != 2 || updates[0].message != "starting" ||
            updates[1].progress != 2 ||
            response.at("structuredContent") !=
                (version == mcp::ProtocolVersion::v2026_07_28
                     ? mcp::Json(42)
                     : mcp::Json{{"value", 42}})) {
            throw std::runtime_error(
                "The C++ client did not deliver progress inline");
        }
    }

    auto interrupted = request(true, "cancel_progress", true);
    interrupted.content_receiver = [](const char *, std::size_t, std::size_t,
                                      std::size_t) { return false; };
    auto cancellation = stopped.get_future();
    const auto aborted = connection.send(interrupted);
    if (aborted || cancellation.wait_for(4s) != std::future_status::ready ||
        !cancellation.get()) {
        throw std::runtime_error(
            "The disconnected progress stream did not request stop");
    }
}

void test_http_legacy_resource_subscriptions() {
    using namespace std::chrono_literals;
    auto server = std::make_shared<mcp::Server>("legacy-subscriptions", "1");
    server->enable_subscriptions();
    const auto read = [](const mcp::RequestContext &) {
        return std::vector<mcp::ResourceContents>{};
    };
    server->add_resource({.uri = "test://private", .name = "Private"}, read,
                         {"private:read"});
    server->add_resource({.uri = "test://marker", .name = "Marker"}, read);
    httplib::Server http;
    mcp::HttpOptions options;
    options.authenticate =
        [](const httplib::Request &request) -> std::optional<mcp::AuthContext> {
        if (request.get_header_value("Authorization") == "Bearer alice") {
            return mcp::AuthContext{.subject = "alice", .issuer = "test",
                                    .scopes = {"private:read"}};
        }
        if (request.get_header_value("Authorization") == "Bearer bob") {
            return mcp::AuthContext{.subject = "bob", .issuer = "test"};
        }
        return std::nullopt;
    };
    mcp::HttpTransport(server, std::move(options)).mount(http);
    const auto port = http.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        throw std::runtime_error("Could not bind legacy subscriptions listener");
    }
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback stop_listener(stop, [&] { http.stop(); });
        http.listen_after_bind();
    });
    httplib::Client client("127.0.0.1", port);
    client.set_read_timeout(5s);
    const auto initialize = [&](std::string token) {
        httplib::Headers headers{
            {"Accept", "application/json, text/event-stream"},
            {"Authorization", "Bearer " + token}};
        const auto result = client.Post(
            "/mcp", headers,
            R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"test","version":"1"}}})",
            "application/json");
        if (!result || result->status != 200 ||
            !mcp::parse_message(result->body).at("result").at("capabilities")
                 .at("resources").value("subscribe", false)) {
            throw std::runtime_error("Legacy subscription capability missing");
        }
        headers.emplace("Mcp-Session-Id", result->get_header_value("Mcp-Session-Id"));
        const auto ready = client.Post(
            "/mcp", headers,
            R"({"jsonrpc":"2.0","method":"notifications/initialized"})",
            "application/json");
        if (!ready || ready->status != 202) {
            throw std::runtime_error("Legacy subscription session is not ready");
        }
        return headers;
    };
    const auto alice = initialize("alice");
    const auto bob = initialize("bob");
    auto stolen = alice;
    stolen.erase("Authorization");
    stolen.emplace("Authorization", "Bearer bob");
    const auto foreign = client.Get("/mcp", stolen);
    if (!foreign || foreign->status != 404) {
        throw std::runtime_error("Legacy subscription stream leaked across identities");
    }
    const auto change = [&](const httplib::Headers &headers, const char *method,
                            const char *uri, bool allowed = true) {
        const auto reply = client.Post(
            "/mcp", headers,
            mcp::Json{{"jsonrpc", "2.0"}, {"id", 2}, {"method", method},
                      {"params", {{"uri", uri}}}}.dump(),
            "application/json");
        if (!reply || reply->status != 200 ||
            mcp::parse_message(reply->body).contains("result") != allowed) {
            throw std::runtime_error("Unexpected legacy subscription result");
        }
    };
    change(bob, "resources/subscribe", "test://private", false);
    change(alice, "resources/subscribe", "test://private");
    change(alice, "resources/subscribe", "test://marker");
    std::binary_semaphore first(0);
    std::binary_semaphore second(0);
    auto stream = std::async(std::launch::async, [&] {
        httplib::Client reader("127.0.0.1", port);
        reader.set_read_timeout(5s);
        std::vector<mcp::Json> frames;
        std::string pending;
        const auto result = reader.Get(
            "/mcp", alice, [&](const char *bytes, std::size_t size) {
                pending.append(bytes, size);
                for (auto end = pending.find("\n\n"); end != std::string::npos;
                     end = pending.find("\n\n")) {
                    if (pending.starts_with("data: ")) {
                        frames.push_back(mcp::parse_message(
                            std::string_view(pending).substr(6, end - 6)));
                        if (frames.size() == 1) first.release();
                        if (frames.size() == 2) second.release();
                    }
                    pending.erase(0, end + 2);
                }
                return true;
            });
        if (!result || result->status != 200) {
            throw std::runtime_error("Could not consume legacy subscription SSE");
        }
        return frames;
    });
    struct CloseStreams {
        mcp::Server &server;
        ~CloseStreams() { server.close_subscriptions(); }
    } close_streams{*server};
    server->notify_resource_updated("test://private");
    if (!first.try_acquire_for(3s)) {
        throw std::runtime_error("Legacy subscription update was lost");
    }
    change(alice, "resources/unsubscribe", "test://private");
    server->notify_resource_updated("test://private");
    server->notify_resource_updated("test://marker");
    if (!second.try_acquire_for(3s)) {
        throw std::runtime_error("Legacy subscription marker was lost");
    }
    const auto removed = client.Delete("/mcp", alice);
    if (!removed || removed->status != 204 || stream.wait_for(3s) !=
                                                     std::future_status::ready) {
        throw std::runtime_error("Deleting the legacy session did not close SSE");
    }
    const auto frames = stream.get();
    if (frames.size() != 2 ||
        frames.front().at("method") != "notifications/resources/updated" ||
        frames.front().at("params") != mcp::Json{{"uri", "test://private"}} ||
        frames.back().at("params") != mcp::Json{{"uri", "test://marker"}}) {
        throw std::runtime_error("Unexpected legacy subscription frames");
    }

    httplib::Client authenticated("127.0.0.1", port);
    authenticated.set_read_timeout(5s);
    authenticated.set_default_headers({{"Authorization", "Bearer alice"}});
    mcp::HttpClientTransport transport(authenticated);
    mcp::Client subscriber(transport.transport());
    (void)subscriber.initialize("legacy-cpp-listener", "1");
    subscriber.subscribe_resource("test://marker", mcp::call_args::Timeout{3s});
    subscriber.subscribe_resource("test://private");
    subscriber.unsubscribe_resource("test://marker");
    server->notify_resource_updated("test://marker");
    server->notify_resource_updated("test://private");
    std::stop_source stop;
    std::vector<std::string> updates;
    const auto end = subscriber.listen_resource_updates(
        [&](const mcp::ResourceUpdated &update) {
            updates.push_back(update.uri);
            stop.request_stop();
        },
        mcp::call_args::Timeout{3s}, mcp::call_args::StopToken{stop.get_token()});
    if (end != mcp::SubscriptionEnd::stopped ||
        updates != std::vector<std::string>{"test://private"}) {
        throw std::runtime_error("C++ client did not handle legacy resource updates");
    }
    subscriber.unsubscribe_resource("test://private");
}

void test_http_subscriptions() {
    using namespace std::chrono_literals;
    auto server = std::make_shared<mcp::Server>("subscriptions", "1");
    server->enable_subscriptions(mcp::subscription_args::MaxActive{2});
    const auto read = [](const mcp::RequestContext &) {
        return std::vector<mcp::ResourceContents>{};
    };
    server->add_resource({.uri = "test://private", .name = "Private"}, read,
                         {"private:read"});
    server->add_resource({.uri = "test://host-only", .name = "Host policy"},
                         read);
    httplib::Server http;
    mcp::HttpOptions options;
    options.authenticate =
        [](const httplib::Request &request) -> std::optional<mcp::AuthContext> {
        const auto credential = request.get_header_value("Authorization");
        if (credential == "Bearer alice") {
            return mcp::AuthContext{.subject = "alice",
                                    .issuer = "test",
                                    .scopes = {"private:read"}};
        }
        if (credential == "Bearer bob") {
            return mcp::AuthContext{.subject = "bob", .issuer = "test"};
        }
        return std::nullopt;
    };
    std::atomic_bool allow_resource = true;
    std::atomic_bool allow_alice_stream = true;
    options.max_in_flight_requests = 3;
    options.subscription_identity_active = [&](const mcp::AuthContext &auth) {
        return auth.subject != "alice" || allow_alice_stream.load();
    };
    options.authorize = [&](const mcp::AuthContext &, const mcp::Json &message) {
        if (message.at("method") == "resources/read") {
            return allow_resource.load() &&
                   message.at("params").at("uri") != "test://host-only";
        }
        return true;
    };
    mcp::HttpTransport(server, std::move(options)).mount(http);
    const auto port = http.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        throw std::runtime_error("Could not bind subscriptions listener");
    }
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback stop_listener(stop, [&] { http.stop(); });
        http.listen_after_bind();
    });
    const auto make_request = [](std::string_view principal, int id) {
        httplib::Request request;
        request.method = "POST";
        request.path = "/mcp";
        request.headers = {
            {"Content-Type", "application/json"},
            {"Accept", "application/json, text/event-stream"},
            {"MCP-Protocol-Version", "2026-07-28"},
            {"Mcp-Method", "subscriptions/listen"},
            {"Authorization", "Bearer " + std::string(principal)}};
        request.body =
            mcp::Json{
                {"jsonrpc", "2.0"},
                {"id", id},
                {"method", "subscriptions/listen"},
                {"params",
                 {{"_meta",
                   {{"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
                    {"io.modelcontextprotocol/clientCapabilities",
                     mcp::Json::object()}}},
                  {"notifications",
                   {{"toolsListChanged", true},
                    {"promptsListChanged", true},
                    {"resourceSubscriptions",
                     {"test://private", "test://host-only"}}}}}}}
                .dump();
        return request;
    };
    struct Readiness {
        std::binary_semaphore acknowledged{0};
        std::binary_semaphore events{0};
        std::binary_semaphore marker{0};
        std::binary_semaphore after_revocation{0};
    } alice_ready, bob_ready;
    const auto listen = [&](std::string_view principal, int id,
                            std::size_t count, Readiness &ready) {
        httplib::Client client("127.0.0.1", port);
        client.set_read_timeout(5s);
        auto request = make_request(principal, id);
        std::vector<mcp::Json> frames;
        std::string pending;
        request.content_receiver = [&](const char *bytes, std::size_t size,
                                       std::size_t, std::size_t) {
            pending.append(bytes, size);
            for (auto end = pending.find("\n\n"); end != std::string::npos;
                 end = pending.find("\n\n")) {
                if (!std::string_view(pending).starts_with("data: ")) {
                    return false;
                }
                frames.push_back(mcp::parse_message(
                    std::string_view(pending).substr(6, end - 6)));
                pending.erase(0, end + 2);
                if (frames.size() == 1) {
                    ready.acknowledged.release();
                }
                if (frames.size() == count) {
                    ready.events.release();
                } else if (frames.size() == count + 1) {
                    ready.marker.release();
                } else if (frames.size() == count + 2) {
                    ready.after_revocation.release();
                }
            }
            return true;
        };
        const auto response = client.send(request);
        if (!response || response->status != 200 ||
            !response->get_header_value("Content-Type")
                 .starts_with("text/event-stream")) {
            throw std::runtime_error(
                "Subscription did not produce an SSE response");
        }
        return frames;
    };
    auto alice = std::async(std::launch::async, listen, "alice", 21, 3,
                            std::ref(alice_ready));
    auto bob = std::async(std::launch::async, listen, "bob", 22, 2,
                          std::ref(bob_ready));
    struct CloseStreams {
        mcp::Server &server;
        ~CloseStreams() { server.close_subscriptions(); }
    } close_streams{*server};
    if (!alice_ready.acknowledged.try_acquire_for(3s) ||
        !bob_ready.acknowledged.try_acquire_for(3s)) {
        throw std::runtime_error(
            "Both subscriptions must acknowledge before publishing");
    }
    httplib::Client third("127.0.0.1", port);
    third.set_read_timeout(3s);
    const auto over_capacity = third.send(make_request("alice", 23));
    if (!over_capacity || over_capacity->status != 503) {
        throw std::runtime_error("Subscription capacity was not enforced");
    }
    third.set_default_headers({{"Authorization", "Bearer bob"}});
    mcp::HttpClientTransport control(third);
    mcp::Client caller(control.transport());
    (void)caller.connect_auto("subscription-admission", "1");
    (void)caller.list_tools();

    server->notify_prompts_changed();
    server->notify_resources_changed();
    server->notify_resource_updated("test://host-only");
    server->notify_resource_updated("test://private");
    server->notify_tools_changed();
    if (!alice_ready.events.try_acquire_for(3s) ||
        !bob_ready.events.try_acquire_for(3s)) {
        throw std::runtime_error(
            "Authorized subscribers did not receive their events");
    }
    allow_resource.store(false);
    server->notify_resource_updated("test://private");
    server->notify_tools_changed();
    if (!alice_ready.marker.try_acquire_for(3s) ||
        !bob_ready.marker.try_acquire_for(3s)) {
        throw std::runtime_error("Revoking a resource blocked unrelated notifications");
    }

    allow_alice_stream.store(false);
    if (alice.wait_for(3s) != std::future_status::ready) {
        throw std::runtime_error("Idle subscription ignored identity revocation");
    }
    server->notify_tools_changed();
    if (!bob_ready.after_revocation.try_acquire_for(3s)) {
        throw std::runtime_error("Stream revocation did not isolate the affected identity");
    }
    server->close_subscriptions();
    const auto check = [](const std::vector<mcp::Json> &frames, int id,
                          bool private_access) {
        const auto &ack = frames.at(0).at("params");
        const auto &filter = ack.at("notifications");
        constexpr auto key = "io.modelcontextprotocol/subscriptionId";
        if (frames.at(0).at("method") !=
                "notifications/subscriptions/acknowledged" ||
            filter.value("toolsListChanged", false) != true ||
            filter.contains("promptsListChanged") ||
            filter.contains("resourceSubscriptions") != private_access ||
            (private_access && filter.at("resourceSubscriptions") !=
                                   mcp::Json::array({"test://private"})) ||
            frames.size() != 5) {
            throw std::runtime_error(
                "Subscription accepted or delivered unauthorized events");
        }
        for (const auto &frame : frames) {
            const auto &payload = frame.contains("params") ? frame.at("params")
                                                           : frame.at("result");
            if (payload.at("_meta").at(key) != id) {
                throw std::runtime_error(
                    "Subscription ID changed across frames");
            }
        }
        const auto resource_events = std::ranges::count_if(
            frames, [](const mcp::Json &frame) {
                return frame.value("method", "") == "notifications/resources/updated";
            });
        if (resource_events != (private_access ? 1 : 0)) {
            throw std::runtime_error("A resource update escaped the current policy");
        }
        if (frames.at(frames.size() - 2).at("method") !=
                "notifications/tools/list_changed" ||
            frames.back().at("id") != id ||
            frames.back().at("result").at("resultType") != "complete" ||
            (private_access &&
             (frames.at(1).at("method") != "notifications/resources/updated" ||
              frames.at(1).at("params").at("uri") != "test://private"))) {
            throw std::runtime_error(
                "Subscription did not close with the expected ordered result");
        }
    };
    check(alice.get(), 21, true);
    check(bob.get(), 22, false);
}

void test_http_legacy_reconnect_limit() {
    using namespace std::chrono_literals;
    httplib::Server http;
    std::atomic<unsigned> calls = 0;
    std::atomic<unsigned> reconnects = 0;
    std::atomic<bool> correct_cursor = true;
    http.Post("/mcp", [&](const httplib::Request &incoming,
                          httplib::Response &response) {
        const auto message = mcp::Json::parse(incoming.body);
        if (message.at("method") == "initialize") {
            response.set_header("Mcp-Session-Id", "legacy-session");
            response.set_content(mcp::Json{
                {"jsonrpc", "2.0"}, {"id", message.at("id")},
                {"result", {{"protocolVersion", "2025-11-25"},
                            {"serverInfo", {{"name", "fixture"}, {"version", "1"}}},
                            {"capabilities", {{"tools", mcp::Json::object()}}}}}}.dump(),
                "application/json");
        } else if (message.at("method") == "notifications/initialized") {
            response.status = 202;
        } else {
            ++calls;
            response.set_content("id: first\nretry: 0\ndata: \n\n",
                                 "text/event-stream");
        }
    });
    http.Get("/mcp", [&](const httplib::Request &incoming,
                         httplib::Response &response) {
        ++reconnects;
        correct_cursor = incoming.get_header_value("Last-Event-ID") == "first" &&
                         incoming.get_header_value("Mcp-Session-Id") == "legacy-session";
        response.set_content("id: second\nretry: 0\ndata: \n\n",
                             "text/event-stream");
    });
    const auto port = http.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        throw std::runtime_error("Could not bind the SSE reconnection fixture");
    }
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback stop_listener(stop, [&] { http.stop(); });
        http.listen_after_bind();
    });
    httplib::Client connection("127.0.0.1", port);
    mcp::HttpClientTransport transport(connection, {.max_legacy_stream_reconnects = 1});
    mcp::Client client(transport.transport());
    (void)client.initialize("retry-fixture", "1");
    bool failed = false;
    try {
        (void)client.call_dynamic("work", mcp::Json::object(),
                                  mcp::call_args::Timeout{3s});
    } catch (const mcp::CallError &) {
        failed = true;
    }
    if (!failed || calls != 1 || reconnects != 1 || !correct_cursor) {
        throw std::runtime_error("SSE reconnection replayed POST or exceeded its bound");
    }
}

void test_http_legacy_reverse_input(bool listen_get) {
    using namespace std::chrono_literals;
    auto server = std::make_shared<mcp::Server>("reverse-input", "1");
    server->add_tool("confirm", "", mcp::arguments(),
                     [](const mcp::RequestContext &context) {
                         if (!context.input_responses) {
                             const mcp::Json schema{{"type", "object"},
                                 {"properties", {{"ok", {{"type", "boolean"}}}}}};
                             return mcp::ToolResult::input_required(
                                 {mcp::FormElicitation{"approval", "Continue?", schema}});
                         }
                         return mcp::ToolResult::text("Completed");
                     });
    httplib::Server http;
    mcp::HttpTransport transport(server, {
        .authenticate = [](const httplib::Request &request)
            -> std::optional<mcp::AuthContext> {
            const auto token = request.get_header_value("Authorization");
            if (token == "Bearer alice" || token == "Bearer expiring") {
                mcp::AuthContext identity{.subject = "alice", .issuer = "fixture",
                                           .scopes = {"write"}};
                if (token == "Bearer expiring") {
                    identity.expires_at = std::chrono::system_clock::now() + 500ms;
                }
                return identity;
            }
            if (token == "Bearer limited" || token == "Bearer bob") {
                return mcp::AuthContext{
                    .subject = token == "Bearer limited" ? "alice" : "bob",
                    .issuer = "fixture"};
            }
            return std::nullopt;
        },
        .legacy_input_timeout = 3s,
        .max_in_flight_requests = 1});
    transport.mount(http);
    const auto port = http.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        throw std::runtime_error("Could not bind the reverse-input listener");
    }
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback stop_listener(stop, [&] { http.stop(); });
        http.listen_after_bind();
    });
    httplib::Client caller("127.0.0.1", port);
    httplib::Client replies("127.0.0.1", port);
    caller.set_read_timeout(5s);
    replies.set_read_timeout(5s);
    httplib::Headers headers{{"Accept", "application/json, text/event-stream"},
                             {"Authorization", "Bearer alice"}};
    const auto initialized = caller.Post(
        "/mcp", headers,
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{"elicitation":{"form":{}}},"clientInfo":{"name":"test","version":"1"}}})",
        "application/json");
    if (!initialized || initialized->status != 200 ||
        !initialized->has_header("Mcp-Session-Id")) {
        throw std::runtime_error("Reverse-input session did not initialize");
    }
    const auto session = initialized->get_header_value("Mcp-Session-Id");
    headers.emplace("Mcp-Session-Id", session);
    const auto ready = caller.Post(
        "/mcp", headers, R"({"jsonrpc":"2.0","method":"notifications/initialized"})",
        "application/json");
    if (!ready || ready->status != 202) {
        throw std::runtime_error("Reverse-input session did not become ready");
    }
    httplib::Request call;
    call.method = "POST";
    call.path = "/mcp";
    call.headers = headers;
    call.set_header("Content-Type", "application/json");
    call.body = R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"confirm"}})";
    std::string frames;
    bool verified = false;
    call.content_receiver = [&](const char *data, std::size_t size, auto, auto) {
        frames.append(data, size);
        const auto end = frames.find("\n\n");
        if (!verified && end != std::string::npos) {
            const auto input = mcp::Json::parse(frames.substr(6, end - 6));
            const auto answer = mcp::Json{
                {"jsonrpc", "2.0"}, {"id", input.at("id")},
                {"result", {{"action", "accept"}, {"content", {{"ok", true}}}}}}.dump();
            const auto respond = [&](std::string token, std::string response_session) {
                return replies.Post("/mcp",
                    {{"Authorization", std::move(token)},
                     {"Mcp-Session-Id", std::move(response_session)},
                     {"Accept", "application/json, text/event-stream"}},
                    answer, "application/json");
            };
            const auto foreign = respond("Bearer bob", session);
            const auto wrong_session = respond("Bearer alice", "unknown");
            const auto reduced = respond("Bearer limited", session);
            const auto allowed = respond("Bearer alice", session);
            verified = input.at("method") == "elicitation/create" &&
                foreign && foreign->status == 404 &&
                wrong_session && wrong_session->status == 404 &&
                reduced && reduced->status == 403 &&
                allowed && allowed->status == 202;
            return verified;
        }
        return true;
    };
    const auto response = caller.send(call);
    if (!response || response->status != 200 || !verified ||
        !frames.contains("Completed")) {
        throw std::runtime_error("HTTP reverse input failed session or scope isolation");
    }
    if (!listen_get) {
        call.headers.erase("Authorization");
        call.set_header("Authorization", "Bearer expiring");
        std::string expired_frames;
        bool rejected = false;
        call.content_receiver = [&](const char *data, std::size_t size, auto, auto) {
            expired_frames.append(data, size);
            if (!rejected && expired_frames.find("\n\n") != std::string::npos) {
                const auto id = mcp::Json::parse(
                    expired_frames.substr(6, expired_frames.find("\n\n") - 6)).at("id");
                std::this_thread::sleep_for(600ms);
                const auto stale = replies.Post(
                    "/mcp", headers,
                    mcp::Json{{"jsonrpc", "2.0"}, {"id", id},
                              {"result", {{"action", "accept"},
                                          {"content", {{"ok", true}}}}}}.dump(),
                    "application/json");
                rejected = stale && stale->status == 404;
                return rejected;
            }
            return true;
        };
        const auto expired_response = caller.send(call);
        if (!expired_response || !rejected || expired_frames.contains("Completed")) {
            throw std::runtime_error("Expired request resumed with a fresh credential");
        }
    }
    unsigned connections = 0;
    mcp::HttpClientTransport client_transport([&] {
        ++connections;
        auto http_client = std::make_unique<httplib::Client>("127.0.0.1", port);
        http_client->set_default_headers({{"Authorization", "Bearer alice"}});
        http_client->set_read_timeout(5s);
        return http_client;
    }, {.legacy_input_get_stream = listen_get});
    mcp::Client client(client_transport.transport());
    unsigned callbacks = 0;
    client.set_legacy_input_handlers({
        .on_elicitation = [&](const mcp::FormElicitation &) {
            ++callbacks;
            return mcp::ElicitationAnswer{mcp::ElicitationAnswer::Action::Accept,
                                          mcp::Json{{"ok", true}}};
        }});
    (void)client.initialize("reverse-http-client", "1");
    const auto result = client.call_dynamic("confirm", mcp::Json::object(),
                                            mcp::call_args::Timeout{4s});
    if (callbacks != 1 || connections != (listen_get ? 3U : 2U) ||
        result.at("content").at(0).at("text") != "Completed") {
        throw std::runtime_error("C++ HTTP client did not answer on a separate connection");
    }
}

void test_http_catalog_routing_cache() {
    httplib::Server http;
    std::atomic<unsigned> pages = 0;
    http.Post("/mcp", [&](const httplib::Request &request,
                          httplib::Response &response) {
        const auto envelope = mcp::Json::parse(request.body);
        mcp::Json result{{"resultType", "complete"}};
        if (envelope.at("method") == "server/discover") {
            result["supportedVersions"] = {"2026-07-28"};
            result["capabilities"] = {{"tools", mcp::Json::object()}};
        } else {
            const auto page = ++pages;
            const auto *name = page == 1 ? "cached" : "untrusted";
            result["tools"] = mcp::Json::array(
                {{{"name", name}, {"inputSchema", {{"type", "object"}}}}});
            if (page == 2) {
                result["nextCursor"] = 42;
            } else if (page == 1) {
                result["nextCursor"] = "page-two";
            }
        }
        response.set_content(mcp::Json{{"jsonrpc", "2.0"},
                                       {"id", envelope.at("id")},
                                       {"result", std::move(result)}}.dump(),
                             "application/json");
    });
    const auto port = http.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        throw std::runtime_error("Could not bind the catalog test listener");
    }
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback stop_listener(stop, [&] { http.stop(); });
        http.listen_after_bind();
    });
    httplib::Client connection("127.0.0.1", port);
    mcp::HttpClientTransport remote(connection, {.max_tool_catalog_bytes = 80});
    auto transport = remote.transport();
    mcp::Client client(remote.transport());
    (void)client.connect_auto("catalog-cache-test", "1");
    const auto first = client.list_tools();
    bool rejected = false;
    try {
        (void)client.list_tools(first.next_cursor);
    } catch (const mcp::CallError &error) {
        rejected = error.kind() == mcp::CallError::Kind::invalid_result;
    }
    if (!rejected || transport.needs_tool_schema("cached") ||
        !transport.needs_tool_schema("untrusted")) {
        throw std::runtime_error("Invalid page changed the HTTP routing cache");
    }
    bool oversized = false;
    try {
        (void)client.list_tools(first.next_cursor);
    } catch (const mcp::CallError &error) {
        oversized = error.kind() == mcp::CallError::Kind::invalid_result &&
                    std::string_view(error.what()).find("catalog exceeds") !=
                        std::string_view::npos;
    }
    if (!oversized || transport.needs_tool_schema("cached") ||
        !transport.needs_tool_schema("untrusted")) {
        throw std::runtime_error("Oversized catalog changed the HTTP routing cache");
    }
    (void)client.list_tools();
    if (!transport.needs_tool_schema("cached") ||
        transport.needs_tool_schema("untrusted")) {
        throw std::runtime_error("Fresh catalog did not reset the routing budget");
    }
}

void test_http_catalog_request_context() {
    httplib::Server http;
    std::atomic<unsigned> catalogs = 0;
    http.Post("/mcp", [&](const httplib::Request &request,
                          httplib::Response &response) {
        const auto message = mcp::Json::parse(request.body);
        const auto &method = message.at("method");
        const auto &meta = message.at("params").at("_meta");
        const auto &caps = meta.at("io.modelcontextprotocol/clientCapabilities");
        const auto workspace = meta.value("example.test/workspace", "a");
        const auto suffix = caps.contains("roots") ? "roots" : "plain";
        const auto parameter = workspace + "-" + suffix;
        mcp::Json result{{"resultType", "complete"}};
        if (method == "server/discover") {
            result["supportedVersions"] = {"2026-07-28"};
            result["capabilities"] = {{"tools", mcp::Json::object()}};
        } else if (method == "tools/list") {
            ++catalogs;
            const mcp::Json property{{"type", "string"},
                                     {"x-mcp-header", parameter}};
            const mcp::Json schema{{"type", "object"},
                                   {"properties", {{"value", property}}}};
            result["tools"] = mcp::Json::array(
                {{{"name", "example"}, {"inputSchema", schema}}});
        } else {
            const bool correct =
                request.get_header_value("Mcp-Param-" + parameter) == "value";
            result["content"] = mcp::Json::array();
            result["structuredContent"] = correct;
        }
        response.set_content(mcp::Json{{"jsonrpc", "2.0"},
                                       {"id", message.at("id")},
                                       {"result", std::move(result)}}.dump(),
                             "application/json");
    });
    const auto port = http.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        throw std::runtime_error("Could not bind the contextual catalog listener");
    }
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback stop_listener(stop, [&] { http.stop(); });
        http.listen_after_bind();
    });
    httplib::Client connection("127.0.0.1", port);
    mcp::HttpClientTransport remote(connection);
    mcp::Client client(remote.transport());
    (void)client.connect_auto("catalog-context-test", "1");
    const auto call = [&](const mcp::CallOptions &options, unsigned expected) {
        const auto result =
            client.call_dynamic("example", {{"value", "value"}}, options);
        if (result.at("structuredContent") != true || catalogs != expected) {
            throw std::runtime_error("HTTP tool headers used the wrong catalog context");
        }
    };
    call({}, 1);
    const mcp::Json workspace{{"example.test/workspace", "b"}};
    call({.metadata = workspace}, 2);
    call({.metadata = workspace}, 2);
    call({.metadata = workspace,
          .request_capabilities = mcp::Json{{"roots", mcp::Json::object()}}}, 3);
    call({}, 4);
}

void test_cpp_subscription_client() {
    using namespace std::chrono_literals;
    auto server = std::make_shared<mcp::Server>("subscription-client", "1");
    server->enable_subscriptions();
    httplib::Server http;
    mcp::HttpTransport(server, mcp::http_args::InsecureLocalDevelopment{})
        .mount(http);
    const auto port = http.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        throw std::runtime_error(
            "Could not bind the typed subscription listener");
    }
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback stop_listener(stop, [&] { http.stop(); });
        http.listen_after_bind();
    });

    const auto connection = [&] {
        auto result = std::make_unique<httplib::Client>("127.0.0.1", port);
        result->set_read_timeout(5s);
        return result;
    };
    auto cancelled_http = connection();
    mcp::HttpClientTransport cancelled_transport(*cancelled_http);
    mcp::Client cancelled(cancelled_transport.transport());
    (void)cancelled.connect_auto("cancelled-subscription", "1");
    std::stop_source stopping;
    const auto stopped = cancelled.listen(
        {.tools_list_changed = true},
        [&](const mcp::SubscriptionEvent &event) {
            if (std::holds_alternative<mcp::SubscriptionAcknowledged>(event)) {
                stopping.request_stop();
            }
        },
        mcp::call_args::StopToken{stopping.get_token()});
    if (stopped != mcp::SubscriptionEnd::stopped ||
        !cancelled.list_tools().tools.empty()) {
        throw std::runtime_error(
            "Subscription cancellation did not leave HTTP reusable");
    }

    std::binary_semaphore acknowledged{0};
    std::binary_semaphore received{0};
    constexpr unsigned total_events = 12;
    auto subscribed = std::async(std::launch::async, [&] {
        auto active_http = connection();
        mcp::HttpClientTransport transport(*active_http,
                                           {.max_body_bytes = 1024});
        mcp::Client client(transport.transport());
        (void)client.connect_auto("typed-subscription", "1");
        unsigned events = 0;
        const auto end = client.listen(
            {.tools_list_changed = true, .prompts_list_changed = true},
            [&](const mcp::SubscriptionEvent &event) {
                if (const auto *ack =
                        std::get_if<mcp::SubscriptionAcknowledged>(&event)) {
                    if (!ack->honored.tools_list_changed ||
                        ack->honored.prompts_list_changed) {
                        throw std::runtime_error(
                            "Unexpected acknowledged filter");
                    }
                    acknowledged.release();
                } else if (std::holds_alternative<mcp::ToolsListChanged>(
                               event)) {
                    if (++events == total_events) {
                        received.release();
                    }
                }
            });
        return end == mcp::SubscriptionEnd::complete && events == total_events;
    });
    struct CloseStreams {
        mcp::Server &server;
        ~CloseStreams() { server.close_subscriptions(); }
    } close_streams{*server};
    if (!acknowledged.try_acquire_for(3s)) {
        throw std::runtime_error(
            "Typed subscription never received an acknowledgment");
    }
    for (unsigned n = 0; n < total_events; ++n) {
        server->notify_tools_changed();
    }
    if (!received.try_acquire_for(3s)) {
        throw std::runtime_error("Subscription did not deliver more than one "
                                 "body's worth of events");
    }
    server->close_subscriptions();
    if (!subscribed.get()) {
        throw std::runtime_error("Typed subscription did not close gracefully");
    }
}

} // namespace

int main(int argc, char **argv) {
    using namespace std::chrono_literals;
    try {
        constexpr std::pair<std::string_view, void (*)()> oauth_scenarios[] = {
            {"oauth_metadata_discovery", test_oauth_metadata_discovery},
            {"oauth_code_flow", test_oauth_code_flow},
            {"oauth_client_registration", test_oauth_client_registration},
        };
        if (argc > 1) {
            constexpr std::pair<std::string_view, void (*)()> scenarios[] = {
                {"finite_event_stream", test_finite_event_stream},
                {"client_context", test_http_client_context},
                {"initialized_observer", test_http_initialized_observer},
                {"incremental_progress", test_incremental_progress},
                {"server_response_budget", test_server_response_budget},
                {"post_admission", test_http_post_admission},
                {"subscriptions", test_http_subscriptions},
                {"legacy_resource_subscriptions", test_http_legacy_resource_subscriptions},
                {"cpp_subscription_client", test_cpp_subscription_client},
                {"catalog_routing_cache", test_http_catalog_routing_cache},
                {"catalog_request_context", test_http_catalog_request_context},
                {"legacy_reverse_input", [] { test_http_legacy_reverse_input(false); }},
                {"legacy_reverse_input_stream", [] { test_http_legacy_reverse_input(true); }},
                {"legacy_reconnect_limit", test_http_legacy_reconnect_limit},
            };
            const std::string_view requested = argv[1];
            if (requested == "sse") {
                int passes = 1;
                if (argc == 3) {
                    const std::string_view count = argv[2];
                    const auto end = count.data() + count.size();
                    const auto parsed = std::from_chars(count.data(), end, passes);
                    if (parsed.ec != std::errc{} || parsed.ptr != end || passes < 1) {
                        throw std::invalid_argument("Expected a positive SSE pass count");
                    }
                } else if (argc != 2) {
                    throw std::invalid_argument("Usage: mcp_http_session_tests sse [passes]");
                }
                for (int pass = 0; pass < passes; ++pass) {
                    for (const auto &[name, run] : scenarios) {
                        std::cerr << "SSE pass " << pass + 1 << ": " << name << '\n';
                        run();
                    }
                }
                return 0;
            }
            if (argc != 2) {
                throw std::invalid_argument("Expected a single HTTP test scenario");
            }
            for (const auto &[name, run] : scenarios) {
                if (name == requested) {
                    run();
                    return 0;
                }
            }
            for (const auto &[name, run] : oauth_scenarios) {
                if (name == requested) {
                    run();
                    return 0;
                }
            }
            throw std::invalid_argument("Unknown HTTP test scenario");
        }
        for (const auto &scenario : oauth_scenarios) {
            scenario.second();
        }
        auto server = std::make_shared<mcp::Server>("session-ttl", "1");
        server->add_tool<AsyncNumber>(
            [](AsyncInput input) { return input.value + 1; });
        httplib::Server plaintext;
        bool rejected_plaintext = false;
        try {
            mcp::HttpTransport(
                server, mcp::http_args::Remote{},
                mcp::http_args::AllowedHosts{"localhost"},
                mcp::http_args::DirectTls{},
                mcp::http_args::Authenticate{[](const httplib::Request &) {
                    return std::optional<mcp::AuthContext>{};
                }})
                .mount(plaintext);
        } catch (const std::invalid_argument &) {
            rejected_plaintext = true;
        }
        if (!rejected_plaintext) {
            throw std::runtime_error(
                "Direct TLS accepted a plaintext listener");
        }
        const auto routed_schema = mcp::Json::parse(R"({
            "type":"object","properties":{
                "context":{"type":"object","properties":{"region":{"type":"string","x-mcp-header":"Region"}}},
                "enabled":{"type":"boolean","x-mcp-header":"Enabled"},
                "index":{"type":"integer","x-mcp-header":"Index"}
            }})");
        std::atomic<int> routed_calls = 0;
        server->add_raw_tool("routed", "", routed_schema,
                             [&](const mcp::Json &) {
                                 ++routed_calls;
                                 return mcp::ToolResult::text("ok");
                             });
        auto duplicate_header = routed_schema;
        duplicate_header["properties"]["index"]["x-mcp-header"] = "REGION";
        server->add_raw_tool(
            "duplicate_header", "", duplicate_header,
            [](const mcp::Json &) { return mcp::ToolResult::text("invalid"); });
        auto ambiguous_header = routed_schema;
        ambiguous_header["allOf"] = mcp::Json::array({routed_schema});
        server->add_raw_tool(
            "ambiguous_header", "", ambiguous_header,
            [](const mcp::Json &) { return mcp::ToolResult::text("invalid"); });
        server->tool("bad_text", mcp::args(), [] {
            return mcp::ToolResult::text(std::string(1, char(0xff)));
        });
        server->tool("slow", mcp::args(), [] {
            std::this_thread::sleep_for(1100ms);
            return 42;
        });
        std::promise<void> started;
        std::promise<bool> stopped;
        server->add_tool("await_disconnect", "", mcp::arguments(),
                         [&](const mcp::RequestContext &context) {
                             started.set_value();
                             std::condition_variable_any changed;
                             std::mutex mutex;
                             std::unique_lock lock(mutex);
                             changed.wait_for(lock, context.stop_token, 4s,
                                              [] { return false; });
                             stopped.set_value(
                                 context.stop_token.stop_requested());
                             return 0;
                         });
        std::promise<void> parallel_started;
        server->add_tool("await_parallel", "", mcp::arguments(),
                         [&](const mcp::RequestContext &context) {
                             parallel_started.set_value();
                             std::condition_variable_any changed;
                             std::mutex mutex;
                             std::unique_lock lock(mutex);
                             changed.wait_for(lock, context.stop_token, 4s,
                                              [] { return false; });
                             return 0;
                         });
        std::promise<void> shutdown_started;
        server->add_tool("await_shutdown", "", mcp::arguments(),
                         [&](const mcp::RequestContext &context) {
                             shutdown_started.set_value();
                             std::condition_variable_any changed;
                             std::mutex mutex;
                             std::unique_lock lock(mutex);
                             changed.wait_for(lock, context.stop_token, 4s,
                                              [] { return false; });
                             return 0;
                         });
        server->add_resource(
            {.uri = "memory://résumé", .name = "document"},
            [](const mcp::RequestContext &) {
                return std::vector<mcp::ResourceContents>{
                    mcp::BlobResourceContents{"memory://résumé", "YQ=="}};
            });
        server->enable_tasks(std::make_shared<mcp::TaskStore>());
        server->add_task_tool(
            "job", "", mcp::arguments().schema(),
            [](mcp::TaskHandle job, const mcp::RequestContext &,
               const mcp::Json &) {
                (void)job.complete(mcp::ToolResult::text("finished"));
            });
        server->prompt("restricted", "Restricted prompt", mcp::args(),
                       [] { return mcp::PromptResult{}; }, {"catalog:read"});
        server->add_resource(
            {.uri = "memory://restricted", .name = "Restricted resource"},
            [](const mcp::RequestContext &) {
                return std::vector<mcp::ResourceContents>{};
            },
            mcp::tool_args::RequireScope{"catalog:read"});
        httplib::Server http;
        std::atomic<unsigned> discovery_posts = 0;
        http.Post("/oauth-challenges", [&](const httplib::Request &,
                                           httplib::Response &response) {
            ++discovery_posts;
            response.status = 401;
            response.set_header(
                "WWW-Authenticate",
                R"(Basic realm="ignore, me", bEaReR resource_metadata="https://issuer.example.test/meta?a=1,b=2", scope="read write", error=invalid_token)");
            response.set_header(
                "WWW-Authenticate",
                R"(Bearer resource_metadata="https://invalid.example.test/a", RESOURCE_METADATA="https://invalid.example.test/b")");
            response.set_header("WWW-Authenticate", R"(Bearer scope=basic)");
            response.set_content("sensitive diagnostic", "text/plain");
        });
        mcp::HttpTransport transport(
            server,
            mcp::http_args::InsecureLocalDevelopment{},
            mcp::http_args::MaxSessions{mcp::HttpOptions::default_max_sessions},
            mcp::http_args::SessionTtl{1s});
        transport.mount(http);
        std::atomic_bool generated_session = false;
        auto invalid_server =
            std::make_shared<mcp::Server>(std::string(1, char(0xff)), "1");
        mcp::HttpTransport invalid_transport(
            invalid_server,
            {.access = mcp::HttpOptions::Access::InsecureLocalDevelopment,
             .session_id_generator = [&] {
                 generated_session = true;
                 return std::string("invalid-server-session");
             }});
        invalid_transport.mount(http, "/invalid");
        mcp::HttpOptions protected_options;
        protected_options.authenticate = [](const httplib::Request &request)
            -> std::optional<mcp::AuthContext> {
            const auto token = request.get_header_value("Authorization");
            if (token == "Bearer expired") {
                return mcp::AuthContext{
                    .subject = "expired",
                    .issuer = "fixture",
                    .scopes = {},
                    .expires_at = std::chrono::system_clock::now() - 1s};
            }
            if (token == "Bearer alice" || token == "Bearer bob") {
                return mcp::AuthContext{
                    .subject = token.substr(7),
                    .issuer = "fixture",
                    .scopes = token == "Bearer alice"
                                  ? std::vector<std::string>{"catalog:read"}
                                  : std::vector<std::string>{}};
            }
            return std::nullopt;
        };
        auto proxy_options = protected_options;
        proxy_options.access = mcp::HttpOptions::Access::Remote;
        proxy_options.tls = mcp::HttpOptions::TlsDeployment::trusted_proxy;
        proxy_options.allowed_hosts = {"mcp.example.test"};
        proxy_options.trusted_proxy_peers = {"127.0.0.1"};
        mcp::HttpTransport proxy_transport(
            server, mcp::http_args::Remote{},
            mcp::http_args::AllowedHosts{"mcp.example.test"},
            mcp::http_args::TrustedProxy{"127.0.0.1"},
            mcp::http_args::Authenticate{protected_options.authenticate});
        proxy_transport.mount(http, "/proxy");
        auto oauth_options = proxy_options;
        oauth_options.oauth_resource = mcp::OAuthResourceMetadata{
            .resource = "https://mcp.example.test/oauth",
            .authorization_servers = {"https://identity.example.test/tenant"},
            .scopes_supported = {"catalog:read"},
            .initial_scopes = {"catalog:read"},
        };
        oauth_options.authenticate =
            [authenticate =
                 oauth_options.authenticate](const httplib::Request &request) {
                auto principal = authenticate(request);
                if (principal && principal->subject == "alice") {
                    principal->scopes.emplace_back("session:open");
                }
                return principal;
            };
        std::atomic_bool block_tool_listing = false;
        oauth_options.authorize = [&](const mcp::AuthContext &,
                                      const mcp::Json &message) {
            const auto &method = message.at("method");
            return method != "blocked" &&
                   !(block_tool_listing && method == "tools/list");
        };
        oauth_options.oauth_required_scopes = [](const mcp::AuthContext &,
                                                 const mcp::Json &message) {
            if (message.at("method") == "bad_scope") {
                return std::vector<std::string>{"broken\"scope"};
            }
            return std::vector<std::string>{"catalog:read", "session:open"};
        };
        mcp::HttpTransport oauth_transport(
            server, mcp::http_args::Remote{},
            mcp::http_args::AllowedHosts{"mcp.example.test"},
            mcp::http_args::TrustedProxy{"127.0.0.1"},
            mcp::http_args::Authenticate{oauth_options.authenticate},
            mcp::http_args::Authorize{oauth_options.authorize},
            mcp::http_args::ProtectedResource{*oauth_options.oauth_resource},
            mcp::http_args::RequiredOAuthScopes{oauth_options.oauth_required_scopes});
        oauth_transport.mount(http, "/oauth");
        auto verified_options = oauth_options;
        verified_options.authenticate = {};
        verified_options.oauth_resource->resource =
            "https://mcp.example.test/verified-oauth";
        mcp::http_args::ValidationCache{mcp::OAuthValidationCache{
            .ttl = 1s,
            .max_entries = 1,
            .fingerprint =
                [](std::string_view token) {
                    // Deterministic fixture key for this finite set of tokens.
                    mcp::OAuthValidationCache::Fingerprint key{};
                    std::ranges::copy(token.substr(0, key.size()), key.begin());
                    return key;
                },
        }}(verified_options);
        std::atomic<unsigned> verifications = 0;
        std::atomic<bool> short_lived_active = true;
        mcp::http_args::VerifyAccessToken{[&](std::string_view token)
            -> std::optional<mcp::OAuthTokenClaims> {
            ++verifications;
            const auto now = std::chrono::system_clock::now();
            if (token == "inactive") {
                return std::nullopt;
            }
            if (token == "provider-error") {
                throw std::runtime_error("provider detail");
            }
            mcp::OAuthTokenClaims claims{
                .identity = {.subject = "verified",
                             .issuer = "https://identity.example.test/tenant",
                             .scopes = {"catalog:read", "session:open"},
                             .expires_at = now + 1min},
                .audiences = {"https://other.example.test/",
                              "https://mcp.example.test/verified-oauth"},
            };
            if (token == "issuer") {
                claims.identity.issuer = "https://foreign.example.test";
            } else if (token == "audience") {
                claims.audiences.pop_back();
            } else if (token == "expired") {
                claims.identity.expires_at = now - 1s;
            } else if (token == "no-expiry") {
                claims.identity.expires_at.reset();
            } else if (token == "future") {
                claims.not_before = now + 1min;
            } else if (token == "scope") {
                claims.identity.scopes = {"invalid scope"};
            } else if (token == "subject") {
                claims.identity.subject.clear();
            } else if (token == "short-lived") {
                if (!short_lived_active.exchange(false)) {
                    return std::nullopt;
                }
                claims.identity.expires_at = now + 200ms;
            } else if (token != "verified" && token != "second") {
                return std::nullopt;
            }
            return claims;
        }}(verified_options);
        auto invalid_cache = verified_options;
        invalid_cache.oauth_validation_cache->max_entries = 0;
        bool rejected_bad_cache = false;
        try {
            (void)mcp::HttpTransport(server, std::move(invalid_cache));
        } catch (const std::invalid_argument &) {
            rejected_bad_cache = true;
        }
        if (!rejected_bad_cache) {
            throw std::runtime_error("Invalid OAuth cache policy was accepted");
        }
        mcp::HttpTransport(server, std::move(verified_options))
            .mount(http, "/verified-oauth");
        bool rejected_bad_metadata = false;
        try {
            oauth_options.oauth_resource->initial_scopes = {"injected\"scope"};
            (void)mcp::HttpTransport(server, oauth_options);
        } catch (const std::invalid_argument &) {
            rejected_bad_metadata = true;
        }
        if (!rejected_bad_metadata) {
            throw std::runtime_error(
                "OAuth accepted a malformed challenge scope");
        }
        proxy_options.trusted_proxy_peers = {"::1"};
        mcp::HttpTransport untrusted_proxy_transport(server, proxy_options);
        untrusted_proxy_transport.mount(http, "/untrusted-proxy");
        bool rejected_incomplete_policy = false;
        try {
            (void)mcp::HttpTransport(
                server, mcp::http_args::Remote{},
                mcp::http_args::AllowedHosts{"mcp.example.test"},
                mcp::http_args::Authenticate{protected_options.authenticate});
        } catch (const std::invalid_argument &) {
            rejected_incomplete_policy = true;
        }
        if (!rejected_incomplete_policy) {
            throw std::runtime_error(
                "Modifiers accepted remote HTTP without TLS");
        }
        mcp::HttpTransport protected_transport(
            server, mcp::http_args::LocalOnly{},
            mcp::http_args::Authenticate{
                std::move(protected_options.authenticate)});
        protected_transport.mount(http, "/protected");
        const auto port = http.bind_to_any_port("127.0.0.1");
        if (port <= 0) {
            throw std::runtime_error("Could not bind the HTTP test listener");
        }
        std::jthread listener([&](std::stop_token stop) {
            std::stop_callback stop_listener(stop, [&] { http.stop(); });
            http.listen_after_bind();
        });

        httplib::Client connection("127.0.0.1", port);
        connection.set_connection_timeout(3s);
        connection.set_read_timeout(5s);
        const httplib::Headers oauth_host{{"Host", "mcp.example.test"}};
        constexpr auto metadata_path =
            "/.well-known/oauth-protected-resource/oauth";
        const auto oauth_metadata = connection.Get(metadata_path, oauth_host);
        const auto foreign_host = connection.Get(
            metadata_path, httplib::Headers{{"Host", "foreign.example.test"}});
        const auto challenge = connection.Options("/oauth", oauth_host);
        const auto invalid_token = connection.Options(
            "/oauth", httplib::Headers{{"Host", "mcp.example.test"},
                                       {"Authorization", "Bearer invalid"}});
        const auto good_token = connection.Options(
            "/oauth", httplib::Headers{{"Host", "mcp.example.test"},
                                       {"Authorization", "Bearer alice"}});
        const auto verify_token = [&](std::string authorization) {
            return connection.Options(
                "/verified-oauth",
                httplib::Headers{{"Host", "mcp.example.test"},
                                 {"Authorization", std::move(authorization)}});
        };
        const auto malformed_bearer = verify_token("Bearer broken==token");
        if (!malformed_bearer || malformed_bearer->status != 401 ||
            verifications != 0) {
            throw std::runtime_error(
                "Malformed credential reached the token verifier");
        }
        for (const auto *token :
             {"inactive", "provider-error", "issuer", "audience", "expired",
              "no-expiry", "future", "scope", "subject"}) {
            const auto rejected = verify_token(std::string("Bearer ") + token);
            if (!rejected || rejected->status != 401 ||
                !rejected->get_header_value("WWW-Authenticate")
                     .ends_with("error=\"invalid_token\"") ||
                rejected->body.contains("provider detail")) {
                throw std::runtime_error(
                    "Invalid token claims were not rejected safely");
            }
        }
        const auto accepted = verify_token("Bearer verified");
        if (!accepted || accepted->status != 405 || verifications != 10) {
            throw std::runtime_error(
                "Valid token claims did not reach the MCP endpoint");
        }
        const auto expect_status = [&](const char *token, int status,
                                       unsigned count) {
            const auto result = verify_token(std::string("Bearer ") + token);
            if (!result || result->status != status || verifications != count) {
                throw std::runtime_error("OAuth validation cache mismatch");
            }
        };
        expect_status("verified", 405, 10);
        expect_status("inactive", 401, 11);
        expect_status("inactive", 401, 12);
        expect_status("second", 405, 13);
        expect_status("verified", 405, 14);
        expect_status("short-lived", 405, 15);
        std::this_thread::sleep_for(220ms);
        expect_status("short-lived", 401, 16);
        expect_status("verified", 405, 17);
        std::this_thread::sleep_for(1050ms);
        expect_status("verified", 405, 18);
        const auto expected_challenge =
            "Bearer resource_metadata=\"https://mcp.example.test"
            "/.well-known/oauth-protected-resource/oauth\", "
            "scope=\"catalog:read\"";
        if (!oauth_metadata || oauth_metadata->status != 200 ||
            mcp::Json::parse(oauth_metadata->body) !=
                mcp::Json{{"resource", "https://mcp.example.test/oauth"},
                          {"authorization_servers",
                           {"https://identity.example.test/tenant"}},
                          {"bearer_methods_supported", {"header"}},
                          {"scopes_supported", {"catalog:read"}}} ||
            !foreign_host || foreign_host->status != 403 || !challenge ||
            challenge->status != 401 ||
            challenge->get_header_value("WWW-Authenticate") !=
                expected_challenge ||
            !invalid_token || invalid_token->status != 401 ||
            invalid_token->get_header_value("WWW-Authenticate") !=
                std::string(expected_challenge) + ", error=\"invalid_token\"" ||
            !good_token || good_token->status != 405) {
            throw std::runtime_error(
                "OAuth resource metadata or Bearer challenge failed");
        }
        const auto oauth_post = [&](std::string authorization, std::string body,
                                    httplib::Headers headers = {}) {
            headers.emplace("Host", "mcp.example.test");
            headers.emplace("Authorization", std::move(authorization));
            headers.emplace("Accept", "application/json, text/event-stream");
            return connection.Post("/oauth", headers, body, "application/json");
        };
        const std::string initialize_oauth =
            R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"oauth","version":"1"}}})";
        const auto verified_session = connection.Post(
            "/verified-oauth",
            httplib::Headers{{"Host", "mcp.example.test"},
                             {"Authorization", "Bearer verified"},
                             {"Accept", "application/json, text/event-stream"}},
            initialize_oauth, "application/json");
        if (!verified_session || verified_session->status != 200 ||
            !verified_session->has_header("Mcp-Session-Id")) {
            throw std::runtime_error(
                "Verified claims did not satisfy the operation's scopes");
        }
        const auto step_up = oauth_post("Bearer bob", initialize_oauth);
        const auto authorized = oauth_post("Bearer alice", initialize_oauth);
        const httplib::Headers modern_headers{
            {"MCP-Protocol-Version", "2026-07-28"},
            {"Mcp-Method", "tools/list"}};
        const std::string list_oauth =
            R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{},"io.modelcontextprotocol/clientInfo":{"name":"oauth","version":"1"}}}})";
        const auto modern_step_up =
            oauth_post("Bearer bob", list_oauth, modern_headers);
        const auto modern_authorized =
            oauth_post("Bearer alice", list_oauth, modern_headers);
        const auto policy_denied = oauth_post(
            "Bearer bob", R"({"jsonrpc":"2.0","id":2,"method":"blocked"})");
        const auto invalid_scope = oauth_post(
            "Bearer bob", R"({"jsonrpc":"2.0","id":3,"method":"bad_scope"})");
        const auto step_up_challenge =
            "Bearer resource_metadata=\"https://mcp.example.test"
            "/.well-known/oauth-protected-resource/oauth\", "
            "error=\"insufficient_scope\", scope=\"catalog:read session:open\"";
        if (!step_up || step_up->status != 403 ||
            step_up->get_header_value("WWW-Authenticate") !=
                step_up_challenge ||
            step_up->has_header("Mcp-Session-Id") || !modern_step_up ||
            modern_step_up->status != 403 ||
            modern_step_up->get_header_value("WWW-Authenticate") !=
                step_up_challenge ||
            !modern_authorized || modern_authorized->status != 200 ||
            !mcp::Json::parse(modern_authorized->body)
                 .at("result")
                 .contains("tools") ||
            !authorized || authorized->status != 200 ||
            !authorized->has_header("Mcp-Session-Id") || !policy_denied ||
            policy_denied->status != 403 ||
            policy_denied->has_header("WWW-Authenticate") || !invalid_scope ||
            invalid_scope->status != 500 ||
            invalid_scope->has_header("WWW-Authenticate")) {
            throw std::runtime_error(
                "OAuth step-up challenge or authorization failed");
        }
        const auto denied = connection.Get("/protected");
        {
            httplib::Client challenge_connection("127.0.0.1", port);
            mcp::HttpClientTransport challenge_transport(
                challenge_connection, {.path = "/oauth-challenges"});
            mcp::Client challenge_client(challenge_transport.transport());
            try {
                (void)challenge_client.connect_auto("challenge", "1");
                throw std::runtime_error("Discovery ignored a 401 response");
            } catch (const mcp::HttpAuthorizationError &error) {
                const auto &challenges = error.challenges();
                const auto parsed =
                    std::ranges::find_if(challenges, [](const auto &item) {
                        return item.resource_metadata.has_value();
                    });
                if (error.kind() != mcp::CallError::Kind::authentication ||
                    error.code() != 401 || discovery_posts != 1 ||
                    challenges.size() != 2 || parsed == challenges.end() ||
                    parsed->resource_metadata !=
                        "https://issuer.example.test/meta?a=1,b=2" ||
                    parsed->scopes !=
                        std::vector<std::string>{"read", "write"} ||
                    parsed->error != "invalid_token" ||
                    std::string_view(error.what())
                        .contains("sensitive diagnostic")) {
                    throw std::runtime_error(
                        "Bearer challenge was not decoded safely");
                }
            }
        }
        {
            httplib::Client oauth_connection("127.0.0.1", port);
            mcp::HttpClientTransport oauth_client_transport(oauth_connection,
                                                            {.path = "/oauth"});
            mcp::Client oauth_client(oauth_client_transport.transport());
            const auto credentials = [&](const char *authorization) {
                oauth_connection.set_default_headers(
                    {{"Host", "mcp.example.test"},
                     {"Authorization", authorization}});
            };
            credentials("Bearer alice");
            (void)oauth_client.connect_auto("oauth-client", "1");
            credentials("Bearer bob");
            try {
                (void)oauth_client.list_tools({}, mcp::call_args::Timeout{1s});
                throw std::runtime_error("Client ignored required scopes");
            } catch (const mcp::HttpAuthorizationError &error) {
                if (error.kind() != mcp::CallError::Kind::authorization ||
                    error.code() != 403 || error.challenges().size() != 1 ||
                    error.challenges().front().error != "insufficient_scope" ||
                    error.challenges().front().scopes !=
                        std::vector<std::string>{"catalog:read",
                                                 "session:open"}) {
                    throw std::runtime_error(
                        "Client lost the step-up challenge");
                }
            }
            credentials("Bearer alice");
            block_tool_listing = true;
            try {
                (void)oauth_client.list_tools({}, mcp::call_args::Timeout{1s});
                throw std::runtime_error("Client ignored the operation policy");
            } catch (const mcp::HttpAuthorizationError &error) {
                if (error.kind() != mcp::CallError::Kind::authorization ||
                    error.code() != 403 || !error.challenges().empty()) {
                    throw std::runtime_error("Client misclassified a plain HTTP 403");
                }
            }
            block_tool_listing = false;
            if (oauth_client.list_tools().tools.empty()) {
                throw std::runtime_error("Explicit retry after step-up failed");
            }
        }
        const auto bad_origin = connection.Get(
            "/protected",
            httplib::Headers{{"Authorization", "Bearer alice"},
                             {"Origin", "https://invalid.example"}});
        const auto bad_host = connection.Get(
            "/protected", httplib::Headers{{"Authorization", "Bearer alice"},
                                           {"Host", "invalid.example"}});
        if (!denied || denied->status != 401 || !bad_origin ||
            bad_origin->status != 403 || !bad_host || bad_host->status != 403) {
            throw std::runtime_error("HTTP authentication policy failed");
        }
        const auto expired_credential = connection.Get(
            "/protected",
            httplib::Headers{{"Authorization", "Bearer expired"}});
        const auto invalid = connection.Get(
            "/protected",
            httplib::Headers{{"Authorization", "Bearer invalid"}});
        const httplib::Headers proxy_headers{{"Authorization", "Bearer alice"},
                                             {"Host", "mcp.example.test"}};
        const auto via_proxy = connection.Options("/proxy", proxy_headers);
        const auto untrusted =
            connection.Options("/untrusted-proxy", proxy_headers);
        auto forwarded_headers = proxy_headers;
        forwarded_headers.emplace("X-Forwarded-For", "127.0.0.1");
        const auto rewritten = connection.Options("/proxy", forwarded_headers);
        if (!expired_credential || expired_credential->status != 401 ||
            !invalid || invalid->status != 401 || !via_proxy ||
            via_proxy->status != 405 || !untrusted ||
            untrusted->status != 403 || !rewritten ||
            rewritten->status != 403) {
            throw std::runtime_error("HTTP credential or proxy policy failed");
        }

        const auto catalog = [&](std::string token, std::string method) {
            httplib::Headers headers{
                {"Authorization", "Bearer " + token},
                {"Accept", "application/json, text/event-stream"},
                {"MCP-Protocol-Version", "2026-07-28"},
                {"Mcp-Method", method}};
            const auto reply = connection.Post(
                "/protected", headers,
                mcp::Json{{"jsonrpc", "2.0"},
                          {"id", 1},
                          {"method", method},
                          {"params",
                           {{"_meta",
                             {{"io.modelcontextprotocol/protocolVersion",
                               "2026-07-28"},
                              {"io.modelcontextprotocol/clientInfo",
                               {{"name", "test"}, {"version", "1"}}},
                              {"io.modelcontextprotocol/clientCapabilities",
                               mcp::Json::object()}}}}}}
                    .dump(),
                "application/json");
            if (!reply || reply->status != 200) {
                throw std::runtime_error("Authenticated catalog failed");
            }
            return mcp::Json::parse(reply->body).at("result");
        };
        if (catalog("alice", "prompts/list").at("prompts").size() != 1 ||
            !catalog("bob", "prompts/list").at("prompts").empty() ||
            catalog("alice", "resources/list").at("resources").size() !=
                catalog("bob", "resources/list").at("resources").size() + 1) {
            throw std::runtime_error(
                "Scoped catalogs exposed restricted entries");
        }
        const auto opened = connection.Post(
            "/protected",
            httplib::Headers{{"Authorization", "Bearer alice"},
                             {"Accept", "application/json, text/event-stream"}},
            R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"test","version":"1"}}})",
            "application/json");
        if (!opened || opened->status != 200 ||
            !opened->has_header("Mcp-Session-Id")) {
            throw std::runtime_error("Authenticated initialize failed");
        }
        const auto session = opened->get_header_value("Mcp-Session-Id");
        const auto cross_identity = connection.Delete(
            "/protected", httplib::Headers{{"Authorization", "Bearer bob"},
                                           {"Mcp-Session-Id", session}});
        const auto owner = connection.Delete(
            "/protected", httplib::Headers{{"Authorization", "Bearer alice"},
                                           {"Mcp-Session-Id", session}});
        if (!cross_identity || cross_identity->status != 404 || !owner ||
            owner->status != 204) {
            throw std::runtime_error("HTTP session identity isolation failed");
        }
        mcp::HttpClientTransport modern_remote(connection);
        mcp::Client modern(modern_remote.transport());
        const auto discovery = modern.connect_auto("http-client", "1");
        if (!discovery.at("capabilities").contains("resources") ||
            modern.read_resource("memory://résumé")
                    .at("contents")
                    .at(0)
                    .at("blob") != "YQ==") {
            throw std::runtime_error("Modern HTTP resource read failed");
        }
        const mcp::Json args{{"context", {{"region", " São Paulo "}}},
                             {"index", 42},
                             {"enabled", true}};
        (void)modern.call_dynamic("routed", args);
        (void)modern.call_dynamic("routed", {{"enabled", nullptr}});
        (void)modern.call_dynamic(
            "routed", {{"context", {{"region", "=?base64?literal?="}}}});
        const auto listing = modern.list_tools();
        for (const auto &descriptor : listing.response.at("tools")) {
            if (descriptor.at("name") == "duplicate_header" ||
                descriptor.at("name") == "ambiguous_header") {
                throw std::runtime_error(
                    "HTTP client exposed an invalid annotated tool");
            }
        }
        try {
            (void)modern.call_dynamic("routed",
                                      {{"index", 9007199254740992LL}});
            throw std::runtime_error(
                "HTTP client sent an unsafe integer header");
        } catch (const mcp::CallError &error) {
            if (error.kind() != mcp::CallError::Kind::binding) {
                throw;
            }
        }
        httplib::Headers headers{
            {"Accept", "application/json, text/event-stream"},
            {"MCP-Protocol-Version", "2026-07-28"},
            {"Mcp-Method", "tools/call"},
            {"Mcp-Name", "routed"},
            {"Mcp-Param-Enabled", "true"},
            {"Mcp-Param-Index", "42"}};
        const mcp::Json metadata{
            {"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
            {"io.modelcontextprotocol/clientCapabilities",
             mcp::Json::object()}};
        const mcp::Json call{
            {"jsonrpc", "2.0"},
            {"id", 1},
            {"method", "tools/call"},
            {"params",
             {{"name", "routed"}, {"_meta", metadata}, {"arguments", args}}}};
        for (bool omit_meta : {false, true}) {
            auto malformed = call;
            if (omit_meta) {
                malformed.at("params").erase("_meta");
            } else {
                malformed.at("params").at("_meta").erase(
                    "io.modelcontextprotocol/protocolVersion");
            }
            const auto response = connection.Post(
                "/mcp", headers, malformed.dump(), "application/json");
            if (!response || response->status != 400) {
                throw std::runtime_error("Modern metadata validation failed");
            }
            const auto error = mcp::parse_message(response->body);
            if (error.at("id") != 1 || error.at("error").at("code") != -32602) {
                throw std::runtime_error(
                    "Missing modern metadata did not produce Invalid params");
            }
        }
        for (const auto &region : {"", "wrong", "=?base64?broken?="}) {
            auto mismatched = headers;
            if (*region) {
                mismatched.emplace("mcp-param-region", region);
            }
            const auto response = connection.Post(
                "/mcp", mismatched, call.dump(), "application/json");
            if (!response || response->status != 400 ||
                mcp::parse_message(response->body).at("error").at("code") !=
                    -32020) {
                throw std::runtime_error(
                    "HTTP server accepted an inconsistent parameter header");
            }
        }
        auto duplicate_version = headers;
        duplicate_version.emplace("Mcp-Param-Region",
                                  "=?base64?IFPDo28gUGF1bG8g?=");
        duplicate_version.emplace("MCP-Protocol-Version", "2026-07-28");
        const auto duplicate = connection.Post("/mcp", duplicate_version,
                                               call.dump(), "application/json");
        if (!duplicate || duplicate->status != 400 ||
            mcp::parse_message(duplicate->body).at("error").at("code") !=
                -32020) {
            throw std::runtime_error("Duplicate modern protocol version did "
                                     "not produce a header mismatch");
        }
        if (routed_calls != 3) {
            throw std::runtime_error(
                "Unexpected number of annotated tool executions");
        }
        const auto job = modern.call_with_tasks("job");
        if (modern.get_task(job.at("taskId").get<std::string>()).at("status") !=
            "completed") {
            throw std::runtime_error("Modern HTTP task polling failed");
        }
        const auto controlled_call = [&](const mcp::CallOptions &options,
                                         mcp::CallError::Kind expected) {
            try {
                (void)modern.call_dynamic("slow", mcp::Json::object(), options);
            } catch (const mcp::CallError &error) {
                if (error.kind() == expected) {
                    return;
                }
                throw;
            }
            throw std::runtime_error("Controlled call unexpectedly completed");
        };
        const auto before_timeout = std::chrono::steady_clock::now();
        controlled_call({.timeout = 50ms}, mcp::CallError::Kind::timeout);
        if (std::chrono::steady_clock::now() - before_timeout >= 900ms) {
            throw std::runtime_error(
                "Call deadline did not interrupt the HTTP response");
        }

        std::stop_source stop;
        std::jthread canceller([&] {
            std::this_thread::sleep_for(40ms);
            stop.request_stop();
        });
        controlled_call({.stop_token = stop.get_token()},
                        mcp::CallError::Kind::cancelled);
        if (!modern.call_dynamic("routed", args, {.timeout = 1s}).is_object()) {
            throw std::runtime_error("Unexpected result after cancellation");
        }
        mcp::HttpClientTransport parallel_transport(
            [port] {
                return std::make_unique<httplib::Client>("127.0.0.1", port);
            },
            {.max_async_requests = 2});
        std::vector<std::jthread> parallel_workers;
        mcp::Client parallel(parallel_transport.transport(),
                             [&](std::function<void()> work) {
                                 parallel_workers.emplace_back(std::move(work));
                                 return true;
                             });
        (void)parallel.connect_auto("parallel", "1");
        (void)parallel.list_tools();
        std::stop_source stop_one;
        auto slow = parallel.call_async<AsyncWait>(
            mcp::call_args::StopToken{stop_one.get_token()});
        if (parallel_started.get_future().wait_for(3s) !=
            std::future_status::ready) {
            throw std::runtime_error(
                "Parallel request did not reach the server");
        }
        auto fast = parallel.call_async("routed", args, {.timeout = 500ms});
        (void)fast.get();
        auto typed_fast = parallel.call_async<AsyncNumber>(
            {.value = 41}, mcp::call_args::Timeout{500ms});
        if (typed_fast.get().value != 42) {
            throw std::runtime_error(
                "Modern parallel call lost its typed result");
        }
        try {
            (void)parallel.call_async<AsyncWrongOutput>({.value = 41}).get();
            throw std::runtime_error("Typed future accepted an invalid result");
        } catch (const mcp::CallError &error) {
            if (error.kind() != mcp::CallError::Kind::invalid_result) {
                throw;
            }
        }
        if (slow.wait_for(0s) != std::future_status::timeout) {
            throw std::runtime_error(
                "Fast request did not finish before the pending request");
        }
        stop_one.request_stop();
        try {
            (void)slow.get();
            throw std::runtime_error("Parallel cancellation was ignored");
        } catch (const mcp::CallError &error) {
            if (error.kind() != mcp::CallError::Kind::cancelled) {
                throw;
            }
        }
        auto during_close = parallel.call_async("await_shutdown");
        if (shutdown_started.get_future().wait_for(3s) !=
                std::future_status::ready ||
            !parallel.close(2s) || !parallel.close(2s)) {
            throw std::runtime_error(
                "Parallel HTTP client did not close cleanly");
        }
        try {
            (void)during_close.get();
            throw std::runtime_error(
                "Shutdown did not cancel the pending call");
        } catch (const mcp::CallError &error) {
            if (error.kind() != mcp::CallError::Kind::cancelled) {
                throw;
            }
        }
        try {
            (void)parallel.call_async("routed", args);
            throw std::runtime_error("Closed client admitted another call");
        } catch (const std::logic_error &) {
        }
        mcp::HttpClientTransport legacy_parallel_transport([port] {
            return std::make_unique<httplib::Client>("127.0.0.1", port);
        });
        mcp::Client legacy_parallel(legacy_parallel_transport.transport());
        (void)legacy_parallel.connect(mcp::ProtocolVersion::v2025_11_25,
                                      "legacy-parallel", "1");
        auto legacy_result = legacy_parallel.call_async<AsyncNumber>(
            {.value = 41}, {.timeout = 500ms});
        if (legacy_result.get().value != 42 || !legacy_parallel.close(2s)) {
            throw std::runtime_error(
                "Legacy parallel call did not decode its typed result");
        }
        auto active = std::async(std::launch::async, [&] {
            try {
                (void)modern.call_dynamic("await_disconnect");
            } catch (const mcp::CallError &failure) {
                return failure.kind() == mcp::CallError::Kind::transport;
            }
            return false;
        });
        if (started.get_future().wait_for(3s) != std::future_status::ready) {
            throw std::runtime_error(
                "Modern HTTP call never reached the callback");
        }
        modern_remote.cancel_in_flight();
        if (!active.get() || !stopped.get_future().get()) {
            throw std::runtime_error(
                "HTTP disconnect did not cancel the in-flight request");
        }
        mcp::HttpClientTransport invalid_remote(connection,
                                                {.path = "/invalid"});
        mcp::Client invalid_client(invalid_remote.transport());
        bool invalid_initialize = false;
        try {
            (void)invalid_client.initialize("session-test", "1");
        } catch (const mcp::CallError &error) {
            invalid_initialize = error.kind() == mcp::CallError::Kind::rpc &&
                                 error.code() == -32603;
        }
        if (!invalid_initialize || generated_session) {
            throw std::runtime_error("HTTP allocated a session or lost the "
                                     "initialize serialization error");
        }
        mcp::HttpClientTransport remote(connection);
        mcp::Client client(remote.transport());
        (void)client.initialize("session-test", "1");
        bool bad_output_rejected = false;
        try {
            (void)client.call_dynamic("bad_text");
        } catch (const mcp::CallError &error) {
            bad_output_rejected = error.kind() == mcp::CallError::Kind::rpc &&
                                  error.code() == -32603;
        }
        if (!bad_output_rejected) {
            throw std::runtime_error(
                "HTTP did not return a JSON-RPC serialization error");
        }
        client.ping();
        const auto result = client.call_dynamic("slow");
        if (result.at("structuredContent").at("value") != 42) {
            throw std::runtime_error("Slow tool did not return its result");
        }
        client.ping();
        std::this_thread::sleep_for(1100ms);
        bool expired = false;
        try {
            client.ping();
        } catch (const mcp::CallError &error) {
            expired =
                error.kind() == mcp::CallError::Kind::transport &&
                std::string_view(error.what()) == "MCP HTTP session has ended";
        }
        if (!expired) {
            throw std::runtime_error(
                "Session did not expire after the idle timeout");
        }
        if (!client.close(2s)) {
            throw std::runtime_error("Legacy client did not close");
        }
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
