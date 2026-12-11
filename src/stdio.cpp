#include <mcp/stdio.hpp>
#include <mcp/client.hpp>
#include <mcp/protocol.hpp>
#include <mcp/server.hpp>
#include <mcp/types.hpp>
#include <cstddef>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>

namespace mcp {
namespace {

void validate_limits(StdioOptions options) {
    if (options.max_message_bytes == 0 || options.max_json_depth == 0)
        throw std::invalid_argument("stdio limits must be positive");
}

struct Frame {
    std::string line;
    bool too_large = false;
    bool saw_byte = false;
};

Frame read_frame(std::istream& input, std::size_t max_bytes) {
    Frame frame;
    char ch;
    while (input.get(ch)) {
        frame.saw_byte = true;
        if (ch == '\n') break;
        if (frame.line.size() < max_bytes) frame.line.push_back(ch);
        else frame.too_large = true; // Drain the remainder without allocating.
    }
    return frame;
}

} // namespace

ClientTransport stdio_client_transport(std::istream& input, std::ostream& output, StdioOptions options) {
    validate_limits(options);
    return {
        [&output](const Json& value, std::optional<ProtocolVersion>) {
            output << value.dump() << '\n' << std::flush;
            if (!output) throw std::runtime_error("Could not write MCP stdio message");
        },
        [&input, options]() -> std::optional<Json> {
            const auto frame = read_frame(input, options.max_message_bytes);
            if (input.bad() || (input.fail() && !input.eof()))
                throw std::runtime_error("Could not read MCP stdio message");
            if (!frame.saw_byte) return std::nullopt;
            if (frame.too_large) throw ParseError("MCP stdio message exceeds configured byte limit");
            return parse_message(frame.line, options.max_json_depth);
        },
    };
}

int run_stdio(const Server& server, std::istream& input, std::ostream& output, StdioOptions options) {
    validate_limits(options);
    Session session;
    server.seal();
    for (;;) {
        const auto frame = read_frame(input, options.max_message_bytes);
        if (!frame.saw_byte) return input.bad() ? 2 : 0;
        const auto previous_session = session;
        std::optional<Json> response;
        if (frame.too_large) response = rpc_error(nullptr, -32600, "Message exceeds configured byte limit");
        else {
            try {
                response = server.dispatch(session, parse_message(frame.line, options.max_json_depth));
            } catch (const ParseError& e) {
                response = rpc_error(nullptr, -32700, e.what());
            }
        }
        if (response) {
            std::string encoded;
            try {
                encoded = response->dump();
            } catch (const Json::type_error&) {
                // Parsed request IDs are valid UTF-8. Keep the ID, but never
                // copy the serializer's diagnostic into the reply.
                session = previous_session;
                encoded = rpc_error(response->at("id"), -32603, "Could not serialize MCP response").dump();
            }
            output << encoded << '\n';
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
