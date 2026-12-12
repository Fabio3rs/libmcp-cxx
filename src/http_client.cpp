#include <httplib.h>
#include <mcp/client.hpp>
#include <mcp/http.hpp>
#include <mcp/http_oauth.hpp>
#include <mcp/protocol.hpp>
#include <mcp/server.hpp>
#include <mcp/types.hpp>

#include "http_parameters.hpp"
#include "protocol_messages.hpp"

#ifdef MCP_HTTP_MTLS
#include <openssl/evp.h>
#endif

#include <algorithm>
#include <array>
#include <charconv>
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

bool auth_token_char(char byte) {
    constexpr std::string_view allowed =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#$%&'*+"
        "-.^_`|~";
    return allowed.contains(byte);
}

std::string_view auth_token_prefix(std::string_view text) {
    const auto end = std::ranges::find_if_not(text, auth_token_char);
    return text.substr(0, static_cast<std::size_t>(end - text.begin()));
}

std::optional<std::string> auth_parameter_value(std::string_view text) {
    if (!text.starts_with('"')) {
        if (!text.empty() && auth_token_prefix(text) == text) {
            return std::string(text);
        }
        return std::nullopt;
    }
    text.remove_prefix(1);
    std::string value;
    while (!text.empty()) {
        char byte = text.front();
        text.remove_prefix(1);
        if (byte == '"') {
            return text.empty() ? std::optional(std::move(value))
                                : std::nullopt;
        }
        if (byte == '\\') {
            if (text.empty()) {
                return std::nullopt;
            }
            byte = text.front();
            text.remove_prefix(1);
        }
        const auto code = static_cast<unsigned char>(byte);
        if ((code < 0x20 && code != '\t') || code == 0x7f) {
            return std::nullopt;
        }
        value += byte;
    }
    return std::nullopt;
}

// Commas inside a quoted string are data. Outside quotes a comma can
// introduce another auth-param or a new authentication scheme.
std::string_view next_challenge_part(std::string_view &header) {
    bool quoted = false;
    bool escaped = false;
    for (std::size_t index = 0; index < header.size(); ++index) {
        const auto byte = header[index];
        if (escaped) {
            escaped = false;
        } else if (quoted && byte == '\\') {
            escaped = true;
        } else if (byte == '"') {
            quoted = !quoted;
        } else if (!quoted && byte == ',') {
            const auto part = header.substr(0, index);
            header.remove_prefix(index + 1);
            return trim(part);
        }
    }
    return trim(std::exchange(header, {}));
}

void read_bearer_challenges(std::string_view header,
                            std::vector<OAuthBearerChallenge> &result) {
    std::map<std::string, std::string, std::less<>> parameters;
    bool bearer = false;
    bool valid = true;
    const auto finish = [&] {
        if (!bearer || !valid) {
            return;
        }
        OAuthBearerChallenge challenge;
        if (const auto uri = parameters.find("resource_metadata");
            uri != parameters.end()) {
            challenge.resource_metadata = std::move(uri->second);
        }
        if (const auto error = parameters.find("error");
            error != parameters.end()) {
            challenge.error = std::move(error->second);
        }
        if (const auto scope = parameters.find("scope");
            scope != parameters.end()) {
            auto scopes = std::string_view(scope->second);
            while (!scopes.empty()) {
                const auto space = scopes.find(' ');
                const auto name = scopes.substr(0, space);
                if (!detail::http_wire::valid_oauth_scope(name)) {
                    return;
                }
                challenge.scopes.emplace_back(name);
                if (space == std::string_view::npos) {
                    break;
                }
                scopes.remove_prefix(space + 1);
                if (scopes.empty()) {
                    return;
                }
            }
        }
        result.push_back(std::move(challenge));
    };

    while (!header.empty()) {
        auto part = next_challenge_part(header);
        if (part.empty()) {
            continue;
        }
        auto name = auth_token_prefix(part);
        auto rest = trim(part.substr(name.size()));
        if (!rest.starts_with('=')) {
            finish();
            parameters.clear();
            bearer = lower(std::string(name)) == "bearer";
            valid = rest.empty() ||
                    (part.size() > name.size() && part[name.size()] == ' ');
            if (!bearer || rest.empty()) {
                continue;
            }
            name = auth_token_prefix(rest);
            rest = trim(rest.substr(name.size()));
        }
        if (!bearer || !valid) {
            continue;
        }
        if (name.empty() || !rest.starts_with('=')) {
            valid = false;
            continue;
        }
        auto value = auth_parameter_value(trim(rest.substr(1)));
        valid = value &&
                parameters.emplace(lower(std::string(name)), std::move(*value))
                    .second;
    }
    finish();
}

