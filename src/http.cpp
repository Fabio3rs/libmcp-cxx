#include <mcp/http.hpp>
#include <mcp/protocol.hpp>
#include <mcp/server.hpp>

#include "bounded_json.hpp"
#include "http_parameters.hpp"
#include "protocol_messages.hpp"
#include "random_id.hpp"

#include <httplib.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <map>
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
using detail::http_wire::valid_host;
using detail::http_wire::valid_oauth_scope;
using detail::http_wire::valid_session_id;
using detail::protocol::bounded_json;
using detail::protocol::bounded_rpc;
using detail::protocol::ResponseSizeLimit;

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

constexpr std::string_view sse_prefix = "data: ";
constexpr std::string_view sse_suffix = "\n\n";
constexpr auto sse_overhead = sse_prefix.size() + sse_suffix.size();

std::optional<std::string> notification_frame(const Json &note, std::size_t limit) {
    if (limit <= sse_overhead) {
        return std::nullopt;
    }
    try {
        return "data: " + bounded_json(note, limit - sse_overhead) + "\n\n";
    } catch (const ResponseSizeLimit &) {
        return std::nullopt;
    } catch (const Json::type_error &) {
        return std::nullopt;
    }
}

void rpc_reply_body(httplib::Response &response, std::string body) {
    if (body.empty()) {
        response.status = httplib::StatusCode::InternalServerError_500;
        return;
    }
    response.status = httplib::StatusCode::OK_200;
    response.set_content(std::move(body), "application/json");
}

bool rpc_reply(httplib::Response &response, const std::optional<Json> &reply,
               std::size_t limit) {
    if (!reply) {
        response.status = httplib::StatusCode::Accepted_202;
        return true;
    }
    auto encoded = bounded_rpc(*reply, limit);
    rpc_reply_body(response, std::move(encoded.text));
    return !encoded.fallback;
}

void modern_rpc_reply(httplib::Response &response,
                      const std::optional<Json> &reply, std::size_t limit) {
    namespace code = detail::protocol::error_code;
    if (rpc_reply(response, reply, limit) && reply && reply->contains("error")) {
        const auto error = reply->at("error").at("code");
        if (error == code::method_not_found) {
            response.status = httplib::StatusCode::NotFound_404;
        } else if (error == code::unsupported_version ||
                   error == code::missing_capability ||
                   error == code::invalid_request ||
                   error == code::invalid_params) {
            response.status = httplib::StatusCode::BadRequest_400;
        }
    }
}

bool requests_notifications(const Json &input, bool modern = false) {
    namespace protocol = detail::protocol;
    const auto envelope = protocol::read_envelope(input);
    const auto *request = std::get_if<protocol::Request>(&envelope);
    if (!request) {
        return false;
    }
    const auto meta = request->operation.params.find("_meta");
    if (meta == request->operation.params.end() || !meta->is_object()) {
        return false;
    }
    const auto token = meta->find("progressToken");
    const auto *level = modern ? protocol::read_string(*meta, protocol::log_level_key)
                               : nullptr;
    return (token != meta->end() && protocol::read_id(*token).has_value()) ||
           (level && protocol::read_log_level(*level).has_value() &&
            protocol::supports_input_required(request->operation.method));
}

struct StreamReply {
    std::optional<Json> body;
    bool session_closed = false;
};

class ResponseStream {
  public:
    ResponseStream(const httplib::Request &request, std::size_t limit)
        : disconnected_(request.is_connection_closed), limit_(limit) {}

    ~ResponseStream() { cancel(); }

    template <class Dispatch> void start(Dispatch dispatch, Json id) {
        worker_ = std::jthread([this, dispatch = std::move(dispatch),
                                id = std::move(id)]() mutable {
            StreamReply reply;
            try {
                auto operation = std::move(dispatch);
                reply = operation(stop_.get_token(), [this](const Json &note) {
                    return publish(note);
                });
            } catch (...) {
                reply.body = rpc_error(
                    std::move(id), detail::protocol::error_code::internal_error,
                    "Could not process request");
            }
            {
                std::scoped_lock lock(mutex_);
                reply_ = std::move(reply);
                finished_ = true;
            }
            changed_.notify_all();
        });
    }

    void respond(httplib::Response &response,
                 const std::shared_ptr<ResponseStream> &owner, bool modern) {
        std::unique_lock lock(mutex_);
        if (!wait_ready(lock)) {
            return;
        }
        if (!frame_) {
            auto reply = std::move(reply_);
            lock.unlock();
            if (reply.session_closed) {
                fail(response, httplib::StatusCode::NotFound_404,
                     "MCP session has ended");
            } else if (modern) {
                modern_rpc_reply(response, reply.body, limit_);
            } else {
                rpc_reply(response, reply.body, limit_);
            }
            return;
        }
        lock.unlock();
        response.status = httplib::StatusCode::OK_200;
        response.set_header("Cache-Control", "no-store");
        response.set_chunked_content_provider(
            "text/event-stream", [owner](std::size_t, httplib::DataSink &sink) {
                return owner->send(sink);
            });
    }

  private:
    void cancel() {
        {
            std::scoped_lock lock(mutex_);
            stopping_ = true;
        }
        changed_.notify_all();
        stop_.request_stop();
    }

