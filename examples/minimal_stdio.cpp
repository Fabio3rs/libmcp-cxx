#include <mcp/stdio.hpp>

double reciprocal(int value) {
    if (value == 0) throw mcp::ToolError("Zero has no reciprocal");
    return 1.0 / value;
}

int main() {
    mcp::Server server{"minimal", "1"};
    server.tool("reciprocal", "Return the reciprocal of a nonzero integer",
                mcp::args("value"), reciprocal);
    return mcp::run_stdio(server);
}
