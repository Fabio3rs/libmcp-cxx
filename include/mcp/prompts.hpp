#pragma once

#include <mcp/tool.hpp>

#include <concepts>
#include <functional>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace mcp {

struct PromptArgument {
    std::string name;
    std::optional<std::string> title{};
    std::optional<std::string> description{};
    bool required = false;
};

struct PromptDescriptor {
    std::string name;
    std::optional<std::string> title{};
    std::optional<std::string> description{};
    std::vector<PromptArgument> arguments{};
    std::vector<Icon> icons{};
};

struct PromptMessage {
    ContentRole role = ContentRole::user;
    Content content;
};

struct PromptResult {
    std::vector<PromptMessage> messages;
    std::optional<std::string> description{};
};

[[nodiscard]] inline PromptMessage user_message(std::string text) {
    return {
        .role = ContentRole::user,
        .content = TextContent{.text = std::move(text)},
    };
}

namespace detail {
template <class T>
inline constexpr bool nullable_prompt_callback = std::is_pointer_v<T>;
template <class Signature>
inline constexpr bool nullable_prompt_callback<std::function<Signature>> = true;
template <class Signature>
inline constexpr bool nullable_prompt_callback<move_only_function<Signature>> =
    true;

template <class T>
concept PromptParameter =
    std::same_as<std::remove_cvref_t<T>, std::string> ||
    std::same_as<std::remove_cvref_t<T>, std::optional<std::string>>;

template <class... A>
consteval bool supports_prompt_parameters(type_list<A...> /*unused*/) {
    return (PromptParameter<A> && ...);
}

template <class F, std::size_t N>
concept PromptCallback =
    MatchingArity<callable_traits<F>, N> &&
    std::constructible_from<std::decay_t<F>, F> &&
    supports_prompt_parameters(
        typename callable_traits<F>::parameter_types{}) &&
    accepts_decoded_args<std::decay_t<F> &>(
        typename callable_traits<F>::parameter_types{}) &&
    (std::same_as<typename callable_traits<F>::result_type, PromptMessage> ||
     std::same_as<typename callable_traits<F>::result_type, PromptResult>);

template <class F, std::size_t... I>
consteval bool supports_interactive_prompt(std::index_sequence<I...>) {
    using Params = callable_traits<F>::parameter_types;
    return std::same_as<typename Params::template get<0>,
                        const RequestContext &> &&
           (PromptParameter<typename Params::template get<I + 1>> && ...) &&
           std::invocable<
               std::decay_t<F> &, const RequestContext &,
               std::remove_cvref_t<typename Params::template get<I + 1>>...> &&
           std::convertible_to<typename callable_traits<F>::result_type,
                               InteractiveResult<PromptResult>>;
}

template <class F, std::size_t N>
concept InteractivePromptCallback =
    MatchingArity<callable_traits<F>, N + 1> &&
    std::constructible_from<std::decay_t<F>, F> &&
    supports_interactive_prompt<F>(std::make_index_sequence<N>{});

template <class T> T prompt_value(const Json &args, const std::string &name) {
    if constexpr (std::same_as<T, std::optional<std::string>>) {
        if (!args.contains(name)) {
            return std::nullopt;
        }
    }
    return args.at(name).get<std::string>();
}

template <bool Interactive = false, class F, std::size_t N, std::size_t... I>
auto bind_prompt(PromptDescriptor &descriptor, argument_names<N> names,
                 F &&callback, std::index_sequence<I...> /*unused*/) {
    using Params = callable_traits<F>::parameter_types;
    constexpr std::size_t offset = Interactive ? 1 : 0;
    (descriptor.arguments.push_back(PromptArgument{
         .name = names.values[I],
         .required = std::same_as<
             std::remove_cvref_t<typename Params::template get<I + offset>>,
             std::string>,
     }),
     ...);
    return [names = std::move(names), fn = std::forward<F>(callback)](
               const RequestContext &context, const Json &args) mutable {
        if constexpr (Interactive) {
            return InteractiveResult<PromptResult>(
                std::invoke(fn, context,
                            prompt_value<std::remove_cvref_t<
                                typename Params::template get<I + offset>>>(
                                args, names.values[I])...));
        } else {
            auto result =
                std::invoke(fn, prompt_value<std::remove_cvref_t<
                                    typename Params::template get<I + offset>>>(
                                    args, names.values[I])...);
            if constexpr (std::same_as<decltype(result), PromptMessage>) {
                PromptResult single;
                single.messages.push_back(std::move(result));
                return single;
            } else {
                return result;
            }
        }
    };
}
} // namespace detail
} // namespace mcp
