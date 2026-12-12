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

namespace detail {

template <class Configuration,
          ConfigurationModifier<Configuration>... Modifiers>
void apply_modifiers(Configuration &configuration, Modifiers &&...modifiers) {
    (std::forward<Modifiers>(modifiers)(configuration), ...);
}

template <class Configuration,
          ConfigurationModifier<Configuration>... Modifiers>
Configuration compose_configuration(Modifiers &&...modifiers) {
    Configuration configuration{};
    apply_modifiers(configuration, std::forward<Modifiers>(modifiers)...);
    return configuration;
}

} // namespace detail

} // namespace mcp
