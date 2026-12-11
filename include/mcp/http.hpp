#pragma once

#include <httplib.h>
#include <mcp/api.hpp>
#include <mcp/client.hpp>
#include <mcp/server.hpp>

#include <chrono>
#include <cstddef>
#include <functional>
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
};

// JSON-response Streamable HTTP with legacy sessions and modern stateless POST.
// No SSE, OAuth, TLS, reverse-proxy trust, or remote deployment policy is
// supplied. Register tools before mounting. Each installed handler retains
// shared ownership of the RPC server and transport state, so destroying this
// handle is safe.
class MCP_HTTP_API HttpTransport {
  public:
    explicit HttpTransport(std::shared_ptr<const Server> server,
                           HttpOptions options = {});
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
    struct State;
    std::shared_ptr<State> state_;
};

} // namespace mcp
