#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>

namespace mcp::detail {

#if defined(__cpp_lib_move_only_function) &&                                   \
    __cpp_lib_move_only_function >= 202110L
template <class Signature>
using move_only_function = std::move_only_function<Signature>;
#else
// The SDK uses only unqualified signatures. Keep ownership unique when
// the standard library does not provide std::move_only_function.
template <class Signature> class move_only_function;

template <class Result, class... Args>
class move_only_function<Result(Args...)> {
    struct Target {
        virtual ~Target() = default;
        virtual Result invoke(Args &&...args) = 0;
    };

    template <class Function> struct Callable final : Target {
        explicit Callable(auto &&value)
            : function(std::forward<decltype(value)>(value)) {}

        Result invoke(Args &&...args) override {
            return std::invoke_r<Result>(function, std::forward<Args>(args)...);
        }

        Function function;
    };

  public:
    move_only_function() noexcept = default;
    move_only_function(std::nullptr_t) noexcept {}
    move_only_function(move_only_function &&) noexcept = default;
    move_only_function &operator=(move_only_function &&) noexcept = default;

    template <class Function>
        requires(!std::is_same_v<std::remove_cvref_t<Function>,
                                 move_only_function>) &&
                std::is_constructible_v<std::decay_t<Function>, Function> &&
                std::is_invocable_r_v<Result, std::decay_t<Function> &, Args...>
    move_only_function(Function &&function) {
        using Stored = std::decay_t<Function>;
        if constexpr (std::is_pointer_v<Stored> ||
                      std::is_member_pointer_v<Stored>) {
            if (function == nullptr) {
                return;
            }
        }
        target_ = std::make_unique<Callable<Stored>>(
            std::forward<Function>(function));
    }

    explicit operator bool() const noexcept {
        return static_cast<bool>(target_);
    }

    Result operator()(Args... args) {
        if (!target_) {
            throw std::bad_function_call{};
        }
        return target_->invoke(std::forward<Args>(args)...);
    }

  private:
    std::unique_ptr<Target> target_;
};
#endif

} // namespace mcp::detail