    bool publish(const Json &note) {
        auto frame = notification_frame(note, limit_);
        if (!frame) {
            return false;
        }
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [&] { return stopping_ || !frame_; });
        if (stopping_) {
            return false;
        }
        frame_ = std::move(frame);
        changed_.notify_all();
        return true;
    }

    bool wait_ready(std::unique_lock<std::mutex> &lock) {
        while (!frame_ && !finished_ && !stopping_) {
            changed_.wait_for(lock, std::chrono::milliseconds(25));
            lock.unlock();
            if (disconnected_()) {
                cancel();
            }
            lock.lock();
        }
        return !stopping_;
    }

    bool send(httplib::DataSink &sink) {
        std::unique_lock lock(mutex_);
        while (wait_ready(lock)) {
            if (!frame_) {
                auto reply = std::move(reply_.body);
                lock.unlock();
                if (reply && limit_ > sse_overhead) {
                    auto encoded = bounded_rpc(*reply, limit_ - sse_overhead);
                    if (!encoded.text.empty()) {
                        const auto frame = "data: " + std::move(encoded.text) + "\n\n";
                        if (!sink.write(frame.data(), frame.size())) {
                            cancel();
                            return false;
                        }
                    }
                }
                sink.done();
                return true;
            }
            // Keep the slot occupied until the current frame reaches the
            // socket. The producer may only inspect whether the slot has a
            // value here.
            const auto &frame = *frame_;
            lock.unlock();
            if (!sink.write(frame.data(), frame.size())) {
                cancel();
                return false;
            }
            lock.lock();
            frame_.reset();
            changed_.notify_all();
        }
        return false;
    }

    std::function<bool()> disconnected_;
    std::size_t limit_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::stop_source stop_;
    std::optional<std::string> frame_;
    StreamReply reply_;
    bool finished_ = false;
    bool stopping_ = false;
    std::jthread worker_;
};

template <class Dispatch>
void serve_stream(const httplib::Request &request, httplib::Response &response,
                  const Json &input, std::size_t limit, bool modern,
                  Dispatch dispatch) {
    const auto id = input.find("id");
    auto stream = std::make_shared<ResponseStream>(request, limit);
    try {
        stream->start(std::move(dispatch),
                      id == input.end() ? Json(nullptr) : *id);
    } catch (const std::system_error &) {
        fail(response, httplib::StatusCode::ServiceUnavailable_503,
             "Could not start MCP response stream");
        return;
    }
    stream->respond(response, stream, modern);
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

struct HttpsUrl {
    std::string_view origin;
    std::string_view path;
};

HttpsUrl oauth_https_url(std::string_view url) {
    constexpr std::string_view scheme = "https://";
    if (!url.starts_with(scheme)) {
        throw std::invalid_argument("OAuth discovery requires an HTTPS URL");
    }
    const auto slash = url.find('/', scheme.size());
    const auto origin = url.substr(0, slash);
    const auto path = slash == std::string_view::npos ? std::string_view{}
                                                      : url.substr(slash);
    constexpr std::string_view path_chars =
        "/abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._~";
    if (!valid_host(origin.substr(scheme.size())) ||
        path.find_first_not_of(path_chars) != std::string_view::npos ||
        path.contains("//") || path.contains("/./") || path.contains("/../") ||
        path.ends_with("/.") || path.ends_with("/..")) {
        throw std::invalid_argument("Invalid OAuth discovery URL");
    }
    return {origin, path};
}

std::string oauth_scope_list(const std::vector<std::string> &scopes) {
    std::string result;
    for (const auto &scope : scopes) {
        if (!valid_oauth_scope(scope)) {
            throw std::invalid_argument("Invalid OAuth scope token");
        }
        if (!result.empty()) {
            result += ' ';
        }
        result += scope;
    }
    return result;
}

struct OAuthDiscovery {
    std::string endpoint;
    std::string metadata_path;
    std::string challenge;
    std::string initial_scopes;
    std::string document;
};

OAuthDiscovery oauth_discovery(const OAuthResourceMetadata &config) {
    const auto resource = oauth_https_url(config.resource);
    if (config.authorization_servers.empty()) {
        throw std::invalid_argument(
            "OAuth metadata requires an authorization server");
    }
    for (const auto &issuer : config.authorization_servers) {
        (void)oauth_https_url(issuer);
    }
    (void)oauth_scope_list(config.scopes_supported);
    auto initial_scopes = oauth_scope_list(config.initial_scopes);
    const auto endpoint =
        resource.path.empty() ? "/" : std::string(resource.path);
    auto metadata_path = std::string("/.well-known/oauth-protected-resource");
    if (endpoint != "/") {
        metadata_path += endpoint;
    }
    std::string challenge = "Bearer resource_metadata=\"";
    challenge += resource.origin;
    challenge += metadata_path + "\"";
    Json document{{"resource", config.resource},
                  {"authorization_servers", config.authorization_servers},
                  {"bearer_methods_supported", {"header"}}};
    if (!config.scopes_supported.empty()) {
        document.emplace("scopes_supported", config.scopes_supported);
    }
    return {endpoint, std::move(metadata_path), std::move(challenge),
            std::move(initial_scopes), document.dump()};
}

std::optional<std::string_view> oauth_bearer_token(std::string_view header) {
    if (header.size() < 8 ||
        lower(std::string(header.substr(0, 7))) != "bearer ") {
        return std::nullopt;
    }
    auto token = header.substr(7);
    const auto first = token.find_first_not_of(' ');
    if (first == std::string_view::npos) {
        return std::nullopt;
    }
    token.remove_prefix(first);
    if (!detail::http_wire::valid_bearer_token(token)) {
        return std::nullopt;
    }
    return token;
}

} // namespace

