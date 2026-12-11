#pragma once

#include <mcp/client.hpp>

namespace mcp::detail {

SchemaCompatibility compare_schema_subset(const Json &source,
                                          const Json &target);

} // namespace mcp::detail
