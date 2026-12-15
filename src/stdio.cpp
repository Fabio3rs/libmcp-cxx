#include <mcp/protocol.hpp>
#include <mcp/server.hpp>
#include <mcp/stdio.hpp>
#include <mcp/types.hpp>

#include "bounded_json.hpp"
#include "protocol_messages.hpp"
#include "stdio_frame.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace mcp {
namespace {

using detail::read_frame;
using detail::validate_limits;

class StdioRequests : public std::enable_shared_from_this<StdioRequests> {
  public:
    StdioRequests(const Server &server, std::ostream &output, std::size_t limit,
                  std::size_t max_response_bytes, std::size_t max_in_flight_bytes,
                  StdioExecutor executor,
                  std::chrono::milliseconds legacy_input_timeout,
                  std::optional<AuthContext> identity, StdioAuthorization authorize,
                  StdioRequestObserver observer)
        : server_(server), output_(output), limit_(limit),
          max_response_bytes_(max_response_bytes),
          max_in_flight_bytes_(max_in_flight_bytes),
          executor_(std::move(executor)),
          legacy_input_timeout_(legacy_input_timeout),
          identity_(std::move(identity)), authorize_(std::move(authorize)),
          observer_(std::move(observer)) {}

    StdioRequests(const StdioRequests &) = delete;
    StdioRequests &operator=(const StdioRequests &) = delete;
    StdioRequests(StdioRequests &&) = delete;
    StdioRequests &operator=(StdioRequests &&) = delete;
    ~StdioRequests() { shutdown(); }

    int finish(int input_status) {
        shutdown();
        return output_failed_ ? 3 : input_status;
    }

    bool output_failed() const { return output_failed_; }

  private:
    void request_shutdown() {
        decltype(active_) pending;
        {
            std::scoped_lock lock(request_mutex_);
            closing_ = true;
            pending.swap(active_);
            in_flight_bytes_ = 0;
            queue_.clear();
        }
        changed_.notify_all();
        for (const auto &entry : pending) {
            entry.second->stop.request_stop();
            if (!entry.second->started) {
                observe({StdioRequestOutcome::cancelled, entry.second->bytes, 0});
            }
        }
    }

    void shutdown() {
        request_shutdown();
        pool_.clear();
        {
            std::unique_lock lock(request_mutex_);
            changed_.wait(lock, [this] { return host_workers_ == 0; });
        }
        if (failure_worker_.joinable()) {
            failure_worker_.join();
        }
    }

  public:
    bool write(const detail::protocol::SerializedResponse &encoded) {
        std::scoped_lock lock(output_mutex_);
        return write_locked(encoded);
    }

    std::optional<Json> dispatch(Session &session, const Json &message) {
        return dispatch_with_identity(
            session, message, {}, [this](const Json &note) { return notify(note); });
    }