struct HttpTransport::State : std::enable_shared_from_this<State> {
    struct ReverseReply {
        std::vector<std::string> scopes;
        std::optional<std::chrono::system_clock::time_point> expires;

        bool expired() const {
            return expires && *expires <= std::chrono::system_clock::now();
        }

        std::optional<Json> result{};
        bool ready = false;
    };

    struct Connection {
        std::mutex mutex;
        Session rpc;
        AuthContext identity;
        Clock::time_point last_used = Clock::now();
        bool closed = false;
        std::size_t active_input_streams = 0;
        bool listening = false;
        std::condition_variable_any input_changed;
        std::map<Json, ReverseReply> reverse_inputs;
    };

    std::shared_ptr<const Server> server;
    HttpOptions options;
    std::optional<OAuthDiscovery> oauth;
    struct CachedIdentity {
        AuthContext identity;
        Clock::time_point verified_at;
    };
    mutable std::mutex validation_cache_mutex;
    mutable std::map<OAuthValidationCache::Fingerprint, CachedIdentity>
        validation_cache;
    std::mutex sessions_mutex;
    std::unordered_map<std::string, std::shared_ptr<Connection>> sessions;

    std::atomic_size_t in_flight{0};
    std::atomic_size_t subscription_requests{0};

    static bool acquire(std::atomic_size_t &counter, std::size_t limit) {
        auto active = counter.load(std::memory_order_relaxed);
        while (active < limit) {
            if (counter.compare_exchange_weak(active, active + 1,
                                              std::memory_order_relaxed)) {
                return true;
            }
        }
        return false;
    }

    std::shared_ptr<State> admit(httplib::Response &response,
                                 bool subscription = false) {
        const auto reserved = std::min(
            options.max_in_flight_requests,
            options.reserved_non_subscription_requests.value_or(
                options.max_in_flight_requests > 1 ? 1 : 0));
        if (subscription &&
            !acquire(subscription_requests, options.max_in_flight_requests - reserved)) {
            fail(response, httplib::StatusCode::ServiceUnavailable_503,
                 "MCP concurrent subscription request limit reached");
            return {};
        }
        if (!acquire(in_flight, options.max_in_flight_requests)) {
            if (subscription) {
                subscription_requests.fetch_sub(1, std::memory_order_relaxed);
            }
            fail(response, httplib::StatusCode::ServiceUnavailable_503,
                 "MCP concurrent request limit reached");
            return {};
        }
        return std::shared_ptr<State>(
            this, [owner = shared_from_this(), subscription](State *) {
                owner->in_flight.fetch_sub(1, std::memory_order_relaxed);
                if (subscription) {
                    owner->subscription_requests.fetch_sub(1, std::memory_order_relaxed);
                }
            });
    }

    bool subscription_identity_active(const AuthContext &identity) const {
        try {
            return !options.subscription_identity_active ||
                   options.subscription_identity_active(identity);
        } catch (...) {
            return false;
        }
    }

    std::size_t response_limit() const {
        return options.max_response_bytes.value_or(options.max_body_bytes);
    }

    bool common_headers(const httplib::Request &request,
                        httplib::Response &response) const {
        // Reject ambiguous security-sensitive headers, not merely the first
        // value.
        for (const auto *name :
             {"Host", "Origin", "Authorization", "Mcp-Session-Id"}) {
            if (request.get_header_value_count(name) > 1) {
                fail(response, httplib::StatusCode::BadRequest_400,
                     "duplicate security-sensitive header");
                return false;
            }
        }
        const auto peer = httplib::detail::canonical_ip(request.remote_addr);
        const bool loopback =
            peer == "::1" ||
            (peer.starts_with("127.") && httplib::detail::is_ip_address(peer));
        const auto host = lower(request.get_header_value("Host"));
        const auto port = ":" + std::to_string(request.local_port);
        const bool local_host = host == "localhost" || host == "127.0.0.1" ||
                                host == "[::1]" || host == "localhost" + port ||
                                host == "127.0.0.1" + port ||
                                host == "[::1]" + port;
        const bool allowed_host =
            options.allowed_hosts.empty()
                ? local_host
                : std::ranges::find(options.allowed_hosts, host) !=
                      options.allowed_hosts.end();
        if (!allowed_host || request.has_header("Forwarded") ||
            request.has_header("X-Forwarded-For") ||
            (options.access != HttpOptions::Access::Remote && !loopback) ||
            !httplib::detail::is_ip_address(peer) ||
            (options.tls == HttpOptions::TlsDeployment::trusted_proxy &&
             std::ranges::find(options.trusted_proxy_peers, peer) ==
                 options.trusted_proxy_peers.end())) {
            fail(response, httplib::StatusCode::Forbidden_403,
                 "HTTP deployment policy denied the request");
            return false;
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

    static bool cache_entry_is_current(const CachedIdentity &entry,
                                       const OAuthValidationCache &policy) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   Clock::now() - entry.verified_at) < policy.ttl &&
               *entry.identity.expires_at > std::chrono::system_clock::now();
    }

