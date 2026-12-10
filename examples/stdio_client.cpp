#include "client_tools.hpp"

#include <mcp/stdio.hpp>

int main(int argc, char** argv) {
    const bool dynamic = argc == 2 && std::string_view(argv[1]) == "--dynamic";
    if (argc > 1 && !dynamic) {
        std::cerr << "Usage: mcp_stdio_client_demo [--dynamic]\n";
        return 2;
    }
    try {
        auto transport = mcp::stdio_client_transport(std::cin, std::cout);
        if (!dynamic) {
            run_sum_client(std::move(transport));
        } else {
            mcp::Client client(std::move(transport));
            (void)client.initialize("dynamic-client", "1");
            const auto listing = client.list_tools();
            const auto tool = std::ranges::find(listing.tools, "sum", &mcp::RemoteTool::name);
            if (tool == listing.tools.end()) throw std::runtime_error("Remote server does not advertise sum");
            const auto response = client.call_dynamic(tool->name, {{"a", 20}, {"b", 22}});
            if (response.at("structuredContent").at("value") != 42)
                throw std::runtime_error("Unexpected sum result");
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
