#pragma once

#include <mcp/reflection.hpp>

#include <string_view>
#include <type_traits>
#include <variant>

namespace mcp {

template <class E> struct enum_entry {
    E value;
    std::string_view name;
};

template <class E> struct enum_traits;

template <class V> struct variant_tags;

template <class... Ts> struct untagged_variant {
    std::variant<Ts...> value;
};

namespace detail {

template <class T> struct variant_traits_impl : std::false_type {};

template <class... Ts>
struct variant_traits_impl<std::variant<Ts...>> : std::true_type {
    using alternatives = type_list<Ts...>;
    static constexpr std::size_t size = sizeof...(Ts);

    template <std::size_t I>
    using alternative_type = alternatives::template get<I>;
};

template <class... Ts>
struct variant_traits_impl<untagged_variant<Ts...>>
    : variant_traits_impl<std::variant<Ts...>> {};

} // namespace detail

template <class T>
struct variant_traits : detail::variant_traits_impl<std::remove_cvref_t<T>> {};

} // namespace mcp
