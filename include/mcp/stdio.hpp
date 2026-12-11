#pragma once
#include <cstddef>
#include <iosfwd>
#include <mcp/api.hpp>
#include <mcp/client.hpp>
#include <mcp/server.hpp>

namespace mcp {
struct StdioOptions {
    std::size_t max_message_bytes = detail::default_message_bytes;
    std::size_t max_json_depth = detail::default_json_depth;
    // Nonzero lets tools/call and resources/read run concurrently while the
    // reader handles cancellations. Each in-flight request owns a worker.
    std::size_t max_concurrent_requests = 0;
    std::chrono::milliseconds discovery_timeout{std::chrono::seconds(3)};
};
// Streams must outlive the transport. The caller owns process startup and
// pipes.
MCP_STDIO_API ClientTransport stdio_client_transport(
    std::istream &input MCP_LIFETIME_BOUND,
    std::ostream &output MCP_LIFETIME_BOUND, StdioOptions options = {});
MCP_STDIO_API int run_stdio(const Server &server, std::istream &input,
                            std::ostream &output, StdioOptions options = {});
MCP_STDIO_API int run_stdio(const Server &server, StdioOptions options = {});
} // namespace mcp
