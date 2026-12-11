#pragma once

#include <cstddef>
#include <optional>
#include <type_traits>
#include <utility>

namespace mcp {

template <class T> class presence {
  public:
    using value_type = T;

    constexpr presence() = default;
    explicit(false) constexpr presence(std::nullptr_t) noexcept
        : storage_(std::in_place) {}

    template <class... Args>
        requires std::is_constructible_v<T, Args...>
    explicit constexpr presence(std::in_place_t /*unused*/, Args &&...args)
        : storage_(std::in_place, std::in_place, std::forward<Args>(args)...) {}

    [[nodiscard]] constexpr bool is_missing() const noexcept {
        return !storage_;
    }
    [[nodiscard]] constexpr bool is_null() const noexcept {
        return storage_ && !*storage_;
    }
    [[nodiscard]] constexpr bool has_value() const noexcept {
        return storage_ && storage_->has_value();
    }

    constexpr T &value() & { return storage_.value().value(); }
    constexpr const T &value() const & { return storage_.value().value(); }
    constexpr T &&value() && { return std::move(storage_).value().value(); }
    constexpr const T &&value() const && {
        return std::move(storage_).value().value();
    }

    friend constexpr bool operator==(const presence &,
                                     const presence &) = default;

  private:
    std::optional<std::optional<T>> storage_;
};

namespace detail {

template <class T> inline constexpr bool is_presence_v = false;

template <class T> inline constexpr bool is_presence_v<presence<T>> = true;

} // namespace detail
} // namespace mcp
