#pragma once

#include <mcp/container_traits.hpp>
#include <mcp/reflection.hpp>
#include <mcp/schema.hpp>
#include <mcp/validation_error.hpp>
#include <mcp/value_io.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace mcp::detail {

template <class Descriptor>
concept BoundedDescriptor = requires(const Descriptor &descriptor) {
    typename Descriptor::constraint_type;
    descriptor.constraints.lower;
    descriptor.constraints.upper;
};

template <class Descriptor>
void validate_descriptor_bounds(const Descriptor &descriptor) {
    if constexpr (BoundedDescriptor<Descriptor>) {
        const auto &[lower, upper] = descriptor.constraints;
        if constexpr (std::floating_point<
                          typename Descriptor::constraint_type>) {
            if ((lower && !std::isfinite(*lower)) ||
                (upper && !std::isfinite(*upper))) {
                throw std::logic_error(
                    "non-finite bound for field or argument: " +
                    descriptor.name);
            }
        }
        if (lower && upper && *lower > *upper) {
            throw std::logic_error(
                "minimum exceeds maximum for field or argument: " +
                descriptor.name);
        }
    }
}

template <class Descriptor, class Value>
void validate_descriptor_value(const Descriptor &descriptor, const Value &value,
                               std::string_view path) {
    if constexpr (BoundedDescriptor<Descriptor>) {
        if constexpr (is_optional_v<Value> || is_presence_v<Value>) {
            if (value.has_value()) {
                validate_descriptor_value(descriptor, value.value(), path);
            }
        } else {
            const auto &[lower, upper] = descriptor.constraints;
            if (!lower && !upper) {
                return;
            }
            if constexpr (std::same_as<Value, std::string>) {
                // Wire strings are decoded UTF-8. JSON Schema counts code
                // points, so UTF-8 continuation bytes do not contribute to
                // length.
                const auto length = static_cast<std::size_t>(std::count_if(
                    value.begin(), value.end(), [](unsigned char byte) {
                        return (byte & continuation_mask) != continuation_tag;
                    }));
                if (lower && length < *lower) {
                    throw ValidationError(std::string(path),
                                          "string is shorter than minLength");
                }
                if (upper && length > *upper) {
                    throw ValidationError(std::string(path),
                                          "string is longer than maxLength");
                }
            } else {
                if (lower && value < *lower) {
                    throw ValidationError(std::string(path),
                                          "value is below minimum");
                }
                if (upper && value > *upper) {
                    throw ValidationError(std::string(path),
                                          "value is above maximum");
                }
            }
        }
    }
}

template <class D>
inline constexpr bool accepts_input_v = [] {
    if constexpr (requires { D::accepts_input; }) {
        return D::accepts_input;
    }
    return true;
}();

template <class D>
inline constexpr bool produces_output_v = [] {
    if constexpr (requires { D::produces_output; }) {
        return D::produces_output;
    }
    return true;
}();

template <class D> constexpr bool participates(SchemaDirection direction) {
    return direction == SchemaDirection::Input ? accepts_input_v<D>
                                               : produces_output_v<D>;
}

template <class IO, SchemaDirection Default>
inline constexpr auto schema_direction_v = [] {
    if constexpr (requires { IO::schema_direction; }) {
        return IO::schema_direction;
    } else {
        return Default;
    }
}();

template <class D> bool output_required(const D &descriptor) {
    using T = D::value_type;
    if constexpr (is_presence_v<T>) {
        return descriptor.required();
    } else if constexpr (is_optional_v<T>) {
        return !descriptor.allow_omission ||
               descriptor.default_value_storage.has_value();
    }
    return true;
}

template <class D>
std::span<const std::string> input_aliases(const D &descriptor) {
    if constexpr (requires {
                      std::span<const std::string>{descriptor.aliases};
                  }) {
        return descriptor.aliases;
    }
    return {};
}

template <class D>
bool matches_input_name(const D &descriptor, std::string_view name) {
    const auto aliases = input_aliases(descriptor);
    return descriptor.name == name ||
           std::find(aliases.begin(), aliases.end(), name) != aliases.end();
}

