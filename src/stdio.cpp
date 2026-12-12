#include <mcp/client.hpp>
#include <mcp/protocol.hpp>
#include <mcp/server.hpp>
#include <mcp/stdio.hpp>
#include <mcp/types.hpp>

#include "bounded_json.hpp"
#include "protocol_messages.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winternl.h>

#include <bit>
#else
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace mcp {
namespace {

void validate_limits(const StdioOptions &options) {
    if (options.max_message_bytes == 0 || options.max_json_depth == 0) {
        throw std::invalid_argument("stdio limits must be positive");
    }
}

struct Frame {
    std::string line;
    bool too_large = false;
    bool saw_byte = false;
};

Frame read_frame(std::istream &stream, std::size_t max_bytes,
                 bool drain = true) {
    // Reading through a tied stream may flush the output concurrently with a
    // request worker or the discovery timer. Each writer flushes its own frame.
    std::istream input(stream.rdbuf());
    input.clear(stream.rdstate());
    Frame frame;
    char ch{};
    while (input.get(ch)) {
        frame.saw_byte = true;
        if (ch == '\n') {
            break;
        }
        if (frame.line.size() < max_bytes) {
            frame.line.push_back(ch);
        } else {
            frame.too_large = true;
            if (!drain) {
                break;
            }
        }
    }
    stream.setstate(input.rdstate());
    return frame;
}

class StdioRequests : public std::enable_shared_from_this<StdioRequests> {
  public:
    StdioRequests(const Server &server, std::ostream &output, std::size_t limit,
                  std::size_t max_response_bytes, std::size_t max_in_flight_bytes,
                  StdioExecutor executor,
                  std::chrono::milliseconds legacy_input_timeout,
                  std::optional<AuthContext> identity, StdioAuthorization authorize)
        : server_(server), output_(output), limit_(limit),
          max_response_bytes_(max_response_bytes),
          max_in_flight_bytes_(max_in_flight_bytes),
          executor_(std::move(executor)),
          legacy_input_timeout_(legacy_input_timeout),
          identity_(std::move(identity)), authorize_(std::move(authorize)) {}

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

    bool handle(Session session, Json &message, std::size_t bytes) {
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
                {
                    std::scoped_lock lock(request_mutex_);
                    const auto active = active_.find(*id);
                    if (active != active_.end()) {
                        request = active->second;
                        request->cancelled = true;
                        if (!request->started) {
                            std::erase(queue_, request);
                            forget_request(request->id);
                        }
                    }
                }
                if (request) {
                    request->stop.request_stop();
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
        write(protocol::bounded_rpc(
            rpc_error(std::move(id), code, std::move(error)), max_response_bytes_));
        return true;
    }

  private:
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
        Request(Json request_id, Session connection, Json message, std::size_t size)
            : id(std::move(request_id)), session(connection),
              input(std::move(message)), bytes(size) {}
        Json id;
        Session session;
        Json input;
        std::size_t bytes;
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
        if (request->started) {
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
        std::scoped_lock output_lock(output_mutex_);
        bool cancelled;
        {
            std::scoped_lock lock(request_mutex_);
            forget_request(request.id);
            cancelled = request.cancelled;
        }
        if (reply && !cancelled) {
            write_locked(protocol::bounded_rpc(*reply, max_response_bytes_));
        }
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

void check_control(const ClientTransport::CallControl &control) {
    if (control.stop_token.stop_requested()) {
        throw CallError(CallError::Kind::cancelled, "MCP stdio call cancelled");
    }
    if (control.deadline &&
        std::chrono::steady_clock::now() >= *control.deadline) {
        throw CallError(CallError::Kind::timeout,
                        "MCP stdio deadline exceeded");
    }
}

#ifndef _WIN32
using PipeHandle = int;

void wait_fd(int descriptor, short events,
             const ClientTransport::CallControl &control) {
    using namespace std::chrono;
    for (;;) {
        check_control(control);
        int delay = control.stop_token.stop_possible() ? 10 : -1;
        if (control.deadline) {
            const auto left =
                ceil<milliseconds>(*control.deadline - steady_clock::now());
            if (left.count() <= 0) {
                continue;
            }
            delay = static_cast<int>(std::min<long long>(
                left.count(),
                delay < 0 ? std::numeric_limits<int>::max() : delay));
        }
        pollfd descriptor_event{descriptor, events, 0};
        const auto count = ::poll(&descriptor_event, 1, delay);
        if (count > 0) {
            check_control(control);
            return;
        }
        if (count < 0 && errno != EINTR) {
            throw std::system_error(errno, std::generic_category(),
                                    "Polling MCP stdio");
        }
    }
}

ssize_t write_pipe(int descriptor, std::string_view bytes) {
    // Block SIGPIPE on this thread alone. Consume only the signal raised by
    // this write, leaving any previously pending signal to the caller.
    sigset_t pipe_signal{}, old_mask{}, pending{};
    sigemptyset(&pipe_signal);
    sigaddset(&pipe_signal, SIGPIPE);
    const int mask_error = pthread_sigmask(SIG_BLOCK, &pipe_signal, &old_mask);
    if (mask_error) {
        throw std::system_error(mask_error, std::generic_category(),
                                "Blocking SIGPIPE");
    }
    const bool can_consume =
        sigpending(&pending) == 0 && !sigismember(&pending, SIGPIPE);
    const auto count = ::write(descriptor, bytes.data(), bytes.size());
    const int write_error = errno;
    if (count < 0 && write_error == EPIPE && can_consume &&
        sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 1) {
        int signal{};
        (void)sigwait(&pipe_signal, &signal);
    }
    (void)pthread_sigmask(SIG_SETMASK, &old_mask, nullptr);
    errno = write_error;
    return count;
}

std::optional<std::size_t>
pipe_io(PipeHandle descriptor, char *data, std::size_t size, bool writing,
        const ClientTransport::CallControl &control) {
    wait_fd(descriptor, writing ? POLLOUT : POLLIN, control);
    const auto count = writing ? write_pipe(descriptor, {data, size})
                               : ::read(descriptor, data, size);
    if (count >= 0) {
        return static_cast<std::size_t>(count);
    }
    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
        return std::nullopt;
    }
    throw std::system_error(errno, std::generic_category(),
                            writing ? "Writing MCP stdio" : "Reading MCP stdio");
}
#else
using PipeHandle = HANDLE;

bool is_overlapped_pipe(HANDLE pipe) {
    if (!pipe || pipe == INVALID_HANDLE_VALUE ||
        GetFileType(pipe) != FILE_TYPE_PIPE) {
        return false;
    }
    using QueryFile = NTSTATUS(NTAPI *)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG,
                                       FILE_INFORMATION_CLASS);
    static const auto query = std::bit_cast<QueryFile>(GetProcAddress(
        GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationFile"));
    // FileModeInformation is not named in every Windows SDK header.
    constexpr auto file_mode_information =
        static_cast<FILE_INFORMATION_CLASS>(16);
    constexpr ULONG synchronous_io = 0x10 | 0x20;
    IO_STATUS_BLOCK status{};
    ULONG mode{};
    return query && query(pipe, &status, &mode, sizeof(mode),
                          file_mode_information) == 0 &&
           !(mode & synchronous_io);
}

std::optional<std::size_t>
pipe_io(PipeHandle pipe, char *data, std::size_t size, bool writing,
        const ClientTransport::CallControl &control) {
    using namespace std::chrono;
    check_control(control);
    const auto event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!event) {
        throw std::system_error(static_cast<int>(GetLastError()),
                                std::system_category(), "Creating MCP stdio event");
    }
    const std::unique_ptr<void, decltype(&CloseHandle)> event_owner(event,
                                                                    CloseHandle);
    OVERLAPPED operation{};
    operation.hEvent = event;
    DWORD transferred{};
    const auto length =
        static_cast<DWORD>(std::min<std::size_t>(size, MAXDWORD));
    const BOOL immediate =
        writing ? WriteFile(pipe, data, length, &transferred, &operation)
                : ReadFile(pipe, data, length, &transferred, &operation);
    DWORD error = immediate ? ERROR_SUCCESS : GetLastError();
    if (error == ERROR_IO_PENDING) {
        try {
            for (;;) {
                check_control(control);
                DWORD wait = control.stop_token.stop_possible() ? 10 : INFINITE;
                if (control.deadline) {
                    const auto left =
                        ceil<milliseconds>(*control.deadline - steady_clock::now());
                    wait = static_cast<DWORD>(std::clamp<milliseconds::rep>(
                        left.count(), 0, std::min<DWORD>(wait, INFINITE - 1)));
                }
                const auto status = WaitForSingleObject(event, wait);
                if (status == WAIT_OBJECT_0) {
                    error = GetOverlappedResult(pipe, &operation, &transferred,
                                                FALSE)
                                ? ERROR_SUCCESS : GetLastError();
                    break;
                }
                if (status != WAIT_TIMEOUT) {
                    throw std::system_error(static_cast<int>(GetLastError()),
                                            std::system_category(),
                                            "Waiting for MCP stdio pipe");
                }
            }
        } catch (...) {
            // Keep the operation, event and buffer alive until I/O completes.
            CancelIoEx(pipe, &operation);
            GetOverlappedResult(pipe, &operation, &transferred, TRUE);
            throw;
        }
    }
    if (error == ERROR_SUCCESS) {
        return transferred;
    }
    if (!writing && (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED ||
                     error == ERROR_HANDLE_EOF)) {
        return 0;
    }
    throw std::system_error(static_cast<int>(error), std::system_category(),
                            writing ? "Writing MCP stdio" : "Reading MCP stdio");
}
#endif

std::string encode_client_frame(const Json &message, std::size_t max_bytes) {
    try {
        auto frame = detail::protocol::bounded_json(message, max_bytes);
        frame.push_back('\n');
        return frame;
    } catch (const detail::protocol::ResponseSizeLimit &) {
        throw ParseError("MCP stdio message exceeds configured byte limit");
    }
}

struct DecodedFrame {
    Json message;
    std::size_t size;
};

struct DescriptorStream {
    PipeHandle input;
    PipeHandle output;
    StdioOptions options;
    std::mutex output_mutex;
    bool output_failed = false;
    std::string pending;

    DescriptorStream(PipeHandle input_fd, PipeHandle output_fd, StdioOptions limits)
        : input(input_fd), output(output_fd), options(limits) {}

    void send(const Json &message,
              const ClientTransport::CallControl &control,
              bool *write_started = nullptr) {
        auto frame = encode_client_frame(message, options.max_message_bytes);
        std::unique_lock lock(output_mutex, std::defer_lock);
        if (control.deadline || control.stop_token.stop_possible()) {
            using namespace std::chrono;
            while (!lock.try_lock()) {
                check_control(control);
                const auto next_check = steady_clock::now() + milliseconds(2);
                std::this_thread::sleep_until(
                    control.deadline ? std::min(next_check, *control.deadline)
                                     : next_check);
            }
        } else {
            lock.lock();
        }
        check_control(control);
        if (output_failed) {
            throw CallError(CallError::Kind::transport, "MCP stdio output failed");
        }
        if (write_started) {
            *write_started = true;
        }
        std::size_t written = 0;
        try {
            while (written < frame.size()) {
                const auto count = pipe_io(output, frame.data() + written,
                                           frame.size() - written, true, control);
                if (count) {
                    if (*count == 0) {
                        throw std::runtime_error("Writing MCP stdio made no progress");
                    }
                    written += *count;
                }
            }
        } catch (...) {
            // Record loss of framing before allowing the next writer in.
            output_failed = write_started != nullptr;
            throw;
        }
    }

    std::optional<DecodedFrame>
    read_frame(const ClientTransport::CallControl &control) {
        std::array<char, 4096> buffer{};
        std::size_t scanned = 0;
        for (;;) {
            check_control(control);
            const auto newline = pending.find('\n', scanned);
            const auto length =
                newline == std::string::npos ? pending.size() : newline;
            if (length > options.max_message_bytes) {
                throw ParseError(
                    "MCP stdio message exceeds configured byte limit");
            }
            if (length > control.remaining_response_bytes()) {
                throw CallError(CallError::Kind::response_too_large,
                                "MCP call response exceeds its byte budget");
            }
            if (newline != std::string::npos) {
                if (!control.consume_response_bytes(length)) {
                    throw CallError(CallError::Kind::response_too_large,
                                    "MCP call response exceeds its byte budget");
                }
                auto result =
                    parse_message(std::string_view(pending).substr(0, newline),
                                  options.max_json_depth);
                pending.erase(0, newline + 1);
                return DecodedFrame{std::move(result), length};
            }
            const auto count = pipe_io(input, buffer.data(), buffer.size(),
                                       false, control);
            if (!count) {
                continue;
            }
            if (*count == 0) {
                if (!pending.empty()) {
                    throw ParseError("Incomplete MCP stdio frame");
                }
                return std::nullopt;
            }
            scanned = pending.size();
            pending.append(buffer.data(), *count);
        }
    }

    std::optional<Json> receive(const ClientTransport::CallControl &control) {
        auto frame = read_frame(control);
        if (!frame) {
            return std::nullopt;
        }
        return std::move(frame->message);
    }
};

// Owned by the coordinator and its logical exchanges. One reader owns
// framing for the lifetime of the multiplexed connection.
class DescriptorMultiplexer {
  public:
    struct Inbox {
        std::optional<std::uint64_t> request;
        std::deque<DecodedFrame> frames;
    };

    explicit DescriptorMultiplexer(std::shared_ptr<DescriptorStream> stream)
        : stream_(std::move(stream)), reader_([this](std::stop_token stop) {
              try {
                  while (auto frame = stream_->read_frame({{}, stop})) {
                      dispatch(std::move(*frame));
                  }
                  finish({});
              } catch (...) {
                  finish(std::current_exception());
              }
          }) {}

    void send(Inbox &inbox, const Json &message,
              const ClientTransport::CallControl &control) {
        check_control(control);
        const auto id = numeric_id(message, "id");
        {
            std::scoped_lock lock(mutex_);
            if (closed_) {
                throw CallError(CallError::Kind::transport, "MCP stdio stream closed");
            }
            if (message.contains("method") && id) {
                if (inbox.request) {
                    requests_.erase(*inbox.request);
                }
                inbox.request = id;
                requests_.emplace(*id, &inbox);
            }
        }
        bool write_started = false;
        try {
            stream_->send(message, control, &write_started);
        } catch (...) {
            if (write_started) {
                // An interrupted write can leave a partial JSON frame.
                finish(std::current_exception());
                reader_.request_stop();
            } else {
                release(inbox);
            }
            throw;
        }
    }

    std::optional<Json> receive(Inbox &inbox,
                                const ClientTransport::CallControl &control) {
        std::stop_callback wake(control.stop_token, [this] {
            // Synchronize with the predicate-to-wait transition.
            std::scoped_lock lock(mutex_);
            changed_.notify_all();
        });
        std::unique_lock lock(mutex_);
        const auto ready = [&] {
            return closed_ || !inbox.frames.empty() || control.stop_token.stop_requested();
        };
        if (control.deadline) {
            changed_.wait_until(lock, *control.deadline, ready);
        } else {
            changed_.wait(lock, ready);
        }
        check_control(control);
        if (inbox.frames.empty()) {
            if (failure_) {
                std::rethrow_exception(failure_);
            }
            return std::nullopt;
        }
        auto frame = std::move(inbox.frames.front());
        inbox.frames.pop_front();
        queued_bytes_ -= frame.size;
        if (!control.consume_response_bytes(frame.size)) {
            throw CallError(CallError::Kind::response_too_large,
                            "MCP call response exceeds its byte budget");
        }
        return std::move(frame.message);
    }

    void release(Inbox &inbox) {
        std::scoped_lock lock(mutex_);
        if (inbox.request) {
            requests_.erase(*inbox.request);
            inbox.request.reset();
        }
        for (const auto &frame : inbox.frames) {
            queued_bytes_ -= frame.size;
        }
        inbox.frames.clear();
    }

    void close() {
        reader_.request_stop();
        if (reader_.joinable()) {
            reader_.join();
        }
    }

  private:
    static std::optional<std::uint64_t> numeric_id(const Json &object,
                                                   std::string_view key) {
        const auto id = object.find(key);
        if (id == object.end() || !id->is_number_integer() || *id < 0) {
            return std::nullopt;
        }
        return id->get<std::uint64_t>();
    }

    void dispatch(DecodedFrame frame) {
        const auto &message = frame.message;
        const auto method = message.find("method");
        const auto params = message.find("params");
        const bool response = method == message.end();
        std::optional<std::uint64_t> id;
        if (response) {
            id = numeric_id(message, "id");
            if (!id) {
                return;
            }
        } else if (*method == "notifications/progress" && params != message.end()) {
            id = numeric_id(*params, "progressToken");
        }

        std::scoped_lock lock(mutex_);
        if (closed_) {
            return;
        }
        auto target = id ? requests_.find(*id) : requests_.end();
        if (!id && requests_.size() == 1) {
            target = requests_.begin();
        }
        if (target == requests_.end()) {
            return; // A late reply or an uncorrelated notification.
        }
        if (frame.size > stream_->options.max_in_flight_bytes - queued_bytes_) {
            throw CallError(CallError::Kind::response_too_large,
                            "MCP stdio receive queue exceeds its byte limit");
        }
        auto &inbox = *target->second;
        inbox.frames.push_back(std::move(frame));
        queued_bytes_ += inbox.frames.back().size;
        if (response) {
            inbox.request.reset();
            requests_.erase(target);
        }
        changed_.notify_all();
    }

    void finish(std::exception_ptr failure) {
        {
            std::scoped_lock lock(mutex_);
            if (!closed_) {
                closed_ = true;
                failure_ = std::move(failure);
            }
        }
        changed_.notify_all();
    }

    std::shared_ptr<DescriptorStream> stream_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::map<std::uint64_t, Inbox *> requests_;
    std::exception_ptr failure_;
    std::size_t queued_bytes_ = 0;
    bool closed_ = false;
    std::jthread reader_;
};

struct DescriptorExchange {
    std::shared_ptr<DescriptorStream> stream;
    std::shared_ptr<DescriptorMultiplexer> multiplexer;
    DescriptorMultiplexer::Inbox inbox;

    ~DescriptorExchange() {
        if (multiplexer) {
            multiplexer->release(inbox);
        }
    }

    ClientTransport transport(const std::shared_ptr<DescriptorExchange> &self) {
        return {
            .send = [self](const Json &message, std::optional<ProtocolVersion>) {
                self->send(message, {});
            },
            .receive = [self] { return self->receive({}); },
            .discovery_timeout = stream->options.discovery_timeout,
            .send_controlled = [self](const Json &message, std::optional<ProtocolVersion>,
                                      const ClientTransport::CallControl &control) {
                self->send(message, control);
            },
            .receive_controlled = [self](const ClientTransport::CallControl &control) {
                return self->receive(control);
            },
            .accounts_response_bytes = true,
        };
    }

    void send(const Json &message, const ClientTransport::CallControl &control) {
        if (multiplexer) {
            multiplexer->send(inbox, message, control);
        } else {
            stream->send(message, control);
        }
    }

    std::optional<Json> receive(const ClientTransport::CallControl &control) {
        return multiplexer ? multiplexer->receive(inbox, control)
                           : stream->receive(control);
    }
};

} // namespace

ClientTransport stdio_client_transport(std::istream &input,
                                       std::ostream &output,
                                       StdioOptions options) {
    if (options.max_parallel_client_requests != 0) {
        throw std::invalid_argument(
            "Parallel MCP stdio calls require a descriptor-backed connection");
    }
    validate_limits(options);
    if (options.discovery_timeout.count() <= 0) {
        throw std::invalid_argument("stdio discovery timeout must be positive");
    }
    const auto receive = [&input, options](
                             const ClientTransport::CallControl &control)
        -> std::optional<Json> {
        const auto budget = control.remaining_response_bytes();
        const auto frame = read_frame(input, std::min(options.max_message_bytes, budget),
                                      !control.response_budget);
        if (input.bad() || (input.fail() && !input.eof())) {
            throw std::runtime_error("Could not read MCP stdio message");
        }
        if (!frame.saw_byte) {
            return std::nullopt;
        }
        if ((frame.too_large && budget <= options.max_message_bytes) ||
            !control.consume_response_bytes(frame.line.size())) {
            throw CallError(CallError::Kind::response_too_large,
                            "MCP call response exceeds its byte budget");
        }
        if (frame.too_large) {
            throw ParseError(
                "MCP stdio message exceeds configured byte limit");
        }
        return parse_message(frame.line, options.max_json_depth);
    };
    return {
        .send =
            [&output, limit = options.max_message_bytes,
             mutex = std::make_unique<std::mutex>()](
                const Json &value, std::optional<ProtocolVersion>) {
                const auto frame = encode_client_frame(value, limit);
                std::scoped_lock lock(*mutex);
                output << frame << std::flush;
                if (!output) {
                    throw std::runtime_error(
                        "Could not write MCP stdio message");
                }
            },
        .receive = [receive] { return receive({}); },
        .kind = ClientTransport::Kind::message_stream,
        .discovery_timeout = options.discovery_timeout,
        .receive_controlled = receive,
        .accounts_response_bytes = true,
    };
}

#ifdef _WIN32
ClientTransport stdio_client_transport(void *input_pipe, void *output_pipe,
                                       StdioOptions options) {
    if (!is_overlapped_pipe(input_pipe) || !is_overlapped_pipe(output_pipe)) {
        throw std::invalid_argument(
            "MCP stdio requires Windows pipe handles opened for overlapped I/O");
    }
#else
ClientTransport stdio_client_transport(int input_pipe, int output_pipe,
                                       StdioOptions options) {
    const auto nonblocking = [](int descriptor) {
        const int flags = fcntl(descriptor, F_GETFL);
        struct stat info{};
        return flags >= 0 && (flags & O_NONBLOCK) != 0 &&
               ::fstat(descriptor, &info) == 0 &&
               (S_ISFIFO(info.st_mode) || S_ISSOCK(info.st_mode));
    };
    if (!nonblocking(input_pipe) || !nonblocking(output_pipe)) {
        throw std::invalid_argument(
            "MCP stdio requires nonblocking POSIX pipe or socket descriptors");
    }
#endif
    validate_limits(options);
    if (input_pipe == output_pipe || options.discovery_timeout.count() <= 0) {
        throw std::invalid_argument(
            "MCP stdio requires distinct handles and a positive discovery timeout");
    }
    auto exchange = std::make_shared<DescriptorExchange>();
    exchange->stream = std::make_shared<DescriptorStream>(input_pipe, output_pipe, options);
    auto result = exchange->transport(exchange);
    if (options.max_parallel_client_requests != 0) {
        if (options.max_in_flight_bytes == 0) {
            throw std::invalid_argument("MCP stdio receive queue limit must be positive");
        }
        result.max_async_requests = options.max_parallel_client_requests;
        result.fork_exchange = [exchange] {
            if (!exchange->multiplexer) {
                exchange->multiplexer =
                    std::make_shared<DescriptorMultiplexer>(exchange->stream);
            }
            auto child = std::make_shared<DescriptorExchange>();
            child->stream = exchange->stream;
            child->multiplexer = exchange->multiplexer;
            return child->transport(child);
        };
        result.close_exchange = [exchange](const ClientTransport::CallControl &) {
            if (exchange->multiplexer) {
                exchange->multiplexer->close();
            }
        };
    }
    return result;
}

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
        std::move(options.authorize));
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
