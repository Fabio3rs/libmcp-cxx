#pragma once

#include <concepts>
#include <string>
#include <string_view>
#include <type_traits>

namespace mcp {

template<class T, class = void>
struct codec;

template<class T, class Reader>
concept Decodable = requires(Reader& reader) {
    { codec<std::remove_cvref_t<T>>::decode(reader) } -> std::same_as<std::remove_cvref_t<T>>;
};

template<class T, class Writer>
concept Encodable = requires(Writer& writer, const std::remove_cvref_t<T>& value) {
    { codec<std::remove_cvref_t<T>>::encode(writer, value) } -> std::same_as<void>;
};

template<class T, class Reader> requires Decodable<T, Reader>
[[nodiscard]] std::remove_cvref_t<T> read_value(Reader& reader) {
    return codec<std::remove_cvref_t<T>>::decode(reader);
}

template<class T, class Writer> requires Encodable<T, Writer>
void write_value(Writer& writer, const T& value) {
    codec<std::remove_cvref_t<T>>::encode(writer, value);
}

namespace detail {

template<class T>
struct scalar_codec;

template<>
struct scalar_codec<bool> {
    template<class Reader> requires requires(Reader& reader) {
        { reader.read_boolean() } -> std::same_as<bool>;
    }
    static bool decode(Reader& reader) { return reader.read_boolean(); }

    template<class Writer> requires requires(Writer& writer, bool value) {
        { writer.write_boolean(value) } -> std::same_as<void>;
    }
    static void encode(Writer& writer, bool value) { writer.write_boolean(value); }
};

template<std::integral T> requires (!std::same_as<T, bool>)
struct scalar_codec<T> {
    template<class Reader> requires requires(Reader& reader) {
        { reader.template read_integer<T>() } -> std::same_as<T>;
    }
    static T decode(Reader& reader) { return reader.template read_integer<T>(); }

    template<class Writer> requires requires(Writer& writer, T value) {
        { writer.write_integer(value) } -> std::same_as<void>;
    }
    static void encode(Writer& writer, T value) { writer.write_integer(value); }
};

template<std::floating_point T>
struct scalar_codec<T> {
    template<class Reader> requires requires(Reader& reader) {
        { reader.template read_number<T>() } -> std::same_as<T>;
    }
    static T decode(Reader& reader) { return reader.template read_number<T>(); }

    template<class Writer> requires requires(Writer& writer, T value) {
        { writer.write_number(value) } -> std::same_as<void>;
    }
    static void encode(Writer& writer, T value) { writer.write_number(value); }
};

template<>
struct scalar_codec<std::string> {
    template<class Reader> requires requires(Reader& reader) {
        { reader.read_string() } -> std::same_as<std::string>;
    }
    static std::string decode(Reader& reader) { return reader.read_string(); }

    template<class Writer> requires requires(Writer& writer, std::string_view value) {
        { writer.write_string(value) } -> std::same_as<void>;
    }
    static void encode(Writer& writer, const std::string& value) {
        writer.write_string(std::string_view(value));
    }
};

} // namespace detail
} // namespace mcp
