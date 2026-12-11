#include <mcp/http_mtls.hpp>

#include <chrono>
#include <filesystem>
#include <iostream>
#include <thread>

namespace {

void check(bool valid, const char *message) {
    if (!valid) {
        throw std::runtime_error(message);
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
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) {
        return 2;
    }
    try {
        test_mtls(argv[1]);
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
