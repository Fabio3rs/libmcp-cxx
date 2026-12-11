#pragma once

#include <mcp/presence.hpp>

#include <concepts>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace mcp {

template <class T> struct optional_traits : std::false_type {
    using value_type = T;
};

template <class T> struct optional_traits<std::optional<T>> : std::true_type {
    using value_type = T;
};

template <class T>
inline constexpr bool is_optional_v =
    optional_traits<std::remove_cvref_t<T>>::value;

namespace detail {

template <class T> struct descriptor_value : optional_traits<T> {};

template <class T> struct descriptor_value<presence<T>> {
    using value_type = T;
};

template <class T>
using constraint_value_t = descriptor_value<std::remove_cvref_t<T>>::value_type;

template <class T>
concept NumericConstraint =
    (std::integral<T> && !std::same_as<T, bool>) || std::floating_point<T>;

template <class T> struct descriptor_constraints {};

template <NumericConstraint T> struct descriptor_constraints<T> {
    std::optional<T> lower;
    std::optional<T> upper;
};

template <> struct descriptor_constraints<std::string> {
    std::optional<std::size_t> lower;
    std::optional<std::size_t> upper;
};

template <class T, class Derived> struct descriptor_metadata {
    using value_type = T;
    using constraint_type = constraint_value_t<T>;

    std::string name;
    std::string description;
    std::optional<T> default_value_storage;
    bool allow_omission = is_presence_v<T>;
    [[no_unique_address]] descriptor_constraints<constraint_type> constraints;
    std::vector<std::string> aliases;

    descriptor_metadata() = default;

    descriptor_metadata(std::string name, std::string description,
                        std::optional<T> default_value = {},
                        bool allow_omission = is_presence_v<T>)
        : name(std::move(name)), description(std::move(description)),
          default_value_storage(std::move(default_value)),
          allow_omission(allow_omission) {}

    [[nodiscard]] bool required() const noexcept {
        return !allow_omission && !default_value_storage.has_value();
    }

    [[nodiscard]] Derived default_value(T value) const {
        auto copy = derived();
        copy.default_value_storage.emplace(std::move(value));
        return copy;
    }

    [[nodiscard]] Derived alias(std::string_view name) const {
        auto copy = derived();
        copy.aliases.emplace_back(name);
        return copy;
    }

    // An optional value is nullable. Omission is a separate policy.
    [[nodiscard]] Derived omittable() const
        requires(is_optional_v<T> || is_presence_v<T>)
    {
        auto copy = derived();
        copy.allow_omission = true;
        return copy;
    }

    [[nodiscard]] Derived require_presence() const
        requires is_presence_v<T>
    {
        auto copy = derived();
        copy.allow_omission = false;
        return copy;
    }

    [[nodiscard]] Derived minimum(constraint_type value) const
        requires NumericConstraint<constraint_type>
    {
        auto copy = derived();
        copy.constraints.lower = value;
        return copy;
    }

    [[nodiscard]] Derived maximum(constraint_type value) const
        requires NumericConstraint<constraint_type>
    {
        auto copy = derived();
        copy.constraints.upper = value;
        return copy;
    }

    [[nodiscard]] Derived min_length(std::size_t value) const
        requires std::same_as<constraint_type, std::string>
    {
        auto copy = derived();
        copy.constraints.lower = value;
        return copy;
    }

    [[nodiscard]] Derived max_length(std::size_t value) const
        requires std::same_as<constraint_type, std::string>
    {
        auto copy = derived();
        copy.constraints.upper = value;
        return copy;
    }

  private:
    const Derived &derived() const noexcept {
        return static_cast<const Derived &>(*this);
    }
};

} // namespace detail
} // namespace mcp