    std::optional<AuthContext>
    oauth_identity(const httplib::Request &request) const {
        const auto authorization = request.get_header_value("Authorization");
        const auto token = oauth_bearer_token(authorization);
        if (!token) {
            return std::nullopt;
        }
        if (!options.oauth_verify_token) {
            return options.authenticate(request);
        }
        const auto &policy = options.oauth_validation_cache;
        std::optional<OAuthValidationCache::Fingerprint> key;
        if (policy) {
            key = policy->fingerprint(*token);
            std::scoped_lock lock(validation_cache_mutex);
            const auto cached = validation_cache.find(*key);
            if (cached != validation_cache.end()) {
                if (cache_entry_is_current(cached->second, *policy)) {
                    return cached->second.identity;
                }
                validation_cache.erase(cached);
            }
        }
        const auto started = Clock::now();
        auto claims = options.oauth_verify_token(*token);
        const auto &resource = *options.oauth_resource;
        const auto now = std::chrono::system_clock::now();
        if (!claims || claims->identity.subject.empty() ||
            !claims->identity.expires_at ||
            *claims->identity.expires_at <= now ||
            (claims->not_before && *claims->not_before > now) ||
            std::ranges::find(resource.authorization_servers,
                              claims->identity.issuer) ==
                resource.authorization_servers.end() ||
            std::ranges::find(claims->audiences, resource.resource) ==
                claims->audiences.end() ||
            !std::ranges::all_of(claims->identity.scopes, valid_oauth_scope)) {
            return std::nullopt;
        }
        if (key) {
            CachedIdentity entry{claims->identity, started};
            std::scoped_lock lock(validation_cache_mutex);
            if (cache_entry_is_current(entry, *policy)) {
                const auto existing = validation_cache.find(*key);
                if (existing == validation_cache.end()) {
                    if (validation_cache.size() == policy->max_entries) {
                        const auto oldest = std::ranges::min_element(
                            validation_cache, {}, [](const auto &cached) {
                                return cached.second.verified_at;
                            });
                        validation_cache.erase(oldest);
                    }
                    validation_cache.emplace(*key, std::move(entry));
                } else if (existing->second.verified_at < started) {
                    existing->second = std::move(entry);
                }
            }
        }
        return std::move(claims->identity);
    }

    std::optional<AuthContext> authenticate(const httplib::Request &request,
                                            httplib::Response &response) const {
        if (!common_headers(request, response)) {
            return std::nullopt;
        }
        if (options.access == HttpOptions::Access::InsecureLocalDevelopment) {
            return AuthContext{};
        }
        try {
            auto identity =
                oauth ? oauth_identity(request) : options.authenticate(request);
            if (identity && !identity->issuer.empty() &&
                !identity->subject.empty() &&
                (!identity->expires_at ||
                 *identity->expires_at > std::chrono::system_clock::now())) {
                return identity;
            }
        } catch (...) {
            // Provider failures fail closed without disclosing credentials.
        }
        auto challenge = oauth ? oauth->challenge : "Bearer";
        if (oauth && !oauth->initial_scopes.empty()) {
            challenge += ", scope=\"" + oauth->initial_scopes + "\"";
        }
        if (oauth && request.has_header("Authorization")) {
            challenge += ", error=\"invalid_token\"";
        }
        response.set_header("WWW-Authenticate", std::move(challenge));
        fail(response, httplib::StatusCode::Unauthorized_401,
             "Authentication required");
        return std::nullopt;
    }

    void collect_expired_locked() {
        const auto now = Clock::now();
        std::erase_if(sessions, [&](auto &pair) {
            std::unique_lock lock(pair.second->mutex, std::try_to_lock);
            if (!lock.owns_lock()) {
                return false;
            }
            if (pair.second->closed ||
                (pair.second->active_input_streams == 0 &&
                 now - pair.second->last_used > options.session_ttl)) {
                pair.second->closed = true;
                server->close_legacy_subscriptions(pair.second->rpc);
                return true;
            }
            return false;
        });
    }

