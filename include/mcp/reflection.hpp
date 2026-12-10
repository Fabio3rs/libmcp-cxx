#pragma once

#include <mcp/descriptor.hpp>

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

template<class List, class T>
struct type_list_contains;

template<class... Ts, class T>
struct type_list_contains<type_list<Ts...>, T> : std::bool_constant<(std::is_same_v<Ts, T> || ...)> {};

template<class List, class T>
inline constexpr bool type_list_contains_v = type_list_contains<List, T>::value;

template<class List, class Fn>
constexpr void for_each_type(Fn&& fn) {
    []<class... Ts>(type_list<Ts...>, auto& visitor) {
        (visitor.template operator()<Ts>(), ...);
    }(List{}, fn);
}

template<class T>
struct member_pointer_traits;

template<class T, class C>
struct member_pointer_traits<T C::*> {
    using value_type = T;
    using model_type = C;
};

namespace detail {

template<class T>
using reflected_fields_t = std::remove_cvref_t<decltype(reflect<T>::fields)>;

template<class T, class Descriptor>
concept FieldFor = requires(T& object) {
    typename Descriptor::value_type;
    requires std::is_member_object_pointer_v<decltype(Descriptor::member)>;
    requires std::same_as<decltype(object.*Descriptor::member), typename Descriptor::value_type&>;
};

template<class T, std::size_t... I>
consteval bool valid_fields(std::index_sequence<I...>) {
    return (FieldFor<T, std::remove_cvref_t<std::tuple_element_t<I, reflected_fields_t<T>>>> && ...);
}

template<class T>
concept ReflectedModel = requires { typename std::tuple_size<reflected_fields_t<T>>::type; }
    && valid_fields<T>(std::make_index_sequence<std::tuple_size_v<reflected_fields_t<T>>>{});

template<class Tuple, std::size_t... I>
auto tuple_field_types(std::index_sequence<I...>)
    -> type_list<std::remove_cvref_t<std::tuple_element_t<I, Tuple>>...>;

template<auto Member, class Descriptor>
consteval bool same_member() {
    if constexpr (std::same_as<decltype(Member), std::remove_cv_t<decltype(Descriptor::member)>>) {
        return Member == Descriptor::member;
    }
    return false;
}

} // namespace detail

template<class T>
concept Reflected = detail::ReflectedModel<std::remove_cvref_t<T>>;

template<Reflected T>
struct reflected_type_traits {
    using model_type = std::remove_cvref_t<T>;
    using tuple_type = detail::reflected_fields_t<model_type>;
    static constexpr std::size_t field_count = std::tuple_size_v<tuple_type>;
    using fields = decltype(detail::tuple_field_types<tuple_type>(std::make_index_sequence<field_count>{}));
};

template<Reflected T>
inline constexpr std::size_t field_count_v = reflected_type_traits<T>::field_count;

template<Reflected T>
using field_list_t = typename reflected_type_traits<T>::fields;

template<Reflected T, std::size_t I> requires (I < field_count_v<T>)
using field_t = typename field_list_t<T>::template get<I>;

template<Reflected T, std::size_t I> requires (I < field_count_v<T>)
using field_value_t = typename field_t<T, I>::value_type;

template<Reflected T>
[[nodiscard]] constexpr const auto& describe() noexcept {
    return reflect<std::remove_cvref_t<T>>::fields;
}

template<std::size_t I, Reflected T> requires (I < field_count_v<T>)
[[nodiscard]] constexpr decltype(auto) get_field(T&& object) noexcept {
    return std::forward<T>(object).*field_t<T, I>::member;
}

template<Reflected T, auto Member>
[[nodiscard]] consteval std::optional<std::size_t> find_field_index() {
    std::optional<std::size_t> found;
    std::size_t index = 0;
    for_each_type<field_list_t<T>>([&]<class Descriptor> {
        if (!found && detail::same_member<Member, Descriptor>()) found = index;
        ++index;
    });
    return found;
}

template<auto Member>
struct field_descriptor : detail::descriptor_metadata<
    typename member_pointer_traits<decltype(Member)>::value_type, field_descriptor<Member>> {
    static_assert(std::is_member_object_pointer_v<decltype(Member)>,
                  "mcp::field requires a pointer to a data member");
    static_assert(Member != nullptr, "mcp::field requires a nonnull member pointer");
    using traits = member_pointer_traits<decltype(Member)>;
    using value_type = typename traits::value_type;
    using model_type = typename traits::model_type;
    static constexpr auto member = Member;

    using metadata = detail::descriptor_metadata<value_type, field_descriptor<Member>>;
    using metadata::metadata;
};

template<auto Member>
[[nodiscard]] auto field(std::string_view name, std::string_view description = {}) {
    return field_descriptor<Member>{std::string(name), std::string(description), {}, false};
}

template<Reflected T, class Fn>
constexpr void visit_fields(T&& object, Fn&& fn) {
    std::apply([&](const auto&... descriptor) {
        (std::invoke(fn, descriptor, std::forward<T>(object).*descriptor.member), ...);
    }, describe<T>());
}

} // namespace mcp