void check_http_authorization(const httplib::Response &response,
                              bool defer_forbidden = false) {
    const bool unauthenticated =
        response.status == httplib::StatusCode::Unauthorized_401;
    if (!unauthenticated &&
        response.status != httplib::StatusCode::Forbidden_403) {
        return;
    }
    std::vector<OAuthBearerChallenge> challenges;
    const auto count = response.get_header_value_count("WWW-Authenticate");
    for (std::size_t index = 0; index < count; ++index) {
        read_bearer_challenges(
            response.get_header_value("WWW-Authenticate", "", index),
            challenges);
    }
    if (unauthenticated || !defer_forbidden ||
        std::ranges::any_of(challenges, [](const auto &challenge) {
            return challenge.error == "insufficient_scope";
        })) {
        throw HttpAuthorizationError(response.status, std::move(challenges));
    }
}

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

struct EventStreamResume {
    std::string event_id;
    std::chrono::milliseconds retry{250};
    std::size_t reconnects = 0;
};

class EventStreamReader {
  public:
    EventStreamReader(std::size_t max_depth, std::size_t max_bytes,
                      EventStreamResume *resume = nullptr)
        : max_depth_(max_depth), max_bytes_(max_bytes), resume_(resume) {}

    template <class Deliver>
    void feed(std::string_view chunk, Deliver &deliver, bool finished = false) {
        pending_.append(chunk);
        if (first_) {
            if (!finished && pending_.size() < 3) {
                return;
            }
            if (pending_.starts_with("\xef\xbb\xbf")) {
                pending_.erase(0, 3);
            }
            first_ = false;
        }
        if (skip_lf_ && !pending_.empty()) {
            if (pending_.front() == '\n') {
                pending_.erase(0, 1);
            }
            skip_lf_ = false;
        }
        const std::string_view pending(pending_);
        std::size_t consumed = 0;
        auto scan = scanned_;
        while (scan < pending.size()) {
            const auto end = pending.find_first_of("\r\n", scan);
            if (end == std::string_view::npos) {
                scan = pending.size();
                break;
            }
            line(pending.substr(consumed, end - consumed), deliver);
            const bool carriage_return = pending[end] == '\r';
            consumed = end + (pending.substr(end).starts_with("\r\n") ? 2 : 1);
            skip_lf_ = carriage_return && end + 1 == pending.size();
            scan = consumed;
        }
        scanned_ = scan - consumed;
        pending_.erase(0, consumed);
        if (pending_.size() > max_bytes_ - frame_bytes_) {
            oversized_event();
        }
    }

  private:
    [[noreturn]] static void oversized_event() {
        throw CallError(CallError::Kind::transport,
                        "MCP HTTP event exceeds configured byte limit");
    }

    template <class Deliver>
    void line(std::string_view line, Deliver &deliver) {
        if (line.size() >= max_bytes_ - frame_bytes_) {
            oversized_event();
        }
        frame_bytes_ += line.size() + 1; // Count normalized line endings.
        if (line.empty()) {
            frame_bytes_ = 0;
            if (resume_ && event_id_) {
                resume_->event_id = std::move(*event_id_);
                event_id_.reset();
            }
            if (!data_.empty() && (event_.empty() || event_ == "message")) {
                data_.pop_back();
                if (!data_.empty()) {
                    deliver(parse_message(data_, max_depth_));
                }
            }
            data_.clear();
            event_.clear();
            return;
        }
        const auto colon = line.find(':');
        const auto field = line.substr(0, colon);
        auto value = colon == std::string_view::npos ? std::string_view{}
                                                     : line.substr(colon + 1);
        if (value.starts_with(' ')) {
            value.remove_prefix(1);
        }
        if (field == "data") {
            data_.append(value);
            data_ += '\n';
        } else if (field == "event") {
            event_ = value;
        } else if (resume_ && field == "id") {
            if (value.empty() || valid_session_id(value)) {
                event_id_ = std::string(value);
            }
        } else if (resume_ && field == "retry" && !value.empty() &&
                   value.find_first_not_of("0123456789") == value.npos) {
            std::chrono::milliseconds::rep delay{};
            const auto [end, error] =
                std::from_chars(value.data(), value.data() + value.size(), delay);
            if (error == std::errc{} && end == value.data() + value.size()) {
                resume_->retry = std::chrono::milliseconds(delay);
            } else {
                resume_->retry = std::chrono::milliseconds::max();
            }
        }
    }

