#pragma once
#include <mcp/api.hpp>
#include <mcp/server.hpp>
#include <cstddef>
#include <iosfwd>

namespace mcp {
struct StdioOptions {
    std::size_t max_message_bytes = 1024 * 1024;
    std::size_t max_json_depth = 64;
};
MCP_STDIO_API int run_stdio(const Server& server, std::istream& input,
                           std::ostream& output, StdioOptions options = {});
MCP_STDIO_API int run_stdio(const Server& server, StdioOptions options = {});
}
