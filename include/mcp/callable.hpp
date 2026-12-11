#pragma once

#include <mcp/reflection.hpp>

#include <cstddef>
#include <type_traits>

namespace mcp {
namespace detail {

template <class T> struct function_traits_impl {};

template <class R, class... Args, bool Noexcept>
struct function_traits_impl<R(Args...) noexcept(Noexcept)> {
    using result_type = R;
    using parameter_types = type_list<Args...>;
    static constexpr std::size_t arity = sizeof...(Args);
    static constexpr bool is_noexcept = Noexcept;
};

template <class R, class... Args, bool Noexcept>
struct function_traits_impl<R (*)(Args...) noexcept(Noexcept)>
    : function_traits_impl<R(Args...) noexcept(Noexcept)> {};

// These tokens form cv/ref qualifiers in a partial specialization.
// Parentheses would change the member-function declarator.
// NOLINTBEGIN(cppcoreguidelines-macro-usage,bugprone-macro-parentheses)
#define MCP_MEMBER_FUNCTION_TRAITS(Qualifiers)                                 \
    template <class R, class C, class... Args, bool Noexcept>                  \
    struct function_traits_impl<R (C::*)(Args...)                              \
                                    Qualifiers noexcept(Noexcept)>             \
        : function_traits_impl<R(Args...) noexcept(Noexcept)> {                \
        using class_type = C;                                                  \
    };

// NOLINTEND(cppcoreguidelines-macro-usage,bugprone-macro-parentheses)

MCP_MEMBER_FUNCTION_TRAITS()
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

} // namespace mcp
