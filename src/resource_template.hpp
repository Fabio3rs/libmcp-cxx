#pragma once

#include <mcp/detail/json_utf8.hpp>
#include <mcp/types.hpp>

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace mcp::detail {

class UriTemplate {
  public:
    explicit UriTemplate(std::string_view value) {
        while (true) {
            const auto open = value.find('{');
            const auto literal = value.substr(0, open);
            if (literal.find('}') != std::string_view::npos) {
                throw std::invalid_argument(
                    "Unmatched resource template brace");
            }
            literals_.emplace_back(literal);
            if (open == std::string_view::npos) {
                break;
            }
            const auto close = value.find('}', open + 1);
            if (close == std::string_view::npos || close == open + 1) {
                throw std::invalid_argument("Expected a resource template expression");
            }
            auto name = value.substr(open + 1, close - open - 1);
            const auto prefix = name.front();
            if (prefix == '/' || prefix == '?' || prefix == '&') {
                name.remove_prefix(1);
                // Inverse matching requires every variable. Lower these scalar
                // operators to literal delimiters and the existing value parser.
                auto &separator = literals_.back();
                separator.push_back(prefix);
                if (prefix != '/') {
                    separator.append(name);
                    separator.push_back('=');
                }
            }
            if (name.empty() ||
                name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklm"
                                       "nopqrstuvwxyz0123456789_.") !=
                    std::string_view::npos ||
                (!variables_.empty() &&
                 literals_.back().find_first_of(reserved) == std::string_view::npos)) {
                throw std::invalid_argument("Expected separated scalar "
                                            "expressions in resource template");
            }
            variables_.emplace_back(name);
            value.remove_prefix(close + 1);
        }
        if (variables_.empty() ||
            literals_.front().find(':') == std::string::npos) {
            throw std::invalid_argument(
                "Resource template requires a URI scheme and a variable");
        }
    }

    bool has_variable(std::string_view name) const {
        return std::ranges::find(variables_, name) != variables_.end();
    }

    std::optional<Json> match(std::string_view uri) const {
        if (!uri.starts_with(literals_.front())) {
            return std::nullopt;
        }
        uri.remove_prefix(literals_.front().size());
        auto values = Json::object();
        for (std::size_t i = 0; i < variables_.size(); ++i) {
            const auto &next = literals_[i + 1];
            const auto suffix =
                std::string_view(next).substr(0, next.find_first_of(reserved));
            const auto segment = uri.substr(0, uri.find_first_of(reserved));
            if (!segment.ends_with(suffix)) {
                return std::nullopt;
            }
            const auto length = segment.size() - suffix.size();
            auto decoded = decode(uri.substr(0, length));
            if (!decoded) {
                return std::nullopt;
            }
            auto [where, inserted] = values.emplace(variables_[i], *decoded);
            if (!inserted && *where != *decoded) {
                return std::nullopt;
            }
            uri.remove_prefix(length);
            if (!uri.starts_with(next)) {
                return std::nullopt;
            }
            uri.remove_prefix(next.size());
        }
        return uri.empty() ? std::optional<Json>(std::move(values))
                           : std::nullopt;
    }

  private:
    static constexpr std::string_view reserved = ":/?#[]@!$&'()*+,;=";

    static std::optional<std::string> decode(std::string_view encoded) {
        constexpr std::string_view allowed =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._"
            "~";
        constexpr std::string_view lower = "0123456789abcdef";
        constexpr std::string_view upper = "0123456789ABCDEF";
        const auto digit = [lower, upper](char ch) {
            const auto value = lower.find(ch);
            return value == std::string_view::npos ? upper.find(ch) : value;
        };
        std::string decoded;
        decoded.reserve(encoded.size());
        for (std::size_t i = 0; i < encoded.size(); ++i) {
            const auto ch = encoded[i];
            if (allowed.find(ch) != std::string_view::npos) {
                decoded.push_back(ch);
                continue;
            }
            if (ch != '%' || encoded.size() - i < 3 ||
                digit(encoded[i + 1]) == std::string_view::npos ||
                digit(encoded[i + 2]) == std::string_view::npos) {
                return std::nullopt;
            }
            const auto byte =
                digit(encoded[i + 1]) * 16 + digit(encoded[i + 2]);
            if (byte < 0x20 || byte == 0x7F) {
                return std::nullopt;
            }
            decoded.push_back(static_cast<char>(byte));
            i += 2;
        }
        try {
            for (std::size_t i = 0; i < decoded.size();) {
                i += static_cast<unsigned char>(decoded[i]) < 0x80
                         ? 1
                         : json_utf8_width(decoded, i, "$.uri");
            }
        } catch (const ValidationError &) {
            return std::nullopt;
        }
        return decoded;
    }

    std::vector<std::string> literals_;
    std::vector<std::string> variables_;
};

} // namespace mcp::detail