    bool handle(const Session &session, Json &message, std::size_t bytes) {
        namespace protocol = detail::protocol;
        if (limit_ == 0U) {
            return false;
        }
        auto envelope = protocol::read_envelope(message);
        if (const auto *reply = std::get_if<protocol::Response>(&envelope)) {
            std::scoped_lock lock(request_mutex_);
            const auto waiting = reverse_.find(protocol::write_id(reply->id));
            if (waiting != reverse_.end() && !waiting->second->ready) {
                auto &request = *waiting->second;
                if (const auto *result =
                        std::get_if<std::reference_wrapper<const Json>>(&reply->payload)) {
                    request.result = result->get();
                }
                request.ready = true;
                request.changed.notify_one();
            }
            return true;
        }
        if (auto *note = std::get_if<protocol::Notification>(&envelope)) {
            if (note->operation.name != "notifications/cancelled") {
                return false;
            }
            const auto &params = note->operation.params;
            const auto id = params.find("requestId");
            if (id != params.end() && protocol::read_id(*id)) {
                std::shared_ptr<Request> request;
                bool queued_cancelled = false;
                {
                    std::scoped_lock lock(request_mutex_);
                    const auto active = active_.find(*id);
                    if (active != active_.end()) {
                        request = active->second;
                        request->cancelled = true;
                        if (!request->started) {
                            queued_cancelled = true;
                            std::erase(queue_, request);
                            forget_request(request->id);
                        }
                    }
                }
                if (request) {
                    request->stop.request_stop();
                    if (queued_cancelled) {
                        observe({StdioRequestOutcome::cancelled, request->bytes, 0});
                    }
                }
            }
            return true;
        }
        auto *call = std::get_if<protocol::Request>(&envelope);
        if (call == nullptr) {
            return false;
        }
        auto id = protocol::write_id(call->id);
        std::string error;
        int code = protocol::error_code::internal_error;
        std::shared_ptr<Request> scheduled;
        {
            std::scoped_lock lock(request_mutex_);
            if (closing_ || output_failed_) {
                return true;
            }
            if (active_.contains(id)) {
                code = protocol::error_code::invalid_request;
                error = "Request ID is already active";
            } else if (call->operation.method != protocol::Method::call_tool &&
                       call->operation.method !=
                           protocol::Method::read_resource &&
                       call->operation.method != protocol::Method::get_prompt &&
                       call->operation.method != protocol::Method::complete) {
                return false;
            } else if (active_.size() >= limit_) {
                error = "Concurrent request limit reached";
            } else if (bytes > max_in_flight_bytes_ - in_flight_bytes_) {
                error = "Concurrent request byte limit reached";
            } else {
                try {
                    if (!executor_ && pool_.size() <= active_.size()) {
                        pool_.emplace_back([this] { work(); });
                    }
                    auto request = std::make_shared<Request>(
                        id, session, std::move(message), bytes);
                    if (observer_) {
                        request->queued_at = std::chrono::steady_clock::now();
                    }
                    const auto entry =
                        active_.emplace(request->id, request).first;
                    in_flight_bytes_ += bytes;
                    if (executor_) {
                        scheduled = std::move(request);
                    } else {
                        try {
                            queue_.push_back(std::move(request));
                        } catch (...) {
                            in_flight_bytes_ -= bytes;
                            active_.erase(entry);
                            throw;
                        }
                        changed_.notify_one();
                        return true;
                    }
                } catch (const std::system_error &) {
                    error = "Could not start request worker";
                }
            }
        }
        if (scheduled) {
            if (submit(scheduled)) {
                return true;
            }
            error = "Stdio executor rejected the request";
        }
        const auto encoded = protocol::bounded_rpc(
            rpc_error(std::move(id), code, std::move(error)), max_response_bytes_);
        const bool written = write(encoded);
        observe({StdioRequestOutcome::rejected, bytes,
                 written ? encoded.text.size() : 0});
        return true;
    }

  private:
    void observe(StdioRequestObservation observation) const noexcept {
        if (observer_) {
            try {
                observer_(observation);
            } catch (...) {
                // Observability must not alter the protocol exchange.
            }
        }
    }

    bool write_locked(const detail::protocol::SerializedResponse &encoded) {
        if (output_failed_) {
            return false;
        }
        if (!encoded.text.empty()) {
            try {
                output_ << encoded.text << '\n' << std::flush;
                if (output_) {
                    return true;
                }
            } catch (...) {
                // A caller-owned stream can enable exceptions on write failure.
            }
        }
        {
            std::scoped_lock lock(request_mutex_);
            output_failed_ = true;
            if (!closing_ && !active_.empty()) {
                try {
                    // Stop callbacks can run application code. The failing writer
                    // may be inside a progress callback and holds output_mutex_.
                    failure_worker_ = std::jthread([this] { request_shutdown(); });
                } catch (const std::system_error &) {
                    // The reader will still request stop when it unblocks.
                }
            }
        }
        changed_.notify_all();
        return false;
    }

    struct Request {
        Request(Json request_id, const Session &connection, Json message, std::size_t size)
            : id(std::move(request_id)), session(connection),
              input(std::move(message)), bytes(size) {}
        Json id;
        Session session;
        Json input;
        std::size_t bytes;
        std::chrono::steady_clock::time_point queued_at;
        std::stop_source stop;
        bool cancelled = false;
        bool started = false;
    };

    // Caller holds request_mutex_. Shutdown may already have removed the entry.
    void forget_request(const Json &id) {
        if (const auto entry = active_.find(id); entry != active_.end()) {
            in_flight_bytes_ -= entry->second->bytes;
            active_.erase(entry);
        }
    }

    struct ReverseRequest {
        std::condition_variable changed;
        std::optional<Json> result;
        bool ready = false;
    };

    std::optional<Json> ask_client(Request &parent, std::string_view method,
                                   const Json &params, std::stop_token stop) {
        auto pending = std::make_shared<ReverseRequest>();
        Json id;
        {
            std::scoped_lock lock(request_mutex_);
            if (closing_ || parent.cancelled ||
                next_reverse_id_ == std::numeric_limits<std::uint64_t>::max()) {
                return std::nullopt;
            }
            id = "mcp-stdio-input-" + std::to_string(++next_reverse_id_);
            reverse_.emplace(id, pending);
        }
        bool sent = false;
        try {
            sent = notify({{"jsonrpc", "2.0"}, {"id", id},
                           {"method", method}, {"params", params}}, &parent);
        } catch (...) {
            // Erase the registration below even if serialization fails.
        }
        const std::stop_callback wake(stop, [&] {
            std::scoped_lock lock(request_mutex_);
            pending->changed.notify_one();
        });
        std::unique_lock lock(request_mutex_);
        if (sent) {
            pending->changed.wait_for(lock, legacy_input_timeout_, [&] {
                return pending->ready || stop.stop_requested();
            });
        }
        reverse_.erase(id);
        return stop.stop_requested() ? std::nullopt : std::move(pending->result);
    }

