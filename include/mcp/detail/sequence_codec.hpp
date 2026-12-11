#pragma once

#include <mcp/presence.hpp>
#include <mcp/validation_error.hpp>
#include <mcp/value_io.hpp>

#include <array>
#include <cstddef>
#include <exception>
#include <optional>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace mcp::detail {

template <class Reader>
concept NullableReader = requires(Reader &reader) {
    { reader.try_read_null() } -> std::same_as<bool>;
};

template <class Writer>
concept NullableWriter = requires(Writer &writer) {
    { writer.write_null() } -> std::same_as<void>;
};

template <class T> struct optional_codec {
    template <NullableReader Reader>
        requires Decodable<T, Reader>
    static std::optional<T> decode(Reader &reader) {
        if (reader.try_read_null()) {
            return std::nullopt;
        }
        return mcp::read_value<T>(reader);
    }

    template <NullableWriter Writer>
        requires Encodable<T, Writer>
    static void encode(Writer &writer, const std::optional<T> &value) {
        if (value) {
            mcp::write_value(writer, *value);
        } else {
            writer.write_null();
        }
    }
};

template <class T> struct presence_codec {
    template <NullableReader Reader>
        requires Decodable<T, Reader>
    static presence<T> decode(Reader &reader) {
        if (reader.try_read_null()) {
            return nullptr;
        }
        return presence<T>(std::in_place, mcp::read_value<T>(reader));
    }

    template <NullableWriter Writer>
        requires Encodable<T, Writer> && requires(Writer &writer) {
            { writer.is_null() } -> std::same_as<bool>;
            { writer.path() } -> std::convertible_to<std::string_view>;
        }
    static void encode(Writer &writer, const presence<T> &value) {
        if (value.is_missing()) {
            throw ValidationError(
                std::string(writer.path()),
                "absent value cannot be encoded outside an object property");
        }
        if (value.is_null()) {
            writer.write_null();
            return;
        }
        mcp::write_value(writer, value.value());
        if (writer.is_null()) {
            throw ValidationError(std::string(writer.path()),
                                  "present value cannot encode as null");
        }
    }
};

template <class Reader>
concept SequenceReader = requires(Reader &reader) {
    { reader.begin_array() } -> std::same_as<std::optional<std::size_t>>;
    { reader.next_element() } -> std::same_as<std::optional<Reader>>;
};

template <class Writer>
concept SequenceWriter = requires(Writer &writer, std::size_t size) {
    { writer.begin_array(size) } -> std::same_as<void>;
    { writer.append_element() } -> std::same_as<Writer>;
    { writer.end_array() } -> std::same_as<void>;
};

template <class T, SequenceWriter Writer, class Sequence>
    requires Encodable<T, Writer>
void write_sequence(Writer &writer, const Sequence &sequence) {
    writer.begin_array(sequence.size());
    for (const auto &item : sequence) {
        auto child = writer.append_element();
        mcp::write_value<T>(child,
                            item); // Also works with vector<bool> proxies.
    }
    writer.end_array();
}

template <class T, class Allocator> struct vector_codec {
    using value_type = std::vector<T, Allocator>;

    template <SequenceReader Reader>
        requires Decodable<T, Reader> && std::default_initializable<Allocator>
    static value_type decode(Reader &reader) {
        const auto size = reader.begin_array();
        value_type result;
        if (size) {
            result.reserve(*size);
        }
        while (auto child = reader.next_element()) {
            result.push_back(mcp::read_value<T>(*child));
        }
        return result;
    }

    template <SequenceWriter Writer>
        requires Encodable<T, Writer>
    static void encode(Writer &writer, const value_type &value) {
        write_sequence<T>(writer, value);
    }
};

template <class Reader>
concept FixedSequenceReader =
    SequenceReader<Reader> && requires(Reader &reader) {
        { reader.error(std::string{}) } -> std::derived_from<std::exception>;
    };

template <std::size_t Size, FixedSequenceReader Reader, class Construct>
auto read_fixed_sequence(Reader &reader, Construct &&construct) {
    const auto length_error = [&] {
        return reader.error("expected array of length " + std::to_string(Size));
    };
    const auto size = reader.begin_array();
    if (size && *size != Size) {
        throw length_error();
    }

    const auto read_next = [&]<class T> {
        auto child = reader.next_element();
        if (!child) {
            throw length_error();
        }
        return mcp::read_value<T>(*child);
    };
    auto result = std::forward<Construct>(construct)(read_next);
    if (reader.next_element()) {
        throw length_error();
    }
    return result;
}

template <class T, std::size_t N> struct array_codec {
    using value_type = std::array<T, N>;

    template <FixedSequenceReader Reader>
        requires Decodable<T, Reader>
    static value_type decode(Reader &reader) {
        return read_fixed_sequence<N>(reader, [](auto &next) {
            return [&]<std::size_t... I>(std::index_sequence<I...>) {
                return value_type{
                    (static_cast<void>(I), next.template operator()<T>())...};
            }(std::make_index_sequence<N>{});
        });
    }

    template <SequenceWriter Writer>
        requires Encodable<T, Writer>
    static void encode(Writer &writer, const value_type &value) {
        write_sequence<T>(writer, value);
    }
};

template <class Product, class... Ts> struct positional_codec {
    template <FixedSequenceReader Reader>
        requires((!std::is_reference_v<Ts> && Decodable<Ts, Reader>) && ...)
    static Product decode(Reader &reader) {
        return read_fixed_sequence<sizeof...(Ts)>(reader, [](auto &next) {
            return Product{next.template operator()<Ts>()...};
        });
    }

    template <SequenceWriter Writer>
        requires(Encodable<Ts, Writer> && ...)
    static void encode(Writer &writer, const Product &value) {
        writer.begin_array(sizeof...(Ts));
        const auto append = [&](const auto &item) {
            auto child = writer.append_element();
            mcp::write_value(child, item);
        };
        std::apply([&](const auto &...item) { (append(item), ...); }, value);
        writer.end_array();
    }
};

} // namespace mcp::detail
