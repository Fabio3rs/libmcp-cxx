#include <httplib.h>
#include <mcp/client.hpp>
#include <mcp/http.hpp>
#include <mcp/protocol.hpp>
#include <mcp/server.hpp>
#include <mcp/types.hpp>

#include "http_parameters.hpp"
#include "protocol_messages.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>

namespace mcp {
namespace {

using detail::http_wire::lower;
using detail::http_wire::trim;
using detail::http_wire::valid_session_id;

std::optional<Json> rpc_error_body(const httplib::Response &response,
                                   std::size_t max_depth, bool probe) {
    Json body;
    try {
        body = parse_message(response.body, max_depth);
    } catch (const ParseError &) {
        return std::nullopt;
    }
    const auto envelope = detail::protocol::read_envelope(body);
    const auto *reply = std::get_if<detail::protocol::Response>(&envelope);
    if (reply == nullptr) {
        return std::nullopt;
    }
    const auto *error =
        std::get_if<detail::protocol::RemoteRpcError>(&reply->payload);
    if (error == nullptr ||
        (probe && !detail::protocol::modern_error_code(error->code))) {
        return std::nullopt;
    }
    return body;
}

void read_event_stream(std::string_view stream, std::size_t max_depth,
                       std::deque<Json> &messages) {
    if (stream.starts_with("\xef\xbb\xbf")) {
        stream.remove_prefix(3);
    }
    std::string data;
    std::string_view event;
    while (!stream.empty()) {
        const auto end = stream.find_first_of("\r\n");
        if (end == std::string_view::npos) {
            break; // An incomplete final event is discarded.
        }
        const auto line = stream.substr(0, end);
        const auto width = stream.substr(end).starts_with("\r\n") ? 2 : 1;
        stream.remove_prefix(end + width);
        if (line.empty()) {
            if (!data.empty() && (event.empty() || event == "message")) {
                data.pop_back(); // SSE joins data lines with LF and removes the
                                 // final LF.
                if (!data.empty()) {
                    messages.push_back(parse_message(data, max_depth));
                }
            }
            data.clear();
            event = {};
            continue;
        }
        const auto colon = line.find(':');
        const auto field = line.substr(0, colon);
        auto value = colon == std::string_view::npos ? std::string_view{}
                                                     : line.substr(colon + 1);
        if (value.starts_with(' ')) {
            value.remove_prefix(1);
        }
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
    // The host owns the HTTP connection and its configuration.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members)
    httplib::Client &client;
    std::unique_ptr<httplib::Client> owned_client;
    ClientFactory factory;
    HttpClientOptions options;
    std::optional<ProtocolVersion> version;
    std::string session;
    std::deque<Json> pending;
    std::map<std::string, detail::http_wire::ParameterHeaders, std::less<>>
        tool_headers;
    bool closed = false;

    State(httplib::Client &connection, HttpClientOptions config)
        : client(connection), options(std::move(config)) {}

    void read_header_annotations(Json &message,
                                 const detail::protocol::Request &request) {
        auto result = message.find("result");
        if (!message.contains("id") ||
            message.at("id") != detail::protocol::write_id(request.id) ||
            result == message.end() || !result->is_object() ||
            result->value("resultType", Json(nullptr)) != "complete") {
            return;
        }
        auto tools = result->find("tools");
        if (tools == result->end() || !tools->is_array()) {
            return;
        }
        auto &descriptors = tools->get_ref<Json::array_t &>();
        std::erase_if(descriptors, [&](const Json &descriptor) {
            const auto *name =
                detail::protocol::read_string(descriptor, "name");
            const auto schema = descriptor.find("inputSchema");
            if (!name || schema == descriptor.end()) {
                return false;
            }
            auto headers = detail::http_wire::parameter_headers(*schema);
            if (!headers) {
                tool_headers.erase(*name);
                return true;
            }
            tool_headers.insert_or_assign(*name, std::move(*headers));
            return false;
        });
    }

    httplib::Response
    exchange(std::string method, std::string payload,
             const detail::protocol::Request *rpc = nullptr,
             const ClientTransport::CallControl *control = nullptr) {
        if (payload.size() > options.max_body_bytes) {
            throw std::runtime_error(
                "MCP HTTP request exceeds configured byte limit");
        }
        httplib::Request request;
        request.method = std::move(method);
        request.path = options.path;
        request.headers.emplace("Accept",
                                "application/json, text/event-stream");
        if (request.method == "POST") {
            request.headers.emplace("Content-Type", "application/json");
        }
        if (version) {
            request.headers.emplace("MCP-Protocol-Version",
                                    protocol_version_name(*version));
        }
        if ((rpc != nullptr) && version == ProtocolVersion::v2026_07_28) {
            request.headers.emplace("Mcp-Method", rpc->operation.name);
            const auto &op = rpc->operation;
            if (const auto field = detail::http_wire::name_field(op.name);
                !field.empty()) {
                const auto *name =
                    detail::protocol::read_string(op.params, field);
                if (name == nullptr) {
                    throw std::invalid_argument(
                        "Named MCP request requires a string identifier");
                }
                if (op.method == detail::protocol::Method::call_tool) {
                    const auto known = tool_headers.find(*name);
                    if (known == tool_headers.end()) {
                        throw CallError(CallError::Kind::binding,
                                        "Missing HTTP tool descriptor");
                    }
                    const auto args = op.params.find("arguments");
                    const auto &arguments =
                        args == op.params.end()
                            ? detail::protocol::empty_object()
                            : *args;
                    try {
                        for (const auto &header : known->second) {
                            auto value = detail::http_wire::parameter_value(
                                header, arguments);
                            if (value) {
                                request.headers.emplace(
                                    header.name,
                                    detail::http_wire::plain_name(*value)
                                        ? *value
                                        : detail::http_wire::encoded_name(
                                              *value));
                            }
                        }
                    } catch (const std::invalid_argument &error) {
                        throw CallError(CallError::Kind::binding, error.what());
                    }
                }
                request.headers.emplace(
                    "Mcp-Name", detail::http_wire::plain_name(*name)
                                    ? *name
                                    : detail::http_wire::encoded_name(*name));
            }
        }
        if (!session.empty()) {
            request.headers.emplace("Mcp-Session-Id", session);
        }
        request.body = std::move(payload);

        httplib::Response response;
        std::string body;
        bool oversized = false;
        request.content_receiver = [&](const char *bytes, std::size_t size,
                                       std::uint64_t, std::uint64_t) {
            if (size > options.max_body_bytes - body.size()) {
                oversized = true;
                return false;
            }
            body.append(bytes, size);
            return true;
        };
        httplib::Error error{};
        const bool sent = send_http(request, response, error, control);
        if (!sent) {
            if (oversized) {
                throw std::runtime_error(
                    "MCP HTTP response exceeds configured byte limit");
            }
            throw std::runtime_error("MCP HTTP request failed: " +
                                     httplib::to_string(error));
        }
        response.body = std::move(body);
        return response;
    }

    bool send_http(httplib::Request &request, httplib::Response &response,
                   httplib::Error &error,
                   const ClientTransport::CallControl *control) {
        if (!control) {
            return client.send(request, response, error);
        }
        const auto check = [&] {
            if (control->stop_token.stop_requested()) {
                throw CallError(CallError::Kind::cancelled,
                                "MCP call cancelled");
            }
            if (control->deadline &&
                std::chrono::steady_clock::now() >= *control->deadline) {
                throw CallError(CallError::Kind::timeout,
                                "MCP call deadline exceeded");
            }
        };
        check();
        std::mutex mutex;
        std::condition_variable_any changed;
        bool cancellation_requested = false;
        const std::stop_callback notify(control->stop_token, [&] {
            {
                std::scoped_lock lock(mutex);
                cancellation_requested = true;
            }
            changed.notify_all();
        });
        std::jthread interrupt([&](std::stop_token done) {
            std::unique_lock lock(mutex);
            const auto cancelled = [&] { return cancellation_requested; };
            if (control->deadline) {
                changed.wait_until(lock, done, *control->deadline, cancelled);
            } else {
                changed.wait(lock, done, cancelled);
            }
            while (!done.stop_requested()) {
                lock.unlock();
                client.stop();
                lock.lock();
                // stop() may run just before cpp-httplib opens its socket.
                changed.wait_for(lock, done, std::chrono::milliseconds(2),
                                 [] { return false; });
            }
        });
        const auto sent = client.send(request, response, error);
        interrupt.request_stop();
        interrupt.join();
        check();
        return sent;
    }

    void send(const Json &value, std::optional<ProtocolVersion> negotiated,
              const ClientTransport::CallControl *control = nullptr) {
        if (closed) {
            throw std::logic_error("MCP HTTP transport is closed");
        }
        const auto envelope = detail::protocol::read_envelope(value);
        const auto *request = std::get_if<detail::protocol::Request>(&envelope);
        if ((request != nullptr) && !pending.empty()) {
            // A completed finite stream can contain notifications after its
            // result. They must not block the next synchronous request.
            const bool only_notifications =
                std::ranges::all_of(pending, [](const Json &message) {
                    return std::holds_alternative<
                        detail::protocol::Notification>(
                        detail::protocol::read_envelope(message));
                });
            if (!only_notifications) {
                throw std::logic_error(
                    "Previous MCP HTTP response was not consumed");
            }
            pending.clear();
        }
        version = negotiated;
        const auto response = exchange("POST", value.dump(), request, control);
        if ((request != nullptr) && version == ProtocolVersion::v2026_07_28 &&
            response.status >= httplib::StatusCode::BadRequest_400 &&
            response.status < httplib::StatusCode::InternalServerError_500) {
            const bool probe =
                request->operation.method == detail::protocol::Method::discover;
            if (auto body =
                    rpc_error_body(response, options.max_json_depth, probe)) {
                pending.push_back(std::move(*body));
                return;
            }
            if (probe &&
                (response.status == httplib::StatusCode::BadRequest_400 ||
                 response.status == httplib::StatusCode::NotFound_404 ||
                 response.status ==
                     httplib::StatusCode::MethodNotAllowed_405)) {
                throw CallError(CallError::Kind::legacy_endpoint,
                                "HTTP endpoint rejected discovery");
            }
        }
        if (response.status == httplib::StatusCode::NotFound_404 &&
            !session.empty()) {
            closed = true;
            session.clear();
            throw std::runtime_error("MCP HTTP session has ended");
        }
        if (response.status != ((request != nullptr)
                                    ? httplib::StatusCode::OK_200
                                    : httplib::StatusCode::Accepted_202)) {
            throw std::runtime_error("Unexpected MCP HTTP status: " +
                                     std::to_string(response.status));
        }
        if (request == nullptr) {
            if (!response.body.empty()) {
                throw std::runtime_error(
                    "Unexpected MCP HTTP notification reply body");
            }
            return;
        }

        if (response.get_header_value_count("Content-Type") != 1) {
            throw std::runtime_error(
                "Missing or duplicated MCP HTTP response content type");
        }
        const auto header = lower(response.get_header_value("Content-Type"));
        const auto media =
            trim(std::string_view(header).substr(0, header.find(';')));
        std::deque<Json> messages;
        if (media == "application/json") {
            messages.push_back(
                parse_message(response.body, options.max_json_depth));
        } else if (media == "text/event-stream") {
            read_event_stream(response.body, options.max_json_depth, messages);
        } else {
            throw std::runtime_error(
                "Unsupported MCP HTTP response content type");
        }

        const auto session_headers =
            response.get_header_value_count("Mcp-Session-Id");
        if (session_headers > 1) {
            throw std::runtime_error("Duplicated MCP HTTP session ID");
        }
        if (session_headers == 1) {
            const auto offered = response.get_header_value("Mcp-Session-Id");
            if (!valid_session_id(offered) ||
                (request->operation.method !=
                     detail::protocol::Method::initialize &&
                 session != offered)) {
                throw std::runtime_error("Invalid MCP HTTP session ID");
            }
            session = offered;
        }
        if (version == ProtocolVersion::v2026_07_28 &&
            request->operation.method == detail::protocol::Method::list_tools) {
            if (!request->operation.params.contains("cursor")) {
                tool_headers.clear();
            }
            for (auto &message : messages) {
                read_header_annotations(message, *request);
            }
        }
        pending.swap(messages);
    }

    std::optional<Json> receive() {
        if (pending.empty()) {
            return std::nullopt;
        }
        auto value = std::move(pending.front());
        pending.pop_front();
        return value;
    }

    void close(const ClientTransport::CallControl *control = nullptr) {
        if (closed) {
            return;
        }
        if (!session.empty()) {
            const auto response = exchange("DELETE", {}, nullptr, control);
            if ((response.status < httplib::StatusCode::OK_200 ||
                 response.status >= httplib::StatusCode::MultipleChoices_300) &&
                response.status != httplib::StatusCode::NotFound_404 &&
                response.status != httplib::StatusCode::MethodNotAllowed_405) {
                throw std::runtime_error(
                    "MCP HTTP session termination failed: " +
                    std::to_string(response.status));
            }
        }
        session.clear();
        pending.clear();
        closed = true;
    }
};

HttpClientTransport::HttpClientTransport(httplib::Client &client,
                                         HttpClientOptions options) {
    if (options.path.empty() || options.path.front() != '/' ||
        options.path.find_first_of("#\r\n") != std::string::npos ||
        options.max_body_bytes == 0 || options.max_json_depth == 0) {
        throw std::invalid_argument("Invalid MCP HTTP client path or limits");
    }
    state_ = std::make_shared<State>(client, std::move(options));
}

HttpClientTransport::HttpClientTransport(ClientFactory factory,
                                         HttpClientOptions options) {
    auto client = factory ? factory() : nullptr;
    if (!client || !client->is_valid() || options.max_async_requests == 0) {
        throw std::invalid_argument(
            "Invalid MCP HTTP connection factory or async limit");
    }
    HttpClientTransport adapter(*client, std::move(options));
    state_ = std::move(adapter.state_);
    state_->owned_client = std::move(client);
    state_->factory = std::move(factory);
}

ClientTransport HttpClientTransport::transport() const {
    ClientTransport result{
        .send =
            [state = state_](const Json &message,
                             std::optional<ProtocolVersion> version) {
                state->send(message, version);
            },
        .receive = [state = state_] { return state->receive(); },
        .kind = ClientTransport::Kind::streamable_http,
        .discovery_timeout = {},
        .needs_tool_schema =
            [state = state_](std::string_view name) {
                return !state->tool_headers.contains(name);
            },
        .send_controlled =
            [state = state_](const Json &message,
                             std::optional<ProtocolVersion> version,
                             const ClientTransport::CallControl &control) {
                state->send(message, version, &control);
            },
    };
    result.close_exchange =
        [state = state_](const ClientTransport::CallControl &control) {
            state->close(&control);
        };
    if (state_->factory) {
        result.max_async_requests = state_->options.max_async_requests;
        result.fork_exchange = [state = state_] {
            if (state->closed) {
                throw std::logic_error("MCP HTTP transport is closed");
            }
            HttpClientTransport child(state->factory, state->options);
            child.state_->factory = {};
            child.state_->session = state->session;
            child.state_->tool_headers = state->tool_headers;
            return child.transport();
        };
    }
    return result;
}

void HttpClientTransport::cancel_in_flight() { state_->client.stop(); }

void HttpClientTransport::close() { state_->close(); }

} // namespace mcp