    std::size_t max_depth_;
    std::size_t max_bytes_;
    std::size_t frame_bytes_ = 0;
    bool first_ = true;
    bool skip_lf_ = false;
    std::size_t scanned_ = 0;
    std::string pending_;
    std::string data_;
    std::string event_;
    EventStreamResume *resume_;
    std::optional<std::string> event_id_;
};

} // namespace

HttpAuthorizationError::HttpAuthorizationError(
    int status, std::vector<OAuthBearerChallenge> challenges)
    : CallError(status == httplib::StatusCode::Unauthorized_401
                    ? Kind::authentication
                    : Kind::authorization,
                status == httplib::StatusCode::Unauthorized_401
                    ? "MCP HTTP authentication required"
                    : "MCP HTTP authorization denied",
                status),
      challenges_(std::move(challenges)) {}

struct HttpClientTransport::State {
    // The host owns the HTTP connection and its configuration.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members)
    httplib::Client &client;
    std::unique_ptr<httplib::Client> owned_client;
    ClientFactory factory;
    ClientFactory reverse_factory;
    HttpClientOptions options;
    std::function<std::string()> load_access_token;
    std::optional<std::array<unsigned char, 32>> catalog_credential;
    std::optional<Json> catalog_metadata;
    std::optional<ProtocolVersion> version;
    std::string session;
    std::deque<Json> pending;
    std::map<std::string, detail::http_wire::ParameterHeaders, std::less<>>
        tool_headers;
    std::size_t tool_catalog_bytes = 0;
    bool closed = false;

    State(httplib::Client &connection, HttpClientOptions config)
        : client(connection), options(std::move(config)) {}

    std::string catalog_access_token() {
        auto token = load_access_token();
#ifdef MCP_HTTP_MTLS
        std::array<unsigned char, 32> digest{};
        unsigned int size = 0;
        if (EVP_Digest(token.data(), token.size(), digest.data(), &size,
                       EVP_sha256(), nullptr) != 1 || size != digest.size()) {
            throw CallError(CallError::Kind::transport,
                            "Could not identify the OAuth catalog credential");
        }
        if (digest != catalog_credential) {
            tool_headers.clear();
            tool_catalog_bytes = 0;
            catalog_metadata.reset();
            catalog_credential = digest;
        }
#endif
        return token;
    }

    bool needs_tool_schema(std::string_view name) {
        if (load_access_token && tool_headers.contains(name)) {
            (void)catalog_access_token();
        }
        return !tool_headers.contains(name);
    }

    bool needs_tool_schema(std::string_view name, const Json &metadata) {
        return needs_tool_schema(name) || catalog_metadata != detail::protocol::catalog_metadata(metadata);
    }

