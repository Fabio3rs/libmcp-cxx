#pragma once
#include <mcp/api.hpp>
#include <mcp/client.hpp>
#include <mcp/server.hpp>
#include <cstddef>
#include <iosfwd>

namespace mcp {
struct StdioOptions {
    std::size_t max_message_bytes = 1024 * 1024;
    std::size_t max_json_depth = 64;
};
// Streams must outlive the transport. The caller owns process startup and pipes.
MCP_STDIO_API ClientTransport stdio_client_transport(std::istream& input MCP_LIFETIME_BOUND,
                                                    std::ostream& output MCP_LIFETIME_BOUND,
                                                    StdioOptions options = {});
MCP_STDIO_API int run_stdio(const Server& server, std::istream& input,
                           std::ostream& output, StdioOptions options = {});
MCP_STDIO_API int run_stdio(const Server& server, StdioOptions options = {});
}
