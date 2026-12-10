#pragma once

#include <mcp/validation_error.hpp>

#include <nlohmann/json.hpp>

// Json crosses the compiled library boundary: headers and binaries must agree.
static_assert(NLOHMANN_JSON_VERSION_MAJOR == 3 && NLOHMANN_JSON_VERSION_MINOR == 12 &&
              NLOHMANN_JSON_VERSION_PATCH == 0,
              "This prototype requires nlohmann/json 3.12.0 on both sides of the public ABI");

namespace mcp {

using Json = nlohmann::json;

} // namespace mcp
