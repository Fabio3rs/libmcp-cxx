#pragma once

#include <mcp/codec.hpp>

#include <array>
#include <concepts>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace mcp {

template <class T>
struct argument_descriptor
    : detail::descriptor_metadata<T, argument_descriptor<T>> {
    using detail::descriptor_metadata<
        T, argument_descriptor<T>>::descriptor_metadata;
};

template <class T>
[[nodiscard]] auto arg(std::string_view name,
                       std::string_view description = {}) {
    static_assert(
        !std::is_reference_v<T>,
        "argument descriptors own their decoded values; use a value type");
    return argument_descriptor<T>{std::string(name), std::string(description)};
}

template <class... Descriptors> struct argument_pack {
    static_assert((detail::accepts_input_v<Descriptors> && ...),
                  "argument descriptors must accept input");

    using tuple_type = std::tuple<typename Descriptors::value_type...>;
    using value_types = type_list<typename Descriptors::value_type...>;
    std::tuple<Descriptors...> descriptors;

    [[nodiscard]] SchemaDocument schema_model() const {
        detail::schema_document_scope document(SchemaDirection::Input);
        auto root = detail::object_schema(descriptors);
        return {std::move(root), std::move(document.definitions())};
    }

    [[nodiscard]] Json schema() const {
        return mcp::schema_json(schema_model());
    }

    template <detail::ObjectReader Reader>
        requires(Decodable<typename Descriptors::value_type, Reader> && ...)
    [[nodiscard]] tuple_type decode(Reader &reader) const {
        auto values = detail::read_object_values(reader, descriptors);
        return std::apply(
            [](auto &...value) { return tuple_type{std::move(*value)...}; },
            values);
    }

    [[nodiscard]] tuple_type decode(const Json &value,
                                    std::string path = "$") const {
        detail::JsonValueReader reader(value, std::move(path));
        return decode(reader);
    }
};

template <class... Descriptors>
[[nodiscard]] auto arguments(Descriptors &&...descriptors) {
    return argument_pack<std::remove_cvref_t<Descriptors>...>{
        std::tuple{std::forward<Descriptors>(descriptors)...},
    };
}

template <std::size_t N> struct argument_names {
    std::array<std::string, N> values;
};

template <class... Names>
    requires(std::convertible_to<Names, std::string_view> && ...)
[[nodiscard]] auto args(Names &&...names) {
    return argument_names<sizeof...(Names)>{
        {std::string(std::string_view(std::forward<Names>(names)))...},
    };
}

namespace detail {

template <class Fn, class... Prefix, class... Params>
consteval bool accepts_decoded_args(type_list<Params...> /*unused*/) {
    return std::invocable<Fn, Prefix..., std::remove_cvref_t<Params>...>;
}

template <class Traits, std::size_t N>
concept MatchingArity = requires {
    typename Traits::parameter_types;
    requires Traits::arity == N;
};

template <class Traits, std::size_t N, std::size_t... I>
auto inferred_arguments(const argument_names<N> &names,
                        std::index_sequence<I...> /*unused*/) {
    using Params = Traits::parameter_types;
    return mcp::arguments(
        mcp::arg<std::remove_cvref_t<typename Params::template get<I>>>(
            names.values[I])...);
}

} // namespace detail

} // namespace mcp
