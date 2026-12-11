#pragma once

#include <array>
#include <cstddef>
#include <map>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mcp {

enum class ContainerKind { none, sequence, fixed_sequence, positional, map };

namespace detail {

template <class T> struct container_traits_impl {
    static constexpr auto kind = ContainerKind::none;
};

template <class T, class Allocator>
struct container_traits_impl<std::vector<T, Allocator>> {
    static constexpr auto kind = ContainerKind::sequence;
    using element_type = T;
};

template <class T, std::size_t N>
struct container_traits_impl<std::array<T, N>> {
    static constexpr auto kind = ContainerKind::fixed_sequence;
    static constexpr std::size_t extent = N;
    using element_type = T;
};

template <class... Ts> struct container_traits_impl<std::tuple<Ts...>> {
    static constexpr auto kind = ContainerKind::positional;
    static constexpr std::size_t extent = sizeof...(Ts);
    using element_types = std::tuple<Ts...>;
};

template <class First, class Second>
struct container_traits_impl<std::pair<First, Second>>
    : container_traits_impl<std::tuple<First, Second>> {};

template <class Key, class Value> struct map_container_traits {
    static constexpr auto kind = ContainerKind::map;
    using key_type = Key;
    using mapped_type = Value;
};

template <class Key, class Value, class Compare, class Allocator>
struct container_traits_impl<std::map<Key, Value, Compare, Allocator>>
    : map_container_traits<Key, Value> {};

template <class Key, class Value, class Hash, class Equal, class Allocator>
struct container_traits_impl<
    std::unordered_map<Key, Value, Hash, Equal, Allocator>>
    : map_container_traits<Key, Value> {};

} // namespace detail

template <class T>
struct container_traits
    : detail::container_traits_impl<std::remove_cvref_t<T>> {};

} // namespace mcp
