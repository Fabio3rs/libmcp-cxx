#pragma once

#include <concepts>
#include <utility>

namespace mcp {

template <class Modifier, class Configuration>
concept ConfigurationModifier =
    requires(Modifier &&modifier, Configuration &configuration) {
        {
            std::forward<Modifier>(modifier)(configuration)
        } -> std::same_as<void>;
    };

template <class Configuration,
          ConfigurationModifier<Configuration>... Modifiers>
constexpr void apply_modifiers(Configuration &configuration,
                               Modifiers &&...modifiers) {
    (std::forward<Modifiers>(modifiers)(configuration), ...);
}

template <class Configuration,
          ConfigurationModifier<Configuration>... Modifiers>
    requires requires { Configuration{}; }
constexpr Configuration compose_configuration(Modifiers &&...modifiers) {
    Configuration configuration{};
    mcp::apply_modifiers(configuration, std::forward<Modifiers>(modifiers)...);
    return configuration;
}

namespace detail {
using ::mcp::apply_modifiers;
using ::mcp::compose_configuration;
} // namespace detail

} // namespace mcp
