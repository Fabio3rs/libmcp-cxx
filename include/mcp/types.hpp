#pragma once

#include <nlohmann/json.hpp>

// Json crosses the compiled library boundary: headers and binaries must agree.
static_assert(NLOHMANN_JSON_VERSION_MAJOR == 3 && NLOHMANN_JSON_VERSION_MINOR == 12 &&
              NLOHMANN_JSON_VERSION_PATCH == 0,
              "This prototype requires nlohmann/json 3.12.0 on both sides of the public ABI");

#include <stdexcept>
#include <string>
#include <utility>

namespace mcp {

using Json = nlohmann::json;

class ValidationError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;

    ValidationError(std::string path, std::string message)
        : std::runtime_error(std::move(path) + ": " + std::move(message)) {}
};

} // namespace mcp
