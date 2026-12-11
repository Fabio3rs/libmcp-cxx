#pragma once

#include "http_wire.hpp"
#include "schema_children.hpp"

#include <mcp/types.hpp>

#include <cmath>
#include <cstdint>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace mcp::detail::http_wire {

struct ParameterHeader {
    std::string name;
    std::string type;
    std::vector<std::string> path;
};

using ParameterHeaders = std::vector<ParameterHeader>;

inline bool field_token(std::string_view name) {
    constexpr std::string_view punctuation = "!#$%&'*+-.^_`|~";
    return !name.empty() && std::ranges::all_of(name, [&](char ch) {
        return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
               (ch >= '0' && ch <= '9') || punctuation.contains(ch);
    });
}

// Only "properties" selects a fixed location in the instance. Walk the
// remaining schema keywords to reject annotations in ambiguous locations.
inline std::optional<ParameterHeaders> parameter_headers(const Json &schema) {
    ParameterHeaders headers;
    std::set<std::string> names;
    const auto visit = [&](auto &&self, const Json &node,
                           const std::vector<std::string> &path,
                           bool reachable) -> bool {
        if (!node.is_object()) {
            return true;
        }
        const auto annotation = node.find("x-mcp-header");
        if (annotation != node.end()) {
            const auto type = node.find("type");
            if (!reachable || path.empty() || !annotation->is_string() ||
                !field_token(annotation->get_ref<const std::string &>()) ||
                type == node.end() ||
                (*type != "string" && *type != "integer" &&
                 *type != "boolean")) {
                return false;
            }
            auto name = "Mcp-Param-" + annotation->get<std::string>();
            if (!names.insert(lower(name)).second) {
                return false;
            }
            headers.emplace_back(std::move(name), type->get<std::string>(),
                                 path);
        }
        return visit_subschemas(
            node,
            [&](const Json &child, std::optional<std::string_view> property) {
                if (!reachable || !property) {
                    return self(self, child, path, false);
                }
                auto nested = path;
                nested.emplace_back(*property);
                return self(self, child, nested, true);
            });
    };
    if (!visit(visit, schema, {}, true)) {
        return std::nullopt;
    }
    return headers;
}

inline std::optional<std::string> parameter_value(const ParameterHeader &header,
                                                  const Json &arguments) {
    // Traverse object properties only. JSON pointers can also index arrays,
    // which would select an unintended value in a malformed request.
    const Json *value = &arguments;
    for (const auto &property : header.path) {
        if (!value->is_object()) {
            return std::nullopt;
        }
        const auto child = value->find(property);
        if (child == value->end()) {
            return std::nullopt;
        }
        value = &*child;
    }
    if (value->is_null()) {
        return std::nullopt;
    }
    if (header.type == "string" && value->is_string()) {
        return value->get<std::string>();
    }
    if (header.type == "boolean" && value->is_boolean()) {
        return value->dump();
    }
    if (header.type == "integer" && value->is_number()) {
        constexpr double safe_limit = 9007199254740991.0;
        const auto number = value->get<double>();
        if (std::abs(number) <= safe_limit && std::trunc(number) == number) {
            return std::to_string(static_cast<std::int64_t>(number));
        }
    }
    throw std::invalid_argument("Invalid tool argument for " + header.name);
}

inline bool matches_value(const std::string &header, const std::string &body) {
    return (plain_name(body) && header == body) || header == encoded_name(body);
}

} // namespace mcp::detail::http_wire
