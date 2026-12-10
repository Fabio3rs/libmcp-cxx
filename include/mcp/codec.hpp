#pragma once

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

enum class SchemaDirection { Input, Output };

// Extension point. A specialization must implement all three functions and
// enforce the same contract in schema(), decode() and encode().
template<class T, class = void>
struct codec;

namespace detail {

template<class>
inline constexpr bool dependent_false_v = false;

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

inline std::string member_path(const std::string& parent, std::string_view member) {
    return parent + "[" + Json(std::string(member)).dump() + "]";
}

} // namespace detail

template<class T>
[[nodiscard]] Json schema(SchemaDirection direction) {
    using U = std::remove_cvref_t<T>;
    detail::schema_guard guard(&detail::schema_type_token<U>, direction);
    if constexpr (requires { codec<U>::schema(direction); }) {
        return codec<U>::schema(direction);
    } else {
        return codec<U>::schema();
    }
}

template<class T>
[[nodiscard]] Json schema() {
    return mcp::schema<T>(detail::active_schema_direction);
}

template<class T>
[[nodiscard]] std::remove_cvref_t<T> decode(const Json& value, std::string path = "$") {
    return codec<std::remove_cvref_t<T>>::decode(value, std::move(path));
}

template<class T>
[[nodiscard]] Json encode(const T& value) {
    return codec<std::remove_cvref_t<T>>::encode(value);
}

template<class T, class>
struct codec {
    static Json schema() {
        static_assert(detail::dependent_false_v<T>, "No mcp::codec<T> specialization or mcp::reflect<T> metadata");
        return {};
    }
    static T decode(const Json&, std::string) {
        static_assert(detail::dependent_false_v<T>, "No mcp::codec<T> specialization or mcp::reflect<T> metadata");
    }
    static Json encode(const T&) {
        static_assert(detail::dependent_false_v<T>, "No mcp::codec<T> specialization or mcp::reflect<T> metadata");
        return {};
    }
};

template<>
struct codec<bool> {
    static Json schema() { return {{"type", "boolean"}}; }
    static bool decode(const Json& value, std::string path) {
        if (!value.is_boolean()) throw ValidationError(std::move(path), "expected boolean");
        return value.get<bool>();
    }
    static Json encode(bool value) { return value; }
};

template<std::integral T> requires (!std::same_as<T, bool>)
struct codec<T> {
    // make_signed/make_unsigned also normalize char/wchar_t for std::in_range.
    using checked_type = std::conditional_t<std::is_signed_v<T>, std::make_signed_t<T>, std::make_unsigned_t<T>>;

    static Json schema() {
        return {{"type", "integer"}, {"minimum", std::numeric_limits<T>::lowest()},
                {"maximum", std::numeric_limits<T>::max()}};
    }
    static T decode(const Json& value, std::string path) {
        if (value.is_number_unsigned()) {
            const auto number = value.get<std::uint64_t>();
            if (!std::in_range<checked_type>(number)) {
                throw ValidationError(std::move(path), "integer is out of range");
            }
            return static_cast<T>(number);
        }
        if (value.is_number_integer()) {
            const auto number = value.get<std::int64_t>();
            if (!std::in_range<checked_type>(number)) {
                throw ValidationError(std::move(path), "integer is out of range");
            }
            return static_cast<T>(number);
        }
        if (value.is_number_float()) {
            const auto number = value.get<long double>();
            // JSON Schema's integer type includes mathematical integers such
            // as 2.0. The exclusive power-of-two upper bound is essential:
            // converting INT64_MAX/UINT64_MAX to double can round it upward.
            const auto upper = std::ldexp(static_cast<long double>(1), std::numeric_limits<T>::digits);
            const auto lower = std::is_signed_v<T> ? -upper : static_cast<long double>(0);
            if (!std::isfinite(number) || std::trunc(number) != number) {
                throw ValidationError(std::move(path), "expected a finite integer without a fractional part");
            }
            if (number < lower || number >= upper) {
                throw ValidationError(std::move(path), "integer is out of range");
            }
            return static_cast<T>(number);
        }
        throw ValidationError(std::move(path), "expected integer (no string or boolean coercion)");
    }
    static Json encode(T value) {
        if constexpr (std::is_signed_v<T>) return static_cast<std::int64_t>(value);
        else return static_cast<std::uint64_t>(value);
    }
};

template<std::floating_point T>
struct codec<T> {
    using json_float = Json::number_float_t;