template <class Tuple>
void validate_descriptors(const Tuple &descriptors, SchemaDirection direction) {
    std::vector<std::string_view> names;
    const auto add_name = [&](std::string_view name) {
        if (name.empty()) {
            throw std::logic_error(
                "field and argument names must not be empty");
        }
        if (std::ranges::find(names, name) != names.end()) {
            throw std::logic_error("duplicate field or argument name: " +
                                   std::string(name));
        }
        names.emplace_back(name);
    };
    std::apply(
        [&](const auto &...descriptor) {
            (
                [&] {
                    using D = std::remove_cvref_t<decltype(descriptor)>;
                    if (!participates<D>(direction)) {
                        return;
                    }
                    add_name(descriptor.name);
                    if (direction == SchemaDirection::Input) {
                        for (const auto &alias : input_aliases(descriptor)) {
                            add_name(alias);
                        }
                    }
                    validate_descriptor_bounds(descriptor);
                }(),
                ...);
        },
        descriptors);
}

template <class Reader>
concept ObjectReader = requires(Reader &reader, std::string_view name) {
    { reader.begin_object() } -> std::same_as<void>;
    {
        reader.next_member()
    } -> std::same_as<std::optional<std::pair<std::string_view, Reader>>>;
    { reader.path() } -> std::convertible_to<std::string_view>;
    { reader.property_path(name) } -> std::same_as<std::string>;
};

template <class Writer>
concept ObjectWriter = requires(Writer &writer, std::string_view name) {
    { writer.begin_object() } -> std::same_as<void>;
    { writer.member(name) } -> std::same_as<Writer>;
    { writer.end_object() } -> std::same_as<void>;
    { writer.path() } -> std::convertible_to<std::string_view>;
    { writer.property_path(name) } -> std::same_as<std::string>;
};

template <class D>
using decoded_member_t = std::remove_cvref_t<typename D::value_type>;

template <class D, class Reader>
decoded_member_t<D> read_descriptor_value(const D &descriptor, Reader &reader) {
    std::optional<long double> wire_number;
    if constexpr (BoundedDescriptor<D>) {
        if constexpr (std::floating_point<typename D::constraint_type> &&
                      requires {
                          {
                              reader.peek_number()
                          } -> std::same_as<std::optional<long double>>;
                      }) {
            // Check the wire number before rounding can move it onto an
            // inclusive bound.
            wire_number = reader.peek_number();
        }
    }
    auto value = mcp::read_value<typename D::value_type>(reader);
    if constexpr (BoundedDescriptor<D>) {
        if constexpr (std::floating_point<typename D::constraint_type>) {
            if (wire_number) {
                validate_descriptor_value(descriptor, *wire_number,
                                          reader.path());
            }
        }
    }
    validate_descriptor_value(descriptor, value, reader.path());
    return value;
}

template <SchemaDirection Direction, class D>
decoded_member_t<D> read_missing_member(const D &descriptor,
                                        const std::string &path) {
    using T = decoded_member_t<D>;
    if constexpr (Direction == SchemaDirection::Input) {
        if (descriptor.default_value_storage) {
            if constexpr (std::constructible_from<
                              T, const typename D::value_type &>) {
                validate_descriptor_value(
                    descriptor, *descriptor.default_value_storage, path);
                return *descriptor.default_value_storage;
            } else {
                throw std::logic_error(
                    "default value must be copyable for property " +
                    descriptor.name);
            }
        }
    }
    const bool required = Direction == SchemaDirection::Input
                              ? !descriptor.allow_omission
                              : output_required(descriptor);
    if (required) {
        throw ValidationError(path, "required property is missing");
    }
    if constexpr (is_optional_v<T>) {
        return std::nullopt;
    }
    if constexpr (is_presence_v<T>) {
        return {};
    }
    throw ValidationError(path, "required property is missing");
}

template <SchemaDirection Direction = SchemaDirection::Input,
          ObjectReader Reader, class Tuple, class Store>
