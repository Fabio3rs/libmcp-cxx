#include "client_tools.hpp"

#include <mcp/http.hpp>

#include <charconv>
#include <chrono>
#include <string_view>

int main(int argc, char **argv) {
    if (argc != 2) {
        std::cerr << "Usage: mcp_http_client_demo PORT\n";
        return 2;
    }
    const std::string_view argument(argv[1]);
    int port = 0;
    const auto [end, error] = std::from_chars(
        argument.data(), argument.data() + argument.size(), port);
    if (error != std::errc{} || end != argument.data() + argument.size() ||
        port <= 0 || port > 65535) {
        std::cerr << "Invalid TCP port\n";
        return 2;
    }
    try {
        using namespace std::chrono_literals;
        httplib::Client http("127.0.0.1", port);
        http.set_connection_timeout(5s);
        http.set_read_timeout(5s);
        http.set_write_timeout(5s);
        http.set_keep_alive(true);
        mcp::HttpClientTransport transport(http);
        run_sum_client(transport.transport());
        transport.close();
        transport.close();
        return 0;
    } catch (const std::exception &failure) {
        std::cerr << failure.what() << '\n';
        return 1;
    }
}
