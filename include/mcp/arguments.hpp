#pragma once

#include <mcp/codec.hpp>

#include <array>
#include <concepts>
#include <cstddef>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace mcp {

namespace detail {

struct NamedParameter {
    std::string name;
    std::optional<Json> value;
};

template <class T>
concept ParameterValue =
    std::same_as<std::remove_cvref_t<T>, Json> ||
    std::same_as<std::remove_cvref_t<T>, std::nullptr_t> ||
    std::convertible_to<const std::remove_reference_t<T> &, std::string_view> ||
    JsonWritableContract<SchemaDirection::Input, T>;

} // namespace detail

template <detail::ParameterValue T>
[[nodiscard]] detail::NamedParameter param(std::string_view name, T &&value) {
    if (name.empty()) {
        throw std::invalid_argument("Parameter name must not be empty");
    }
    using Value = std::remove_cvref_t<T>;
    detail::NamedParameter parameter{std::string(name), std::nullopt};
    if constexpr (std::same_as<Value, Json> ||
                  std::same_as<Value, std::nullptr_t>) {
        parameter.value.emplace(std::forward<T>(value));
    } else if constexpr (detail::JsonWritableContract<SchemaDirection::Input,
                                                      T>) {
        if constexpr (is_optional_v<Value>) {
            if (!value) {
                return parameter;
            }
        }
        if constexpr (detail::is_presence_v<Value>) {
            if (value.is_missing()) {
                return parameter;
            }
        }
        parameter.value.emplace(mcp::encode_input(value));
    } else {
        if constexpr (std::is_pointer_v<Value>) {
            if (value == nullptr) {
                throw std::invalid_argument("Null C string parameter");
            }
        }
        parameter.value.emplace(
            mcp::encode_input(std::string(std::string_view(value))));
    }
    return parameter;
}

template <class... Parameters>
    requires(
        std::same_as<std::remove_cvref_t<Parameters>, detail::NamedParameter> &&
        ...)
[[nodiscard]] Json params(Parameters &&...parameters) {
    auto result = Json::object();
    if constexpr (sizeof...(Parameters) > 0) {
        std::set<std::string_view> names;
        const auto add = [&]<class Parameter>(Parameter &&parameter) {
            if (!names.emplace(parameter.name).second) {
                throw std::invalid_argument("Duplicate parameter: " +
                                            parameter.name);
            }
            if (parameter.value) {
                result.emplace(parameter.name,
                               *std::forward<Parameter>(parameter).value);
            }
        };
        (add(std::forward<Parameters>(parameters)), ...);
    }
    return result;
}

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
