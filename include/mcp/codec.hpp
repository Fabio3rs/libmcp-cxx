#pragma once

#include <mcp/detail/json_value_io.hpp>
#include <mcp/detail/object_codec.hpp>
#include <mcp/detail/sequence_codec.hpp>
#include <mcp/reflection.hpp>
#include <mcp/types.hpp>

#include <algorithm>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace mcp {

// JSON schema, reading, and writing are independently detectable.
template<class T>
concept SchemaProvider = requires {
    { codec<std::remove_cvref_t<T>>::schema(SchemaDirection::Input) } -> std::same_as<Json>;
} || requires {
    { codec<std::remove_cvref_t<T>>::schema() } -> std::same_as<Json>;
};

namespace detail {

template<class T>
inline constexpr char schema_type_token = 0;

inline thread_local std::vector<const void*> active_schema_types;
inline thread_local SchemaDirection active_schema_direction = SchemaDirection::Input;

class schema_guard {
public:
    schema_guard(const void* token, SchemaDirection direction) : previous_(active_schema_direction) {
        if (std::find(active_schema_types.begin(), active_schema_types.end(), token)
            != active_schema_types.end()) {
            throw std::logic_error("recursive types require $defs/$ref support; this prototype does not generate them");
        }
        active_schema_types.push_back(token);
        active_schema_direction = direction;
    }
    ~schema_guard() {
        active_schema_direction = previous_;
        active_schema_types.pop_back();
    }
    schema_guard(const schema_guard&) = delete;
    schema_guard& operator=(const schema_guard&) = delete;

private:
    SchemaDirection previous_;
};

} // namespace detail

template<SchemaProvider T>
[[nodiscard]] Json schema(SchemaDirection direction) {
    using U = std::remove_cvref_t<T>;
    detail::schema_guard guard(&detail::schema_type_token<U>, direction);
    if constexpr (requires { { codec<U>::schema(direction) } -> std::same_as<Json>; }) {
        return codec<U>::schema(direction);
    } else {
        return codec<U>::schema();
    }
}

template<SchemaProvider T>
[[nodiscard]] Json schema() {
    return mcp::schema<T>(detail::active_schema_direction);
}

template<class T>
[[nodiscard]] std::remove_cvref_t<T> decode(const Json& value, std::string path = "$") {
    using U = std::remove_cvref_t<T>;
    if constexpr (requires { codec<U>::decode(value, std::move(path)); }) {
        return codec<U>::decode(value, std::move(path));
    } else {
        detail::JsonValueReader reader(value, std::move(path));
        return mcp::read_value<U>(reader);
    }
}

template<class T>
[[nodiscard]] Json encode(const T& value) {
    using U = std::remove_cvref_t<T>;
    if constexpr (requires { codec<U>::encode(value); }) {
        return codec<U>::encode(value);
    } else {
        Json result;
        detail::JsonValueWriter writer(result);
        mcp::write_value(writer, value);
        return result;
    }
}

template<>
struct codec<bool> : detail::json_value_codec<bool> {
    static Json schema() { return {{"type", "boolean"}}; }
};

template<std::integral T> requires (!std::same_as<T, bool>)
struct codec<T> : detail::json_value_codec<T> {
    static Json schema() {
        return {{"type", "integer"}, {"minimum", std::numeric_limits<T>::lowest()},
                {"maximum", std::numeric_limits<T>::max()}};
    }
};

template<std::floating_point T>
struct codec<T> : detail::json_value_codec<T> {
    static Json schema() {
        const auto bound = static_cast<Json::number_float_t>(detail::json_number_bound<T>());
        return {{"type", "number"}, {"minimum", -bound}, {"maximum", bound}};
    }
};

template<>
struct codec<std::string> : detail::json_value_codec<std::string> {
    static Json schema() { return {{"type", "string"}}; }
};

template<class T>
struct codec<std::optional<T>> : detail::json_value_codec<std::optional<T>, detail::optional_codec<T>> {
    static Json schema() requires SchemaProvider<T> {
        return {{"anyOf", Json::array({mcp::schema<T>(), Json{{"type", "null"}}})}};
    }
};

template<class T>
struct codec<presence<T>> {
    static Json schema() { return codec<std::optional<T>>::schema(); }

    static presence<T> decode(const Json& value, std::string path) {
        if (value.is_null()) return nullptr;
        return presence<T>(std::in_place, mcp::decode<T>(value, std::move(path)));
    }

    static Json encode(const presence<T>& value) {
        if (value.is_missing()) throw ValidationError("$", "absent value cannot be encoded as JSON");
        if (value.is_null()) return nullptr;
        auto encoded = mcp::encode(value.value());
        if (encoded.is_null()) throw ValidationError("$", "present value cannot encode as null");
        return encoded;
    }
};

template<class T, class Allocator>
struct codec<std::vector<T, Allocator>> : detail::json_value_codec<
    std::vector<T, Allocator>, detail::vector_codec<T, Allocator>> {
    static Json schema() requires SchemaProvider<T> {
        return {{"type", "array"}, {"items", mcp::schema<T>()}};
    }
};

