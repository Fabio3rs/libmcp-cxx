#include "tools.hpp"
#include <mcp/stdio.hpp>
#include <exception>
#include <iostream>

int main() {
    try {
        mcp::Server server{"typed-cpp-prototypes", "0.1.0"};
        demo::register_tools(server);
        return mcp::run_stdio(server);
    } catch (const std::exception& e) {
        std::cerr << "MCP startup failed: " << e.what() << '\n';
        return 1;
    }
}