    bool notify(const Json &note, const Request *request = nullptr) {
        detail::protocol::SerializedResponse encoded;
        try {
            encoded.text = detail::protocol::bounded_json(note, max_response_bytes_);
        } catch (const detail::protocol::ResponseSizeLimit &) {
            return false;
        } catch (const Json::type_error &) {
            return false;
        }
        std::scoped_lock output_lock(output_mutex_);
        if (request) {
            std::scoped_lock lock(request_mutex_);
            if (closing_ || request->cancelled) {
                return false;
            }
        }
        return write_locked(encoded);
    }

    bool submit(const std::shared_ptr<Request> &request) {
        try {
            if (executor_([owner = weak_from_this(),
                           work = std::weak_ptr<Request>(request)] {
                    if (auto runtime = owner.lock()) {
                        if (auto entry = work.lock()) {
                            runtime->run_on_host(*entry);
                        }
                    }
                })) {
                return true;
            }
        } catch (...) {
            // Treat a failed submission as rejection unless it already started.
        }
        std::scoped_lock lock(request_mutex_);
        if (request->started || closing_) {
            return true;
        }
        forget_request(request->id);
        return false;
    }

    void run_on_host(Request &request) {
        {
            std::scoped_lock lock(request_mutex_);
            const auto entry = active_.find(request.id);
            if (closing_ || output_failed_ || request.started ||
                entry == active_.end() || entry->second.get() != &request) {
                return;
            }
            request.started = true;
            ++host_workers_;
        }
        struct Release {
            StdioRequests &runtime;
            ~Release() {
                {
                    std::scoped_lock lock(runtime.request_mutex_);
                    --runtime.host_workers_;
                }
                runtime.changed_.notify_all();
            }
        };
        const Release release{*this};
        process(request);
    }

    std::optional<Json> dispatch_with_identity(
        Session &session, const Json &message, std::stop_token stop,
        Server::NotificationSink notify) {
        namespace protocol = detail::protocol;
        const auto *identity = identity_ ? &*identity_ : nullptr;
        const bool expired = detail::identity_expired(identity);
        if (expired || authorize_) {
            const auto envelope = protocol::read_envelope(message);
            if (const auto *request = std::get_if<protocol::Request>(&envelope)) {
                const auto error = [&](int code, std::string text) {
                    return rpc_error(protocol::write_id(request->id), code,
                                     std::move(text));
                };
                if (expired) {
                    return error(-32000, "Stdio identity expired");
                }
                try {
                    if (!authorize_(identity, message)) {
                        return error(-32001, "Stdio operation forbidden");
                    }
                } catch (...) {
                    return error(protocol::error_code::internal_error,
                                 "Stdio authorization provider failed");
                }
            } else if (expired &&
                       std::holds_alternative<protocol::Notification>(envelope)) {
                return std::nullopt;
            }
        }
        return server_.dispatch(session, message, stop, identity,
                                std::move(notify));
    }

    void process(Request &request) {
        namespace protocol = detail::protocol;
        StdioRequestObservation observation{
            StdioRequestOutcome::completed, request.bytes, 0};
        if (observer_) {
            observation.queue_time = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - request.queued_at);
        }
        std::optional<Json> reply;
        try {
            if (legacy_input_timeout_.count() > 0 &&
                request.session.phase == Session::Phase::ready &&
                request.session.version == ProtocolVersion::v2025_11_25) {
                request.session.legacy_input_exchange =
                    [this, &request](std::string_view method, const Json &params,
                                     std::stop_token stop) {
                        return ask_client(request, method, params, stop);
                    };
            }
            reply = dispatch_with_identity(
                request.session, request.input, request.stop.get_token(),
                [this, &request](const Json &note) { return notify(note, &request); });
        } catch (...) {
            reply = rpc_error(request.id, protocol::error_code::internal_error,
                              "Could not process request");
        }
        {
            std::scoped_lock output_lock(output_mutex_);
            bool cancelled;
            {
                std::scoped_lock lock(request_mutex_);
                forget_request(request.id);
                cancelled = request.cancelled;
            }
            if (cancelled) {
                observation.outcome = StdioRequestOutcome::cancelled;
            } else if (reply) {
                const auto encoded = protocol::bounded_rpc(*reply, max_response_bytes_);
                if (write_locked(encoded)) {
                    observation.response_bytes = encoded.text.size();
                } else {
                    observation.outcome = StdioRequestOutcome::write_failed;
                }
            }
        }
        observe(observation);
    }

