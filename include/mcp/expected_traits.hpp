#pragma once

#if __has_include(<expected>)
#include <expected>
#endif
#include <type_traits>

namespace mcp {
namespace detail {

template <class T> struct expected_traits_impl : std::false_type {};

#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
template <class T, class E>
struct expected_traits_impl<std::expected<T, E>> : std::true_type {
    using value_type = T;
    using error_type = E;
};
#endif

} // namespace detail

template <class T>
struct expected_traits : detail::expected_traits_impl<std::remove_cvref_t<T>> {
};

} // namespace mcp
