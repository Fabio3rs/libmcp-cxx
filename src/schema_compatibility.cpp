#include "json_string.hpp"
#include "schema_compatibility.hpp"
#include <mcp/client.hpp>
#include <mcp/types.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace mcp::detail {
namespace {

std::string_view type(const Json &schema) {
    const auto it = schema.find("type");
    if (it == schema.end()) {
        return {};
    }
    if (!it->is_string()) {
        return "?";
    }
    return it->get_ref<const std::string &>();
}

const Json &empty_schema() {
    static const auto value = Json::object();
    return value;
}

const Json &property_map(const Json &schema) {
    const auto it = schema.find("properties");
    return it == schema.end() ? empty_schema() : *it;
}

const Json *additional_schema(const Json &schema) {
    const auto it = schema.find("additionalProperties");
    if (it == schema.end() || *it == true) {
        return &empty_schema();
    }
    if (*it == false) {
        return nullptr;
    }
    return &*it;
}

bool required(const Json &schema, std::string_view name) {
    const auto it = schema.find("required");
    return it != schema.end() && std::ranges::any_of(*it, [&](const Json &key) {
               return json_string_equals(key, name);
           });
}

bool annotation(std::string_view key) {
    return key == "title" || key == "description" || key == "$comment" ||
           key == "default" || key == "examples" || key == "deprecated" ||
           key == "readOnly" || key == "writeOnly";
}

long double exact_integer_limit() {
    return std::exp2(
        static_cast<long double>(std::numeric_limits<long double>::digits));
}

bool bound(const Json &value, bool count) {
    if (!value.is_number()) {
        return false;
    }
    const auto number = value.get<long double>();
    if (!std::isfinite(number)) {
        return false;
    }
    if constexpr (std::numeric_limits<long double>::digits <
                  std::numeric_limits<std::uint64_t>::digits) {
        if (value.is_number_integer() &&
            std::abs(number) >= exact_integer_limit()) {
            return false;
        }
    }
    return !count || (value.is_number_integer() && number >= 0);
}

long double limit(const Json &schema, std::string_view key,
                  long double fallback) {
    const auto it = schema.find(key);
    return it == schema.end() ? fallback : it->get<long double>();
}

constexpr auto infinity = std::numeric_limits<long double>::infinity();

struct NumericBound {
    long double value;
    bool exclusive = false;
};

struct NumericRange {
    NumericBound lower;
    NumericBound upper;
};

NumericRange numeric_range(const Json &schema) {
    NumericRange range{
        .lower = {.value = limit(schema, "minimum", -infinity)},
        .upper = {.value = limit(schema, "maximum", infinity)},
    };
    const auto lower = limit(schema, "exclusiveMinimum", -infinity);
    const auto upper = limit(schema, "exclusiveMaximum", infinity);
    if (std::isfinite(lower) && lower >= range.lower.value) {
        range.lower = {.value = lower, .exclusive = true};
    }
    if (std::isfinite(upper) && upper <= range.upper.value) {
        range.upper = {.value = upper, .exclusive = true};
    }
    if (type(schema) == "integer") {
        range.lower = {
            .value = range.lower.exclusive ? std::floor(range.lower.value) + 1
                                           : std::ceil(range.lower.value),
        };
        range.upper = {
            .value = range.upper.exclusive ? std::ceil(range.upper.value) - 1
                                           : std::floor(range.upper.value),
        };
    }
    return range;
}

const Json &prefix_items(const Json &schema) {
    static const auto empty = Json::array();
    const auto it = schema.find("prefixItems");
    return it == schema.end() ? empty : *it;
}

long double max_items(const Json &schema) {
    const auto maximum = limit(schema, "maxItems", infinity);
    if (schema.contains("items") && schema.at("items") == false) {
        return std::min(maximum,
                        static_cast<long double>(prefix_items(schema).size()));
    }
    return maximum;
}

const Json &item_schema(const Json &schema, std::size_t index) {
    const auto &prefix = prefix_items(schema);
    if (index < prefix.size()) {
        return prefix.at(index);
    }
    const auto items = schema.find("items");
    return items == schema.end() || *items == true ? empty_schema() : *items;
}

std::string child_path(const std::string &path, std::string_view key) {
    return path + "[" + Json(key).dump() + "]";
}

// Establish that the whole schema uses our subset before drawing conclusions.
std::optional<std::string>
unsupported(const Json &schema, const std::string &path, unsigned depth = 0) {
    if (schema == true) {
        return std::nullopt;
    }
    if (!schema.is_object() || depth == detail::default_json_depth) {
        return path + ": unsupported schema structure";
    }
    const auto kind = type(schema);
    if ((kind.empty() && schema.contains("type")) ||
        (!kind.empty() && kind != "object" && kind != "array" &&
         kind != "string" && kind != "integer" && kind != "number" &&
         kind != "boolean" && kind != "null")) {
        return path + ": unsupported type";
    }

    for (auto it = schema.begin(); it != schema.end(); ++it) {
        const auto &key = it.key();
        const auto &value = it.value();
        if (key == "type" || annotation(key)) {
            continue;
        }
        if (key == "$schema" &&
            value == "https://json-schema.org/draft/2020-12/schema") {
            continue;
        }
        if (kind == "object") {
            if (key == "additionalProperties") {
                if (!value.is_boolean()) {
                    if (auto error = unsupported(value, child_path(path, key),
                                                 depth + 1)) {
                        return error;
                    }
                }
                continue;
            }
            if (key == "required" && value.is_array() &&
                std::ranges::all_of(value, [&](const Json &name) {
                    return name.is_string() &&
                           property_map(schema).contains(
                               name.get_ref<const std::string &>());
                })) {
                continue;
            }
            if (key == "properties" && value.is_object()) {
                for (auto child = value.begin(); child != value.end();
                     ++child) {
                    if (auto error = unsupported(
                            *child, child_path(path, child.key()), depth + 1)) {
                        return error;
                    }
                }
                continue;
            }
        }
        if (kind == "array") {
            if ((key == "minItems" || key == "maxItems") &&
                bound(value, true)) {
                continue;
            }
            if (key == "items") {
                if (!value.is_boolean()) {
                    if (auto error =
                            unsupported(value, path + "[]", depth + 1)) {
                        return error;
                    }
                }
                continue;
            }
            if (key == "prefixItems" && value.is_array() && !value.empty()) {
                for (std::size_t index = 0; index < value.size(); ++index) {
                    if (auto error = unsupported(
                            value.at(index),
                            path + "[" + std::to_string(index) + "]",
                            depth + 1)) {
                        return error;
                    }
                }
                continue;
            }
        }
        if (kind == "string" && (key == "minLength" || key == "maxLength") &&
            bound(value, true)) {
            continue;
        }
        if (kind == "integer" || kind == "number") {
            if ((key == "minimum" || key == "maximum") && bound(value, false)) {
                continue;
            }
            if ((key == "exclusiveMinimum" || key == "exclusiveMaximum") &&
                bound(value, false)) {
                const auto endpoint = std::abs(value.get<long double>());
                if (kind == "number" || endpoint < exact_integer_limit()) {
                    continue;
                }
            }
        }
        return child_path(path, key) + ": unsupported keyword or value";
    }

    const auto [lower, upper] = numeric_range(schema);
    if (lower.value > upper.value ||
        (lower.value == upper.value && (lower.exclusive || upper.exclusive)) ||
        (kind == "array" && limit(schema, "minItems", 0) > max_items(schema)) ||
        limit(schema, "minLength", 0) > limit(schema, "maxLength", infinity)) {
        return path + ": contradictory bounds";
    }
    return std::nullopt;
}

std::optional<std::string> schema_mismatch(const Json &source,
                                           const Json &target,
                                           const std::string &path) {
    const auto from = type(source);
    const auto to = type(target);
    if (to.empty()) {
        return std::nullopt;
    }
    const bool number_type = from == "integer" || from == "number";
    const auto [source_min, source_max] = numeric_range(source);
    const bool integer_singleton =
        from == "number" && source_min.value == source_max.value &&
        std::trunc(source_min.value) == source_min.value;
    if (from != to && !(from == "integer" && to == "number") &&
        !(integer_singleton && to == "integer")) {
        return path + ": accepted types differ";
    }
    if (number_type) {
        const auto [target_min, target_max] = numeric_range(target);
        if (source_min.value < target_min.value ||
            source_max.value > target_max.value ||
            (source_min.value == target_min.value && !source_min.exclusive &&
             target_min.exclusive) ||
            (source_max.value == target_max.value && !source_max.exclusive &&
             target_max.exclusive)) {
            return path +
                   ": numeric bounds are wider than the receiving contract";
        }
    }

    const auto range_mismatch = [&](std::string_view min_key,
                                    std::string_view max_key) {
        return limit(source, min_key, 0) < limit(target, min_key, 0) ||
               limit(source, max_key, infinity) >
                   limit(target, max_key, infinity);
    };
    if (from == "string" && range_mismatch("minLength", "maxLength")) {
        return path +
               ": string length bounds are wider than the receiving contract";
    }
    if (from == "array") {
        const auto maximum = max_items(source);
        if (limit(source, "minItems", 0) < limit(target, "minItems", 0) ||
            maximum > max_items(target)) {
            return path + ": array length bounds differ";
        }
        const auto prefix_size =
            std::max(prefix_items(source).size(), prefix_items(target).size());
        for (std::size_t index = 0; index < prefix_size && index < maximum;
             ++index) {
            if (auto error = schema_mismatch(
                    item_schema(source, index), item_schema(target, index),
                    path + "[" + std::to_string(index) + "]")) {
                return error;
            }
        }
        if (prefix_size < maximum) {
            return schema_mismatch(item_schema(source, prefix_size),
                                   item_schema(target, prefix_size),
                                   path + "[]");
        }
    }
    if (from == "object") {
        const auto &from_props = property_map(source);
        const auto &to_props = property_map(target);
        const auto *from_extra = additional_schema(source);
        const auto *to_extra = additional_schema(target);
        if (from_extra != nullptr) {
            if (to_extra == nullptr) {
                return path + ": additional properties may be rejected";
            }
            if (auto error =
                    schema_mismatch(*from_extra, *to_extra,
                                    child_path(path, "additionalProperties"))) {
                return error;
            }
        }
        for (auto property = from_props.begin(); property != from_props.end();
             ++property) {
            const auto target_property = to_props.find(property.key());
            const auto *accepted = target_property == to_props.end()
                                       ? to_extra
                                       : &*target_property;
            const auto child = child_path(path, property.key());
            if (accepted == nullptr) {
                return child + ": property may be rejected";
            }
            if (auto error = schema_mismatch(*property, *accepted, child)) {
                return error;
            }
        }
        for (auto property = to_props.begin(); property != to_props.end();
             ++property) {
            const auto child = child_path(path, property.key());
            if (required(target, property.key()) &&
                !required(source, property.key())) {
                return child + ": required property is not guaranteed";
            }
            if ((from_extra != nullptr) &&
                !from_props.contains(property.key())) {
                if (auto error =
                        schema_mismatch(*from_extra, *property, child)) {
                    return error;
                }
            }
        }
    }
    return std::nullopt;
}

} // namespace

SchemaCompatibility compare_schema_subset(const Json &source,
                                          const Json &target) {
    if (auto reason = unsupported(source, "$")) {
        return {
            .status = Compatibility::unknown,
            .reason = "Source " + *reason,
        };
    }
    if (auto reason = unsupported(target, "$")) {
        return {
            .status = Compatibility::unknown,
            .reason = "Target " + *reason,
        };
    }
    if (auto reason = schema_mismatch(source, target, "$")) {
        return {
            .status = Compatibility::incompatible,
            .reason = std::move(*reason),
        };
    }
    return {.status = Compatibility::compatible, .reason = {}};
}

} // namespace mcp::detail
