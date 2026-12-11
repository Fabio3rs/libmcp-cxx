#pragma once

#include <mcp/api.hpp>

#include <stdexcept>
#include <string>
#include <utility>

namespace mcp {

class MCP_CORE_API ValidationError : public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;

    ValidationError(std::string path, std::string message)
        : std::runtime_error(std::move(path) + ": " + std::move(message)) {}
};

} // namespace mcp
