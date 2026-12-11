#pragma once

#include <mcp/detail/json_value_io.hpp>
#include <mcp/schema.hpp>

namespace mcp {

inline Json schema_json(const Schema &schema);

namespace detail {

inline Json render_schema_node(const BooleanSchema & /*unused*/) {
    return {{"type", "boolean"}};
}
inline Json render_schema_node(const NullSchema & /*unused*/) {
    return {{"type", "null"}};
}

inline Json render_schema_node(const NumberSchema &number) {
    Json result{{"type", number.integer ? "integer" : "number"}};
    if (const auto magnitude = number.minimum_nonzero_magnitude) {
        const auto bound = static_cast<Json::number_float_t>(*magnitude);
        result.emplace("anyOf", Json::array({
                                    {{"const", 0}},
                                    {{"maximum", -bound}},
                                    {{"minimum", bound}},
                                }));
    }
    return result;
}

inline Json render_schema_node(const StringSchema &string) {
    Json result{{"type", "string"}};
    if (!string.names.empty()) {
        result.emplace("enum", string.names);
    }
    return result;
}

inline Json render_schema_node(const ArraySchema &array) {
    Json result{{"type", "array"}};
    if (array.reject_extra_items) {
        result.emplace("items", false);
    } else if (array.items) {
        result.emplace("items", schema_json(*array.items));
    }
    if (array.min_items) {
        result.emplace("minItems", *array.min_items);
    }
    if (array.max_items) {
        result.emplace("maxItems", *array.max_items);
    }
    if (!array.prefix.empty()) {
        auto prefix = Json::array();
        for (const auto &item : array.prefix) {
            prefix.push_back(schema_json(item));
        }
        result.emplace("prefixItems", std::move(prefix));
    }
    return result;
}

inline Json render_schema_node(const ObjectSchema &object) {
    Json result{{"type", "object"}};
    if (object.reject_additional_properties) {
        result.emplace("additionalProperties", false);
    } else if (object.additional_properties) {
        result.emplace("additionalProperties",
                       schema_json(*object.additional_properties));
    }
    if (object.additional_properties && object.properties.empty()) {
        return result;
    }

    auto properties = Json::object();
    auto required = Json::array();
    auto alias_groups = Json::array();
    for (const auto &property : object.properties) {
        if (!property.value) {
            throw std::logic_error("property schema is missing: " +
                                   property.name);
        }
        auto schema = schema_json(*property.value);
        if (!property.aliases.empty()) {
            auto choices =
                Json::array({Json{{"required", Json::array({property.name})}}});
            for (const auto &alias : property.aliases) {
                properties.get_ref<Json::object_t &>().insert_or_assign(alias,
                                                                        schema);
                choices.push_back(Json{{"required", Json::array({alias})}});
            }
            if (!property.required) {
                Json absent{{"not", Json{{"anyOf", choices}}}};
                choices.push_back(std::move(absent));
            }
            alias_groups.push_back(Json{{"oneOf", std::move(choices)}});
        } else if (property.required) {
            required.push_back(property.name);
        }
        properties.get_ref<Json::object_t &>().insert_or_assign(
            property.name, std::move(schema));
    }
    result.emplace("properties", std::move(properties));
    result.emplace("required", std::move(required));
    if (!alias_groups.empty()) {
        result.emplace("allOf", std::move(alias_groups));
    }
    return result;
}

inline Json render_schema_node(const ChoiceSchema &choice) {
    auto choices = Json::array();
    for (const auto &item : choice.choices) {
        choices.push_back(schema_json(item));
    }
    return {{choice.exclusive ? "oneOf" : "anyOf", std::move(choices)}};
}

inline Json render_schema_node(const TaggedVariantSchema &tagged) {
    auto alternatives = Json::array();
    for (const auto &alternative : tagged.alternatives) {
        if (!alternative.value) {
            throw std::logic_error("variant alternative schema is missing: " +
                                   alternative.tag);
        }
        alternatives.push_back(Json{
            {
                "prefixItems",
                Json::array({
                    Json{{"const", alternative.tag}},
                    schema_json(*alternative.value),
                }),
            },
        });
    }
    return {
        {"type", "array"},
        {"minItems", 2},
        {"maxItems", 2},
        {"oneOf", std::move(alternatives)},
    };
}

inline Json render_schema_node(const ReferenceSchema &reference) {
    return {{"$ref", "#/$defs/" + reference.definition}};
}

inline Json render_schema_node(const LegacyJsonSchema &legacy) {
    return Json::parse(legacy.text);
}

inline Json render_schema_number(const SchemaNumber &number) {
    Json value;
    JsonValueWriter writer(value);
    std::visit(
        [&](auto item) {
            if constexpr (std::floating_point<decltype(item)>) {
                writer.write_number(item);
            } else {
                writer.write_integer(item);
            }
        },
        number);
    return value;
}

inline Json
schema_with_definitions(Json root,
                        const std::vector<SchemaDefinition> &definitions) {
    if (definitions.empty()) {
        return root;
    }
    if (!root.is_object()) {
        throw std::logic_error("recursive schema requires an object document");
    }
    if (!root.contains("$defs")) {
        root.emplace("$defs", Json::object());
    }
    auto &existing = root.at("$defs");
    if (!existing.is_object()) {
        throw std::logic_error("schema $defs must be an object");
    }
    for (const auto &definition : definitions) {
        if (existing.contains(definition.name)) {
            throw std::logic_error("duplicate schema definition: " +
                                   definition.name);
        }
        existing.emplace(definition.name, schema_json(definition.value));
    }
    return root;
}

} // namespace detail

inline Json schema_json(const Schema &schema) {
    auto result = std::visit(
        [](const auto &node) { return detail::render_schema_node(node); },
        schema.node);
    const bool has_annotations =
        !schema.description.empty() || schema.minimum || schema.maximum ||
        schema.min_length || schema.max_length || schema.json_default;
    if (result.is_boolean() && has_annotations) {
        result = Json{{"allOf", Json::array({result})}};
    }
    if (!schema.description.empty()) {
        result.get_ref<Json::object_t &>().insert_or_assign("description",
                                                            schema.description);
    }
    if (schema.minimum) {
        result.get_ref<Json::object_t &>().insert_or_assign(
            "minimum", detail::render_schema_number(*schema.minimum));
    }
    if (schema.maximum) {
        result.get_ref<Json::object_t &>().insert_or_assign(
            "maximum", detail::render_schema_number(*schema.maximum));
    }
    if (schema.min_length) {
        result.get_ref<Json::object_t &>().insert_or_assign("minLength",
                                                            *schema.min_length);
    }
    if (schema.max_length) {
        result.get_ref<Json::object_t &>().insert_or_assign("maxLength",
                                                            *schema.max_length);
    }
    if (schema.json_default) {
        result.get_ref<Json::object_t &>().insert_or_assign(
            "default", Json::parse(*schema.json_default));
    }
    return result;
}

inline Json schema_json(const SchemaDocument &document) {
    return detail::schema_with_definitions(schema_json(document.root),
                                           document.definitions);
}

} // namespace mcp
