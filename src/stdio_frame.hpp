#pragma once

#include <mcp/stdio.hpp>

#include <istream>
#include <stdexcept>
#include <string>

namespace mcp::detail {

inline void validate_limits(const StdioOptions &options) {
    if (options.max_message_bytes == 0 || options.max_json_depth == 0) {
        throw std::invalid_argument("stdio limits must be positive");
    }
}

struct Frame {
    std::string line;
    bool too_large = false;
    bool saw_byte = false;
};

inline Frame read_frame(std::istream &stream, std::size_t max_bytes,
                        bool drain = true) {
    // Reading through a tied stream may flush the output concurrently with a
    // request worker or the discovery timer. Each writer flushes its own frame.
    std::istream input(stream.rdbuf());
    input.clear(stream.rdstate());
    Frame frame;
    char ch{};
    while (input.get(ch)) {
        frame.saw_byte = true;
        if (ch == '\n') {
            break;
        }
        if (frame.line.size() < max_bytes) {
            frame.line.push_back(ch);
        } else {
            frame.too_large = true;
            if (!drain) {
                break;
            }
        }
    }
    stream.setstate(input.rdstate());
    return frame;
}

} // namespace mcp::detail