    static long double upper_bound() {
        return std::min(static_cast<long double>(std::numeric_limits<T>::max()),
                        static_cast<long double>(std::numeric_limits<json_float>::max()));
    }
    static Json schema() {
        const auto bound = static_cast<json_float>(upper_bound());
        return {{"type", "number"}, {"minimum", -bound}, {"maximum", bound}};
    }
    static T decode(const Json& value, std::string path) {
        if (!value.is_number()) throw ValidationError(std::move(path), "expected number");
        const auto wide = value.get<long double>();
        if (!std::isfinite(wide) || wide < -upper_bound() || wide > upper_bound()) {
            throw ValidationError(std::move(path), "number is non-finite or out of range");
        }
        const auto result = static_cast<T>(wide);
        if (wide != 0 && result == 0) throw ValidationError(std::move(path), "number underflows the destination type");
        return result;
    }
    static Json encode(T value) {
        const auto wide = static_cast<long double>(value);
        if (!std::isfinite(wide) || wide < -upper_bound() || wide > upper_bound()) {
            throw ValidationError("$", "output number is non-finite or out of JSON range");
        }
        const auto result = static_cast<json_float>(value);
        if (value != 0 && result == 0) throw ValidationError("$", "output number underflows the JSON number type");
        return result;
    }
};

template<>
struct codec<std::string> {
    static Json schema() { return {{"type", "string"}}; }
    static std::string decode(const Json& value, std::string path) {
        if (!value.is_string()) throw ValidationError(std::move(path), "expected string");
        return value.get<std::string>();
    }
    static Json encode(const std::string& value) { return value; }
};

