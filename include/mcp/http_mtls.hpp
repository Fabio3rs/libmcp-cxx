#pragma once

#include <mcp/http.hpp>

#ifdef MCP_HTTP_MTLS

#include <stdexcept>

namespace mcp {

struct TlsIdentityFiles {
    std::string certificate;
    std::string private_key;
    std::string peer_ca;
};

[[nodiscard]] inline std::unique_ptr<httplib::SSLServer>
make_mtls_server(const TlsIdentityFiles &files) {
    if (files.certificate.empty() || files.private_key.empty() ||
        files.peer_ca.empty()) {
        throw std::invalid_argument(
            "mTLS requires certificate, key and peer CA");
    }
    auto server = std::make_unique<httplib::SSLServer>(
        files.certificate.c_str(), files.private_key.c_str(),
        files.peer_ca.c_str());
    if (!server->is_valid()) {
        throw std::runtime_error("Could not configure the mTLS listener");
    }
    return server;
}

[[nodiscard]] inline std::unique_ptr<httplib::Client>
make_mtls_client(const std::string &origin, const TlsIdentityFiles &files) {
    if (!origin.starts_with("https://") || files.certificate.empty() ||
        files.private_key.empty() || files.peer_ca.empty()) {
        throw std::invalid_argument(
            "mTLS requires HTTPS, certificate, key and peer CA");
    }
    auto client = std::make_unique<httplib::Client>(origin, files.certificate,
                                                    files.private_key);
    if (!client->is_valid()) {
        throw std::runtime_error("Could not configure the mTLS client");
    }
    client->set_follow_location(false);
    client->enable_system_ca(false);
    client->set_ca_cert_path(files.peer_ca);
    client->enable_server_certificate_verification(true);
    client->enable_server_hostname_verification(true);
    return client;
}

namespace auth {
using CertificateMapper =
    std::function<std::optional<AuthContext>(const httplib::tls::PeerCert &)>;

// Pair this callback with a listener that requires verified peer certificates,
// such as make_mtls_server. The mapper selects the identity and its scopes.
[[nodiscard]] inline auto mtls(CertificateMapper mapper) {
    if (!mapper) {
        throw std::invalid_argument("mTLS requires an identity mapper");
    }
    return [mapper = std::move(mapper)](
               const httplib::Request &request) -> std::optional<AuthContext> {
        auto certificate = request.peer_cert();
        return certificate ? mapper(certificate) : std::nullopt;
    };
}
} // namespace auth
} // namespace mcp

#endif
