#include "schema_compatibility.hpp"
#include <mcp/client.hpp>
#include <mcp/types.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace mcp::detail {
namespace {

std::string_view type(const Json& schema) {
    const auto it = schema.find("type");
    if (it == schema.end()) return {};
    if (!it->is_string()) return "?";
    return it->get_ref<const std::string&>();
}

const Json& empty_schema() {
    static const auto value = Json::object();
    return value;
}

const Json& property_map(const Json& schema) {
    const auto it = schema.find("properties");
    return it == schema.end() ? empty_schema() : *it;
}

const Json* additional_schema(const Json& schema) {
    const auto it = schema.find("additionalProperties");
    if (it == schema.end() || *it == true) return &empty_schema();
    if (*it == false) return nullptr;
    return &*it;
}

bool required(const Json& schema, std::string_view name) {
    const auto it = schema.find("required");
    return it != schema.end() && std::ranges::any_of(*it, [&](const Json& key) { return key == name; });
}

bool annotation(std::string_view key) {
    return key == "title" || key == "description" || key == "$comment" || key == "default" ||
           key == "examples" || key == "deprecated" || key == "readOnly" || key == "writeOnly";
}

bool bound(const Json& value, bool count) {
    if (!value.is_number()) return false;
    const auto number = value.get<long double>();
    if (!std::isfinite(number)) return false;
    if constexpr (std::numeric_limits<long double>::digits < 64) {
        if (value.is_number_integer() &&
            std::abs(number) >= std::ldexp(1.0L, std::numeric_limits<long double>::digits)) return false;
    }
    return !count || (value.is_number_integer() && number >= 0);
}

long double limit(const Json& schema, std::string_view key, long double fallback) {
    const auto it = schema.find(key);
    return it == schema.end() ? fallback : it->get<long double>();
}

constexpr auto infinity = std::numeric_limits<long double>::infinity();

std::string child_path(const std::string& path, std::string_view key) {
    return path + "[" + Json(key).dump() + "]";
}

// Establish that the whole schema uses our subset before drawing conclusions.
std::optional<std::string> unsupported(const Json& schema, const std::string& path, unsigned depth = 0) {
    if (!schema.is_object() || depth == 64) return path + ": unsupported schema structure";
    const auto kind = type(schema);
    if ((kind.empty() && schema.contains("type")) ||
        (!kind.empty() && kind != "object" && kind != "array" && kind != "string" &&
         kind != "integer" && kind != "number" && kind != "boolean" && kind != "null"))
        return path + ": unsupported type";

    for (auto it = schema.begin(); it != schema.end(); ++it) {
        const auto& key = it.key();
        const auto& value = it.value();
        if (key == "type" || annotation(key)) continue;
        if (key == "$schema" && value == "https://json-schema.org/draft/2020-12/schema") continue;
        if (kind == "object") {
            if (key == "additionalProperties") {
                if (!value.is_boolean()) {
                    if (auto error = unsupported(value, child_path(path, key), depth + 1)) return error;
                }
                continue;
            }
            if (key == "required" && value.is_array() &&
                std::ranges::all_of(value, [&](const Json& name) {
                    return name.is_string() && property_map(schema).contains(name.get_ref<const std::string&>());
                })) continue;
            if (key == "properties" && value.is_object()) {
                for (auto child = value.begin(); child != value.end(); ++child) {
                    if (auto error = unsupported(*child, child_path(path, child.key()), depth + 1)) return error;
                }
                continue;
            }
        }
        if (kind == "array") {
            if ((key == "minItems" || key == "maxItems") && bound(value, true)) continue;
            if (key == "items") {
                if (auto error = unsupported(value, path + "[]", depth + 1)) return error;
                continue;
            }
        }
        if (kind == "string" && (key == "minLength" || key == "maxLength") && bound(value, true)) continue;
        if ((kind == "integer" || kind == "number") &&
            (key == "minimum" || key == "maximum") && bound(value, false)) continue;
        return child_path(path, key) + ": unsupported keyword or value";
    }

    const auto min = limit(schema, "minimum", -infinity);
    const auto max = limit(schema, "maximum", infinity);
    if (min > max || (kind == "integer" && std::ceil(min) > std::floor(max)) ||
        limit(schema, "minItems", 0) > limit(schema, "maxItems", infinity) ||
        limit(schema, "minLength", 0) > limit(schema, "maxLength", infinity))
        return path + ": contradictory bounds";
    return std::nullopt;
}

std::optional<std::string> schema_mismatch(const Json& source, const Json& target, const std::string& path) {
    const auto from = type(source);
    const auto to = type(target);
    if (to.empty()) return std::nullopt;
    const bool number_type = from == "integer" || from == "number";
    auto source_min = limit(source, "minimum", -infinity);
    auto source_max = limit(source, "maximum", infinity);
    if (from == "integer") {
        source_min = std::ceil(source_min);
        source_max = std::floor(source_max);
    }
    const bool integer_singleton = from == "number" && source_min == source_max &&
                                   std::trunc(source_min) == source_min;
    if (from != to && !(from == "integer" && to == "number") && !(integer_singleton && to == "integer"))
        return path + ": accepted types differ";
    if (number_type && (source_min < limit(target, "minimum", -infinity) ||
                        source_max > limit(target, "maximum", infinity)))
        return path + ": numeric bounds are wider than the receiving contract";

    const auto range_mismatch = [&](std::string_view min_key, std::string_view max_key) {
        return limit(source, min_key, 0) < limit(target, min_key, 0) ||
               limit(source, max_key, infinity) > limit(target, max_key, infinity);
    };
    if (from == "string" && range_mismatch("minLength", "maxLength"))
        return path + ": string length bounds are wider than the receiving contract";
    if (from == "array") {
        if (range_mismatch("minItems", "maxItems")) return path + ": array length bounds differ";
        if (limit(source, "maxItems", infinity) == 0) return std::nullopt;
        const auto from_item = source.find("items");
        const auto to_item = target.find("items");
        if (to_item != target.end())
            return schema_mismatch(from_item == source.end() ? empty_schema() : *from_item, *to_item, path + "[]");
    }
    if (from == "object") {
        const auto& from_props = property_map(source);
        const auto& to_props = property_map(target);
        const auto* from_extra = additional_schema(source);
        const auto* to_extra = additional_schema(target);
        if (from_extra) {
            if (!to_extra) return path + ": additional properties may be rejected";
            if (auto error = schema_mismatch(*from_extra, *to_extra, child_path(path, "additionalProperties")))
                return error;
        }
        for (auto property = from_props.begin(); property != from_props.end(); ++property) {
            const auto target_property = to_props.find(property.key());
            const auto* accepted = target_property == to_props.end() ? to_extra : &*target_property;
            const auto child = child_path(path, property.key());
            if (!accepted) return child + ": property may be rejected";
            if (auto error = schema_mismatch(*property, *accepted, child)) return error;
        }
        for (auto property = to_props.begin(); property != to_props.end(); ++property) {
            const auto child = child_path(path, property.key());
            if (required(target, property.key()) && !required(source, property.key()))
                return child + ": required property is not guaranteed";
            if (from_extra && !from_props.contains(property.key()))
                if (auto error = schema_mismatch(*from_extra, *property, child)) return error;
        }
    }
    return std::nullopt;
}

} // namespace

SchemaCompatibility compare_schema_subset(const Json& source, const Json& target) {
    if (auto reason = unsupported(source, "$")) return {Compatibility::unknown, "Source " + *reason};
    if (auto reason = unsupported(target, "$")) return {Compatibility::unknown, "Target " + *reason};
    if (auto reason = schema_mismatch(source, target, "$")) return {Compatibility::incompatible, std::move(*reason)};
    return {Compatibility::compatible, {}};
}

} // namespace mcp::detail