// A single visitor receives every decoded field as an lvalue.
// NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward)
void read_object(Reader &reader, const Tuple &descriptors, Store &&store) {
    constexpr auto count = std::tuple_size_v<Tuple>;
    validate_descriptors(descriptors, Direction);
    reader.begin_object();
    std::array<bool, count> seen{};

    const auto read_field = [&]<std::size_t I>(std::string_view key,
                                               Reader &child) {
        using D = std::remove_cvref_t<std::tuple_element_t<I, Tuple>>;
        if constexpr (participates<D>(Direction)) {
            const auto &descriptor = std::get<I>(descriptors);
            const bool matches = Direction == SchemaDirection::Input
                                     ? matches_input_name(descriptor, key)
                                     : descriptor.name == key;
            if (matches) {
                if (seen[I]) {
                    throw ValidationError(
                        std::string(child.path()),
                        "multiple names supplied for property " +
                            descriptor.name);
                }
                store.template operator()<I>(
                    read_descriptor_value(descriptor, child));
                seen[I] = true;
                return true;
            }
        }
        return false;
    };
    const auto fill_field = [&]<std::size_t I> {
        using D = std::remove_cvref_t<std::tuple_element_t<I, Tuple>>;
        if constexpr (participates<D>(Direction)) {
            if (!seen[I]) {
                const auto &descriptor = std::get<I>(descriptors);
                store.template operator()<I>(read_missing_member<Direction>(
                    descriptor, reader.property_path(descriptor.name)));
            }
        }
    };
    [&]<std::size_t... I>(std::index_sequence<I...>) {
        while (auto entry = reader.next_member()) {
            auto &[key, child] = *entry;
            if (!(read_field.template operator()<I>(key, child) || ...)) {
                throw ValidationError(std::string(child.path()),
                                      "unknown property");
            }
        }
        (fill_field.template operator()<I>(), ...);
    }(std::make_index_sequence<count>{});
}

template <class Tuple, std::size_t I>
using object_descriptor_t = std::remove_cvref_t<std::tuple_element_t<I, Tuple>>;

template <class Tuple, SchemaDirection Direction>
inline constexpr auto field_indices =
    []<std::size_t... I>(std::index_sequence<I...>) {
        constexpr auto count =
            (std::size_t{0} + ... +
             participates<object_descriptor_t<Tuple, I>>(Direction));
        std::array<std::size_t, count> indices{};
        std::size_t next = 0;
        ((participates<object_descriptor_t<Tuple, I>>(Direction)
              ? void(indices[next++] = I)
              : void()),
         ...);
        return indices;
    }(std::make_index_sequence<std::tuple_size_v<Tuple>>{});

template <class Tuple, SchemaDirection Direction, std::size_t... I>
auto select_field_indices(std::index_sequence<I...>)
    -> std::index_sequence<field_indices<Tuple, Direction>[I]...>;

template <class T, SchemaDirection Direction>
using reflected_indices_t = decltype(select_field_indices<
                                     typename reflected_type_traits<
                                         T>::tuple_type,
                                     Direction>(
    std::make_index_sequence<
        field_indices<typename reflected_type_traits<T>::tuple_type, Direction>.size()>{}));

template <class D, SchemaDirection Direction>
using decoded_slot_t =
    std::conditional_t<participates<D>(Direction),
                       std::optional<decoded_member_t<D>>, std::tuple<>>;

template <SchemaDirection Direction = SchemaDirection::Input,
          ObjectReader Reader, class Tuple>
auto read_object_values(Reader &reader, const Tuple &descriptors) {
    auto values = []<std::size_t... I>(std::index_sequence<I...>) {
        return std::tuple<
            decoded_slot_t<object_descriptor_t<Tuple, I>, Direction>...>{};
    }(std::make_index_sequence<std::tuple_size_v<Tuple>>{});
    read_object<Direction>(
        reader, descriptors, [&]<std::size_t I>(auto &&value) {
            std::get<I>(values).emplace(std::forward<decltype(value)>(value));
        });
    return values;
}

template <class T, SchemaDirection Direction, std::size_t... I>
consteval bool has_reflected_factory(std::index_sequence<I...> /*unused*/) {
    if constexpr (Direction == SchemaDirection::Output &&
                  requires(decoded_member_t<mcp::field_t<T, I>> &&...values) {
                      {
                          mcp::reflect<T>::construct_output(
                              std::move(values)...)
                      } -> std::same_as<T>;
                  }) {
        return true;
    } else if constexpr (Direction == SchemaDirection::Input ||
                         std::same_as<
                             std::index_sequence<I...>,
                             reflected_indices_t<T, SchemaDirection::Input>>) {
        return requires(decoded_member_t<mcp::field_t<T, I>> &&...values) {
            {
                mcp::reflect<T>::construct(std::move(values)...)
            } -> std::same_as<T>;
        };
    } else {
        return false;
    }
}

template <class T, std::size_t... I>
consteval bool
reflected_fields_assignable(std::index_sequence<I...> /*unused*/) {
    return (
        std::is_assignable_v<decltype(mcp::get_field<I>(std::declval<T &>())),
                             decoded_member_t<mcp::field_t<T, I>>> &&
        ...);
}