    void read_header_annotations(Json &message,
                                 const detail::protocol::Request &request) {
        namespace protocol = detail::protocol;
        const auto envelope = protocol::read_envelope(message);
        const auto *reply = std::get_if<protocol::Response>(&envelope);
        auto result = message.find("result");
        if (!reply || message.at("id") != protocol::write_id(request.id) ||
            !std::holds_alternative<std::reference_wrapper<const Json>>(
                reply->payload) ||
            result == message.end() || !result->is_object() ||
            result->value("resultType", Json(nullptr)) != "complete") {
            return;
        }
        const auto listing = protocol::read_list_tools_result(*result);
        if (!listing ||
            !std::ranges::all_of(listing->tools, [](const Json &descriptor) {
                return protocol::read_listed_tool(descriptor).has_value();
            })) {
            return;
        }
        const bool continuation = request.operation.params.contains("cursor");
        auto metadata = detail::protocol::catalog_metadata(
            request.operation.params.value("_meta", Json::object()));
        if (continuation && catalog_metadata && *catalog_metadata != metadata) {
            throw CallError(CallError::Kind::binding,
                            "MCP HTTP tool catalog context changed during pagination");
        }
        const auto previous_bytes = continuation ? tool_catalog_bytes : 0;
        const auto page_bytes = listing->tools.dump().size();
        if (page_bytes > options.max_tool_catalog_bytes - previous_bytes) {
            throw CallError(CallError::Kind::invalid_result,
                            "MCP HTTP tool catalog exceeds configured byte limit");
        }
        if (!continuation) {
            tool_headers.clear();
        }
        auto &descriptors = result->at("tools").get_ref<Json::array_t &>();
        std::erase_if(descriptors, [&](const Json &descriptor) {
            const auto &name =
                descriptor.at("name").get_ref<const std::string &>();
            auto headers = detail::http_wire::parameter_headers(
                descriptor.at("inputSchema"));
            if (!headers) {
                tool_headers.erase(name);
                return true;
            }
            tool_headers.insert_or_assign(name, std::move(*headers));
            return false;
        });
        tool_catalog_bytes = previous_bytes + page_bytes;
        catalog_metadata = std::move(metadata);
    }

