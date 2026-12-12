#pragma once

#include "protocol_messages.hpp"

#include <ostream>
#include <streambuf>
#include <string_view>
#include <utility>

namespace mcp::detail::protocol {

class ResponseSizeLimit {};

class BoundedJsonBuffer : public std::streambuf {
  public:
    explicit BoundedJsonBuffer(std::size_t limit, bool store = true)
        : remaining_(limit), store_(store) {}
    std::size_t remaining() const { return remaining_; }
    std::string take() { return std::move(text_); }

  private:
    std::streamsize xsputn(const char *data, std::streamsize count) override {
        const auto bytes = static_cast<std::size_t>(count);
        if (bytes > remaining_) {
            throw ResponseSizeLimit{};
        }
        if (store_) {
            text_.append(data, bytes);
        }
        remaining_ -= bytes;
        return count;
    }

    int_type overflow(int_type ch) override {
        if (!traits_type::eq_int_type(ch, traits_type::eof())) {
            const auto byte = traits_type::to_char_type(ch);
            (void)xsputn(&byte, 1);
        }
        return traits_type::not_eof(ch);
    }

    std::size_t remaining_;
    bool store_;
    std::string text_;
};

inline std::string bounded_json(const Json &value, std::size_t limit) {
    BoundedJsonBuffer buffer(limit);
    std::ostream output(&buffer);
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output << value;
    return buffer.take();
}

inline std::size_t bounded_json_size(const Json &value, std::size_t limit) {
    BoundedJsonBuffer buffer(limit, false);
    std::ostream output(&buffer);
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output << value;
    return limit - buffer.remaining();
}

inline SerializedResponse bounded_rpc(const Json &response, std::size_t limit) {
    std::string_view error;
    try {
        return {.text = bounded_json(response, limit)};
    } catch (const ResponseSizeLimit &) {
        error = "MCP response exceeds configured byte limit";
    } catch (const Json::type_error &) {
        error = "Could not serialize MCP response";
    }

    try {
        return {
            .text = bounded_json(
                rpc_error(response.at("id"), error_code::internal_error,
                          std::string(error)), limit),
            .fallback = true,
        };
    } catch (const ResponseSizeLimit &) {
        return {.text = {}, .fallback = true};
    }
}

} // namespace mcp::detail::protocol
