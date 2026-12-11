#include "client_tools.hpp"

#include <mcp/stdio.hpp>

int main(int argc, char **argv) {
    const bool dynamic = argc == 2 && std::string_view(argv[1]) == "--dynamic";
    const bool automatic = argc == 2 && std::string_view(argv[1]) == "--auto";
    if (argc > 1 && !dynamic && !automatic) {
        std::cerr << "Usage: mcp_stdio_client_demo [--dynamic|--auto]\n";
        return 2;
    }
    try {
        auto transport = mcp::stdio_client_transport(std::cin, std::cout);
        if (!dynamic && !automatic) {
            run_sum_client(std::move(transport));
        } else {
            mcp::Client client(std::move(transport));
            if (automatic) {
                (void)client.connect_auto("dynamic-client", "1");
            } else {
                (void)client.initialize("dynamic-client", "1");
            }
            const auto listing = client.list_tools();
            const auto tool =
                std::ranges::find(listing.tools, "sum", &mcp::RemoteTool::name);
            if (tool == listing.tools.end()) {
                throw std::runtime_error(
                    "Remote server does not advertise sum");
            }
            const auto response =
                client.call_dynamic(tool->name, {{"a", 20}, {"b", 22}});
            const auto &sum = response.at("structuredContent");
            if ((sum.is_object() ? sum.at("value") : sum) != 42) {
                throw std::runtime_error("Unexpected sum result");
            }
        }
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
