#pragma once

#include <mcp/types.hpp>

#include <string>
#include <string_view>

namespace mcp::detail {

[[nodiscard]] inline bool json_string_equals(const Json &value, std::string_view expected) {
    return value.is_string() &&
           std::string_view(value.get_ref<const std::string &>()) == expected;
}

} // namespace mcp::detail
