#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>

namespace mcp::detail::http_wire {

inline std::string_view trim(std::string_view value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front())))
        value.remove_prefix(1);
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back())))
        value.remove_suffix(1);
    return value;
}

inline std::string lower(std::string value) {
    for (char& c : value)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return value;
}

inline bool valid_session_id(std::string_view id) {
    return !id.empty() && id.size() <= 256
        && std::ranges::all_of(id, [](unsigned char c) { return c >= 0x21 && c <= 0x7e; });
}

} // namespace mcp::detail::http_wire
