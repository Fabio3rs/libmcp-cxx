#include <mcp/stdio.hpp>
#include <iostream>
#include <string>

namespace mcp {
int run_stdio(const Server& server, std::istream& input, std::ostream& output, StdioOptions options) {
    if (options.max_message_bytes == 0 || options.max_json_depth == 0)
        throw std::invalid_argument("stdio limits must be positive");
    Session session;
    server.seal();
    for (;;) {
        std::string line;
        bool too_large = false, saw_byte = false;
        char ch;
        while (input.get(ch)) {
            saw_byte = true;
            if (ch == '\n') break;
            if (line.size() < options.max_message_bytes) line.push_back(ch);
            else too_large = true; // Keep draining this line without allocating.
        }
        if (!saw_byte) return input.bad() ? 2 : 0;
        std::optional<Json> response;
        if (too_large) response = rpc_error(nullptr, -32600, "Message exceeds configured byte limit");
        else {
            try {
                response = server.dispatch(session, parse_message(line, options.max_json_depth));
            } catch (const ParseError& e) {
                response = rpc_error(nullptr, -32700, e.what());
            }
        }
        if (response) {
            output << response->dump() << '\n';
            output.flush();
            if (!output) return 3;
        }
        if (input.eof()) return 0;
        if (input.bad()) return 2;
    }
}
int run_stdio(const Server& server, StdioOptions options) {
    return run_stdio(server, std::cin, std::cout, options);
}
}
