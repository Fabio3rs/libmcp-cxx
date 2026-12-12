#pragma once

#include <stdexcept>
#include <string_view>

namespace mcp::detail {

inline void validate_app_uri(std::string_view uri) {
    constexpr std::string_view prefix = "ui://";
    if (!uri.starts_with(prefix) || uri.size() == prefix.size() ||
        uri[prefix.size()] == '/' ||
        uri.find_first_of(" \t\r\n") != std::string_view::npos) {
        throw std::invalid_argument("MCP Apps resources require a ui:// URI");
    }
}

} // namespace mcp::detail
