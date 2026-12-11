#include <sstream>
#include <string_view>

import mcp;

int main() {
    mcp::Server server{"installed-module", "1"};
    std::istringstream requests(R"({"jsonrpc":"2.0","id":1,"method":"ping"})");
    std::ostringstream responses;
    if (mcp::run_stdio(server, requests, responses) != 0) {
        return 1;
    }
    return mcp::parse_message(responses.str()).at("id") == 1 ? 0 : 1;
}