template<class T, std::size_t N>
struct codec<std::array<T, N>> : detail::json_value_codec<std::array<T, N>, detail::array_codec<T, N>> {
    static Json schema() requires SchemaProvider<T> {
        return {{"type", "array"}, {"items", mcp::schema<T>()}, {"minItems", N}, {"maxItems", N}};
    }
};

namespace detail {

template<class Descriptor>
void apply_descriptor_schema(Json& schema, const Descriptor& descriptor) {
    if constexpr (BoundedDescriptor<Descriptor>) {
        const auto& [lower, upper] = descriptor.constraints;
        constexpr bool length = std::same_as<typename Descriptor::constraint_type, std::string>;
        if (lower) schema[length ? "minLength" : "minimum"] = mcp::encode(*lower);
        if (upper) schema[length ? "maxLength" : "maximum"] = mcp::encode(*upper);
    }
}

template<class Tuple>
Json object_schema(const Tuple& descriptors, SchemaDirection direction = SchemaDirection::Input) {
    validate_descriptors(descriptors, direction);
    auto properties = Json::object();
    auto required = Json::array();
    auto alias_groups = Json::array();
    std::apply([&](const auto&... descriptor) {
        ([&] {
            using D = std::remove_cvref_t<decltype(descriptor)>;
            if constexpr (accepts_input_v<D> || produces_output_v<D>) {
                if (!participates<D>(direction)) return;
                using V = typename D::value_type;
                auto property = mcp::schema<V>(direction);
                apply_descriptor_schema(property, descriptor);
                if (!descriptor.description.empty()) property["description"] = descriptor.description;
                if constexpr (accepts_input_v<D>) {
                    if (direction == SchemaDirection::Input && descriptor.default_value_storage) {
                        auto value = mcp::encode(*descriptor.default_value_storage);
                        const auto path = member_path("$default", descriptor.name);
                        validate_descriptor_value(descriptor, mcp::decode<V>(value, path), path);
                        property["default"] = std::move(value);
                    }
                }
                const auto aliases = direction == SchemaDirection::Input
                    ? input_aliases(descriptor) : std::span<const std::string>{};
                if (!aliases.empty()) {
                    auto choices = Json::array({Json{{"required", Json::array({descriptor.name})}}});
                    for (const auto& alias : aliases) {
                        properties[alias] = property;
                        choices.push_back(Json{{"required", Json::array({alias})}});
                    }
                    if (!descriptor.required()) {
                        Json absent = {{"not", Json{{"anyOf", choices}}}};
                        choices.push_back(std::move(absent));
                    }
                    alias_groups.push_back(Json{{"oneOf", std::move(choices)}});
                }
                properties[descriptor.name] = std::move(property);
                const bool is_required = direction == SchemaDirection::Input
                    ? descriptor.required() : output_required(descriptor);
                if (is_required && aliases.empty()) required.push_back(descriptor.name);
            }
        }(), ...);
    }, descriptors);
    Json schema = {{"type", "object"}, {"properties", std::move(properties)},
                   {"required", std::move(required)}, {"additionalProperties", false}};
    if (!alias_groups.empty()) schema["allOf"] = std::move(alias_groups);
    return schema;
}

template<class Tuple>
void validate_object_members(const Json& value, const Tuple& descriptors, const std::string& path) {
    validate_descriptors(descriptors, SchemaDirection::Input);
    if (!value.is_object()) throw ValidationError(path, "expected object");
    for (const auto& [name, ignored] : value.items()) {
        (void)ignored;
        bool known = false;
        std::apply([&](const auto&... descriptor) {
            ((known = known || (accepts_input_v<std::remove_cvref_t<decltype(descriptor)>>
                                && matches_input_name(descriptor, name))), ...);
        }, descriptors);
        if (!known) throw ValidationError(member_path(path, name), "unknown property");
    }
}

template<class Descriptor>
typename Descriptor::value_type read_member(const Json& object, const Descriptor& descriptor, const std::string& path) {
    auto found = object.find(descriptor.name);
    for (const auto& alias : input_aliases(descriptor)) {
        const auto candidate = object.find(alias);
        if (candidate == object.end()) continue;
        if (found != object.end()) {
            throw ValidationError(member_path(path, alias), "multiple names supplied for property " + descriptor.name);
        }
        found = candidate;
    }
    const auto field_path = member_path(path, found == object.end() ? descriptor.name : found.key());
    if (found != object.end()) {
        JsonValueReader reader(*found, field_path);
        return read_descriptor_value(descriptor, reader);
    }
    return read_missing_member(descriptor, field_path);
}

} // namespace detail

template<Reflected T>
struct codec<T> : detail::json_value_codec<T, detail::reflected_codec<T>> {
    static Json schema(SchemaDirection direction = detail::active_schema_direction) {
        return detail::object_schema(describe<T>(), direction);
    }
};

} // namespace mcp
