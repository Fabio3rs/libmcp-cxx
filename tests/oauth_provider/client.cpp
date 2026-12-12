#include <mcp/http_oauth.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace {
using namespace std::chrono_literals;

void check(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

// This fixture owns a private temporary directory. Application credential
// storage and encryption belong to the host in an actual deployment.
class FileCredentials final : public mcp::OAuthCredentialStore {
  public:
    explicit FileCredentials(std::string path) : path_(std::move(path)) {}

    std::optional<mcp::OAuthCredentials> load(const mcp::OAuthCredentialKey &key) override {
        std::ifstream input(path_);
        if (!input) {
            return std::nullopt;
        }
        const auto data = mcp::Json::parse(input);
        if (data.at("issuer") != key.issuer || data.at("resource") != key.resource ||
            data.at("client") != key.client_id) {
            return std::nullopt;
        }
        return mcp::OAuthCredentials{
            .key = key, .token_endpoint = data.at("endpoint"),
            .tokens = {.access_token = data.at("access").get<std::string>(),
                       .refresh_token = data.at("refresh").get<std::string>(),
                       .expires_in = std::chrono::seconds(data.at("expires").get<int>()),
                       .scopes = data.at("scopes").get<std::vector<std::string>>()},
            .obtained_at = std::chrono::system_clock::time_point(
                std::chrono::milliseconds(data.at("obtained").get<std::int64_t>())),
            .requested_scopes = data.at("requested").get<std::vector<std::string>>()};
    }

    void save(const mcp::OAuthCredentials &credential) override {
        const auto &key = credential.key;
        const auto &token = credential.tokens;
        check(token.refresh_token.has_value(), "Provider response omitted the refresh token");
        check(token.expires_in.has_value(), "Provider response omitted the access token lifetime");
        const auto obtained = std::chrono::duration_cast<std::chrono::milliseconds>(
            credential.obtained_at.time_since_epoch()).count();
        std::ofstream output(path_);
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output << mcp::Json{{"issuer", key.issuer}, {"resource", key.resource},
                            {"client", key.client_id}, {"endpoint", credential.token_endpoint},
                            {"access", token.access_token}, {"refresh", token.refresh_token.value()},
                            {"expires", token.expires_in.value().count()}, {"scopes", token.scopes},
                            {"obtained", obtained}, {"requested", credential.requested_scopes}};
        output.close();
    }

    void erase(const mcp::OAuthCredentialKey &key) override {
        if (load(key)) {
            std::filesystem::remove(path_);
        }
    }

  private:
    std::string path_;
};

void run(const std::string &port, const char *ca, const char *path) {
    const auto issuer = "https://127.0.0.1:" + port;
    const auto resource_url = issuer + "/mcp";
    httplib::SSLClient http("127.0.0.1", std::stoi(port));
    http.set_ca_cert_path(ca);
    http.enable_server_certificate_verification(true);
    http.enable_server_hostname_verification(true);
    http.set_read_timeout(3s);
    const auto allow = [&](std::string_view url) { return url.starts_with(issuer + '/'); };
    const auto request = [&](std::string_view url, std::optional<std::string_view> post,
                             std::size_t limit) -> mcp::OAuthDiscoveryResponse {
        check(allow(url), "Unexpected OAuth fixture destination");
        const auto endpoint = std::string(url.substr(issuer.size()));
        std::string payload;
        const auto collect = [&](const char *data, std::size_t size) {
            if (size > limit - payload.size()) {
                return false;
            }
            payload.append(data, size);
            return true;
        };
        const auto response = post
            ? http.Post(endpoint, {}, std::string(*post), "application/x-www-form-urlencoded", collect)
            : http.Get(endpoint, collect);
        check(static_cast<bool>(response), "OAuth HTTPS exchange failed");
        return {response->status, response->get_header_value("Content-Type"), std::move(payload)};
    };
    const mcp::OAuthDiscoveryOptions discovery{
        .allow_url = allow, .get = [&](auto url, auto limit) { return request(url, {}, limit); }};
    const auto resource = mcp::discover_oauth_resource(resource_url, discovery);
    const auto provider = mcp::discover_oauth_authorization_server(resource, issuer, discovery);
    check(resource.scopes == std::vector<std::string>{"read"}, "Unexpected discovered scopes");

    const mcp::OAuthCodeOptions code{
        .client_id = "fixture-public", .redirect_uri = "http://127.0.0.1:49152/callback",
        .allow_url = allow, .request_offline_access = true};
    const mcp::OAuthTokenExchangeOptions exchange{
        .allow_url = allow, .post = [&](auto url, auto body, auto limit) {
            return request(url, body, limit);
        }};
    const auto authorize = [&](const mcp::OAuthProtectedResource &requested) {
        mcp::OAuthCodeFlow flow(requested, provider, code);
        // The parent simulates consent and returns the query from the callback.
        std::cout << mcp::Json{{"authorize", flow.authorization_url()}}.dump() << std::endl;
        std::string callback;
        check(static_cast<bool>(std::getline(std::cin, callback)), "Missing authorization callback");
        return flow.exchange_credentials(mcp::parse_oauth_code_response(callback), exchange);
    };

    const auto initial = authorize(resource);
    auto store = std::make_shared<FileCredentials>(path);
    store->save(initial);
    auto authenticated = mcp::make_oauth_http_client_transport(
        initial.key, store, mcp::oauth_http_args::CaCertificate{ca});
    mcp::Client client(authenticated.transport());
    try {
        (void)client.connect(mcp::ProtocolVersion::v2026_07_28, "provider-fixture", "1");
        throw std::runtime_error("Insufficient scope was accepted");
    } catch (const mcp::HttpAuthorizationError &error) {
        check(error.challenges().size() == 1, "Expected one scope challenge");
        const auto elevated = mcp::oauth_step_up_resource(resource, initial,
                                                         error.challenges().front());
        auto granted = authorize(elevated);
        store->save(granted);
        auto elevated_transport = mcp::make_oauth_http_client_transport(
            initial.key, store, mcp::oauth_http_args::CaCertificate{ca});
        mcp::Client elevated_client(elevated_transport.transport());
        (void)elevated_client.connect(mcp::ProtocolVersion::v2026_07_28, "provider-fixture", "1");

        const auto persisted = FileCredentials(path).load(initial.key);
        check(persisted && persisted->tokens.access_token == granted.tokens.access_token,
              "The external store did not preserve the credential");
        const auto expired_at = granted.obtained_at + granted.tokens.expires_in.value();
        std::this_thread::sleep_until(expired_at + 1s);
        try {
            auto expired_transport = mcp::make_oauth_http_client_transport(
                initial.key, store, mcp::oauth_http_args::CaCertificate{ca});
            mcp::Client expired_client(expired_transport.transport());
            (void)expired_client.connect(mcp::ProtocolVersion::v2026_07_28, "provider-fixture", "1");
            throw std::runtime_error("Expired access token was accepted");
        } catch (const mcp::CallError &failure) {
            check(failure.kind() == mcp::CallError::Kind::authentication,
                  "Expired access token produced an unexpected error");
        }
        const auto expired = http.Post(
            "/mcp", {{"Authorization", "Bearer " + persisted->tokens.access_token}},
            "{}", "application/json");
        check(expired && expired->status == 401, "Provider fixture accepted an expired token");
        const auto rotated = mcp::refresh_oauth_credentials(*persisted, elevated, provider, exchange);
        check(rotated.tokens.refresh_token && rotated.tokens.refresh_token != granted.tokens.refresh_token &&
              rotated.tokens.access_token != granted.tokens.access_token, "Provider did not rotate tokens");
        store->save(rotated);
        auto renewed = mcp::make_oauth_http_client_transport(
            initial.key, store, mcp::oauth_http_args::CaCertificate{ca});
        mcp::Client renewed_client(renewed.transport());
        (void)renewed_client.connect(mcp::ProtocolVersion::v2026_07_28, "provider-fixture", "1");
        try {
            (void)mcp::refresh_oauth_credentials(granted, elevated, provider, exchange);
            throw std::runtime_error("Provider accepted the consumed refresh token");
        } catch (const mcp::OAuthTokenError &failure) {
            check(failure.invalid_grant(), "Consumed refresh token failed for an unexpected reason");
        }
        store->erase(rotated.key);
        check(!store->load(rotated.key), "The external store did not remove the credential");
    }
}
} // namespace

int main(int argc, char **argv) {
    try {
        check(argc == 4, "Expected TLS port, CA certificate and credential file");
        run(argv[1], argv[2], argv[3]);
        std::cout << "{\"passed\":true}" << std::endl;
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
