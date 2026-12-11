#pragma once

#include <httplib.h>

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>

namespace mcp::detail::http_wire {

inline std::string_view trim(std::string_view value) {
    while (!value.empty() &&
           (std::isspace(static_cast<unsigned char>(value.front())) != 0)) {
        value.remove_prefix(1);
    }
    while (!value.empty() &&
           (std::isspace(static_cast<unsigned char>(value.back())) != 0)) {
        value.remove_suffix(1);
    }
    return value;
}

inline std::string lower(std::string value) {
    for (char &c : value) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return value;
}

inline std::string_view name_field(std::string_view method) {
    if (method == "resources/read") {
        return "uri";
    }
    if (method == "tools/call" || method == "prompts/get") {
        return "name";
    }
    if (method == "tasks/get" || method == "tasks/update" ||
        method == "tasks/cancel") {
        return "taskId";
    }
    return {};
}

inline std::string encoded_name(const std::string &value) {
    return "=?base64?" + httplib::detail::base64_encode(value) + "?=";
}

inline bool plain_name(const std::string &value) {
    return trim(value) == value &&
           !(value.starts_with("=?base64?") && value.ends_with("?=")) &&
           std::ranges::all_of(value, [](unsigned char ch) {
               return ch == '\t' || (ch >= ' ' && ch <= '~');
           });
}

inline bool valid_session_id(std::string_view id) {
    constexpr std::size_t max_session_id_length = 256;
    return !id.empty() && id.size() <= max_session_id_length &&
           std::ranges::all_of(
               id, [](unsigned char c) { return c >= '!' && c <= '~'; });
}

} // namespace mcp::detail::http_wire
