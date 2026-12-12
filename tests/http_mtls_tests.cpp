#include <mcp/http_mtls.hpp>
#include <mcp/http_oauth.hpp>

#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <thread>

namespace {

void check(bool valid, const char *message) {
    if (!valid) {
        throw std::runtime_error(message);
    }
}

void test_oauth_transport(const std::filesystem::path &directory) {
    using namespace std::chrono_literals;
    class Store : public mcp::OAuthCredentialStore {
      public:
        std::optional<mcp::OAuthCredentials>
        load(const mcp::OAuthCredentialKey &) override {
            if (before_load) {
                before_load();
            }
            return value;
        }
        void save(const mcp::OAuthCredentials &credentials) override {
            value = credentials;
        }
        void erase(const mcp::OAuthCredentialKey &) override { value.reset(); }
        std::optional<mcp::OAuthCredentials> value;
        std::function<void()> before_load;
    };
    httplib::SSLServer http((directory / "server.pem").string().c_str(),
                            (directory / "server.key").string().c_str());
    const auto port = http.bind_to_any_port("127.0.0.1");
    check(port > 0, "Could not bind OAuth TLS listener");
    const auto origin = "https://127.0.0.1:" + std::to_string(port);
    const mcp::OAuthCredentialKey key{"https://issuer.example.test/tenant",
                                      origin + "/oauth", "public-client"};
    auto server = std::make_shared<mcp::Server>("oauth-transport", "1");
    server->tool("example", mcp::args(), [] { return 42; });
    std::atomic<unsigned> initial = 0;
    std::atomic<unsigned> rotated = 0;
    std::atomic<unsigned> catalogs = 0;
    std::atomic<unsigned> redirected = 0;
    mcp::HttpTransport(
        server,
        {.tls = mcp::HttpOptions::TlsDeployment::direct,
         .authorize = [&](const mcp::AuthContext &, const mcp::Json &message) {
             if (message.value("method", "") == "tools/list") {
                 ++catalogs;
             }
             return true;
         },
         .oauth_resource =
             mcp::OAuthResourceMetadata{.resource = key.resource,
                                        .authorization_servers = {key.issuer}},
         .oauth_verify_token = [&](std::string_view token)
             -> std::optional<mcp::OAuthTokenClaims> {
             if (token == "initial.fixture") {
                 ++initial;
             } else if (token == "rotated.fixture") {
                 ++rotated;
             } else {
                 return std::nullopt;
             }
             return mcp::OAuthTokenClaims{
                 .identity = {.subject = "user",
                              .issuer = key.issuer,
                              .expires_at =
                                  std::chrono::system_clock::now() + 1min},
                 .audiences = {key.resource}};
         }})
        .mount(http, "/oauth");
    auto root_key = key;
    root_key.resource = origin;
    mcp::HttpTransport(
        server,
        {.tls = mcp::HttpOptions::TlsDeployment::direct,
         .oauth_resource =
             mcp::OAuthResourceMetadata{.resource = root_key.resource,
                                        .authorization_servers = {root_key.issuer}},
         .oauth_verify_token = [&](std::string_view token)
             -> std::optional<mcp::OAuthTokenClaims> {
             if (token != "origin.fixture") {
                 return std::nullopt;
             }
             return mcp::OAuthTokenClaims{
                 .identity = {.subject = "user",
                              .issuer = root_key.issuer,
                              .expires_at =
                                  std::chrono::system_clock::now() + 1min},
                 .audiences = {root_key.resource}};
         }})
        .mount(http, "/root-resource");
    http.Post("/redirect",
              [](const httplib::Request &, httplib::Response &response) {
                  response.set_redirect("/capture", 307);
              });
    http.Post("/capture",
              [&](const httplib::Request &, httplib::Response &response) {
                  ++redirected;
                  response.status = 200;
              });
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback stop_listener(stop, [&] { http.stop(); });
        http.listen_after_bind();
    });

    const auto store = std::make_shared<Store>();
    const mcp::OAuthHttpClientOptions tls{
        .ca_certificate = (directory / "trusted.pem").string()};
    auto transport = mcp::make_oauth_http_client_transport(key, store, tls);
    mcp::Client modern(transport.transport());
    auto credential = mcp::OAuthCredentials{
        .key = key,
        .token_endpoint = key.issuer + "/token",
        .tokens = {.access_token = "initial.fixture", .expires_in = 1min},
        .obtained_at = std::chrono::system_clock::now()};

    const auto expect_auth_error = [&] {
        try {
            (void)modern.connect_auto("store-test", "1");
        } catch (const mcp::CallError &error) {
            return error.kind() == mcp::CallError::Kind::authentication;
        }
        return false;
    };
    check(expect_auth_error(), "Missing OAuth credentials opened a connection");
    auto wrong = credential;
    wrong.key.resource += "/wrong";
    store->save(wrong);
    check(expect_auth_error(), "Credential from another resource was used");
    auto expired = credential;
    expired.tokens.expires_in = 0s;
    store->save(expired);
    check(expect_auth_error() && initial == 0,
          "Expired OAuth token reached the server");

    store->save(credential);
    (void)modern.connect_auto("store-test", "1");
    check(initial == 1, "Discovery did not carry an OAuth token");
    (void)modern.list_tools();
    check(catalogs == 1, "The initial OAuth catalog was not requested");

    credential.tokens.access_token = "rotated.fixture";
    store->save(credential);
    check(modern.call_async("example").get().at("structuredContent") == 42 &&
              rotated == 2 && initial == 2 && catalogs == 2,
          "The async exchange reused a catalog from a different OAuth token");

    check(modern.call_dynamic("example").at("structuredContent") == 42 &&
              catalogs == 3,
          "The coordinator reused a catalog from a different OAuth token");
    check(modern.call_dynamic("example").at("structuredContent") == 42 &&
              catalogs == 3,
          "Calls with the same credential did not reuse the catalog");

    auto changing_transport =
        mcp::make_oauth_http_client_transport(key, store, tls);
    mcp::Client changing(changing_transport.transport());
    (void)changing.connect_auto("changing-store-test", "1");
    auto replacement = credential;
    replacement.tokens.access_token = "initial.fixture";
    const auto initial_before = initial.load();
    const auto catalogs_before = catalogs.load();
    unsigned loads = 0;
    store->before_load = [&] {
        if (++loads == 2) {
            store->save(replacement);
        }
    };
    bool refused_after_rotation = false;
    try {
        (void)changing.call_dynamic("example");
    } catch (const mcp::CallError &error) {
        refused_after_rotation = error.kind() == mcp::CallError::Kind::binding;
    }
    store->before_load = {};
    check(refused_after_rotation && catalogs == catalogs_before + 1 &&
              initial == initial_before,
          "Rotation after discovery sent a call with a stale schema");
    check(changing.call_dynamic("example").at("structuredContent") == 42 &&
              catalogs == catalogs_before + 2 && initial == initial_before + 2,
          "A fresh call did not rebuild the catalog after a mid-call rotation");
    store->save(credential);

    auto legacy_transport =
        mcp::make_oauth_http_client_transport(key, store, tls);
    mcp::Client legacy(legacy_transport.transport());
    const auto before_legacy = rotated.load();
    (void)legacy.initialize("legacy-store-test", "1");
    check(legacy.close(2s) && rotated == before_legacy + 3,
          "Legacy initialize, notification or DELETE lacked OAuth credentials");

    auto root_options = tls;
    root_options.endpoint = origin + "/root-resource";
    auto root_credential = credential;
    root_credential.key = root_key;
    root_credential.tokens.access_token = "origin.fixture";
    store->save(root_credential);
    auto root_transport =
        mcp::make_oauth_http_client_transport(
            root_key, store, mcp::oauth_http_args::Transport{tls.transport},
            mcp::oauth_http_args::CaCertificate{tls.ca_certificate},
            mcp::oauth_http_args::Endpoint{origin + "/root-resource"});
    mcp::Client root_client(root_transport.transport());
    (void)root_client.connect_auto("origin-resource", "1");
    check(root_client.list_tools().tools.size() == 1,
          "Origin-wide credential did not reach the configured MCP endpoint");
    bool rejected_path_override = false;
    try {
        (void)mcp::make_oauth_http_client_transport(key, store, root_options);
    } catch (const std::invalid_argument &) {
        rejected_path_override = true;
    }
    root_options.endpoint = "https://other.example.test/root-resource";
    bool rejected_origin_override = false;
    try {
        (void)mcp::make_oauth_http_client_transport(
            root_key, store, mcp::oauth_http_args::Endpoint{*root_options.endpoint});
    } catch (const std::invalid_argument &) {
        rejected_origin_override = true;
    }
    check(rejected_path_override && rejected_origin_override,
          "OAuth endpoint override escaped the credential's resource");

    auto redirect_key = key;
    redirect_key.resource = origin + "/redirect";
    credential.key = redirect_key;
    store->save(credential);
    auto redirect_transport =
        mcp::make_oauth_http_client_transport(redirect_key, store, tls);
    mcp::Client redirect_client(redirect_transport.transport());
    try {
        (void)redirect_client.connect_auto("redirect-test", "1");
        throw std::runtime_error("OAuth HTTP client accepted a redirect");
    } catch (const mcp::CallError &error) {
        check(error.kind() == mcp::CallError::Kind::transport &&
                  redirected == 0,
              "OAuth HTTP client forwarded a request after a redirect");
    }
}