template<class T>
struct codec<std::optional<T>> {
    static Json schema() {
        return {{"anyOf", Json::array({mcp::schema<T>(), Json{{"type", "null"}}})}};
    }
    static std::optional<T> decode(const Json& value, std::string path) {
        if (value.is_null()) return std::nullopt;
        return mcp::decode<T>(value, std::move(path));
    }
    static Json encode(const std::optional<T>& value) {
        return value ? mcp::encode(*value) : Json(nullptr);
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
struct codec<std::vector<T, Allocator>> {
    using vector_type = std::vector<T, Allocator>;
    static Json schema() { return {{"type", "array"}, {"items", mcp::schema<T>()}}; }
    static vector_type decode(const Json& value, std::string path) {
        if (!value.is_array()) throw ValidationError(std::move(path), "expected array");
        vector_type result;
        result.reserve(value.size());
        for (std::size_t i = 0; i < value.size(); ++i) {
            result.push_back(mcp::decode<T>(value[i], path + "[" + std::to_string(i) + "]"));
        }
        return result;
    }
    static Json encode(const vector_type& value) {
        auto result = Json::array();
        for (const auto& item : value) {
            // vector<bool> uses a proxy reference on some implementations.
            if constexpr (std::same_as<T, bool>) result.push_back(mcp::encode(static_cast<bool>(item)));
            else result.push_back(mcp::encode(item));
        }
        return result;
    }
};

namespace detail {

template<class Descriptor>
concept BoundedDescriptor = requires(const Descriptor& descriptor) {
    typename Descriptor::constraint_type;
    descriptor.constraints.lower;
    descriptor.constraints.upper;
};

template<class Descriptor>
void validate_descriptor_bounds(const Descriptor& descriptor) {
    if constexpr (BoundedDescriptor<Descriptor>) {
        const auto& [lower, upper] = descriptor.constraints;
        if constexpr (std::floating_point<typename Descriptor::constraint_type>) {
            if ((lower && !std::isfinite(*lower)) || (upper && !std::isfinite(*upper))) {
                throw std::logic_error("non-finite bound for field or argument: " + descriptor.name);
            }
        }
        if (lower && upper && *lower > *upper) {
            throw std::logic_error("minimum exceeds maximum for field or argument: " + descriptor.name);
        }
    }
}

template<class Descriptor>
void apply_descriptor_schema(Json& schema, const Descriptor& descriptor) {
    if constexpr (BoundedDescriptor<Descriptor>) {
        const auto& [lower, upper] = descriptor.constraints;
        constexpr bool length = std::same_as<typename Descriptor::constraint_type, std::string>;
        if (lower) schema[length ? "minLength" : "minimum"] = mcp::encode(*lower);
        if (upper) schema[length ? "maxLength" : "maximum"] = mcp::encode(*upper);
    }
}

template<class Descriptor, class Value>
void validate_descriptor_value(const Descriptor& descriptor, const Value& value, const std::string& path) {
    if constexpr (BoundedDescriptor<Descriptor>) {
        if constexpr (is_optional_v<Value> || is_presence_v<Value>) {
            if (value.has_value()) validate_descriptor_value(descriptor, value.value(), path);
        } else {
            const auto& [lower, upper] = descriptor.constraints;
            if (!lower && !upper) return;
            if constexpr (std::same_as<Value, std::string>) {
                // Wire strings are decoded UTF-8. JSON Schema counts code points,
                // so UTF-8 continuation bytes do not contribute to length.
                const auto length = static_cast<std::size_t>(std::count_if(value.begin(), value.end(),
                    [](unsigned char byte) { return (byte & 0xc0) != 0x80; }));
                if (lower && length < *lower) throw ValidationError(path, "string is shorter than minLength");
                if (upper && length > *upper) throw ValidationError(path, "string is longer than maxLength");
            } else {
                if (lower && value < *lower) throw ValidationError(path, "value is below minimum");
                if (upper && value > *upper) throw ValidationError(path, "value is above maximum");
            }
        }
    }
}

template<class D>
inline constexpr bool accepts_input_v = [] {
    if constexpr (requires { D::accepts_input; }) return D::accepts_input;
    return true;
}();

template<class D>
inline constexpr bool produces_output_v = [] {
    if constexpr (requires { D::produces_output; }) return D::produces_output;
    return true;
}();

template<class D>
constexpr bool participates(SchemaDirection direction) {
    return direction == SchemaDirection::Input ? accepts_input_v<D> : produces_output_v<D>;
}

template<class D>
bool output_required(const D& descriptor) {
    using T = typename D::value_type;
    if constexpr (is_presence_v<T>) {
        return descriptor.required();
    } else if constexpr (is_optional_v<T>) {
        return !descriptor.allow_omission || descriptor.default_value_storage.has_value();
    }
    return true;
}

template<class D>
std::span<const std::string> input_aliases(const D& descriptor) {
    if constexpr (requires { std::span<const std::string>{descriptor.aliases}; }) {
        return descriptor.aliases;
    }
    return {};
}

template<class D>
bool matches_input_name(const D& descriptor, std::string_view name) {
    const auto aliases = input_aliases(descriptor);
    return descriptor.name == name || std::find(aliases.begin(), aliases.end(), name) != aliases.end();
}

template<class Tuple>
void validate_descriptors(const Tuple& descriptors, SchemaDirection direction) {
    std::vector<std::string_view> names;
    const auto add_name = [&](std::string_view name) {
        if (name.empty()) throw std::logic_error("field and argument names must not be empty");
        if (std::find(names.begin(), names.end(), name) != names.end()) {
            throw std::logic_error("duplicate field or argument name: " + std::string(name));
        }
        names.emplace_back(name);
    };
    std::apply([&](const auto&... descriptor) {
        ([&] {
            using D = std::remove_cvref_t<decltype(descriptor)>;
            if (!participates<D>(direction)) return;
            add_name(descriptor.name);
            if (direction == SchemaDirection::Input) {
                for (const auto& alias : input_aliases(descriptor)) add_name(alias);
            }
            validate_descriptor_bounds(descriptor);
        }(), ...);
    }, descriptors);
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
    using value_type = typename Descriptor::value_type;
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
        auto value = mcp::decode<value_type>(*found, field_path);
        if constexpr (BoundedDescriptor<Descriptor>) {
            if constexpr (std::floating_point<typename Descriptor::constraint_type>) {
                // Check the wire number before rounding can move it onto an inclusive bound.
                if (found->is_number()) {
                    validate_descriptor_value(descriptor, found->template get<long double>(), field_path);
                }
            }
        }
        validate_descriptor_value(descriptor, value, field_path);
        return value;
    }
    if (descriptor.default_value_storage) {
        validate_descriptor_value(descriptor, *descriptor.default_value_storage, field_path);
        return *descriptor.default_value_storage;
    }
    if constexpr (is_optional_v<value_type>) {
        if (descriptor.allow_omission) return std::nullopt;
    }
    if constexpr (is_presence_v<value_type>) {
        if (descriptor.allow_omission) return {};
    }
    throw ValidationError(field_path, "required property is missing");
}

} // namespace detail

template<Reflected T>
struct codec<T> {
    static Json schema(SchemaDirection direction = detail::active_schema_direction) {
        return detail::object_schema(describe<T>(), direction);
    }
    static T decode(const Json& value, std::string path) {
        static_assert(std::default_initializable<T>, "reflected input types must be default constructible");
        detail::validate_object_members(value, describe<T>(), path);
        T result{};
        visit_fields(result, [&](const auto& descriptor, auto& member) {
            if constexpr (detail::accepts_input_v<std::remove_cvref_t<decltype(descriptor)>>) {
                member = detail::read_member(value, descriptor, path);
            }
        });
        return result;
    }
    static Json encode(const T& value) {
        detail::validate_descriptors(describe<T>(), SchemaDirection::Output);
        auto result = Json::object();
        visit_fields(value, [&](const auto& descriptor, const auto& member) {
            using D = std::remove_cvref_t<decltype(descriptor)>;
            if constexpr (detail::produces_output_v<D>) {
                using V = typename D::value_type;
                if constexpr (is_optional_v<V>) {
                    // An explicit null overrides a default, so preserve it.
                    if (!member && !detail::output_required(descriptor)) return;
                }
                if constexpr (detail::is_presence_v<V>) {
                    if (member.is_missing()) {
                        if (detail::output_required(descriptor)) {
                            throw ValidationError(detail::member_path("$", descriptor.name), "required property is missing");
                        }
                        return;
                    }
                }
                if constexpr (detail::BoundedDescriptor<D>) {
                    if (descriptor.constraints.lower || descriptor.constraints.upper) {
                        detail::validate_descriptor_value(descriptor, member, detail::member_path("$", descriptor.name));
                    }
                }
                result[descriptor.name] = mcp::encode(member);
            }
        });
        return result;
    }
};

} // namespace mcp