    httplib::Response
    exchange(std::string method, std::string payload,
             const detail::protocol::Request *rpc = nullptr,
             const ClientTransport::CallControl *control = nullptr,
             std::deque<Json> *events = nullptr,
             const std::function<void()> &stream_open = {},
             EventStreamResume *resume = nullptr) {
        if (payload.size() > options.max_body_bytes) {
            throw std::runtime_error(
                "MCP HTTP request exceeds configured byte limit");
        }
        httplib::Request request;
        request.method = std::move(method);
        const bool resuming = resume && request.method == "GET";
        const bool standalone = request.method == "GET" && !resuming;
        const bool legacy_subscription =
            standalone && control && control->on_notification;
        EventStreamResume cursor;
        if (!resume && request.method == "POST" && rpc &&
            version == ProtocolVersion::v2025_11_25 && !session.empty() &&
            options.max_legacy_stream_reconnects != 0) {
            resume = &cursor;
        }
        if (resuming) {
            request.headers.emplace("Last-Event-ID", resume->event_id);
        }
        request.path = options.path;
        request.headers.emplace("Accept", legacy_subscription
                                              ? "text/event-stream"
                                              : "application/json, text/event-stream");
        if (request.method == "POST") {
            request.headers.emplace("Content-Type", "application/json");
        }
        if (version) {
            request.headers.emplace("MCP-Protocol-Version",
                                    protocol_version_name(*version));
        }
        std::optional<std::string> access_token;
        if (load_access_token) {
            access_token = catalog_access_token();
            request.headers.emplace("Authorization", "Bearer " + *access_token);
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
                    if (known == tool_headers.end() ||
                        catalog_metadata != detail::protocol::catalog_metadata(
                            op.params.value("_meta", Json::object()))) {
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
        std::size_t received = 0;
        bool oversized = false;
        bool event_stream = false;
        bool deliver_notifications = false;
        bool deliver_reverse_requests = false;
        bool received_response = false;
        bool resume_stream = false;
        httplib::Response resumed_head;
        const bool subscription =
            legacy_subscription ||
            (rpc && control && control->on_notification &&
             rpc->operation.method == detail::protocol::Method::listen);
        EventStreamReader event_reader(options.max_json_depth,
                                       options.max_body_bytes, resume);
        std::exception_ptr event_error;
        bool call_budget_exhausted = false;
        if (events) {
            request.response_handler = [&](const httplib::Response &head) {
                if (head.status == httplib::StatusCode::OK_200 &&
                    head.get_header_value_count("Content-Type") == 1) {
                    const auto type =
                        lower(head.get_header_value("Content-Type"));
                    event_stream =
                        trim(std::string_view(type).substr(
                            0, type.find(';'))) == "text/event-stream";
                }
                const auto sessions =
                    head.get_header_value_count("Mcp-Session-Id");
                const bool valid_session_header =
                    sessions == 0 || (sessions == 1 && !session.empty() &&
                                      head.get_header_value("Mcp-Session-Id") == session);
                deliver_notifications =
                    event_stream && control && control->on_notification &&
                    (version == ProtocolVersion::v2026_07_28 || valid_session_header);
                if (legacy_subscription && head.status == httplib::StatusCode::OK_200 &&
                    !deliver_notifications) {
                    event_error = std::make_exception_ptr(CallError(
                        CallError::Kind::protocol,
                        "Invalid legacy HTTP notification stream"));
                    return false;
                }
                deliver_reverse_requests =
                    event_stream && control && control->on_legacy_request &&
                    reverse_factory && version == ProtocolVersion::v2025_11_25 &&
                    !session.empty() && valid_session_header;
                resume_stream = event_stream && resume && valid_session_header;
                if (resuming && resume_stream) {
                    resumed_head = head;
                }
                if (deliver_reverse_requests && stream_open) {
                    stream_open();
                }
                return true;
            };
        }
        auto deliver = [&](Json message) {
            namespace protocol = detail::protocol;
            if (resuming && !resume_stream) {
                throw CallError(CallError::Kind::protocol,
                                "MCP HTTP resumed a different session");
            }
            const auto envelope = protocol::read_envelope(message);
            const bool is_response =
                std::holds_alternative<protocol::Response>(envelope);
            const bool is_notification =
                std::holds_alternative<protocol::Notification>(envelope);
            if (control && control->on_legacy_request &&
                std::holds_alternative<protocol::Request>(envelope)) {
                if (!deliver_reverse_requests || received_response) {
                    throw CallError(CallError::Kind::protocol,
                                    "Unexpected request on legacy HTTP response stream");
                }
                auto connection = reverse_factory();
                if (!connection || !connection->is_valid()) {
                    throw CallError(CallError::Kind::transport,
                                    "Could not open HTTP reverse-response connection");
                }
                State reverse(*connection, options);
                reverse.session = session;
                if (access_token) {
                    reverse.load_access_token = [&access_token] { return *access_token; };
                }
                const auto answer = control->on_legacy_request(message);
                const ClientTransport::CallControl reply_control{
                    .deadline = control->deadline, .stop_token = control->stop_token,
                    .response_budget = control->response_budget};
                reverse.send(answer, version, &reply_control);
                return;
            }
            if (standalone) {
                if (legacy_subscription) {
                    if (!is_notification) {
                        throw CallError(CallError::Kind::protocol,
                                        "Unexpected legacy HTTP stream message");
                    }
                    control->on_notification(message);
                }
                return;
            }
            if (resuming && is_response &&
                message.at("id") != protocol::write_id(rpc->id)) {
                throw CallError(CallError::Kind::protocol,
                                "MCP HTTP resumed an unexpected response");
            }
            if (subscription && (received_response ||
                                 (!is_response && !(deliver_notifications &&
                                                    is_notification)))) {
                throw CallError(
                    CallError::Kind::protocol,
                    "Unexpected message on the subscription response stream");
            }
            received_response |= is_response;
            if (!received_response && deliver_notifications &&
                is_notification) {
                control->on_notification(message);
            } else {
                events->push_back(std::move(message));
            }
        };
        request.content_receiver = [&](const char *bytes, std::size_t size,
                                       std::uint64_t, std::uint64_t) {
            if (control && !control->consume_response_bytes(size)) {
                call_budget_exhausted = true;
                return false;
            }
            if (!subscription || !event_stream) {
                if (size > options.max_body_bytes - received) {
                    oversized = true;
                    return false;
                }
                received += size;
            }
            if (event_stream) {
                try {
                    event_reader.feed({bytes, size}, deliver);
                } catch (...) {
                    event_error = std::current_exception();
                    return false;
                }
            } else {
                body.append(bytes, size);
            }
            return !(resuming && received_response);
        };
        httplib::Error error{};
        const bool sent = send_http(request, response, error, control);
        if (call_budget_exhausted) {
            throw CallError(CallError::Kind::response_too_large,
                            "MCP call response exceeds its byte budget");
        }
        if (resuming && received_response && !event_error) {
            return resumed_head;
        }
        if (!event_error && !oversized && resume_stream && !received_response &&
            !resume->event_id.empty() &&
            resume->reconnects < options.max_legacy_stream_reconnects &&
            (sent || error == httplib::Error::Read)) {
            wait_before_reconnect(resume->retry, control);
            ++resume->reconnects;
            return exchange("GET", {}, rpc, control, events, {}, resume);
        }
        if (!sent) {
            if (event_error) {
                std::rethrow_exception(event_error);
            }
            if (oversized) {
                throw std::runtime_error(
                    "MCP HTTP response exceeds configured byte limit");
            }
            throw std::runtime_error("MCP HTTP request failed: " +
                                     httplib::to_string(error));
        }
        if (event_stream) {
            event_reader.feed({}, deliver, true);
        }
        response.body = std::move(body);
        return response;
    }

    static void wait_before_reconnect(
        std::chrono::milliseconds retry, const ClientTransport::CallControl *control) {
        using namespace std::chrono;
        const auto now = steady_clock::now();
        const auto deadline =
            control && control->deadline
                ? *control->deadline : now + seconds(30);
        if (deadline <= now || retry >= ceil<milliseconds>(deadline - now)) {
            throw CallError(CallError::Kind::timeout,
                            "MCP SSE retry delay exceeds the remaining wait budget");
        }
        std::mutex mutex;
        std::unique_lock lock(mutex);
        std::condition_variable_any changed;
        const auto stop = control ? control->stop_token : std::stop_token{};
        changed.wait_until(lock, stop, now + retry, [] { return false; });
        if (stop.stop_requested()) {
            throw CallError(CallError::Kind::cancelled,
                            "MCP call cancelled before SSE reconnection");
        }
    }

    httplib::Response exchange_with_legacy_listener(
        std::string payload, const detail::protocol::Request &rpc,
        const ClientTransport::CallControl &control, std::deque<Json> &events) {
        std::mutex callbacks;
        auto active = control;
        active.on_legacy_request = [&](const Json &message) {
            std::scoped_lock lock(callbacks);
            return control.on_legacy_request(message);
        };
        if (control.on_notification) {
            active.on_notification = [&](const Json &message) {
                std::scoped_lock lock(callbacks);
                control.on_notification(message);
            };
        }
        auto socket = reverse_factory();
        if (!socket || !socket->is_valid()) {
            throw CallError(CallError::Kind::transport,
                            "Could not open the legacy HTTP input listener");
        }
        State listener(*socket, options);
        listener.version = version;
        listener.session = session;
        listener.reverse_factory = reverse_factory;
        listener.load_access_token = load_access_token;

        std::mutex lifecycle;
        std::condition_variable_any changed;
        bool ready = false;
        std::exception_ptr listener_error;
        std::stop_source operation;
        const std::stop_callback cancel(control.stop_token,
                                        [&] { operation.request_stop(); });
        active.stop_token = operation.get_token();
        std::jthread reader([&](std::stop_token stop) {
            const std::stop_callback finish(stop, [&] { operation.request_stop(); });
            auto listening = active;
            listening.on_notification = {};
            try {
                std::deque<Json> discarded;
                const auto head = listener.exchange(
                    "GET", {}, nullptr, &listening, &discarded, [&] {
                        std::scoped_lock lock(lifecycle);
                        ready = true;
                        changed.notify_one();
                    });
                check_http_authorization(head);
                if (head.status == httplib::StatusCode::MethodNotAllowed_405) {
                    std::scoped_lock lock(lifecycle);
                    ready = true;
                    changed.notify_one();
                    return;
                }
                throw CallError(CallError::Kind::transport,
                                "Legacy HTTP input stream ended");
            } catch (...) {
                if (!operation.stop_requested()) {
                    listener_error = std::current_exception();
                    operation.request_stop();
                }
                changed.notify_one();
            }
        });
        try {
            std::unique_lock lock(lifecycle);
            const auto until = control.deadline.value_or(
                std::chrono::steady_clock::now() + std::chrono::seconds(3));
            if (!changed.wait_until(lock, active.stop_token, until,
                                    [&] { return ready; })) {
                throw CallError(control.stop_token.stop_requested()
                                    ? CallError::Kind::cancelled
                                    : CallError::Kind::timeout,
                                "Legacy HTTP input stream did not open");
            }
            lock.unlock();
            auto result = exchange("POST", std::move(payload), &rpc, &active, &events);
            reader.request_stop();
            reader.join();
            if (listener_error) {
                std::rethrow_exception(listener_error);
            }
            return result;
        } catch (...) {
            reader.request_stop();
            reader.join();
            if (listener_error) {
                std::rethrow_exception(listener_error);
            }
            throw;
        }
    }

    bool send_http(httplib::Request &request, httplib::Response &response,
                   httplib::Error &error,
                   const ClientTransport::CallControl *control) {
        if (!control ||
            (!control->deadline && !control->stop_token.stop_possible())) {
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
        if (version == ProtocolVersion::v2026_07_28) {
            session.clear();
        }
        std::deque<Json> messages;
        const bool listen = options.legacy_input_get_stream && reverse_factory &&
                            request && control && control->on_legacy_request &&
                            version == ProtocolVersion::v2025_11_25 && !session.empty();
        const auto response = listen
            ? exchange_with_legacy_listener(value.dump(), *request, *control, messages)
            : exchange("POST", value.dump(), request, control,
                       request ? &messages : nullptr);
        check_http_authorization(response, true);
        if (response.status == httplib::StatusCode::TooManyRequests_429 ||
            response.status == httplib::StatusCode::ServiceUnavailable_503) {
            throw CallError(CallError::Kind::unavailable,
                            "MCP HTTP endpoint temporarily unavailable",
                            response.status);
        }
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
        if (response.status == httplib::StatusCode::Forbidden_403) {
            check_http_authorization(response);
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
        if (media == "application/json") {
            messages.push_back(
                parse_message(response.body, options.max_json_depth));
        } else if (media != "text/event-stream") {
            throw std::runtime_error(
                "Unsupported MCP HTTP response content type");
        }

        // Session IDs only belong to the legacy Streamable HTTP binding.
        const auto session_headers = version == ProtocolVersion::v2026_07_28
                                         ? 0
                                         : response.get_header_value_count(
                                               "Mcp-Session-Id");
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
            for (auto &message : messages) {
                read_header_annotations(message, *request);
            }
        }
        pending.swap(messages);
    }

    void listen_legacy(const ClientTransport::CallControl &control) {
        if (closed || session.empty() || version != ProtocolVersion::v2025_11_25) {
            throw CallError(CallError::Kind::binding,
                            "Legacy HTTP notification stream requires an active session");
        }
        std::deque<Json> unused;
        const auto response = exchange("GET", {}, nullptr, &control, &unused);
        check_http_authorization(response);
        if (response.status == httplib::StatusCode::MethodNotAllowed_405) {
            throw CallError(CallError::Kind::binding,
                            "Server does not offer a legacy HTTP notification stream");
        }
        if (response.status == httplib::StatusCode::NotFound_404) {
            closed = true;
            session.clear();
        }
        if (response.status != httplib::StatusCode::OK_200) {
            throw CallError(CallError::Kind::transport,
                            "Legacy HTTP notification stream failed");
        }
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
            check_http_authorization(response);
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
        options.max_body_bytes == 0 || options.max_json_depth == 0 ||
        options.max_tool_catalog_bytes == 0) {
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
    state_->reverse_factory = factory;
    state_->factory = std::move(factory);
}

HttpClientTransport
make_oauth_http_client_transport(OAuthCredentialKey key,
                                 std::shared_ptr<OAuthCredentialStore> store,
                                 OAuthHttpClientOptions options) {
    if (!store || key.issuer.empty() || key.client_id.empty()) {
        throw std::invalid_argument(
            "OAuth HTTP transport requires a credential key and store");
    }
#ifdef MCP_HTTP_MTLS
    auto [origin, path] =
        detail::http_wire::oauth_resource_target(key.resource);
    if (options.endpoint) {
        auto [endpoint_origin, endpoint_path] =
            detail::http_wire::oauth_resource_target(*options.endpoint);
        if (path != "/" || endpoint_origin != origin) {
            throw std::invalid_argument(
                "OAuth endpoint override requires an origin-wide resource on the same origin");
        }
        path = std::move(endpoint_path);
    }
    options.transport.path = std::move(path);
    HttpClientTransport transport(
        [origin = std::move(origin), ca = std::move(options.ca_certificate)] {
            auto client = std::make_unique<httplib::Client>(origin);
            client->set_follow_location(false);
            client->enable_server_certificate_verification(true);
            client->enable_server_hostname_verification(true);
            if (!ca.empty()) {
                client->enable_system_ca(false);
                client->set_ca_cert_path(ca);
            }
            return client;
        },
        std::move(options.transport));
    transport.state_->load_access_token = [key = std::move(key),
                                           store = std::move(store)] {
        std::optional<OAuthCredentials> credential;
        try {
            credential = store->load(key);
        } catch (...) {
            throw CallError(CallError::Kind::authentication,
                            "OAuth credential store failed");
        }
        if (!credential || credential->key != key ||
            !detail::http_wire::valid_bearer_token(
                credential->tokens.access_token)) {
            throw CallError(CallError::Kind::authentication,
                            "OAuth access token is missing or invalid");
        }
        if (const auto lifetime = credential->tokens.expires_in) {
            using Seconds = std::chrono::duration<long double>;
            const auto now = std::chrono::system_clock::now();
            const auto age =
                Seconds(now.time_since_epoch()) -
                Seconds(credential->obtained_at.time_since_epoch());
            if (credential->obtained_at > now || age >= *lifetime) {
                throw CallError(CallError::Kind::authentication,
                                "OAuth access token has expired");
            }
        }
        return std::move(credential->tokens.access_token);
    };
    return transport;
#else
    (void)options;
    throw std::invalid_argument(
        "OAuth HTTP transport requires an OpenSSL-enabled HTTP build");
#endif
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
                return state->needs_tool_schema(name);
            },
        .send_controlled =
            [state = state_](const Json &message,
                             std::optional<ProtocolVersion> version,
                             const ClientTransport::CallControl &control) {
                state->send(message, version, &control);
            },
    };
    result.listen_legacy_notifications =
        [state = state_](const ClientTransport::CallControl &control) {
            state->listen_legacy(control);
        };
    result.needs_tool_schema_for_request =
        [state = state_](std::string_view name, const Json &metadata) {
            return state->needs_tool_schema(name, metadata);
        };
    result.accounts_response_bytes = true;
    result.close_exchange =
        [state = state_](const ClientTransport::CallControl &control) {
            state->close(&control);
        };
    result.supports_legacy_reverse_requests = static_cast<bool>(state_->reverse_factory);
    if (state_->factory) {
        result.max_async_requests = state_->options.max_async_requests;
        result.prepare_fork_exchange = [state = state_] {
            if (state->closed) {
                throw std::logic_error("MCP HTTP transport is closed");
            }
            return [factory = state->factory, options = state->options,
                    session = state->session, headers = state->tool_headers,
                    catalog_bytes = state->tool_catalog_bytes,
                    catalog_credential = state->catalog_credential,
                    catalog_metadata = state->catalog_metadata,
                    load_access_token = state->load_access_token]() mutable {
                HttpClientTransport child(std::move(factory),
                                          std::move(options));
                child.state_->factory = {};
                child.state_->session = std::move(session);
                child.state_->tool_headers = std::move(headers);
                child.state_->tool_catalog_bytes = catalog_bytes;
                child.state_->catalog_credential = catalog_credential;
                child.state_->catalog_metadata = std::move(catalog_metadata);
                child.state_->load_access_token = std::move(load_access_token);
                return child.transport();
            };
        };
        result.fork_exchange = [prepare = result.prepare_fork_exchange] {
            return prepare()();
        };
    }
    return result;
}

void HttpClientTransport::cancel_in_flight() { state_->client.stop(); }

void HttpClientTransport::close() { state_->close(); }

} // namespace mcp