template <class T, SchemaDirection Direction>
concept ReflectedDecodable =
    has_reflected_factory<T, Direction>(reflected_indices_t<T, Direction>{}) ||
    (std::default_initializable<T> &&
     reflected_fields_assignable<T>(reflected_indices_t<T, Direction>{}));

template <class Map, class... Policies> struct string_map_codec {
    using V = container_traits<Map>::mapped_type;

    template <ObjectReader Reader>
        requires Decodable<V, Reader> &&
                 (std::default_initializable<Policies> && ...)
    static Map decode(Reader &reader) {
        reader.begin_object();
        Map result;
        while (auto entry = reader.next_member()) {
            auto &[view, child] = *entry;
            // A streaming reader may invalidate the key while reading the
            // child.
            std::string name(view);
            if (result.contains(name)) {
                throw ValidationError(std::string(child.path()),
                                      "duplicate map key");
            }
            auto value = mcp::read_value<V>(child);
            result.emplace(std::move(name), std::move(value));
        }
        return result;
    }

    template <ObjectWriter Writer>
        requires Encodable<V, Writer>
    static void encode(Writer &writer, const Map &value) {
        writer.begin_object();
        for (const auto &[name, mapped] : value) {
            auto child = writer.member(name);
            mcp::write_value(child, mapped);
        }
        writer.end_object();
    }
};

// Keep runtime writes out of the generic lambda's constexpr evaluation.
// GCC 14 can ICE there when a provider returns an indexed field by reference.
template <std::size_t I, class T, class V>
void assign_reflected_field(T &result, V &&value) {
    mcp::get_field<I>(result) = std::forward<V>(value);
}

template <class T> struct reflected_codec {
    template <ObjectReader Reader>
        requires ReflectedDecodable<
            T, schema_direction_v<Reader, SchemaDirection::Input>>
    static T decode(Reader &reader) {
        constexpr auto direction =
            schema_direction_v<Reader, SchemaDirection::Input>;
        using Indices = reflected_indices_t<T, direction>;
        if constexpr (has_reflected_factory<T, direction>(Indices{})) {
            auto values =
                read_object_values<direction>(reader, mcp::describe<T>());
            return [&]<std::size_t... I>(std::index_sequence<I...>) {
                if constexpr (direction == SchemaDirection::Output && requires {
                                  {
                                      mcp::reflect<T>::construct_output(
                                          std::move(*std::get<I>(values))...)
                                  } -> std::same_as<T>;
                              }) {
                    return mcp::reflect<T>::construct_output(
                        std::move(*std::get<I>(values))...);
                } else {
                    return mcp::reflect<T>::construct(
                        std::move(*std::get<I>(values))...);
                }
            }(Indices{});
        } else {
            T result{};
            read_object<direction>(
                reader, mcp::describe<T>(), [&]<std::size_t I>(auto &&value) {
                    assign_reflected_field<I>(
                        result, std::forward<decltype(value)>(value));
                });
            return result;
        }
    }

    template <ObjectWriter Writer>
    static void encode(Writer &writer, const T &value) {
        validate_descriptors(
            mcp::describe<T>(), schema_direction_v<Writer, SchemaDirection::Output>);
        writer.begin_object();
        mcp::visit_fields(
            value, [&](const auto &descriptor, const auto &member) {
                constexpr auto direction =
                    schema_direction_v<Writer, SchemaDirection::Output>;
                using D = std::remove_cvref_t<decltype(descriptor)>;
                if constexpr (participates<D>(direction)) {
                    using V = D::value_type;
                    const bool required = direction == SchemaDirection::Input
                                              ? descriptor.required()
                                              : output_required(descriptor);
                    if constexpr (is_optional_v<V>) {
                        // Omission would apply the default on the receiving
                        // side.
                        if (!member && !required &&
                            !descriptor.default_value_storage) {
                            return;
                        }
                    }
                    if constexpr (is_presence_v<V>) {
                        if (member.is_missing()) {
                            if (required) {
                                throw ValidationError(
                                    writer.property_path(descriptor.name),
                                    "required property is missing");
                            }
                            return;
                        }
                    }
                    auto child = writer.member(descriptor.name);
                    validate_descriptor_value(descriptor, member, child.path());
                    mcp::write_value(child, member);
                }
            });
        writer.end_object();
    }
};

} // namespace mcp::detail
