#pragma once

#include <mcp/http.hpp>

#include <openssl/crypto.h>

#include <algorithm>
#include <mutex>
#include <stdexcept>

namespace mcp::auth {

class BearerToken {
  public:
    BearerToken(std::string token, AuthContext identity)
        : state_(std::make_shared<State>()) {
        if (identity.subject.empty() || identity.issuer.empty()) {
            throw std::invalid_argument(
                "Bearer identity requires issuer and subject");
        }
        state_->identity = std::move(identity);
        rotate(std::move(token));
    }

    void rotate(std::string token) const {
        if (token.empty() ||
            token.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOP"
                                    "QRSTUVWXYZ0123456789-._~+/=") !=
                std::string::npos) {
            throw std::invalid_argument("Invalid bearer credential");
        }
        std::scoped_lock lock(state_->mutex);
        state_->token = std::move(token);
    }

    [[nodiscard]] std::optional<AuthContext>
    operator()(const httplib::Request &request) const {
        if (request.get_header_value_count("Authorization") != 1) {
            return std::nullopt;
        }
        const std::string header = request.get_header_value("Authorization");
        std::string_view value(header);
        if (value.size() < 8 || value[6] != ' ' ||
            !std::ranges::equal(value.substr(0, 6), std::string_view("bearer"),
                                [](char left, char right) {
                                    return (left == right ||
                                            left == right - ('a' - 'A'));
                                })) {
            return std::nullopt;
        }
        value.remove_prefix(7);
        std::scoped_lock lock(state_->mutex);
        if (value.size() != state_->token.size() ||
            CRYPTO_memcmp(value.data(), state_->token.data(), value.size()) !=
                0) {
            return std::nullopt;
        }
        return state_->identity;
    }

  private:
    struct State {
        std::mutex mutex;
        std::string token;
        AuthContext identity;
    };
    std::shared_ptr<State> state_;
};

[[nodiscard]] inline BearerToken bearer_token(std::string token,
                                              AuthContext identity) {
    return BearerToken(std::move(token), std::move(identity));
}

} // namespace mcp::auth
