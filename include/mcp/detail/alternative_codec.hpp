#pragma once

#include <mcp/alternatives.hpp>
#include <mcp/detail/sequence_codec.hpp>

#include <algorithm>
#include <array>
#include <span>

namespace mcp::detail {

template <class Io> std::string value_path(Io &io) {
    if constexpr (requires {
                      { io.path() } -> std::convertible_to<std::string_view>;
                  }) {
        return std::string(io.path());
    }
    return "$";
}

template <class Writer>
concept StringWriter = requires(Writer &writer, std::string_view name) {
    { writer.write_string(name) } -> std::same_as<void>;
};

template <class E>
concept NamedEnum = std::is_enum_v<E> && requires {
    std::span<const enum_entry<E>>{enum_traits<E>::values};
};

template <NamedEnum E> consteval bool valid_enum_names() {
    const std::span<const enum_entry<E>> entries = enum_traits<E>::values;
    if (entries.empty()) {
        return false;
    }
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].name.empty()) {
            return false;
        }
        for (std::size_t j = 0; j < i; ++j) {
            if (entries[i].name == entries[j].name ||
                entries[i].value == entries[j].value) {
                return false;
            }
        }
    }
    return true;
}

template <NamedEnum E> struct named_enum_codec {
    static_assert(valid_enum_names<E>(), "enum values and their names must be "
                                         "unique and names must be nonempty");

    template <class Reader>
        requires Decodable<std::string, Reader>
    static E decode(Reader &reader) {
        const auto name = mcp::read_value<std::string>(reader);
        for (const auto &entry : enum_traits<E>::values) {
            if (entry.name == name) {
                return entry.value;
            }
        }
        throw ValidationError(value_path(reader), "unknown enum name");
    }

    template <StringWriter Writer> static void encode(Writer &writer, E value) {
        for (const auto &entry : enum_traits<E>::values) {
            if (entry.value == value) {
                writer.write_string(entry.name);
                return;
            }
        }
        throw ValidationError(value_path(writer), "undeclared enum value");
    }
};

struct monostate_codec {
    template <NullableReader Reader>
    static std::monostate decode(Reader &reader) {
        if (!reader.try_read_null()) {
            throw ValidationError(value_path(reader), "expected null");
        }
        return {};
    }

    template <NullableWriter Writer>
    static void encode(Writer &writer, std::monostate /*unused*/) {
        writer.write_null();
    }
};

template <class V>
concept TaggedVariant = variant_traits<V>::value && requires {
    std::span<const std::string_view>{variant_tags<V>::names};
};

template <TaggedVariant V> consteval bool valid_variant_tags() {
    const std::span<const std::string_view> names = variant_tags<V>::names;
    if (names.size() != variant_traits<V>::size) {
        return false;
    }
    return std::ranges::all_of(names, [&](std::string_view name) {
        return !name.empty() && std::ranges::count(names, name) == 1;
    });
}

template <class... Ts> struct tagged_variant_codec {
    using V = std::variant<Ts...>;
    static_assert(
        valid_variant_tags<V>(),
        "provide one unique nonempty tag for each variant alternative");
    static constexpr std::span<const std::string_view> names =
        variant_tags<V>::names;

    template <FixedSequenceReader Reader>
        requires Decodable<std::string, Reader> &&
                 (Decodable<Ts, Reader> && ...)
    static V decode(Reader &reader) {
        return read_fixed_sequence<2>(reader, [&](auto &next) {
            const auto tag = next.template operator()<std::string>();
            const auto match = std::find(names.begin(), names.end(), tag);
            if (match == names.end()) {
                throw ValidationError(value_path(reader),
                                      "unknown variant tag");
            }
            const auto index = static_cast<std::size_t>(match - names.begin());
            return decode_payload(index, next,
                                  std::index_sequence_for<Ts...>{});
        });
    }

    template <SequenceWriter Writer>
        requires StringWriter<Writer> && (Encodable<Ts, Writer> && ...)
    static void encode(Writer &writer, const V &value) {
        if (value.valueless_by_exception()) {
            throw ValidationError(value_path(writer), "variant has no value");
        }
        writer.begin_array(2);
        {
            auto tag_writer = writer.append_element();
            tag_writer.write_string(names[value.index()]);
        }
        std::visit(
            [&](const auto &item) {
                auto child = writer.append_element();
                mcp::write_value(child, item);
            },
            value);
        writer.end_array();
    }

  private:
    template <class Next, std::size_t... I>
    static V decode_payload(std::size_t index, Next &next,
                            std::index_sequence<I...> /*unused*/) {
        using Decoder = V (*)(Next &);
        static constexpr std::array<Decoder, sizeof...(Ts)> decoders{
            +[](Next &input) -> V {
                return V(std::in_place_index<I>,
                         input.template operator()<Ts>());
            }...,
        };
        return decoders[index](next);
    }
};

} // namespace mcp::detail
