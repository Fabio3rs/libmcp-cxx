#pragma once

#include <cstddef>
#include <mcp/api.hpp>
#include <string>

namespace mcp::detail {
inline constexpr std::size_t random_id_hex_size = 64;
MCP_CORE_API std::string random_id();
} // namespace mcp::detail
