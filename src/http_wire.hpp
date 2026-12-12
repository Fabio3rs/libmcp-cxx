#pragma once

#include <httplib.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <string>
#include <string_view>
#include <utility>

namespace mcp::detail::http_wire {

inline bool valid_host(std::string_view authority) {
    const auto separator =
        authority.starts_with("[") ? authority.find(']') : authority.find(':');
    const bool ipv6 = authority.starts_with("[");
    if (ipv6 && separator == std::string_view::npos) {
        return false;
    }
    const auto hostname = authority.substr(0, separator);
    if (ipv6) {
        const auto address = std::string(hostname.substr(1));
        if (address.find(':') == std::string::npos ||
            !httplib::detail::is_ip_address(address)) {
            return false;
        }
    } else if (hostname.empty() ||
               hostname.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJ"
                                          "KLMNOPQRSTUVWXYZ0123456789-.") !=
                   std::string_view::npos) {
        return false;
    }
    if (separator == std::string_view::npos) {
        return true;
    }
    auto port = authority.substr(separator + (ipv6 ? 1 : 0));
    if (ipv6 && port.empty()) {
        return true;
    }
    if (!port.starts_with(":")) {
        return false;
    }
    port.remove_prefix(1);
    unsigned value{};
    const auto [end, error] =
        std::from_chars(port.data(), port.data() + port.size(), value);
    return error == std::errc{} && end == port.data() + port.size() &&
           value > 0 && value <= 65535;
}

std::pair<std::string, std::string>
oauth_resource_target(std::string_view resource);

inline bool valid_bearer_token(std::string_view token) {
    const auto padding = token.find('=');
    const auto value = token.substr(0, padding);
    return !value.empty() &&
           value.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQ"
                                   "RSTUVWXYZ0123456789-._~+/") ==
               std::string_view::npos &&
           (padding == std::string_view::npos ||
            token.find_first_not_of('=', padding) == std::string_view::npos);
}

inline bool valid_oauth_scope(std::string_view scope) {
    return !scope.empty() && std::ranges::all_of(scope, [](unsigned char c) {
        return c >= 0x21 && c <= 0x7e && c != '"' && c != '\\';
    });
}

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
