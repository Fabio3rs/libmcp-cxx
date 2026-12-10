#include <mcp/server.hpp>

mcp::Server make_header_server() {
    return mcp::Server{"header-unit", "1"};
}
