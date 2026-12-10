#pragma once

#include <concepts>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace mcp {

// Explicit metadata, not language reflection: only these fields are exposed.
template<class T>
struct reflect;

template<class... Ts>
struct type_list {
    static constexpr std::size_t size = sizeof...(Ts);
    template<std::size_t I>
    using get = std::tuple_element_t<I, std::tuple<Ts...>>;
};

template<class List, class Fn>
constexpr void for_each_type(Fn&& fn) {
    []<class... Ts>(type_list<Ts...>, auto& visitor) {
        (visitor.template operator()<Ts>(), ...);
    }(List{}, fn);
}

namespace detail {

template<class T>
struct optional_traits : std::false_type {};

template<class T>
struct optional_traits<std::optional<T>> : std::true_type {
    using value_type = T;
};

template<class T>
inline constexpr bool is_optional_v = optional_traits<T>::value;

template<class T>
struct member_pointer_traits;

template<class T, class C>
struct member_pointer_traits<T C::*> {
    using value_type = T;
    using model_type = C;
};

} // namespace detail

template<class T>
concept Reflected = requires { reflect<std::remove_cvref_t<T>>::fields; };

template<auto Member>
struct field_descriptor {
    static_assert(std::is_member_object_pointer_v<decltype(Member)>,
                  "mcp::field requires a pointer to a data member");
    static_assert(Member != nullptr, "mcp::field requires a nonnull member pointer");
    using traits = detail::member_pointer_traits<decltype(Member)>;
    using value_type = typename traits::value_type;
    using model_type = typename traits::model_type;
    static constexpr auto member = Member;

    std::string name;
    std::string description;
    std::optional<value_type> default_value_storage;
    bool allow_omission = false;

    [[nodiscard]] bool required() const noexcept {
        return !allow_omission && !default_value_storage.has_value();
    }

    [[nodiscard]] auto default_value(value_type value) const {
        auto copy = *this;
        copy.default_value_storage.emplace(std::move(value));
        return copy;
    }

    // optional<T> alone means required + nullable. Omission is separate.
    [[nodiscard]] auto omittable() const requires detail::is_optional_v<value_type> {
        auto copy = *this;
        copy.allow_omission = true;
        return copy;
    }
};

template<auto Member>
[[nodiscard]] auto field(std::string_view name, std::string_view description = {}) {
    return field_descriptor<Member>{std::string(name), std::string(description), {}, false};
}

template<Reflected T, class Fn>
void visit_fields(T&& object, Fn&& fn) {
    std::apply([&](const auto&... descriptor) {
        (std::invoke(fn, descriptor, std::forward<T>(object).*descriptor.member), ...);
    }, reflect<std::remove_cvref_t<T>>::fields);
}

} // namespace mcp
