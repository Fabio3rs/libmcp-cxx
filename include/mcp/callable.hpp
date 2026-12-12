#pragma once

#include <mcp/reflection.hpp>

#include <cstddef>
#include <type_traits>
#include <functional>

namespace mcp {
namespace detail {

template <class T> struct function_traits_impl {};

template <class R, class... Args>
struct function_traits_impl<R(Args...)> {
    using result_type = R;
    using parameter_types = type_list<Args...>;
    static constexpr std::size_t arity = sizeof...(Args);
    static constexpr bool is_noexcept = false;
};

template <class R, class... Args>
struct function_traits_impl<R(Args...) noexcept>
    : function_traits_impl<R(Args...)> {
    static constexpr bool is_noexcept = true;
};

template <class R, class... Args>
struct function_traits_impl<R (*)(Args...)>
    : function_traits_impl<R(Args...)> {};

template <class R, class... Args>
struct function_traits_impl<R (*)(Args...) noexcept>
    : function_traits_impl<R(Args...) noexcept> {};

// These tokens form cv/ref qualifiers in a partial specialization.
// Parentheses would change the member-function declarator.
// NOLINTBEGIN(cppcoreguidelines-macro-usage,bugprone-macro-parentheses)
#define MCP_MEMBER_FUNCTION_TRAITS(Qualifiers)                                 \
    template <class R, class C, class... Args>                                  \
    struct function_traits_impl<R (C::*)(Args...) Qualifiers>                  \
        : function_traits_impl<R(Args...)> {                                  \
        using class_type = C;                                                  \
    };                                                                         \
    template <class R, class C, class... Args>                                  \
    struct function_traits_impl<R (C::*)(Args...) Qualifiers noexcept>         \
        : function_traits_impl<R(Args...) noexcept> {                         \
        using class_type = C;                                                  \
    };

// NOLINTEND(cppcoreguidelines-macro-usage,bugprone-macro-parentheses)

template <class R, class C, class... Args>
struct function_traits_impl<R (C::*)(Args...)>
    : function_traits_impl<R(Args...)> {
    using class_type = C;
};

template <class R, class C, class... Args>
struct function_traits_impl<R (C::*)(Args...) noexcept>
    : function_traits_impl<R(Args...) noexcept> {
    using class_type = C;
};
MCP_MEMBER_FUNCTION_TRAITS(const)
MCP_MEMBER_FUNCTION_TRAITS(volatile)
MCP_MEMBER_FUNCTION_TRAITS(const volatile)
MCP_MEMBER_FUNCTION_TRAITS(&)
MCP_MEMBER_FUNCTION_TRAITS(const &)
MCP_MEMBER_FUNCTION_TRAITS(volatile &)
MCP_MEMBER_FUNCTION_TRAITS(const volatile &)
MCP_MEMBER_FUNCTION_TRAITS(&&)
MCP_MEMBER_FUNCTION_TRAITS(const &&)
MCP_MEMBER_FUNCTION_TRAITS(volatile &&)
MCP_MEMBER_FUNCTION_TRAITS(const volatile &&)

#undef MCP_MEMBER_FUNCTION_TRAITS

} // namespace detail

template <class T>
struct function_traits : detail::function_traits_impl<std::remove_cvref_t<T>> {
};

template <class T, class = void> struct callable_traits : function_traits<T> {};

template <class T>
struct callable_traits<
    T, std::void_t<decltype(&std::remove_cvref_t<T>::operator())>>
    : function_traits<decltype(&std::remove_cvref_t<T>::operator())> {};

#if defined(__cpp_lib_move_only_function) && __cpp_lib_move_only_function >= 202110L
template <class Signature>
struct callable_traits<std::move_only_function<Signature>, void>
    : function_traits<Signature> {};
#endif

} // namespace mcp