    void work() {
        for (;;) {
            std::shared_ptr<Request> request;
            {
                std::unique_lock lock(request_mutex_);
                changed_.wait(lock, [&] {
                    return closing_ || output_failed_ || !queue_.empty();
                });
                if (closing_ || output_failed_) {
                    return;
                }
                request = std::move(queue_.front());
                queue_.pop_front();
                request->started = true;
            }
            process(*request);
        }
    }

    const Server &server_;
    std::ostream &output_;
    std::size_t limit_;
    std::size_t max_response_bytes_;
    const std::size_t max_in_flight_bytes_;
    std::size_t in_flight_bytes_ = 0;
    StdioExecutor executor_;
    std::chrono::milliseconds legacy_input_timeout_;
    const std::optional<AuthContext> identity_;
    const StdioAuthorization authorize_;
    const StdioRequestObserver observer_;
    std::size_t host_workers_ = 0;
    std::mutex output_mutex_;
    std::atomic_bool output_failed_ = false;
    std::mutex request_mutex_;
    std::condition_variable changed_;
    std::map<Json, std::shared_ptr<Request>> active_;
    std::map<Json, std::shared_ptr<ReverseRequest>> reverse_;
    std::uint64_t next_reverse_id_ = 0;
    std::deque<std::shared_ptr<Request>> queue_;
    std::vector<std::jthread> pool_;
    std::jthread failure_worker_;
    bool closing_ = false;
};

} // namespace

int run_stdio(const Server &server, std::istream &input, std::ostream &output,
              StdioOptions options) {
    validate_limits(options);
    if (options.executor && options.max_concurrent_requests == 0) {
        throw std::invalid_argument(
            "A stdio executor requires a positive request limit");
    }
    if (options.legacy_input_timeout.count() < 0 ||
        (options.legacy_input_timeout.count() > 0 &&
         (!options.max_concurrent_requests || options.executor))) {
        throw std::invalid_argument(
            "Legacy stdio input requires the built-in request pool");
    }
    if (options.identity &&
        (options.identity->issuer.empty() || options.identity->subject.empty())) {
        throw std::invalid_argument("Stdio identity requires an issuer and subject");
    }
    const auto response_limit =
        options.max_response_bytes.value_or(options.max_message_bytes);
    if (response_limit == 0 || options.max_in_flight_bytes == 0) {
        throw std::invalid_argument("stdio response and concurrent input limits must be positive");
    }
    server.begin_serving();
    Session session;
    auto requests = std::make_shared<StdioRequests>(
        server, output, options.max_concurrent_requests,
        response_limit, options.max_in_flight_bytes, std::move(options.executor),
        options.legacy_input_timeout, std::move(options.identity),
        std::move(options.authorize), std::move(options.request_observer));
    for (;;) {
        if (requests->output_failed()) {
            return requests->finish(3);
        }
        const auto frame = read_frame(input, options.max_message_bytes);
        if (requests->output_failed()) {
            return requests->finish(3);
        }
        if (!frame.saw_byte) {
            return requests->finish(input.bad() ? 2 : 0);
        }
        const auto previous_session = session;
        std::optional<Json> response;
        if (frame.too_large) {
            response = rpc_error(nullptr,
                                 detail::protocol::error_code::invalid_request,
                                 "Message exceeds configured byte limit");
        } else {
            try {
                auto message =
                    parse_message(frame.line, options.max_json_depth);
                if (!requests->handle(session, message, frame.line.size())) {
                    response = requests->dispatch(session, message);
                }
            } catch (const ParseError &e) {
                response = rpc_error(nullptr,
                                     detail::protocol::error_code::parse_error,
                                     e.what());
            }
        }
        if (response) {
            const auto encoded =
                detail::protocol::bounded_rpc(*response, response_limit);
            if (encoded.fallback) {
                session = previous_session;
            }
            if (!requests->write(encoded)) {
                return requests->finish(3);
            }
        }
        if (input.eof()) {
            return requests->finish(0);
        }
        if (input.bad()) {
            return requests->finish(2);
        }
    }
}
int run_stdio(const Server &server, StdioOptions options) {
    return run_stdio(server, std::cin, std::cout, std::move(options));
}
} // namespace mcp
