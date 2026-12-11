#pragma once

#include <mcp/codec.hpp>
#include <mcp/server.hpp>

#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace benchmark_sax {

struct Object {};
struct Array {};
struct StringIndex {
    std::size_t value;
};
using Value = std::variant<std::nullptr_t, bool, std::int64_t, std::uint64_t,
                           double, StringIndex, Object, Array>;

struct Token {
    Value value;
    std::size_t next;
    std::size_t count = 0;
};

// An experimental flat tape of SAX events. The next index skips an entire
// subtree, so object fields can be consumed in their wire order.
class Tape {
  public:
    std::vector<Token> tokens;
    std::vector<std::string> strings;

    bool null() { return value(nullptr); }
    bool boolean(bool b) { return value(b); }
    bool number_integer(std::int64_t n) { return value(n); }
    bool number_unsigned(std::uint64_t n) { return value(n); }
    bool number_float(double n, const std::string &) { return value(n); }
    bool string(std::string &text) {
        return value(store_string(std::move(text)));
    }
    bool binary(mcp::Json::binary_t &) { return false; }
    bool start_object(std::size_t) { return start(Object{}); }
    bool start_array(std::size_t) { return start(Array{}); }
    bool end_object() { return end(); }
    bool end_array() { return end(); }
    bool parse_error(std::size_t, const std::string &,
                     const mcp::Json::exception &) {
        return false;
    }

    bool key(std::string &text) {
        check_depth();
        if (!frames_.back().keys.insert(text).second) {
            throw mcp::ParseError("Duplicate JSON object key");
        }
        append(store_string(std::move(text)));
        return true;
    }

  private:
    struct Frame {
        std::size_t index;
        std::unordered_set<std::string> keys;
    };

    void check_depth() const {
        if (frames_.size() > 64) {
            throw mcp::ParseError("Maximum JSON nesting depth exceeded");
        }
    }

    void append(Value item) {
        tokens.push_back({std::move(item), tokens.size() + 1});
    }

    StringIndex store_string(std::string &&text) {
        strings.push_back(std::move(text));
        return {strings.size() - 1};
    }

    bool value(Value item) {
        check_depth();
        if (!frames_.empty()) {
            ++tokens[frames_.back().index].count;
        }
        append(std::move(item));
        return true;
    }

    bool start(Value item) {
        value(std::move(item));
        frames_.push_back({tokens.size() - 1, {}});
        return true;
    }

    bool end() {
        tokens[frames_.back().index].next = tokens.size();
        frames_.pop_back();
        return true;
    }

    std::vector<Frame> frames_;
};

class Reader {
  public:
    Reader(const Tape &tape, std::size_t index, std::string path)
        : tape_(tape), index_(index), cursor_(index + 1),
          path_(std::move(path)) {}

    const std::string &path() const { return path_; }
    std::string property_path(std::string_view name) const {
        return mcp::detail::member_path(path_, name);
    }
    mcp::ValidationError error(std::string message) const {
        return {path_, std::move(message)};
    }
    bool try_read_null() const {
        return std::holds_alternative<std::nullptr_t>(current().value);
    }

    std::string read_string() const {
        if (const auto *text = std::get_if<StringIndex>(&current().value)) {
            return tape_.strings[text->value];
        }
        throw error("expected string");
    }

    template <std::integral T>
        requires(!std::same_as<T, bool>)
    T read_integer() const {
        if (const auto *n = std::get_if<std::int64_t>(&current().value)) {
            return checked_integer<T>(*n);
        }
        if (const auto *n = std::get_if<std::uint64_t>(&current().value)) {
            return checked_integer<T>(*n);
        }
        if (const auto *n = std::get_if<double>(&current().value)) {
            const auto upper = std::ldexp(1.0, std::numeric_limits<T>::digits);
            const auto lower = std::is_signed_v<T> ? -upper : 0.0;
            if (std::isfinite(*n) && std::trunc(*n) == *n && *n >= lower &&
                *n < upper) {
                return static_cast<T>(*n);
            }
        }
        throw error("expected an integer in range");
    }

    void begin_object() {
        if (!std::holds_alternative<Object>(current().value)) {
            throw error("expected object");
        }
        cursor_ = index_ + 1;
    }

    std::optional<std::pair<std::string_view, Reader>> next_member() {
        if (cursor_ == current().next) {
            return std::nullopt;
        }
        const auto key_index =
            std::get<StringIndex>(tape_.tokens[cursor_++].value);
        const std::string_view key = tape_.strings[key_index.value];
        const auto child = cursor_;
        cursor_ = tape_.tokens[child].next;
        return std::pair{key, Reader(tape_, child, property_path(key))};
    }

    std::optional<std::size_t> begin_array() {
        if (!std::holds_alternative<Array>(current().value)) {
            throw error("expected array");
        }
        cursor_ = index_ + 1;
        element_ = 0;
        return current().count;
    }

    std::optional<Reader> next_element() {
        if (cursor_ == current().next) {
            return std::nullopt;
        }
        const auto child = cursor_;
        cursor_ = tape_.tokens[child].next;
        return Reader(tape_, child,
                      path_ + "[" + std::to_string(element_++) + "]");
    }

  private:
    const Token &current() const { return tape_.tokens[index_]; }

    template <class T, class N> T checked_integer(N value) const {
        using Range =
            std::conditional_t<std::is_signed_v<T>, std::make_signed_t<T>,
                               std::make_unsigned_t<T>>;
        if (!std::in_range<Range>(value)) {
            throw error("integer is out of range");
        }
        return static_cast<T>(value);
    }

    const Tape &tape_;
    std::size_t index_;
    std::size_t cursor_;
    std::string path_;
    std::size_t element_ = 0;
};

template <mcp::Decodable<Reader> T> T decode(std::string_view bytes) {
    Tape tape;
    if (!mcp::Json::sax_parse(bytes.begin(), bytes.end(), &tape)) {
        throw mcp::ParseError("Invalid JSON message");
    }
    Reader reader(tape, 0, "$");
    return mcp::read_value<T>(reader);
}

} // namespace benchmark_sax
