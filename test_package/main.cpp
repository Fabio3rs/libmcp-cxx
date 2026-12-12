#include <chrono>
#include <iostream>
#include <mcp/server.hpp>
#include <memory>
#include <optional>
#include <mcp/stdio.hpp>
#include <sstream>
#ifdef MCP_CONSUMER_HTTP
#include <httplib.h>
#include <mcp/http.hpp>
#include <mcp/http_oauth.hpp>
#endif
#if defined(MCP_TEST_EXPECT_MTLS) != defined(MCP_HTTP_MTLS)
#error "Installed MCP target disagrees with the selected mTLS option"
#endif
#ifdef MCP_TEST_EXPECT_MTLS
#include <mcp/http_mtls.hpp>
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
#error "The installed mTLS target must export the cpp-httplib OpenSSL backend"
#endif
#endif

#ifdef MCP_CONSUMER_HTTP
namespace {
class EmptyCredentialStore : public mcp::OAuthCredentialStore {
  public:
    std::optional<mcp::OAuthCredentials>
    load(const mcp::OAuthCredentialKey &) override {
        return std::nullopt;
    }
    void save(const mcp::OAuthCredentials &) override {}
    void erase(const mcp::OAuthCredentialKey &) override {}
};
} // namespace
#endif

int main() {
    mcp::Server server{"installed-consumer", "0.1.0"};
    std::istringstream input{
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}\n"};
    std::ostringstream output;
    if (mcp::run_stdio(server, input, output) != 0) {
        return 1;
    }
    const auto response = mcp::Json::parse(output.str());
    if (!response.contains("result") || response.at("id") != 1) {
        return 2;
    }
    const auto *volatile default_capacity = &mcp::TaskStore::default_capacity;
    const auto *volatile default_ttl = &mcp::TaskStore::default_ttl;
    auto tasks = std::make_shared<mcp::TaskStore>(*default_capacity);
    if (*default_ttl <= std::chrono::milliseconds::zero() ||
        !tasks->snapshot(tasks->create()).contains("taskId")) {
        return 3;
    }
#ifdef MCP_CONSUMER_HTTP
    auto http_server =
        std::make_shared<mcp::Server>("installed-http-consumer", "0.1.0");
    mcp::HttpTransport transport{
        http_server,
        {.access = mcp::HttpOptions::Access::InsecureLocalDevelopment}};
    httplib::Server http;
    transport.mount(http);
    const mcp::OAuthCredentialKey key{
        "https://issuer.example", "https://resource.example/mcp", "consumer"};
    auto credentials = std::make_shared<EmptyCredentialStore>();
#ifdef MCP_TEST_EXPECT_MTLS
    auto oauth = mcp::make_oauth_http_client_transport(key, credentials);
    mcp::Client oauth_client(oauth.transport());
#else
    try {
        (void)mcp::make_oauth_http_client_transport(key, credentials);
        return 4;
    } catch (const std::invalid_argument &) {
        // This build exposes the factory but has no HTTPS backend.
    }
#endif
#endif
#ifdef MCP_TEST_EXPECT_MTLS
    try {
        (void)mcp::make_mtls_server(
            {"missing-cert.pem", "missing-key.pem", "missing-ca.pem"});
        return 5;
    } catch (const std::runtime_error &) {
        // The TLS backend is linked and reports the missing certificate.
    }
#endif
    std::cout << "Installed MCP consumer linked and ran successfully\n";
}
