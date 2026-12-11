#include <mcp/http.hpp>
#include <mcp/protocol.hpp>
#include <mcp/server.hpp>

#include "http_parameters.hpp"
#include "protocol_messages.hpp"
#include "random_id.hpp"

#include <httplib.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>

namespace mcp {
namespace {

using Clock = std::chrono::steady_clock;

using detail::http_wire::lower;
using detail::http_wire::trim;
using detail::http_wire::valid_session_id;

// A media type with q=0 is explicitly unacceptable. This deliberately requires
// both MIME types named by MCP instead of assuming a browser's */* is
// sufficient.
bool accepts(const httplib::Request &request, std::string_view wanted) {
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
                            std::to_address(parameter.begin()),
                            std::to_address(parameter.end()), quality);
                        if (ec != std::errc{} ||
                            ptr != std::to_address(parameter.end()) ||
                            quality <= 0 || quality > 1) {
                            allowed = false;
                        }
                    }
                    if (end == std::string_view::npos) {
                        break;
                    }
                    parameters.remove_prefix(end + 1);
                }
            }
            if (media == wanted && allowed) {
                return true;
            }
            if (comma == std::string_view::npos) {
                break;
            }
            rest.remove_prefix(comma + 1);
        }
    }
    return false;
}

void fail(httplib::Response &response, int status, std::string message) {
    response.status = status;
    // Some failures happen before ContentReader drains the request body. Do not
    // let unread bytes become a second request on a persistent connection.
    response.set_header("Connection", "close");
    response.set_content(Json{{"error", std::move(message)}}.dump(),
                         "application/json");
}

void rpc_reply_body(httplib::Response &response, std::string body) {
    response.status = httplib::StatusCode::OK_200;
    response.set_content(std::move(body), "application/json");
}

void rpc_reply(httplib::Response &response, const std::optional<Json> &reply) {
    if (reply) {
        rpc_reply_body(response,
                       detail::protocol::serialize_response(*reply).text);
    } else {
        response.status = httplib::StatusCode::Accepted_202;
    }
}

