#pragma once

#include <array>
#include <concepts>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace reflection_test {

struct Child {
    std::tuple<int> data;
    static constexpr std::array<std::string_view, 1> names{"number"};
};

struct Record {
    std::tuple<std::string, Child, bool> data;
    static constexpr std::array<std::string_view, 3> names{"name", "child",
                                                           "active"};
};

template <class Model> struct TupleProvider {
    using model_type = Model;
    static constexpr std::size_t field_count =
        std::tuple_size_v<decltype(Model::data)>;

    template <std::size_t I, class T>
        requires(I < field_count) && std::same_as<std::remove_cvref_t<T>, Model>
    static constexpr decltype(auto) get(T &&model) noexcept {
        return std::get<I>(std::forward<T>(model).data);
    }

    template <std::size_t I> static constexpr std::string_view name() noexcept {
        return Model::names[I];
    }
};

} // namespace reflection_test
