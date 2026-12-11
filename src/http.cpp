#include <mcp/http.hpp>
#include <mcp/protocol.hpp>
#include <mcp/server.hpp>

#include "http_wire.hpp"
#include "protocol_messages.hpp"

#include <httplib.h>

#if defined(_WIN32)
#include <bcrypt.h>
#elif defined(__APPLE__)
#include <cstdlib>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>

namespace mcp {
namespace {

using Clock = std::chrono::steady_clock;

using detail::http_wire::lower;
using detail::http_wire::trim;
using detail::http_wire::valid_session_id;

// A media type with q=0 is explicitly unacceptable. This deliberately requires
// both MIME types named by MCP instead of assuming a browser's */* is sufficient.
bool accepts(const httplib::Request& request, std::string_view wanted) {
    for (std::size_t i = 0; i < request.get_header_value_count("Accept"); ++i) {
        const auto header = lower(request.get_header_value("Accept", "", i));
        std::string_view rest(header);
        while (!rest.empty()) {
            const auto comma = rest.find(',');
            auto item = trim(rest.substr(0, comma));
            const auto semi = item.find(';');
            const auto media = trim(item.substr(0, semi));
            bool allowed = true;
            if (semi != std::string_view::npos) {
                auto parameters = item.substr(semi + 1);
                while (!parameters.empty()) {
                    const auto end = parameters.find(';');
                    auto parameter = trim(parameters.substr(0, end));
                    if (parameter.starts_with("q=")) {
                        parameter.remove_prefix(2);
                        double quality = -1;
                        const auto [ptr, ec] = std::from_chars(
                            parameter.data(), parameter.data() + parameter.size(), quality);
                        if (ec != std::errc{} || ptr != parameter.data() + parameter.size()
                            || !(quality > 0 && quality <= 1))
                            allowed = false;
                    }
                    if (end == std::string_view::npos) break;
                    parameters.remove_prefix(end + 1);
                }
            }
            if (media == wanted && allowed) return true;
            if (comma == std::string_view::npos) break;
            rest.remove_prefix(comma + 1);
        }
    }
    return false;
}

void fail(httplib::Response& response, int status, std::string message) {
    response.status = status;
    // Some failures happen before ContentReader drains the request body. Do not
    // let unread bytes become a second request on a persistent connection.
    response.set_header("Connection", "close");
    response.set_content(Json{{"error", std::move(message)}}.dump(), "application/json");
}

void rpc_reply_body(httplib::Response& response, std::string body) {
    response.status = 200;
    response.set_content(std::move(body), "application/json");
}

void rpc_reply(httplib::Response& response, const std::optional<Json>& reply) {
    if (reply) rpc_reply_body(response, detail::protocol::serialize_response(*reply).text);
    else response.status = 202;
}

std::string default_session_id() {
    std::array<std::uint32_t, 8> words{};
#if defined(_WIN32)
    if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(words.data()), static_cast<ULONG>(sizeof(words)),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        throw std::runtime_error("BCryptGenRandom failed");
    }
#elif defined(__APPLE__)
    arc4random_buf(words.data(), sizeof(words));
#else
    std::random_device source;
    // Fail closed on deterministic standard-library implementations.
    if (source.entropy() == 0)
        throw std::runtime_error("no nondeterministic session ID source; provide session_id_generator");
    std::uniform_int_distribution<std::uint32_t> distribution;
    for (auto& word : words) word = distribution(source);
#endif
    constexpr char hex[] = "0123456789abcdef";
    std::string id;
    id.reserve(64);
    for (auto word : words) {
        for (int shift = 28; shift >= 0; shift -= 4)
            id.push_back(hex[(word >> shift) & 0xf]);
    }
    return id;
}

std::string route_pattern(std::string_view path) {
    if (path.empty() || path.front() != '/' || path.find_first_of("?#\r\n") != std::string_view::npos)
        throw std::invalid_argument("MCP HTTP path must be an absolute URL path");
    std::string result;
    for (const char c : path) {
        if (std::string_view(R"(\.^$|()[]{}*+?)").find(c) != std::string_view::npos)
            result += '\\';
        result += c;
    }
    return result;
}

} // namespace

