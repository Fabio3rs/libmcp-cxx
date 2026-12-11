#pragma once

#include <mcp/types.hpp>

#include <optional>
#include <string_view>

namespace mcp::detail {

// The visitor receives a property name only for a direct "properties" edge.
// Literal instance values in keywords such as "const" and "examples" are data.
template <class Node, class Visitor>
bool visit_subschemas(Node &schema, Visitor visit) {
    if (!schema.is_object()) {
        return true;
    }
    for (auto &&[keyword, value] : schema.items()) {
        if (keyword == "properties" || keyword == "$defs" ||
            keyword == "definitions" || keyword == "patternProperties" ||
            keyword == "dependentSchemas" || keyword == "dependencies") {
            if (!value.is_object()) {
                continue;
            }
            for (auto &&[name, child] : value.items()) {
                const std::optional<std::string_view> property =
                    keyword == "properties"
                        ? std::optional<std::string_view>(name)
                        : std::nullopt;
                if (!visit(child, property)) {
                    return false;
                }
            }
        } else if (keyword == "allOf" || keyword == "oneOf" ||
                   keyword == "anyOf" || keyword == "prefixItems" ||
                   (keyword == "items" && value.is_array())) {
            for (auto &child : value) {
                if (!visit(child, std::nullopt)) {
                    return false;
                }
            }
        } else if (keyword == "items" || keyword == "additionalItems" ||
                   keyword == "not" || keyword == "if" || keyword == "then" ||
                   keyword == "else" || keyword == "contains" ||
                   keyword == "propertyNames" ||
                   keyword == "additionalProperties" ||
                   keyword == "unevaluatedProperties" ||
                   keyword == "unevaluatedItems" ||
                   keyword == "contentSchema") {
            if (!visit(value, std::nullopt)) {
                return false;
            }
        }
    }
    return true;
}
} // namespace mcp::detail
