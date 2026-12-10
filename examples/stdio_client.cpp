#include "client_tools.hpp"

#include <mcp/stdio.hpp>

int main() {
    try {
        run_sum_client(mcp::stdio_client_transport(std::cin, std::cout));
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
