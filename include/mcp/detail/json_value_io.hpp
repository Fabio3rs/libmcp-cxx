#pragma once

#include <mcp/detail/json_utf8.hpp>
#include <mcp/schema.hpp>
#include <mcp/types.hpp>
#include <mcp/value_io.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>

namespace mcp::detail {

template <std::floating_point T> long double json_number_bound() {
    return std::min(static_cast<long double>(std::numeric_limits<T>::max()),
                    static_cast<long double>(
                        std::numeric_limits<Json::number_float_t>::max()));
}

template <std::floating_point T>
Json::number_float_t json_minimum_nonzero_magnitude() {
    using Wire = Json::number_float_t;
    using TargetLimits = std::numeric_limits<T>;
    using WireLimits = std::numeric_limits<Wire>;
    if constexpr (TargetLimits::min_exponent - TargetLimits::digits >
                  WireLimits::min_exponent - WireLimits::digits) {
        // At half the smallest subnormal, round-to-nearest ties round to
        // zero. Pick the first wire value above that threshold.
        constexpr auto half_minimum =
            static_cast<Wire>(TargetLimits::denorm_min()) / 2;
        static const auto first_nonzero =
            std::nextafter(half_minimum, WireLimits::infinity());
        return first_nonzero;
    }
    return 0;
}

template <std::floating_point T>
Json::number_float_t checked_json_number(T value, const std::string &path) {
    const auto wide = static_cast<long double>(value);
    if (!std::isfinite(wide) || wide < -json_number_bound<T>() ||
        wide > json_number_bound<T>()) {
        throw ValidationError(
            path, "output number is non-finite or out of JSON range");
    }
    const auto result = static_cast<Json::number_float_t>(value);
    if (value != 0 && result == 0) {
        throw ValidationError(path,
                              "output number underflows the JSON number type");
    }
    return result;
}

inline std::string member_path(const std::string &parent,
                               std::string_view member) {
    const bool unescaped = std::ranges::all_of(member, [](unsigned char byte) {
        return byte >= ' ' && byte < continuation_tag && byte != '"' &&
               byte != '\\';
    });
    if (!unescaped) {
        return parent + "[" + Json(std::string(member)).dump() + "]";
    }

    std::string path;
    path.reserve(parent.size() + member.size() + 4);
    path.append(parent);
    path.append("[\"");
    path.append(member);
    path.append("\"]");
    return path;
}

template <SchemaDirection Direction> class BasicJsonValueReader {
  public:
    static constexpr auto schema_direction = Direction;
    BasicJsonValueReader(const Json &value, std::string path)
        : value_(value), path_(std::move(path)) {}

    [[nodiscard]] bool try_read_null() const noexcept {
        return value_.is_null();
    }

    std::optional<std::size_t> begin_array() {
        if (!value_.is_array()) {
            throw error("expected array");
        }
        array_index_ = 0;
        return value_.size();
    }

    std::optional<BasicJsonValueReader> next_element() {
        if (array_index_ == value_.size()) {
            return std::nullopt;
        }
        const auto index = array_index_++;
        return BasicJsonValueReader(value_.at(index),
                                    path_ + "[" + std::to_string(index) + "]");
    }

    void begin_object() {
        if (!value_.is_object()) {
            throw error("expected object");
        }
        member_ = value_.begin();
    }

    std::optional<std::pair<std::string_view, BasicJsonValueReader>>
    next_member() {
        if (member_ == value_.end()) {
            return std::nullopt;
        }
        auto current = member_++;
        const auto &key = current.key();
        return std::pair{
            std::string_view(key),
            BasicJsonValueReader(current.value(), property_path(key)),
        };
    }

    [[nodiscard]] const std::string &path() const noexcept { return path_; }
    [[nodiscard]] std::string property_path(std::string_view name) const {
        return member_path(path_, name);
    }

    [[nodiscard]] std::optional<long double> peek_number() const {
        if (value_.is_number()) {
            return value_.get<long double>();
        }
        return std::nullopt;
    }

    [[nodiscard]] ValidationError error(std::string message) const {
        return {path_, std::move(message)};
    }

    template <class T>
        requires(Direction == SchemaDirection::Input ||
                 !requires { typename codec<T>::json_backend_codec; }) &&
                requires(const Json &value, const std::string &path) {
                    { codec<T>::decode(value, path) } -> std::same_as<T>;
                }
    T read_fallback() const {
        return codec<T>::decode(value_, path_);
    }

    [[nodiscard]] bool read_boolean() const {
        if (!value_.is_boolean()) {
            throw ValidationError(path_, "expected boolean");
        }
        return value_.get<bool>();
    }

    [[nodiscard]] std::string read_string() const {
        if (!value_.is_string()) {
            throw ValidationError(path_, "expected string");
        }
        return value_.get<std::string>();
    }

    template <std::integral T>
        requires(!std::same_as<T, bool>)
    T read_integer() const {
        // Normalize char and wchar_t for std::in_range.
        using checked_type =
            std::conditional_t<std::is_signed_v<T>, std::make_signed_t<T>,
                               std::make_unsigned_t<T>>;
        if (value_.is_number_unsigned()) {
            const auto number = value_.get<std::uint64_t>();
            if (!std::in_range<checked_type>(number)) {
                throw ValidationError(path_, "integer is out of range");
            }
            return static_cast<T>(number);
        }
        if (value_.is_number_integer()) {
            const auto number = value_.get<std::int64_t>();
            if (!std::in_range<checked_type>(number)) {
                throw ValidationError(path_, "integer is out of range");
            }
            return static_cast<T>(number);
        }
        if (value_.is_number_float()) {
            const auto number = value_.get<long double>();
            // JSON Schema's integer type includes mathematical integers such
            // as 2.0. The exclusive power-of-two upper bound is essential:
            // converting INT64_MAX/UINT64_MAX to double can round it upward.
            const auto upper = std::ldexp(static_cast<long double>(1),
                                          std::numeric_limits<T>::digits);
            const auto lower =
                std::is_signed_v<T> ? -upper : static_cast<long double>(0);
            if (!std::isfinite(number) || std::trunc(number) != number) {
                throw ValidationError(
                    path_,
                    "expected a finite integer without a fractional part");
            }
            if (number < lower || number >= upper) {
                throw ValidationError(path_, "integer is out of range");
            }
            return static_cast<T>(number);
        }
        throw ValidationError(
            path_, "expected integer (no string or boolean coercion)");
    }

    template <std::floating_point T> T read_number() const {
        if (!value_.is_number()) {
            throw ValidationError(path_, "expected number");
        }
        const auto wide = value_.get<long double>();
        if (!std::isfinite(wide) || wide < -json_number_bound<T>() ||
            wide > json_number_bound<T>()) {
            throw ValidationError(path_,
                                  "number is non-finite or out of range");
        }
        if (wide != 0 && std::abs(wide) < json_minimum_nonzero_magnitude<T>()) {
            throw ValidationError(path_,
                                  "number underflows the destination type");
        }
        const auto result = static_cast<T>(wide);
        if (wide != 0 && result == 0) {
            throw ValidationError(path_,
                                  "number underflows the destination type");
        }
        return result;
    }

  private:
    // Child readers borrow a node of the input document.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members)
    const Json &value_;
    std::string path_;
    std::size_t array_index_ = 0;
    Json::const_iterator member_;
};

using JsonValueReader = BasicJsonValueReader<SchemaDirection::Input>;

template <SchemaDirection Direction> class BasicJsonValueWriter {
  public:
    static constexpr auto schema_direction = Direction;
    explicit BasicJsonValueWriter(Json &output, std::string path = "$")
        : output_(output), path_(std::move(path)) {}

    [[nodiscard]] const std::string &path() const noexcept { return path_; }
    [[nodiscard]] std::string property_path(std::string_view name) const {
        return member_path(path_, name);
    }

    void begin_object() { output_ = Json::object(); }

    BasicJsonValueWriter member(std::string_view name) {
        if constexpr (Direction == SchemaDirection::Input) {
            validate_json_utf8(name, path_);
        }
        return BasicJsonValueWriter(*output_.emplace(name, nullptr).first,
                                    property_path(name));
    }

    void end_object() const noexcept {}

    void write_null() { output_ = nullptr; }
    [[nodiscard]] bool is_null() const noexcept { return output_.is_null(); }

    void begin_array(std::size_t size_hint) {
        output_ = Json::array();
        output_.get_ref<Json::array_t &>().reserve(size_hint);
    }

    BasicJsonValueWriter append_element() {
        const auto index = output_.size();
        return BasicJsonValueWriter(output_.emplace_back(),
                                    path_ + "[" + std::to_string(index) + "]");
    }

    void end_array() const noexcept {}

    template <class T>
        requires(Direction == SchemaDirection::Output ||
                 !requires { typename codec<T>::json_backend_codec; }) &&
                requires(const T &value) {
                    { codec<T>::encode(value) } -> std::same_as<Json>;
                }
    void write_fallback(const T &value) {
        output_ = codec<T>::encode(value);
    }

    void write_boolean(bool value) { output_ = value; }
    void write_string(std::string_view value) {
        if constexpr (Direction == SchemaDirection::Input) {
            validate_json_utf8(value, path_);
        }
        output_ = value;
    }

    template <std::integral T>
        requires(!std::same_as<T, bool>)
    void write_integer(T value) {
        if constexpr (std::is_signed_v<T>) {
            output_ = static_cast<std::int64_t>(value);
        } else {
            output_ = static_cast<std::uint64_t>(value);
        }
    }

    template <std::floating_point T> void write_number(T value) {
        output_ = checked_json_number(value, path_);
    }

  private:
    // Child writers update a node of the caller-owned document.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members)
    Json &output_;
    std::string path_;
};

using JsonValueWriter = BasicJsonValueWriter<SchemaDirection::Output>;

template <class T, class BackendCodec = scalar_codec<T>>
struct json_value_codec : BackendCodec {
    using json_backend_codec = void;
    using BackendCodec::decode;
    using BackendCodec::encode;

    static T decode(const Json &value, std::string path)
        requires requires(JsonValueReader &reader) {
            { BackendCodec::decode(reader) } -> std::same_as<T>;
        }
    {
        JsonValueReader reader(value, std::move(path));
        return BackendCodec::decode(reader);
    }

    static Json encode(const T &value)
        requires requires(JsonValueWriter &writer) {
            { BackendCodec::encode(writer, value) } -> std::same_as<void>;
        }
    {
        Json result;
        JsonValueWriter writer(result);
        BackendCodec::encode(writer, value);
        return result;
    }
};

} // namespace mcp::detail
