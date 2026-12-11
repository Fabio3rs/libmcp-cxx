#include <mcp/http.hpp>
#include <mcp/client.hpp>
#include <mcp/protocol.hpp>
#include <mcp/server.hpp>
#include <mcp/types.hpp>
#include <httplib.h>

#include "http_wire.hpp"
#include "protocol_messages.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace mcp {
namespace {

using detail::http_wire::lower;
using detail::http_wire::trim;
using detail::http_wire::valid_session_id;

void read_event_stream(std::string_view stream, std::size_t max_depth, std::deque<Json>& messages) {
    if (stream.starts_with("\xef\xbb\xbf")) stream.remove_prefix(3);
    std::string data;
    std::string_view event;
    while (!stream.empty()) {
        const auto end = stream.find_first_of("\r\n");
        if (end == std::string_view::npos) break; // An incomplete final event is discarded.
        const auto line = stream.substr(0, end);
        const auto width = stream.substr(end).starts_with("\r\n") ? 2 : 1;
        stream.remove_prefix(end + width);
        if (line.empty()) {
            if (!data.empty() && (event.empty() || event == "message")) {
                data.pop_back(); // SSE joins data lines with LF and removes the final LF.
                if (!data.empty()) messages.push_back(parse_message(data, max_depth));
            }
            data.clear();
            event = {};
            continue;
        }
        const auto colon = line.find(':');
        const auto field = line.substr(0, colon);
        auto value = colon == std::string_view::npos ? std::string_view{} : line.substr(colon + 1);
        if (value.starts_with(' ')) value.remove_prefix(1);
        if (field == "data") {
            data.append(value);
            data += '\n';
        } else if (field == "event") {
            event = value;
        }
    }
}

} // namespace

struct HttpClientTransport::State {
    httplib::Client& client;
    HttpClientOptions options;
    std::optional<ProtocolVersion> version;
    std::string session;
    std::deque<Json> pending;
    bool closed = false;

    State(httplib::Client& connection, HttpClientOptions config)
        : client(connection), options(std::move(config)) {}

    httplib::Response exchange(std::string method, std::string payload) {
        if (payload.size() > options.max_body_bytes)
            throw std::runtime_error("MCP HTTP request exceeds configured byte limit");
        httplib::Request request;
        request.method = std::move(method);
        request.path = options.path;
        request.headers.emplace("Accept", "application/json, text/event-stream");
        if (request.method == "POST") request.headers.emplace("Content-Type", "application/json");
        if (version) request.headers.emplace("MCP-Protocol-Version", protocol_version_name(*version));
        if (!session.empty()) request.headers.emplace("Mcp-Session-Id", session);
        request.body = std::move(payload);

        httplib::Response response;
        std::string body;
        bool oversized = false;
        request.content_receiver = [&](const char* bytes, std::size_t size, std::uint64_t, std::uint64_t) {
            if (size > options.max_body_bytes - body.size()) {
                oversized = true;
                return false;
            }
            body.append(bytes, size);
            return true;
        };
        httplib::Error error;
        if (!client.send(request, response, error)) {
            if (oversized) throw std::runtime_error("MCP HTTP response exceeds configured byte limit");
            throw std::runtime_error("MCP HTTP request failed: " + httplib::to_string(error));
        }
        response.body = std::move(body);
        return response;
    }

    void send(const Json& value, std::optional<ProtocolVersion> negotiated) {
        if (closed) throw std::logic_error("MCP HTTP transport is closed");
        const auto envelope = detail::protocol::read_envelope(value);
        const auto* request = std::get_if<detail::protocol::Request>(&envelope);
        if (request && !pending.empty()) {
            // A completed finite stream can contain notifications after its
            // result. They must not block the next synchronous request.
            const bool only_notifications = std::ranges::all_of(pending, [](const Json& message) {
                return std::holds_alternative<detail::protocol::Notification>(
                    detail::protocol::read_envelope(message));
            });
            if (!only_notifications) throw std::logic_error("Previous MCP HTTP response was not consumed");
            pending.clear();
        }
        version = negotiated;
        const auto response = exchange("POST", value.dump());
        if (response.status == 404 && !session.empty()) {
            closed = true;
            session.clear();
            throw std::runtime_error("MCP HTTP session has ended");
        }
        if (response.status != (request ? 200 : 202))
            throw std::runtime_error("Unexpected MCP HTTP status: " + std::to_string(response.status));
        if (!request) {
            if (!response.body.empty()) throw std::runtime_error("Unexpected MCP HTTP notification reply body");
            return;
        }

        if (response.get_header_value_count("Content-Type") != 1)
            throw std::runtime_error("Missing or duplicated MCP HTTP response content type");
        const auto header = lower(response.get_header_value("Content-Type"));
        const auto media = trim(std::string_view(header).substr(0, header.find(';')));
        std::deque<Json> messages;
        if (media == "application/json") {
            messages.push_back(parse_message(response.body, options.max_json_depth));
        } else if (media == "text/event-stream") {
            read_event_stream(response.body, options.max_json_depth, messages);
        } else {
            throw std::runtime_error("Unsupported MCP HTTP response content type");
        }

        const auto session_headers = response.get_header_value_count("Mcp-Session-Id");
        if (session_headers > 1) throw std::runtime_error("Duplicated MCP HTTP session ID");
        if (session_headers == 1) {
            const auto offered = response.get_header_value("Mcp-Session-Id");
            if (!valid_session_id(offered) ||
                (request->operation.method != detail::protocol::Method::initialize && session != offered))
                throw std::runtime_error("Invalid MCP HTTP session ID");
            session = offered;
        }
        pending.swap(messages);
    }

    std::optional<Json> receive() {
        if (pending.empty()) return std::nullopt;
        auto value = std::move(pending.front());
        pending.pop_front();
        return value;
    }

    void close() {
        if (closed) return;
        if (!session.empty()) {
            const auto response = exchange("DELETE", {});
            if ((response.status < 200 || response.status >= 300) &&
                response.status != 404 && response.status != 405)
                throw std::runtime_error("MCP HTTP session termination failed: " + std::to_string(response.status));
        }
        session.clear();
        pending.clear();
        closed = true;
    }
};

HttpClientTransport::HttpClientTransport(httplib::Client& client, HttpClientOptions options) {
    if (options.path.empty() || options.path.front() != '/' ||
        options.path.find_first_of("#\r\n") != std::string::npos ||
        options.max_body_bytes == 0 || options.max_json_depth == 0)
        throw std::invalid_argument("Invalid MCP HTTP client path or limits");
    state_ = std::make_shared<State>(client, std::move(options));
}

ClientTransport HttpClientTransport::transport() const {
    return {
        [state = state_](const Json& message, std::optional<ProtocolVersion> version) { state->send(message, version); },
        [state = state_] { return state->receive(); },
    };
}

void HttpClientTransport::close() { state_->close(); }

} // namespace mcp
