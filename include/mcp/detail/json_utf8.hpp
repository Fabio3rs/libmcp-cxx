#pragma once

#include <mcp/validation_error.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace mcp::detail {

inline std::size_t json_utf8_width(std::string_view text, std::size_t offset, std::string_view path) {
    const auto byte = [&](std::size_t i) { return static_cast<unsigned char>(text[i]); };
    const auto lead = byte(offset);
    const std::size_t size = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    const auto invalid = [&] { return ValidationError(std::string(path), "invalid UTF-8 in JSON output"); };
    if (lead < 0xc2 || lead > 0xf4 || text.size() - offset < size) throw invalid();
    const auto second = byte(offset + 1);
    if ((lead == 0xe0 && second < 0xa0) || (lead == 0xed && second >= 0xa0) ||
        (lead == 0xf0 && second < 0x90) || (lead == 0xf4 && second >= 0x90)) throw invalid();
    for (std::size_t i = 1; i < size; ++i) {
        if ((byte(offset + i) & 0xc0) != 0x80) throw invalid();
    }
    return size;
}

inline void validate_json_utf8(std::string_view text, std::string_view path) {
    for (std::size_t offset = 0; offset < text.size();) {
        // This copy is safe for unaligned strings. The high-bit mask works
        // in either byte order and skips ASCII without decoding each byte.
        std::uint64_t words[4];
        if (text.size() - offset >= sizeof(words)) {
            std::memcpy(words, text.data() + offset, sizeof(words));
            if (((words[0] | words[1] | words[2] | words[3]) & 0x8080808080808080ULL) == 0) {
                offset += sizeof(words);
                continue;
            }
        }
        if (static_cast<unsigned char>(text[offset]) < 0x80) ++offset;
        else offset += json_utf8_width(text, offset, path);
    }
}

} // namespace mcp::detail