struct HttpTransport::State {
    struct Connection {
        std::mutex mutex;
        Session rpc;
        Clock::time_point last_used = Clock::now();
        bool closed = false;
    };

    std::shared_ptr<const Server> server;
    HttpOptions options;
    std::mutex sessions_mutex;
    std::unordered_map<std::string, std::shared_ptr<Connection>> sessions;

    bool common_headers(const httplib::Request& request, httplib::Response& response) const {
        // Reject ambiguous security-sensitive headers, not merely the first value.
        for (const auto* name : {"Origin", "Mcp-Session-Id", "MCP-Protocol-Version"}) {
            if (request.get_header_value_count(name) > 1) {
                fail(response, 400, "duplicate security-sensitive header");
                return false;
            }
        }
        if (request.has_header("Origin")) {
            const auto origin = request.get_header_value("Origin");
            if (std::ranges::find(options.allowed_origins, origin) == options.allowed_origins.end()) {
                fail(response, 403, "Origin is not allowed");
                return false;
            }
        }
        if (request.has_header("MCP-Protocol-Version")
            && !parse_protocol_version(request.get_header_value("MCP-Protocol-Version"))) {
            fail(response, 400, "unsupported MCP-Protocol-Version");
            return false;
        }
        return true;
    }

    void collect_expired_locked() {
        const auto now = Clock::now();
        std::erase_if(sessions, [&](auto& pair) {
            std::unique_lock lock(pair.second->mutex, std::try_to_lock);
            if (!lock.owns_lock()) return false;
            if (pair.second->closed || now - pair.second->last_used > options.session_ttl) {
                pair.second->closed = true;
                return true;
            }
            return false;
        });
    }

    std::shared_ptr<Connection> lookup(const httplib::Request& request, httplib::Response& response) {
        const auto id = request.get_header_value("Mcp-Session-Id");
        if (id.empty()) {
            fail(response, 400, "Mcp-Session-Id is required after initialize");
            return {};
        }
        std::lock_guard lock(sessions_mutex);
        collect_expired_locked();
        const auto found = sessions.find(id);
        if (found == sessions.end()) {
            fail(response, 404, "MCP session does not exist or has expired");
            return {};
        }
        // The negotiated version is fixed before the connection enters the map.
        if (request.has_header("MCP-Protocol-Version") &&
            request.get_header_value("MCP-Protocol-Version") != protocol_version_name(found->second->rpc.version)) {
            fail(response, 400, "MCP-Protocol-Version does not match the session");
            return {};
        }
        return found->second;
    }

    void initialize(const Json& input, httplib::Response& response) {
        auto connection = std::make_shared<Connection>();
        const auto reply = server->dispatch(connection->rpc, input);
        if (!reply || !reply->contains("result") || connection->rpc.phase != Session::Phase::initialized) {
            rpc_reply(response, reply);
            return;
        }
        auto encoded = detail::protocol::serialize_response(*reply);
        if (encoded.fallback) {
            rpc_reply_body(response, std::move(encoded.text));
            return;
        }
        std::string id;
        try {
            std::lock_guard lock(sessions_mutex);
            collect_expired_locked();
            if (sessions.size() >= options.max_sessions) {
                fail(response, 503, "MCP session limit reached");
                return;
            }
            // A broken injected generator cannot spin forever or overwrite a session.
            for (int attempt = 0; attempt < 8; ++attempt) {
                id = options.session_id_generator();
                if (!valid_session_id(id))
                    throw std::runtime_error("session generator returned an invalid ID");
                if (sessions.emplace(id, connection).second) break;
                id.clear();
            }
            if (id.empty()) throw std::runtime_error("session ID collision limit reached");
        } catch (const std::exception&) {
            fail(response, 500, "could not allocate MCP session");
            return;
        }
        rpc_reply_body(response, std::move(encoded.text));
        response.set_header("Mcp-Session-Id", id);
    }

