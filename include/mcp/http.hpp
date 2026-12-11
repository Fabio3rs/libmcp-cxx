#pragma once

// cpp-httplib 0.65 requires Windows 10 APIs. Select that baseline before
// including Windows headers, while preserving an explicit consumer target.
#if defined(_WIN32) && !defined(_WIN32_WINNT)
#define _WIN32_WINNT 0x0A00
#endif

#include <mcp/api.hpp>
#include <mcp/server.hpp>
#include <mcp/client.hpp>
#include <httplib.h>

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
static_assert(std::string_view(CPPHTTPLIB_VERSION) == "0.65.0",
              "mcp::http prototype requires cpp-httplib 0.65.0 in SDK and host");

struct HttpOptions {
    // An absent Origin is permitted; a present Origin requires an exact match.
    std::vector<std::string> allowed_origins;
    std::size_t max_sessions = 128;
    std::size_t max_body_bytes = 1024 * 1024;
    // Idle time after the last POST completes. An active call does not expire.
    std::chrono::seconds session_ttl{1800};
    // Optional host-provided CSPRNG. IDs must be unique, unguessable visible ASCII.
    // Defaults use OS random bytes on Windows and Apple platforms, and a
    // nondeterministic std::random_device on other hosts.
    std::function<std::string()> session_id_generator;
};

// Stateful JSON-response subset of MCP Streamable HTTP (2025-11-25).
// No SSE, OAuth, TLS, reverse-proxy trust, or remote deployment policy is supplied.
// Register tools before mounting. Each installed handler retains shared ownership
// of the RPC server and transport state, so destroying this handle is safe.
class MCP_HTTP_API HttpTransport {
public:
    explicit HttpTransport(std::shared_ptr<const Server> server,
                           HttpOptions options = {});
    void mount(httplib::Server& http, const std::string& path = "/mcp") const;

private:
    struct State;
    std::shared_ptr<State> state_;
};

struct HttpClientOptions {
    std::string path = "/mcp";
    std::size_t max_body_bytes = 1024 * 1024;
    std::size_t max_json_depth = 64;
};

// One synchronous MCP session over a caller-owned HTTP client. Supports JSON
// and finite POST event streams. The HTTP client owns timeouts and TLS policy.
class MCP_HTTP_API HttpClientTransport {
public:
    // The HTTP client must outlive this adapter and any transport obtained from it.
    explicit HttpClientTransport(httplib::Client& client MCP_LIFETIME_BOUND, HttpClientOptions options = {});
    [[nodiscard]] ClientTransport transport() const;
    void close();

private:
    struct State;
    std::shared_ptr<State> state_;
};

} // namespace mcp
