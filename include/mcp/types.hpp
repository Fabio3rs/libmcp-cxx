#pragma once

#include <mcp/validation_error.hpp>

#include <cstddef>
#include <nlohmann/json.hpp>

namespace mcp::detail {
inline constexpr unsigned json_minor_version = 12;
}

// Json crosses the compiled library boundary: headers and binaries must agree.
static_assert(NLOHMANN_JSON_VERSION_MAJOR == 3 &&
                  NLOHMANN_JSON_VERSION_MINOR ==
                      mcp::detail::json_minor_version &&
                  NLOHMANN_JSON_VERSION_PATCH == 0,
              "This prototype requires nlohmann/json 3.12.0 on both sides of "
              "the public ABI");

namespace mcp {

using Json = nlohmann::json;
namespace detail {
inline constexpr std::size_t default_message_bytes = 1U << 20U;
inline constexpr std::size_t default_json_depth = 64;
} // namespace detail

} // namespace mcp