    void post(const httplib::Request& request, httplib::Response& response,
              const httplib::ContentReader& reader) {
        if (!common_headers(request, response)) return;
        if (!accepts(request, "application/json") || !accepts(request, "text/event-stream")) {
            fail(response, 406, "Accept must include application/json and text/event-stream");
            return;
        }
        const auto content_type = lower(request.get_header_value("Content-Type"));
        if (request.get_header_value_count("Content-Type") != 1
            || trim(std::string_view(content_type).substr(0, content_type.find(';'))) != "application/json") {
            fail(response, 415, "Content-Type must be application/json");
            return;
        }
        std::string body;
        bool oversized = false;
        const bool received = reader([&](const char* data, std::size_t size) {
            if (size > options.max_body_bytes - body.size()) {
                oversized = true;
                return false;
            }
            body.append(data, size);
            return true;
        });
        if (!received) {
            fail(response, oversized ? 413 : 400, oversized ? "MCP body too large" : "incomplete HTTP body");
            return;
        }
        Json input;
        try {
            input = parse_message(body, 64);
        } catch (const std::exception&) {
            response.status = 400;
            response.set_content(rpc_error(nullptr, -32700, "Parse error").dump(), "application/json");
            return;
        }
        const bool init = input.is_object() && input.contains("method")
            && input["method"].is_string() && input["method"] == "initialize";
        if (init && !request.has_header("Mcp-Session-Id")) {
            initialize(input, response);
            return;
        }
        auto connection = lookup(request, response);
        if (!connection) return;
        std::lock_guard lock(connection->mutex);
        if (connection->closed) {
            fail(response, 404, "MCP session has ended");
            return;
        }
        // Missing version header can be inferred from this negotiated session.
        rpc_reply(response, server->dispatch(connection->rpc, input));
        connection->last_used = Clock::now();
    }

    void remove(const httplib::Request& request, httplib::Response& response) {
        if (!common_headers(request, response)) return;
        auto connection = lookup(request, response);
        if (!connection) return;
        {
            std::lock_guard lock(connection->mutex);
            connection->closed = true;
        }
        {
            std::lock_guard lock(sessions_mutex);
            sessions.erase(request.get_header_value("Mcp-Session-Id"));
        }
        response.status = 204;
    }
};

HttpTransport::HttpTransport(std::shared_ptr<const Server> server, HttpOptions options)
    : state_(std::make_shared<State>()) {
    if (!server) throw std::invalid_argument("HTTP transport requires a server");
    if (options.max_sessions == 0 || options.max_body_bytes == 0 || options.session_ttl.count() <= 0)
        throw std::invalid_argument("HTTP limits must be positive");
    if (!options.session_id_generator) options.session_id_generator = default_session_id;
    state_->server = std::move(server);
    state_->options = std::move(options);
}

void HttpTransport::mount(httplib::Server& http, const std::string& path) const {
    const auto route = route_pattern(path);
    http.Post(route, [state = state_](const httplib::Request& request,
                                     httplib::Response& response,
                                     const httplib::ContentReader& reader) {
        state->post(request, response, reader);
    });
    http.Get(route, [state = state_](const httplib::Request& request, httplib::Response& response) {
        if (!state->common_headers(request, response)) return;
        auto connection = state->lookup(request, response);
        if (!connection) return;
        response.status = 405; // An independent server-to-client SSE stream is optional.
        response.set_header("Allow", "POST, DELETE");
    });
    http.Delete(route, [state = state_](const httplib::Request& request, httplib::Response& response) {
        state->remove(request, response);
    });
    const auto unsupported = [state = state_](const httplib::Request& request, httplib::Response& response) {
        if (!state->common_headers(request, response)) return;
        response.status = 405;
        response.set_header("Allow", "POST, DELETE");
    };
    http.Options(route, unsupported);
    http.Put(route, unsupported);
    http.Patch(route, unsupported);
}

} // namespace mcp
