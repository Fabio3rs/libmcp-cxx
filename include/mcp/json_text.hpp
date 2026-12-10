#pragma once

#include <mcp/codec.hpp>

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace mcp::detail {

inline std::size_t json_utf8_width(std::string_view text, std::size_t offset, std::string_view path) {
    const auto byte = [&](std::size_t i) { return static_cast<unsigned char>(text[i]); };
    const auto lead = byte(offset);
    const std::size_t size = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    const auto invalid = [&] { return ValidationError(std::string(path), "invalid UTF-8 in JSON output"); };
    if (lead < 0xc2 || lead > 0xf4 || text.size() - offset < size) throw invalid();
    const auto second = byte(offset + 1);
    if ((lead == 0xe0 && second < 0xa0) || (lead == 0xed && second >= 0xa0) ||
        (lead == 0xf0 && second < 0x90) || (lead == 0xf4 && second >= 0x90)) throw invalid();
    for (std::size_t i = 1; i < size; ++i) {
        if ((byte(offset + i) & 0xc0) != 0x80) throw invalid();
    }
    return size;
}

inline void append_json_string(std::string& output, std::string_view text, std::string_view path) {
    constexpr auto hex = "0123456789abcdef";
    output += '"';
    std::size_t start = 0;
    for (std::size_t i = 0; i < text.size();) {
        const auto value = static_cast<unsigned char>(text[i]);
        if (value >= 0x80) {
            i += json_utf8_width(text, i, path);
        } else if (value < 0x20 || value == '"' || value == '\\') {
            output.append(text.substr(start, i - start));
            switch (value) {
                case '"': output += "\\\""; break;
                case '\\': output += "\\\\"; break;
                case '\b': output += "\\b"; break;
                case '\f': output += "\\f"; break;
                case '\n': output += "\\n"; break;
                case '\r': output += "\\r"; break;
                case '\t': output += "\\t"; break;
                default:
                    output += "\\u00";
                    output += hex[value >> 4];
                    output += hex[value & 0x0f];
            }
            start = ++i;
        } else {
            ++i;
        }
    }
    output.append(text.substr(start));
    output += '"';
}

// Children write to the same buffer and must finish before the next sibling.
// Encoders emit each object key once and pair each begin with its end.
class JsonTextWriter {
public:
    explicit JsonTextWriter(std::string& output, std::string path = "$")
        : output_(output), path_(std::move(path)) {}

    const std::string& path() const noexcept { return path_; }
    std::string property_path(std::string_view name) const {
        std::string result = path_;
        result += '[';
        append_json_string(result, name, path_);
        result += ']';
        return result;
    }

    void begin_object() { write_token("{"); }
    void end_object() { output_ += '}'; }
    JsonTextWriter member(std::string_view name) {
        auto child_path = property_path(name);
        separator();
        append_json_string(output_, name, path_);
        output_ += ':';
        return JsonTextWriter(output_, std::move(child_path));
    }

    void begin_array(std::size_t) { write_token("["); }
    void end_array() { output_ += ']'; }
    JsonTextWriter append_element() {
        separator();
        return JsonTextWriter(output_, path_ + "[" + std::to_string(index_++) + "]");
    }

    void write_null() {
        output_ += "null";
        null_ = true;
    }
    bool is_null() const noexcept { return null_; }
    void write_boolean(bool value) { write_token(value ? "true" : "false"); }
    void write_string(std::string_view value) {
        append_json_string(output_, value, path_);
        null_ = false;
    }

    template<std::integral T> requires (!std::same_as<T, bool>)
    void write_integer(T value) {
        char buffer[32];
        if constexpr (std::is_signed_v<T>) {
            const auto result = std::to_chars(buffer, buffer + sizeof(buffer), static_cast<std::int64_t>(value));
            write_token({buffer, result.ptr});
        } else {
            const auto result = std::to_chars(buffer, buffer + sizeof(buffer), static_cast<std::uint64_t>(value));
            write_token({buffer, result.ptr});
        }
    }

    template<std::floating_point T>
    void write_number(T value) {
        const auto number = checked_json_number(value, path_);
        char buffer[64];
        const auto result = std::to_chars(buffer, buffer + sizeof(buffer), number);
        const std::string_view token(buffer, result.ptr);
        write_token(token);
        if (token.find_first_of(".eE") == std::string_view::npos) output_ += ".0";
    }

    template<class T> requires requires(const T& value) {
        { codec<T>::encode(value) } -> std::same_as<Json>;
    }
    void write_fallback(const T& value) {
        const auto json = codec<T>::encode(value);
        output_ += json.dump();
        null_ = json.is_null();
    }

private:
    void write_token(std::string_view text) {
        output_ += text;
        null_ = false;
    }

    void separator() {
        if (!first_) output_ += ',';
        first_ = false;
    }

    std::string& output_;
    std::string path_;
    std::size_t index_ = 0;
    bool first_ = true;
    bool null_ = true;
};

} // namespace mcp::detail

namespace mcp {

template<class T> requires Encodable<T, detail::JsonTextWriter>
[[nodiscard]] std::string encode_json_text(const T& value) {
    std::string output;
    detail::JsonTextWriter writer(output);
    mcp::write_value(writer, value);
    return output;
}

} // namespace mcp
