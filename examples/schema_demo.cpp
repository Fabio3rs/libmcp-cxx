#include "tools.hpp"
#include <iostream>

int main() {
    mcp::Server server{"schema-demo", "0.1.0"};
    demo::register_tools(server);
    std::cout << server.list_tools().dump(2) << '\n';
}