void test_mtls(const std::filesystem::path &directory) {
    using namespace std::chrono_literals;
    const auto files = [&](const std::string &name) {
        return mcp::TlsIdentityFiles{(directory / (name + ".pem")).string(),
                                     (directory / (name + ".key")).string(),
                                     (directory / "trusted.pem").string()};
    };
    auto http = mcp::make_mtls_server(files("server"));
    auto server = std::make_shared<mcp::Server>("mutual-tls", "1");
    server->add_tool(mcp::make_tool("restricted", mcp::args(), [] {
                         return 42;
                     }).require_scope("tool:read"));

    mcp::HttpOptions options;
    options.tls = mcp::HttpOptions::TlsDeployment::direct;
    options.authenticate =
        mcp::auth::mtls([](const httplib::tls::PeerCert &certificate)
                            -> std::optional<mcp::AuthContext> {
            for (const auto &san : certificate.sans()) {
                if (san.type != httplib::tls::SanType::URI) {
                    continue;
                }
                if (san.value == "urn:mcp-test:alice") {
                    return mcp::AuthContext{.subject = san.value,
                                            .issuer = "test-ca",
                                            .scopes = {"tool:read"}};
                }
                if (san.value == "urn:mcp-test:bob") {
                    return mcp::AuthContext{.subject = san.value,
                                            .issuer = "test-ca",
                                            .scopes = {}};
                }
            }
            return std::nullopt;
        });
    mcp::HttpTransport(server, std::move(options)).mount(*http);
    const auto port = http->bind_to_any_port("127.0.0.1");
    check(port > 0, "Could not bind TLS listener");
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback stop_listener(stop, [&] { http->stop(); });
        http->listen_after_bind();
    });

    const auto origin = "https://127.0.0.1:" + std::to_string(port);
    httplib::Client missing(origin);
    missing.set_ca_cert_path(files("server").peer_ca);
    missing.set_read_timeout(2s);
    check(!missing.Get("/mcp"), "Accepted a missing client certificate");
    for (const auto *name : {"expired", "untrusted"}) {
        auto rejected = mcp::make_mtls_client(origin, files(name));
        rejected->set_read_timeout(2s);
        check(!rejected->Get("/mcp"), "Accepted an invalid client certificate");
    }
    auto alice = mcp::make_mtls_client(origin, files("alice"));
    mcp::HttpClientTransport alice_transport(*alice);
    mcp::Client alice_rpc(alice_transport.transport());
    (void)alice_rpc.connect_auto("alice", "1");
    check(alice_rpc.call_dynamic("restricted").at("structuredContent") == 42,
          "Authorized peer could not call the tool");

    auto bob = mcp::make_mtls_client(origin, files("bob"));
    mcp::HttpClientTransport bob_transport(*bob);
    mcp::Client bob_rpc(bob_transport.transport());
    (void)bob_rpc.connect_auto("bob", "1");
    check(bob_rpc.list_tools().tools.empty(),
          "Scope protected tool was advertised");
    const auto forbidden = bob->Post(
        "/mcp",
        httplib::Headers{{"Accept", "application/json, text/event-stream"},
                         {"MCP-Protocol-Version", "2026-07-28"},
                         {"Mcp-Method", "tools/call"},
                         {"Mcp-Name", "restricted"}},
        R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"restricted","_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{},"io.modelcontextprotocol/clientInfo":{"name":"bob","version":"1"}}}})",
        "application/json");
    check(forbidden && forbidden->status == 400,
          "Peer without scope called the tool");

    const auto session = alice->Post(
        "/mcp",
        httplib::Headers{{"Accept", "application/json, text/event-stream"}},
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"alice","version":"1"}}})",
        "application/json");
    check(session && session->status == 200 &&
              session->has_header("Mcp-Session-Id"),
          "Legacy session failed");
    const httplib::Headers session_header{
        {"Mcp-Session-Id", session->get_header_value("Mcp-Session-Id")}};
    const auto other = bob->Delete("/mcp", session_header);
    check(other && other->status == 404,
          "Another identity could access the session");
    auto rotated = mcp::make_mtls_client(origin, files("rotated"));
    const auto owner = rotated->Delete("/mcp", session_header);
    check(owner && owner->status == 204,
          "Certificate rotation changed the session owner");

    auto wrong_host = mcp::make_mtls_server(files("server-wrong-host"));
    wrong_host->Get("/probe",
                    [](const httplib::Request &, httplib::Response &response) {
                        response.status = 204;
                    });
    const auto wrong_port = wrong_host->bind_to_any_port("127.0.0.1");
    check(wrong_port > 0, "Could not bind the wrong-host TLS fixture");
    std::jthread wrong_listener([&](std::stop_token stop) {
        std::stop_callback stop_listener(stop, [&] { wrong_host->stop(); });
        wrong_host->listen_after_bind();
    });
    auto verify_host = mcp::make_mtls_client(
        "https://127.0.0.1:" + std::to_string(wrong_port), files("alice"));
    verify_host->set_read_timeout(2s);
    const auto mismatch = verify_host->Get("/probe");
    check(!mismatch &&
              mismatch.error() == httplib::Error::SSLServerHostnameVerification,
          "mTLS client accepted a trusted certificate for a different IP");
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) {
        return 2;
    }
    try {
        test_mtls(argv[1]);
        test_oauth_transport(argv[1]);
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
