#pragma once

#include <mcp/codec.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace mcp {

template<class T>
struct argument_descriptor {
    using value_type = T;
    std::string name;
    std::string description;
    std::optional<T> default_value_storage;
    bool allow_omission = false;

    [[nodiscard]] bool required() const noexcept {
        return !allow_omission && !default_value_storage.has_value();
    }
    [[nodiscard]] auto default_value(T value) const {
        auto copy = *this;
        copy.default_value_storage.emplace(std::move(value));
        return copy;
    }
    [[nodiscard]] auto omittable() const requires detail::is_optional_v<T> {
        auto copy = *this;
        copy.allow_omission = true;
        return copy;
    }
};

template<class T>
[[nodiscard]] auto arg(std::string_view name, std::string_view description = {}) {
    static_assert(!std::is_reference_v<T>, "argument descriptors own their decoded values; use a value type");
    return argument_descriptor<T>{std::string(name), std::string(description), {}, false};
}

template<class... Descriptors>
struct argument_pack {
    using tuple_type = std::tuple<typename Descriptors::value_type...>;
    using value_types = type_list<typename Descriptors::value_type...>;
    std::tuple<Descriptors...> descriptors;

    [[nodiscard]] Json schema() const { return detail::object_schema(descriptors); }

    [[nodiscard]] tuple_type decode(const Json& value, std::string path = "$") const {
        detail::validate_object_members(value, descriptors, path);
        return std::apply([&](const auto&... descriptor) {
            return tuple_type{detail::read_member(value, descriptor, path)...};
        }, descriptors);
    }
};

template<class... Descriptors>
[[nodiscard]] auto arguments(Descriptors&&... descriptors) {
    return argument_pack<std::remove_cvref_t<Descriptors>...>{
        std::tuple{std::forward<Descriptors>(descriptors)...}};
}

} // namespace mcp