std::string route_pattern(std::string_view path) {
    if (path.empty() || path.front() != '/' ||
        path.find_first_of("?#\r\n") != std::string_view::npos) {
        throw std::invalid_argument(
            "MCP HTTP path must be an absolute URL path");
    }
    std::string result;
    for (const char c : path) {
        if (std::string_view(R"(\.^$|()[]{}*+?)").contains(c)) {
            result += '\\';
        }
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

    bool common_headers(const httplib::Request &request,
                        httplib::Response &response) const {
        // Reject ambiguous security-sensitive headers, not merely the first
        // value.
        for (const auto *name : {"Origin", "Mcp-Session-Id"}) {
            if (request.get_header_value_count(name) > 1) {
                fail(response, httplib::StatusCode::BadRequest_400,
                     "duplicate security-sensitive header");
                return false;
            }
        }
        if (request.has_header("Origin")) {
            const auto origin = request.get_header_value("Origin");
            if (std::ranges::find(options.allowed_origins, origin) ==
                options.allowed_origins.end()) {
                fail(response, httplib::StatusCode::Forbidden_403,
                     "Origin is not allowed");
                return false;
            }
        }
        if (request.method != "POST" &&
            request.has_header("MCP-Protocol-Version") &&
            (request.get_header_value_count("MCP-Protocol-Version") != 1 ||
             request.get_header_value("MCP-Protocol-Version") !=
                 protocol_version)) {
            fail(response, httplib::StatusCode::BadRequest_400,
                 "unsupported MCP-Protocol-Version");
            return false;
        }
        return true;
    }

    void collect_expired_locked() {
        const auto now = Clock::now();
        std::erase_if(sessions, [&](auto &pair) {
            std::unique_lock lock(pair.second->mutex, std::try_to_lock);
            if (!lock.owns_lock()) {
                return false;
            }
            if (pair.second->closed ||
                now - pair.second->last_used > options.session_ttl) {
                pair.second->closed = true;
                return true;
            }
            return false;
        });
    }

    std::shared_ptr<Connection> lookup(const httplib::Request &request,
                                       httplib::Response &response) {
        const auto id = request.get_header_value("Mcp-Session-Id");
        if (id.empty()) {
            fail(response, httplib::StatusCode::BadRequest_400,
                 "Mcp-Session-Id is required after initialize");
            return {};
        }
        std::scoped_lock lock(sessions_mutex);
        collect_expired_locked();
        const auto found = sessions.find(id);
        if (found == sessions.end()) {
            fail(response, httplib::StatusCode::NotFound_404,
                 "MCP session does not exist or has expired");
            return {};
        }
        // The negotiated version is fixed before the connection enters the map.
        if (request.has_header("MCP-Protocol-Version") &&
            request.get_header_value("MCP-Protocol-Version") !=
                protocol_version_name(found->second->rpc.version)) {
            fail(response, httplib::StatusCode::BadRequest_400,
                 "MCP-Protocol-Version does not match the session");
            return {};
        }
        return found->second;
    }

    void initialize(const Json &input, httplib::Response &response) {
        auto connection = std::make_shared<Connection>();
        const auto reply = server->dispatch(connection->rpc, input);
        if (!reply || !reply->contains("result") ||
            connection->rpc.phase != Session::Phase::initialized) {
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
            std::scoped_lock lock(sessions_mutex);
            collect_expired_locked();
            if (sessions.size() >= options.max_sessions) {
                fail(response, httplib::StatusCode::ServiceUnavailable_503,
                     "MCP session limit reached");
                return;
            }
            // A broken injected generator cannot spin forever or overwrite a
            // session.
            constexpr int max_id_attempts = 8;
            for (int attempt = 0; attempt < max_id_attempts; ++attempt) {
                id = options.session_id_generator();
                if (!valid_session_id(id)) {
                    throw std::runtime_error(
                        "session generator returned an invalid ID");
                }
                if (sessions.emplace(id, connection).second) {
                    break;
                }
                id.clear();
            }
            if (id.empty()) {
                throw std::runtime_error("session ID collision limit reached");
            }
        } catch (const std::exception &) {
            fail(response, httplib::StatusCode::InternalServerError_500,
                 "could not allocate MCP session");
            return;
        }
        rpc_reply_body(response, std::move(encoded.text));
        response.set_header("Mcp-Session-Id", id);
    }

    bool matches_parameters(const httplib::Request &request, const Json &schema,
                            const Json &fields) const {
        const auto headers = detail::http_wire::parameter_headers(schema);
        if (!headers) {
            return false;
        }
        const auto arguments = fields.find("arguments");
        const auto &args = arguments == fields.end()
                               ? detail::protocol::empty_object()
                               : *arguments;
        try {
            for (const auto &header : *headers) {
                const auto value =
                    detail::http_wire::parameter_value(header, args);
                if (request.get_header_value_count(header.name) !=
                    (value ? 1U : 0U)) {
                    return false;
                }
                if (value &&
                    !detail::http_wire::matches_value(
                        request.get_header_value(header.name), *value)) {
                    return false;
                }
            }
        } catch (const std::invalid_argument &) {
            return false;
        }
        return true;
    }

    bool serve_modern(const httplib::Request &request,
                      httplib::Response &response, const Json &input) {
        namespace protocol = detail::protocol;
        const auto version = request.get_header_value("MCP-Protocol-Version");
        const auto params = input.find("params");
        const auto &fields =
            params != input.end() ? *params : protocol::empty_object();
        const auto meta = fields.find("_meta");
        const auto *body_version =
            meta == fields.end()
                ? nullptr
                : protocol::read_string(*meta, protocol::version_key);
        const auto *method = protocol::read_string(input, "method");
        if ((body_version == nullptr) && !request.has_header("Mcp-Method") &&
            ((method == nullptr) || *method != "server/discover") &&
            (version.empty() || version == protocol_version)) {
            if (request.get_header_value_count("MCP-Protocol-Version") > 1) {
                fail(response, httplib::StatusCode::BadRequest_400,
                     "Duplicate MCP protocol version");
                return true;
            }
            return false;
        }

        const auto field = (method != nullptr)
                               ? detail::http_wire::name_field(*method)
                               : std::string_view{};
        const auto *name = protocol::read_string(fields, field);
        const auto header_name = request.get_header_value("Mcp-Name");
        const bool call =
            (method != nullptr) && *method == "tools/call" && (name != nullptr);
        const auto *schema = call ? server->tool_input_schema(*name) : nullptr;
        if ((body_version == nullptr) ||
            request.get_header_value_count("MCP-Protocol-Version") != 1 ||
            version != *body_version || (method == nullptr) ||
            request.get_header_value_count("Mcp-Method") != 1 ||
            request.get_header_value("Mcp-Method") != *method ||
            request.has_header("Mcp-Session-Id") ||
            (!field.empty() &&
             ((name == nullptr) ||
              request.get_header_value_count("Mcp-Name") != 1 ||
              !detail::http_wire::matches_value(header_name, *name))) ||
            ((schema != nullptr) &&
             !matches_parameters(request, *schema, fields))) {
            const auto id = input.find("id");
            rpc_reply(response,
                      rpc_error(id != input.end() && protocol::read_id(*id)
                                    ? *id
                                    : Json(nullptr),
                                detail::protocol::error_code::header_mismatch,
                                "Missing or inconsistent MCP request headers"));
            response.status = httplib::StatusCode::BadRequest_400;
            return true;
        }
        // A dynamically registered tool could appear between lookup and
        // dispatch. Only invoke handlers whose immutable descriptor was checked
        // above.
        if (call && (schema == nullptr) &&
            version == protocol_version_name(ProtocolVersion::v2026_07_28)) {
            const auto id = input.find("id");
            rpc_reply(response,
                      rpc_error(id != input.end() && protocol::read_id(*id)
                                    ? *id
                                    : Json(nullptr),
                                detail::protocol::error_code::invalid_params,
                                "Unknown tool"));
            response.status = httplib::StatusCode::BadRequest_400;
            return true;
        }
        Session stateless;
        std::optional<Json> reply;
        if (*method == "tools/call" || *method == "resources/read" ||
            *method == "prompts/get") {
            std::stop_source cancelled;
            std::jthread monitor([&](const std::stop_token &done) {
                std::mutex mutex;
                std::unique_lock lock(mutex);
                std::condition_variable_any changed;
                while (!done.stop_requested()) {
                    if (request.is_connection_closed()) {
                        cancelled.request_stop();
                        return;
                    }
                    constexpr auto disconnect_poll_interval =
                        std::chrono::milliseconds(25);
                    changed.wait_for(lock, done, disconnect_poll_interval,
                                     [] { return false; });
                }
            });
            reply = server->dispatch(stateless, input, cancelled.get_token());
            if (cancelled.stop_requested()) {
                return true;
            }
        } else {
            reply = server->dispatch(stateless, input);
        }
        rpc_reply(response, reply);
        if (reply && reply->contains("error")) {
            const auto code = reply->at("error").at("code");
            if (code == detail::protocol::error_code::method_not_found) {
                response.status = httplib::StatusCode::NotFound_404;
            } else if (code ==
                           detail::protocol::error_code::unsupported_version ||
                       code ==
                           detail::protocol::error_code::missing_capability ||
                       code == detail::protocol::error_code::invalid_request ||
                       code == detail::protocol::error_code::invalid_params) {
                response.status = httplib::StatusCode::BadRequest_400;
            }
        }
        return true;
    }

    void post(const httplib::Request &request, httplib::Response &response,
              const httplib::ContentReader &reader) {
        if (!common_headers(request, response)) {
            return;
        }
        if (!accepts(request, "application/json") ||
            !accepts(request, "text/event-stream")) {
            fail(response, httplib::StatusCode::NotAcceptable_406,
                 "Accept must include application/json and text/event-stream");
            return;
        }
        const auto content_type =
            lower(request.get_header_value("Content-Type"));
        if (request.get_header_value_count("Content-Type") != 1 ||
            trim(std::string_view(content_type)
                     .substr(0, content_type.find(';'))) !=
                "application/json") {
            fail(response, httplib::StatusCode::UnsupportedMediaType_415,
                 "Content-Type must be application/json");
            return;
        }
        std::string body;
        bool oversized = false;
        const bool received = reader([&](const char *data, std::size_t size) {
            if (size > options.max_body_bytes - body.size()) {
                oversized = true;
                return false;
            }
            body.append(data, size);
            return true;
        });
        if (!received) {
            fail(response,
                 oversized ? httplib::StatusCode::PayloadTooLarge_413
                           : httplib::StatusCode::BadRequest_400,
                 oversized ? "MCP body too large" : "incomplete HTTP body");
            return;
        }
        Json input;
        try {
            input = parse_message(body);
        } catch (const std::exception &) {
            response.status = httplib::StatusCode::BadRequest_400;
            response.set_content(
                rpc_error(nullptr, detail::protocol::error_code::parse_error,
                          "Parse error")
                    .dump(),
                "application/json");
            return;
        }
        if (serve_modern(request, response, input)) {
            return;
        }
        const bool init = input.is_object() && input.contains("method") &&
                          input.at("method").is_string() &&
                          input.at("method") == "initialize";
        if (init && !request.has_header("Mcp-Session-Id")) {
            initialize(input, response);
            return;
        }
        auto connection = lookup(request, response);
        if (!connection) {
            return;
        }
        std::scoped_lock lock(connection->mutex);
        if (connection->closed) {
            fail(response, httplib::StatusCode::NotFound_404,
                 "MCP session has ended");
            return;
        }
        // Missing version header can be inferred from this negotiated session.
        rpc_reply(response, server->dispatch(connection->rpc, input));
        connection->last_used = Clock::now();
    }

    void remove(const httplib::Request &request, httplib::Response &response) {
        if (!common_headers(request, response)) {
            return;
        }
        auto connection = lookup(request, response);
        if (!connection) {
            return;
        }
        {
            std::scoped_lock lock(connection->mutex);
            connection->closed = true;
        }
        {
            std::scoped_lock lock(sessions_mutex);
            sessions.erase(request.get_header_value("Mcp-Session-Id"));
        }
        response.status = httplib::StatusCode::NoContent_204;
    }
};

HttpTransport::HttpTransport(std::shared_ptr<const Server> server,
                             HttpOptions options)
    : state_(std::make_shared<State>()) {
    if (!server) {
        throw std::invalid_argument("HTTP transport requires a server");
    }
    if (options.max_sessions == 0 || options.max_body_bytes == 0 ||
        options.session_ttl.count() <= 0) {
        throw std::invalid_argument("HTTP limits must be positive");
    }
    if (!options.session_id_generator) {
        options.session_id_generator = detail::random_id;
    }
    state_->server = std::move(server);
    state_->options = std::move(options);
}

void HttpTransport::mount(httplib::Server &http,
                          const std::string &path) const {
    const auto route = route_pattern(path);
    http.Post(route, [state = state_](const httplib::Request &request,
                                      httplib::Response &response,
                                      const httplib::ContentReader &reader) {
        state->post(request, response, reader);
    });
    http.Get(route, [state = state_](const httplib::Request &request,
                                     httplib::Response &response) {
        if (!state->common_headers(request, response)) {
            return;
        }
        auto connection = state->lookup(request, response);
        if (!connection) {
            return;
        }
        response.status =
            httplib::StatusCode::MethodNotAllowed_405; // An independent
                                                       // server-to-client SSE
                                                       // stream is optional.
        response.set_header("Allow", "POST, DELETE");
    });
    http.Delete(route, [state = state_](const httplib::Request &request,
                                        httplib::Response &response) {
        state->remove(request, response);
    });
    const auto unsupported = [state = state_](const httplib::Request &request,
                                              httplib::Response &response) {
        if (!state->common_headers(request, response)) {
            return;
        }
        response.status = httplib::StatusCode::MethodNotAllowed_405;
        response.set_header("Allow", "POST, DELETE");
    };
    http.Options(route, unsupported);
    http.Put(route, unsupported);
    http.Patch(route, unsupported);
}

} // namespace mcp
