#pragma once

#include <mcp/reflection.hpp>
#include <mcp/types.hpp>

#include <algorithm>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace mcp {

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

class schema_guard {
public:
    explicit schema_guard(const void* token) {
        if (std::find(active_schema_types.begin(), active_schema_types.end(), token)
            != active_schema_types.end()) {
            throw std::logic_error("recursive types require $defs/$ref support; this prototype does not generate them");
        }
        active_schema_types.push_back(token);
    }
    ~schema_guard() { active_schema_types.pop_back(); }
    schema_guard(const schema_guard&) = delete;
    schema_guard& operator=(const schema_guard&) = delete;
};

inline std::string member_path(const std::string& parent, std::string_view member) {
    return parent + "[" + Json(std::string(member)).dump() + "]";
}

} // namespace detail

template<class T>
[[nodiscard]] Json schema() {
    using U = std::remove_cvref_t<T>;
    detail::schema_guard guard(&detail::schema_type_token<U>);
    return codec<U>::schema();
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

template<class Tuple>
void validate_descriptors(const Tuple& descriptors) {
    std::vector<std::string_view> names;
    std::apply([&](const auto&... descriptor) {
        ([&] {
            if (descriptor.name.empty()) throw std::logic_error("field and argument names must not be empty");
            if (std::find(names.begin(), names.end(), descriptor.name) != names.end()) {
                throw std::logic_error("duplicate field or argument name: " + descriptor.name);
            }
            names.emplace_back(descriptor.name);
        }(), ...);
    }, descriptors);
}

template<class Tuple>
Json object_schema(const Tuple& descriptors) {
    validate_descriptors(descriptors);
    auto properties = Json::object();
    auto required = Json::array();
    std::apply([&](const auto&... descriptor) {
        ([&] {
            using value_type = typename std::remove_cvref_t<decltype(descriptor)>::value_type;
            auto property = mcp::schema<value_type>();
            if (!descriptor.description.empty()) property["description"] = descriptor.description;
            if (descriptor.default_value_storage) {
                auto value = mcp::encode(*descriptor.default_value_storage);
                // A custom codec must also accept a declared default on input.
                (void)mcp::decode<value_type>(value, member_path("$default", descriptor.name));
                property["default"] = std::move(value);
            }
            properties[descriptor.name] = std::move(property);
            if (descriptor.required()) required.push_back(descriptor.name);
        }(), ...);
    }, descriptors);
    return {{"type", "object"}, {"properties", std::move(properties)},
            {"required", std::move(required)}, {"additionalProperties", false}};
}

template<class Tuple>
void validate_object_members(const Json& value, const Tuple& descriptors, const std::string& path) {
    validate_descriptors(descriptors);
    if (!value.is_object()) throw ValidationError(path, "expected object");
    for (const auto& [name, ignored] : value.items()) {
        (void)ignored;
        bool known = false;
        std::apply([&](const auto&... descriptor) {
            ((known = known || descriptor.name == name), ...);
        }, descriptors);
        if (!known) throw ValidationError(member_path(path, name), "unknown property");
    }
}

template<class Descriptor>
typename Descriptor::value_type read_member(const Json& object, const Descriptor& descriptor, const std::string& path) {
    using value_type = typename Descriptor::value_type;
    const auto found = object.find(descriptor.name);
    if (found != object.end()) return mcp::decode<value_type>(*found, member_path(path, descriptor.name));
    if (descriptor.default_value_storage) return *descriptor.default_value_storage;
    if constexpr (is_optional_v<value_type>) {
        if (descriptor.allow_omission) return std::nullopt;
    }
    throw ValidationError(member_path(path, descriptor.name), "required property is missing");
}

} // namespace detail

template<Reflected T>
struct codec<T> {
    static Json schema() { return detail::object_schema(reflect<T>::fields); }
    static T decode(const Json& value, std::string path) {
        static_assert(std::default_initializable<T>, "reflected input types must be default constructible");
        detail::validate_object_members(value, reflect<T>::fields, path);
        T result{};
        std::apply([&](const auto&... descriptor) {
            ((result.*descriptor.member = detail::read_member(value, descriptor, path)), ...);
        }, reflect<T>::fields);
        return result;
    }
    static Json encode(const T& value) {
        detail::validate_descriptors(reflect<T>::fields);
        auto result = Json::object();
        std::apply([&](const auto&... descriptor) {
            ([&] {
                using value_type = typename std::remove_cvref_t<decltype(descriptor)>::value_type;
                const auto& member = value.*descriptor.member;
                if constexpr (detail::is_optional_v<value_type>) {
                    // With a nonnull default, omitting an explicit null would
                    // change its value when decoded again. Keep null in that
                    // case; omittable without a default still omits nullopt.
                    if (descriptor.allow_omission && !member && !descriptor.default_value_storage) return;
                }
                result[descriptor.name] = mcp::encode(member);
            }(), ...);
        }, reflect<T>::fields);
        return result;
    }
};

} // namespace mcp
