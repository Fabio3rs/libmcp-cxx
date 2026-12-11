#pragma once

#include <mcp/validation_error.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace mcp::detail {

// Lead-byte ranges and second-byte boundaries from RFC 3629.
inline constexpr unsigned char first_two_byte_lead = 0xc2;
inline constexpr unsigned char first_three_byte_lead = 0xe0;
inline constexpr unsigned char surrogate_lead = 0xed;
inline constexpr unsigned char first_four_byte_lead = 0xf0;
inline constexpr unsigned char last_four_byte_lead = 0xf4;
inline constexpr unsigned char three_byte_boundary = 0xa0;
inline constexpr unsigned char four_byte_boundary = 0x90;
inline constexpr unsigned continuation_mask = 0xc0U;
inline constexpr unsigned continuation_tag = 0x80U;

inline std::size_t json_utf8_width(std::string_view text, std::size_t offset,
                                   std::string_view path) {
    const auto byte = [&](std::size_t i) {
        return static_cast<unsigned char>(text.at(i));
    };
    const auto lead = byte(offset);
    std::size_t size = 2;
    if (lead >= first_four_byte_lead) {
        size = 4;
    } else if (lead >= first_three_byte_lead) {
        size = 3;
    }
    const auto invalid = [&] {
        return ValidationError(std::string(path),
                               "invalid UTF-8 in JSON output");
    };
    if (lead < first_two_byte_lead || lead > last_four_byte_lead ||
        text.size() - offset < size) {
        throw invalid();
    }
    const auto second = byte(offset + 1);
    if ((lead == first_three_byte_lead && second < three_byte_boundary) ||
        (lead == surrogate_lead && second >= three_byte_boundary) ||
        (lead == first_four_byte_lead && second < four_byte_boundary) ||
        (lead == last_four_byte_lead && second >= four_byte_boundary)) {
        throw invalid();
    }
    for (std::size_t i = 1; i < size; ++i) {
        if ((byte(offset + i) & continuation_mask) != continuation_tag) {
            throw invalid();
        }
    }
    return size;
}

inline void validate_json_utf8(std::string_view text, std::string_view path) {
    constexpr std::uint64_t high_bits = 0x8080808080808080ULL;
    using Chunk = std::array<std::uint64_t, 4>;
    while (!text.empty()) {
        if (text.size() >= sizeof(Chunk)) {
            Chunk words;
            std::memcpy(words.data(), text.data(), sizeof(words));
            if (((words.at(0) | words.at(1) | words.at(2) | words.at(3)) &
                 high_bits) == 0) {
                text.remove_prefix(sizeof(words));
                continue;
            }
        }
        if (static_cast<unsigned char>(text.front()) < continuation_tag) {
            text.remove_prefix(1);
        } else {
            text.remove_prefix(json_utf8_width(text, 0, path));
        }
    }
}

} // namespace mcp::detail