    static std::optional<Json> reverse_input(
        Connection &connection, const AuthContext &identity,
        const Server::NotificationSink &notify, std::string_view method,
        const Json &params, std::chrono::milliseconds timeout,
        std::stop_token stop) {
        const Json id = detail::random_id();
        {
            std::scoped_lock lock(connection.mutex);
            if (connection.closed || stop.stop_requested() ||
                !connection.reverse_inputs.try_emplace(
                    id, ReverseReply{.scopes = identity.scopes,
                                     .expires = identity.expires_at}).second) {
                return std::nullopt;
            }
        }
        bool sent = false;
        try {
            sent = notify({{"jsonrpc", "2.0"}, {"id", id}, {"method", method},
                           {"params", params}});
        } catch (...) {
            // The pending registration is removed below.
        }
        std::unique_lock lock(connection.mutex);
        auto pending = connection.reverse_inputs.find(id);
        const auto &reply = pending->second;
        if (sent && !reply.expired()) {
            const auto ready = [&] {
                return connection.closed || reply.ready || reply.expired();
            };
            if (reply.expires &&
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    *reply.expires - std::chrono::system_clock::now()) < timeout) {
                (void)connection.input_changed.wait_until(
                    lock, stop, *reply.expires, ready);
            } else {
                (void)connection.input_changed.wait_for(lock, stop, timeout, ready);
            }
        }
        const bool usable = !connection.closed && !stop.stop_requested() &&
                            !reply.expired();
        auto result = std::move(pending->second.result);
        connection.reverse_inputs.erase(pending);
        return usable ? std::move(result) : std::nullopt;
    }

    static void accept_reverse_reply(Connection &connection,
                                     const detail::protocol::Response &reply,
                                     const AuthContext &identity,
                                     httplib::Response &response) {
        namespace protocol = detail::protocol;
        std::scoped_lock lock(connection.mutex);
        const auto pending = connection.reverse_inputs.find(protocol::write_id(reply.id));
        if (connection.closed || pending == connection.reverse_inputs.end() ||
            pending->second.ready || pending->second.expired()) {
            fail(response, httplib::StatusCode::NotFound_404,
                 "MCP reverse request is not pending");
            return;
        }
        if (!detail::permits_scopes(&identity, pending->second.scopes)) {
            fail(response, httplib::StatusCode::Forbidden_403,
                 "Insufficient scope for the reverse response");
            return;
        }
        if (std::holds_alternative<protocol::InvalidResponse>(reply.payload)) {
            fail(response, httplib::StatusCode::BadRequest_400,
                 "Invalid MCP reverse response");
            return;
        }
        if (const auto *result =
                std::get_if<std::reference_wrapper<const Json>>(&reply.payload)) {
            pending->second.result = result->get();
        }
        pending->second.ready = true;
        connection.input_changed.notify_all();
        response.status = httplib::StatusCode::Accepted_202;
    }

    std::shared_ptr<Connection> lookup(const httplib::Request &request,
                                       httplib::Response &response,
                                       const AuthContext &identity) {
        const auto id = request.get_header_value("Mcp-Session-Id");
        if (id.empty()) {
            fail(response, httplib::StatusCode::BadRequest_400,
                 "Mcp-Session-Id is required after initialize");
            return {};
        }
        std::scoped_lock lock(sessions_mutex);
        collect_expired_locked();
        const auto found = sessions.find(id);
        if (found == sessions.end() ||
            found->second->identity.issuer != identity.issuer ||
            found->second->identity.subject != identity.subject) {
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

    void initialize(const Json &input, httplib::Response &response,
                    const AuthContext &identity) {
        auto connection = std::make_shared<Connection>();
        connection->identity = identity;
        server->prepare_legacy_subscriptions(connection->rpc);
        const auto reply =
            server->dispatch(connection->rpc, input, {}, &identity);
        if (!reply || !reply->contains("result") ||
            connection->rpc.phase != Session::Phase::initialized) {
            rpc_reply(response, reply, response_limit());
            return;
        }
        auto encoded = bounded_rpc(*reply, response_limit());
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
                      httplib::Response &response, const Json &input,
                      const AuthContext &identity) {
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
        const auto method_count = request.get_header_value_count("Mcp-Method");
        const bool compatible_legacy_method =
            method_count == 0 ||
            (method_count == 1 && version == protocol_version && method &&
             request.get_header_value("Mcp-Method") == *method);
        if ((body_version == nullptr) && compatible_legacy_method &&
            ((method == nullptr) || *method != "server/discover") &&
            (version.empty() || version == protocol_version)) {
            if (request.get_header_value_count("MCP-Protocol-Version") > 1) {
                fail(response, httplib::StatusCode::BadRequest_400,
                     "Duplicate MCP protocol version");
                return true;
            }
            return false;
        }

        const auto reject = [&](int code, std::string message) {
            const auto id = input.find("id");
            if (rpc_reply(response,
                          rpc_error(id != input.end() && protocol::read_id(*id)
                                        ? *id
                                        : Json(nullptr),
                                    code, std::move(message)),
                          response_limit())) {
                response.status = httplib::StatusCode::BadRequest_400;
            }
            return true;
        };
        if (!body_version) {
            return reject(
                protocol::error_code::invalid_params,
                "Modern requests require a protocol version in _meta");
        }

        const auto field = (method != nullptr)
                               ? detail::http_wire::name_field(*method)
                               : std::string_view{};
        const auto *name = protocol::read_string(fields, field);
        const auto header_name = request.get_header_value("Mcp-Name");
        const bool call =
            (method != nullptr) && *method == "tools/call" && (name != nullptr);
        const auto *schema =
            call ? server->tool_input_schema(*name, &identity) : nullptr;
        if (request.get_header_value_count("MCP-Protocol-Version") != 1 ||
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
            return reject(protocol::error_code::header_mismatch,
                          "Missing or inconsistent MCP request headers");
        }
        // A dynamically registered tool could appear between lookup and
        // dispatch. Only invoke handlers whose immutable descriptor was checked
        // above.
        if (call && (schema == nullptr) &&
            version == protocol_version_name(ProtocolVersion::v2026_07_28)) {
            return reject(protocol::error_code::invalid_params, "Unknown tool");
        }
        const bool subscription = *method == "subscriptions/listen";
        if (subscription && !subscription_identity_active(identity)) {
            fail(response, httplib::StatusCode::Forbidden_403,
                 "Subscription identity is no longer active");
            return true;
        }
        auto admission = admit(response, subscription);
        if (!admission) {
            return true;
        }
        if (subscription || requests_notifications(input, true)) {
            serve_stream(
                request, response, input, response_limit(), true,
                [admission = std::move(admission), server = server, input, identity,
                 authorize = options.authorize,
                 required_scopes = options.oauth_required_scopes](
                    std::stop_token stop, Server::NotificationSink notify) {
                    Session stateless{.can_listen = true};
                    const auto permits = [&](const Json &message) {
                        return (!authorize || authorize(identity, message)) &&
                               (!required_scopes ||
                                detail::permits_scopes(
                                    &identity, required_scopes(identity, message)));
                    };
                    if (admission->options.subscription_identity_active) {
                        stateless.subscription_identity_active = [&] {
                            return admission->subscription_identity_active(identity);
                        };
                    }
                    if (authorize || required_scopes) {
                        stateless.authorize_subscription = [&] {
                            return permits(input);
                        };
                        stateless.authorize_subscription_resource =
                            [&](std::string_view uri) {
                                return permits(
                                    {{"jsonrpc", "2.0"},
                                     {"id", input.at("id")},
                                     {"method", "resources/read"},
                                     {"params", {{"uri", uri},
                                                 {"_meta", input.at("params").at("_meta")}}}});
                            };
                    }
                    return StreamReply{server->dispatch(
                        stateless, input, stop, &identity, std::move(notify))};
                });
            return true;
        }
        Session stateless{.can_listen = true};
        std::optional<Json> reply;
        if (*method == "tools/call" || *method == "resources/read" ||
            *method == "prompts/get" || *method == "completion/complete") {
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
            reply = server->dispatch(stateless, input, cancelled.get_token(),
                                     &identity);
            if (cancelled.stop_requested()) {
                return true;
            }
        } else {
            reply = server->dispatch(stateless, input, {}, &identity);
        }
        modern_rpc_reply(response, reply, response_limit());
        return true;
    }

    void post(const httplib::Request &request, httplib::Response &response,
              const httplib::ContentReader &reader) {
        auto identity = authenticate(request, response);
        if (!identity) {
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
            input = parse_message(body, options.max_json_depth);
        } catch (const std::exception &) {
            if (rpc_reply(response,
                          rpc_error(nullptr, detail::protocol::error_code::parse_error,
                                    "Parse error"),
                          response_limit())) {
                response.status = httplib::StatusCode::BadRequest_400;
            }
            return;
        }
        try {
            if (options.authorize && !options.authorize(*identity, input)) {
                fail(response, httplib::StatusCode::Forbidden_403,
                     "Operation forbidden");
                return;
            }
            if (options.oauth_required_scopes) {
                const auto required =
                    options.oauth_required_scopes(*identity, input);
                const auto scopes = oauth_scope_list(required);
                if (!detail::permits_scopes(&*identity, required)) {
                    response.set_header(
                        "WWW-Authenticate",
                        oauth->challenge +
                            ", error=\"insufficient_scope\", scope=\"" +
                            scopes + "\"");
                    fail(response, httplib::StatusCode::Forbidden_403,
                         "Insufficient scope");
                    return;
                }
            }
        } catch (...) {
            fail(response, httplib::StatusCode::InternalServerError_500,
                 "Authorization provider failed");
            return;
        }
        if (serve_modern(request, response, input, *identity)) {
            return;
        }
        const bool init = input.is_object() && input.contains("method") &&
                          input.at("method").is_string() &&
                          input.at("method") == "initialize";
        if (init && !request.has_header("Mcp-Session-Id")) {
            if (const auto admission = admit(response)) {
                initialize(input, response, *identity);
            }
            return;
        }
        auto connection = lookup(request, response, *identity);
        if (!connection) {
            return;
        }
        bool log_stream = false;
        const auto envelope = detail::protocol::read_envelope(input);
        if (options.legacy_input_timeout.count() > 0) {
            if (const auto *reply = std::get_if<detail::protocol::Response>(&envelope)) {
                accept_reverse_reply(*connection, *reply, *identity, response);
                return;
            }
        }
        auto admission = admit(response);
        if (!admission) {
            return;
        }
        bool reverse_stream = false;
        if (const auto *call = std::get_if<detail::protocol::Request>(&envelope);
            call && detail::protocol::supports_input_required(call->operation.method)) {
            std::scoped_lock lock(connection->mutex);
            log_stream = connection->rpc.log_level.has_value();
            const auto &client = connection->rpc.legacy_client;
            const auto &caps = client ? client->capabilities
                                      : detail::protocol::empty_object();
            reverse_stream = options.legacy_input_timeout.count() > 0 &&
                call->operation.method == detail::protocol::Method::call_tool &&
                (caps.contains("elicitation") || caps.contains("sampling") ||
                 caps.contains("roots"));
        }
        if (!init && (requests_notifications(input) || log_stream || reverse_stream)) {
            serve_stream(
                request, response, input, response_limit(), false,
                [admission = std::move(admission), server = server, connection, input,
                 identity = *identity,
                 reverse_stream, timeout = options.legacy_input_timeout,
                 limit = options.max_legacy_input_streams](
                    std::stop_token stop, Server::NotificationSink notify) {
                    std::unique_lock lock(connection->mutex);
                    if (connection->closed) {
                        return StreamReply{.body = std::nullopt, .session_closed = true};
                    }
                    if (reverse_stream) {
                        if (connection->active_input_streams >= limit) {
                            return StreamReply{rpc_error(
                                input.at("id"), detail::protocol::error_code::internal_error,
                                "Legacy input stream limit reached")};
                        }
                        auto rpc = connection->rpc;
                        ++connection->active_input_streams;
                        lock.unlock();
                        struct ReleaseStream {
                            Connection &connection;
                            ~ReleaseStream() {
                                std::scoped_lock lock(connection.mutex);
                                --connection.active_input_streams;
                                connection.last_used = Clock::now();
                            }
                        } release{*connection};
                        rpc.legacy_input_exchange =
                            [&connection, &identity, &notify, timeout](
                                std::string_view method, const Json &params,
                                std::stop_token stop_token) {
                                return reverse_input(*connection, identity, notify,
                                                     method, params, timeout, stop_token);
                            };
                        return StreamReply{server->dispatch(rpc, input, stop,
                                                            &identity, notify)};
                    }
                    auto reply = server->dispatch(connection->rpc, input, stop,
                                                  &identity, std::move(notify));
                    connection->last_used = Clock::now();
                    return StreamReply{std::move(reply)};
                });
            return;
        }
        std::unique_lock lock(connection->mutex);
        if (connection->closed) {
            fail(response, httplib::StatusCode::NotFound_404,
                 "MCP session has ended");
            return;
        }
        if (const auto *note =
                std::get_if<detail::protocol::Notification>(&envelope);
            note && note->operation.method == detail::protocol::Method::initialized) {
            const bool ready = server->accept_initialized(connection->rpc, *note, &*identity);
            connection->last_used = Clock::now();
            lock.unlock();
            // The connection pins the immutable negotiated client and version.
            if (ready) {
                server->observe_initialized(connection->rpc);
            }
            response.status = httplib::StatusCode::Accepted_202;
            return;
        }
        // Missing version header can be inferred from this negotiated session.
        if (const auto *call = std::get_if<detail::protocol::Request>(&envelope);
            call && input.at("method") == "resources/subscribe" &&
            connection->rpc.legacy_subscriptions) {
            auto rpc = connection->rpc;
            rpc.authorize_subscription_resource = [&](std::string_view uri) {
                return may_read_subscription(*identity, uri);
            };
            rpc_reply(response, server->dispatch(rpc, input, {}, &*identity),
                      response_limit());
        } else {
            rpc_reply(response,
                      server->dispatch(connection->rpc, input, {}, &*identity),
                      response_limit());
        }
        connection->last_used = Clock::now();
    }

    bool may_read_subscription(const AuthContext &identity,
                               std::string_view uri) const {
        const Json read{{"jsonrpc", "2.0"}, {"id", 0},
                        {"method", "resources/read"}, {"params", {{"uri", uri}}}};
        return (!options.authorize || options.authorize(identity, read)) &&
               (!options.oauth_required_scopes ||
                detail::permits_scopes(
                    &identity, options.oauth_required_scopes(identity, read)));
    }

    void listen(const httplib::Request &request, httplib::Response &response,
                const std::shared_ptr<Connection> &connection,
                const AuthContext &identity) const {
        if (!subscription_identity_active(identity)) {
            fail(response, httplib::StatusCode::Forbidden_403,
                 "Subscription identity is no longer active");
            return;
        }
        std::unique_lock lock(connection->mutex);
        if (connection->closed) {
            fail(response, httplib::StatusCode::NotFound_404, "MCP session has ended");
            return;
        }
        if (!connection->rpc.legacy_subscriptions) {
            response.status = httplib::StatusCode::MethodNotAllowed_405;
            response.set_header("Allow", "POST, DELETE");
            return;
        }
        if (!accepts(request, "text/event-stream")) {
            fail(response, httplib::StatusCode::NotAcceptable_406,
                 "Accept must allow text/event-stream");
            return;
        }
        if (connection->rpc.phase != Session::Phase::ready ||
            connection->listening) {
            fail(response, httplib::StatusCode::Conflict_409,
                 "MCP session is not ready or already has a listener");
            return;
        }
        connection->listening = true;
        connection->last_used = Clock::now();
        lock.unlock();
        response.status = httplib::StatusCode::OK_200;
        response.set_header("Cache-Control", "no-store");
        response.set_chunked_content_provider(
            "text/event-stream",
            [server = server, connection, identity, state = shared_from_this(),
             disconnected = request.is_connection_closed](
                std::size_t offset, httplib::DataSink &sink) {
                constexpr std::string_view heartbeat_comment = ": mcp\n\n";
                const auto comment = state->response_limit() >= heartbeat_comment.size()
                                         ? heartbeat_comment : std::string_view("\n");
                if (offset == 0) {
                    return sink.write(comment.data(), comment.size());
                }
                const auto heartbeat = Clock::now() + std::chrono::seconds(1);
                while (!disconnected()) {
                    Json note;
                    bool overflow = false;
                    {
                        std::scoped_lock guard(connection->mutex);
                        if (connection->closed ||
                            Clock::now() - connection->last_used >
                                state->options.session_ttl ||
                            (identity.expires_at && *identity.expires_at <=
                                std::chrono::system_clock::now()) ||
                            !server->take_legacy_notification(connection->rpc,
                                                              note, &identity,
                                                              overflow)) {
                            if (overflow) {
                                return false;
                            }
                            break;
                        }
                    }
                    if ((!note.is_null() || Clock::now() >= heartbeat) &&
                        !state->subscription_identity_active(identity)) {
                        return false;
                    }
                    if (!note.is_null()) {
                        try {
                            if (state->may_read_subscription(
                                    identity, note.at("params").at("uri")
                                                  .get_ref<const std::string &>())) {
                                const auto frame =
                                    notification_frame(note, state->response_limit());
                                if (!frame) {
                                    break;
                                }
                                return sink.write(frame->data(), frame->size());
                            }
                        } catch (...) {
                            break;
                        }
                    }
                    if (Clock::now() >= heartbeat) {
                        return sink.write(comment.data(), comment.size());
                    }
                    std::unique_lock guard(connection->mutex);
                    connection->input_changed.wait_for(
                        guard, std::chrono::milliseconds(50),
                        [&] { return connection->closed; });
                }
                sink.done();
                return true;
            },
            [connection](bool) {
                std::scoped_lock guard(connection->mutex);
                connection->listening = false;
            });
    }

    void remove(const httplib::Request &request, httplib::Response &response) {
        auto identity = authenticate(request, response);
        if (!identity) {
            return;
        }
        auto connection = lookup(request, response, *identity);
        if (!connection) {
            return;
        }
        {
            std::scoped_lock lock(connection->mutex);
            connection->closed = true;
            server->close_legacy_subscriptions(connection->rpc);
        }
        connection->input_changed.notify_all();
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
        options.max_response_bytes == 0 || options.max_in_flight_requests == 0 ||
        options.max_json_depth == 0 ||
        options.legacy_input_timeout.count() < 0 ||
        (options.legacy_input_timeout.count() > 0 && !options.max_legacy_input_streams) ||
        options.session_ttl.count() <= 0) {
        throw std::invalid_argument("HTTP limits must be positive");
    }
    using Access = HttpOptions::Access;
    using Tls = HttpOptions::TlsDeployment;
    if ((options.access != Access::InsecureLocalDevelopment &&
         !options.authenticate && !options.oauth_verify_token) ||
        (options.access == Access::Remote &&
         (options.allowed_hosts.empty() || options.tls == Tls::none)) ||
        (options.tls == Tls::trusted_proxy &&
         (options.access != Access::Remote ||
          options.trusted_proxy_peers.empty()))) {
        throw std::invalid_argument("Incomplete MCP HTTP deployment policy");
    }
    for (auto &host : options.allowed_hosts) {
        if (!valid_host(host)) {
            throw std::invalid_argument("Invalid permitted HTTP Host");
        }
        host = lower(host);
    }
    for (auto &peer : options.trusted_proxy_peers) {
        if (!httplib::detail::is_ip_address(peer)) {
            throw std::invalid_argument("Invalid trusted proxy IP address");
        }
        peer = httplib::detail::canonical_ip(peer);
    }
    if (!options.session_id_generator) {
        options.session_id_generator = detail::random_id;
    }
    if (options.oauth_verify_token &&
        (!options.oauth_resource || options.authenticate)) {
        throw std::invalid_argument(
            "OAuth token verification requires metadata and a single "
            "authentication provider");
    }
    if (const auto &cache = options.oauth_validation_cache;
        cache && (!options.oauth_verify_token || !cache->fingerprint ||
                  cache->ttl.count() <= 0 || cache->max_entries == 0)) {
        throw std::invalid_argument("Invalid OAuth validation cache policy");
    }
    if (options.oauth_required_scopes && !options.oauth_resource) {
        throw std::invalid_argument(
            "OAuth scope challenges require resource metadata");
    }
    if (options.oauth_resource) {
        if (options.access == Access::InsecureLocalDevelopment ||
            options.tls == Tls::none) {
            throw std::invalid_argument(
                "OAuth metadata requires protected HTTPS deployment");
        }
        state_->oauth = oauth_discovery(*options.oauth_resource);
    }
    state_->server = std::move(server);
    state_->options = std::move(options);
}

void HttpTransport::mount(httplib::Server &http,
                          const std::string &path) const {
    if (state_->options.tls == HttpOptions::TlsDeployment::direct) {
#ifdef MCP_HTTP_MTLS
        const auto *tls = dynamic_cast<const httplib::SSLServer *>(&http);
        if (tls == nullptr || !tls->is_valid()) {
            throw std::invalid_argument(
                "Direct MCP TLS requires a valid HTTPS listener");
        }
#else
        throw std::invalid_argument(
            "Direct MCP TLS requires an OpenSSL-enabled HTTP build");
#endif
    }
    const auto route = route_pattern(path);
    if (state_->oauth) {
        if (state_->oauth->endpoint != "/" && path != state_->oauth->endpoint) {
            throw std::invalid_argument(
                "OAuth resource URL does not match the MCP mount path");
        }
        http.Get(route_pattern(state_->oauth->metadata_path),
                 [state = state_](const httplib::Request &request,
                                  httplib::Response &response) {
                     if (state->common_headers(request, response)) {
                         rpc_reply_body(response, state->oauth->document);
                     }
                 });
    }
    http.Post(route, [state = state_](const httplib::Request &request,
                                      httplib::Response &response,
                                      const httplib::ContentReader &reader) {
        state->post(request, response, reader);
    });
    http.Get(route, [state = state_](const httplib::Request &request,
                                     httplib::Response &response) {
        auto identity = state->authenticate(request, response);
        if (!identity) {
            return;
        }
        auto connection = state->lookup(request, response, *identity);
        if (!connection) {
            return;
        }
        state->listen(request, response, connection, *identity);
    });
    http.Delete(route, [state = state_](const httplib::Request &request,
                                        httplib::Response &response) {
        state->remove(request, response);
    });
    const auto unsupported = [state = state_](const httplib::Request &request,
                                              httplib::Response &response) {
        auto identity = state->authenticate(request, response);
        if (!identity) {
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
