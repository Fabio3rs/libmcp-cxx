#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace mcp {

enum class SchemaDirection { Input, Output };

struct Schema;
using SchemaPtr = std::shared_ptr<const Schema>;
using SchemaNumber = std::variant<std::int64_t, std::uint64_t, long double>;

struct BooleanSchema {};
struct NullSchema {};
struct NumberSchema {
    bool integer = false;
    std::optional<long double> minimum_nonzero_magnitude{};
};
struct StringSchema {
    std::vector<std::string> names;
};

struct ArraySchema {
    SchemaPtr items;
    std::vector<Schema> prefix;
    std::optional<std::size_t> min_items;
    std::optional<std::size_t> max_items;
    bool reject_extra_items = false;
};

struct PropertySchema {
    std::string name;
    SchemaPtr value;
    std::vector<std::string> aliases;
    bool required = false;
};

struct ObjectSchema {
    std::vector<PropertySchema> properties;
    SchemaPtr additional_properties;
    bool reject_additional_properties = false;
};

struct ChoiceSchema {
    std::vector<Schema> choices;
    bool exclusive = false;
};

struct TaggedAlternativeSchema {
    std::string tag;
    SchemaPtr value;
};

struct TaggedVariantSchema {
    std::vector<TaggedAlternativeSchema> alternatives;
};
struct ReferenceSchema {
    std::string definition;
};

// Escape hatch for a JSON Schema supplied by an existing custom codec.
struct LegacyJsonSchema {
    std::string text;
};

struct Schema {
    using Node =
        std::variant<BooleanSchema, NullSchema, NumberSchema, StringSchema,
                     ArraySchema, ObjectSchema, ChoiceSchema,
                     TaggedVariantSchema, ReferenceSchema, LegacyJsonSchema>;

    explicit Schema(Node node) : node(std::move(node)) {}

    Node node;
    std::string description;
    std::optional<SchemaNumber> minimum;
    std::optional<SchemaNumber> maximum;
    std::optional<std::size_t> min_length;
    std::optional<std::size_t> max_length;
    std::optional<std::string> json_default;
};

struct SchemaDefinition {
    std::string name;
    Schema value;
};

struct SchemaDocument {
    Schema root;
    std::vector<SchemaDefinition> definitions;
};

} // namespace mcp
