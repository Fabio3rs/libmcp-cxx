#include <mcp/client.hpp>
#include <mcp/protocol.hpp>
#include <mcp/server.hpp>
#include <mcp/stdio.hpp>
#include <mcp/types.hpp>

#include "protocol_messages.hpp"

#include <algorithm>
#include <array>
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

#ifndef _WIN32
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace mcp {
namespace {

void validate_limits(StdioOptions options) {
    if (options.max_message_bytes == 0 || options.max_json_depth == 0) {
        throw std::invalid_argument("stdio limits must be positive");
    }
}

struct Frame {
    std::string line;
    bool too_large = false;
    bool saw_byte = false;
};

Frame read_frame(std::istream &stream, std::size_t max_bytes) {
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
            frame.too_large = true; // Drain the remainder without allocating.
        }
    }
    stream.setstate(input.rdstate());
    return frame;
}

class StdioRequests {
  public:
    StdioRequests(const Server &server, std::ostream &output, std::size_t limit)
        : server_(server), output_(output), limit_(limit) {}

    StdioRequests(const StdioRequests &) = delete;
    StdioRequests &operator=(const StdioRequests &) = delete;
    StdioRequests(StdioRequests &&) = delete;
    StdioRequests &operator=(StdioRequests &&) = delete;
    ~StdioRequests() {
        decltype(active_) pending;
        {
            std::scoped_lock lock(request_mutex_);
            pending.swap(active_);
        }
        for (const auto &entry : pending) {
            entry.second->stop.request_stop();
        }
        for (auto &worker : pool_) {
            worker.request_stop();
        }
        pool_.clear();
    }

    bool write(const detail::protocol::SerializedResponse &encoded) {
        std::scoped_lock lock(output_mutex_);
        output_ << encoded.text << '\n' << std::flush;
        return static_cast<bool>(output_);
    }

    bool handle(Session session, Json &message) {
        namespace protocol = detail::protocol;
        if (limit_ == 0U) {
            return false;
        }
        auto envelope = protocol::read_envelope(message);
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
                    }
                }
                if (request) {
                    {
                        std::scoped_lock lock(output_mutex_);
                        request->cancelled = true;
                    }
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
        {
            std::scoped_lock lock(request_mutex_);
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
            } else {
                try {
                    if (pool_.size() <= active_.size()) {
                        pool_.emplace_back(
                            [this](std::stop_token stop) { work(stop); });
                    }
                    auto request = std::make_shared<Request>(
                        std::move(id), session, std::move(message));
                    const auto entry =
                        active_.emplace(request->id, request).first;
                    try {
                        queue_.push_back(std::move(request));
                    } catch (...) {
                        active_.erase(entry);
                        throw;
                    }
                    changed_.notify_one();
                    return true;
                } catch (const std::system_error &) {
                    error = "Could not start request worker";
                }
            }
        }
        write(protocol::serialize_response(
            rpc_error(std::move(id), code, std::move(error))));
        return true;
    }

  private:
    struct Request {
        Request(Json request_id, Session connection, Json message)
            : id(std::move(request_id)), session(connection),
              input(std::move(message)) {}
        Json id;
        Session session;
        Json input;
        std::stop_source stop;
        bool cancelled = false;
    };

    void work(std::stop_token worker_stop) {
        namespace protocol = detail::protocol;
        for (;;) {
            std::shared_ptr<Request> request;
            {
                std::unique_lock lock(request_mutex_);
                if (!changed_.wait(lock, worker_stop,
                                   [&] { return !queue_.empty(); })) {
                    return;
                }
                request = std::move(queue_.front());
                queue_.pop_front();
            }
            std::optional<Json> reply;
            try {
                reply = server_.dispatch(request->session, request->input,
                                         request->stop.get_token());
            } catch (const std::exception &) {
                reply =
                    rpc_error(request->id, protocol::error_code::internal_error,
                              "Could not process request");
            }
            std::scoped_lock output_lock(output_mutex_);
            {
                std::scoped_lock lock(request_mutex_);
                active_.erase(request->id);
            }
            if (reply && !request->cancelled) {
                const auto encoded = protocol::serialize_response(*reply);
                output_ << encoded.text << '\n' << std::flush;
            }
        }
    }

    const Server &server_;
    std::ostream &output_;
    std::size_t limit_;
    std::mutex output_mutex_;
    std::mutex request_mutex_;
    std::condition_variable_any changed_;
    std::map<Json, std::shared_ptr<Request>> active_;
    std::deque<std::shared_ptr<Request>> queue_;
    std::vector<std::jthread> pool_;
};

#ifndef _WIN32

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

struct DescriptorStream {
    int input;
    int output;
    StdioOptions options;
    std::mutex output_mutex;
    std::string pending;

    DescriptorStream(int input_fd, int output_fd, StdioOptions limits)
        : input(input_fd), output(output_fd), options(limits) {}

    void send(const Json &message,
              const ClientTransport::CallControl &control) {
        auto frame = message.dump();
        if (frame.size() > options.max_message_bytes) {
            throw ParseError("MCP stdio message exceeds configured byte limit");
        }
        frame.push_back('\n');
        std::scoped_lock lock(output_mutex);
        std::string_view remaining(frame);
        while (!remaining.empty()) {
            wait_fd(output, POLLOUT, control);
            const auto count = write_pipe(output, remaining);
            if (count > 0) {
                remaining.remove_prefix(static_cast<std::size_t>(count));
            } else if (count == 0 || (errno != EINTR && errno != EAGAIN &&
                                      errno != EWOULDBLOCK)) {
                throw std::system_error(count == 0 ? EIO : errno,
                                        std::generic_category(),
                                        "Writing MCP stdio");
            }
        }
    }

    std::optional<Json> receive(const ClientTransport::CallControl &control) {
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
            if (newline != std::string::npos) {
                auto result =
                    parse_message(std::string_view(pending).substr(0, newline),
                                  options.max_json_depth);
                pending.erase(0, newline + 1);
                return result;
            }
            wait_fd(input, POLLIN, control);
            const auto count = ::read(input, buffer.data(), buffer.size());
            if (count == 0) {
                if (!pending.empty()) {
                    throw ParseError("Incomplete MCP stdio frame");
                }
                return std::nullopt;
            }
            if (count > 0) {
                scanned = pending.size();
                pending.append(buffer.data(), static_cast<std::size_t>(count));
            } else if (errno != EINTR && errno != EAGAIN &&
                       errno != EWOULDBLOCK) {
                throw std::system_error(errno, std::generic_category(),
                                        "Reading MCP stdio");
            }
        }
    }
};
#endif

} // namespace

ClientTransport stdio_client_transport(std::istream &input,
                                       std::ostream &output,
                                       StdioOptions options) {
    validate_limits(options);
    if (options.discovery_timeout.count() <= 0) {
        throw std::invalid_argument("stdio discovery timeout must be positive");
    }
    return {
        .send =
            [&output, mutex = std::make_unique<std::mutex>()](
                const Json &value, std::optional<ProtocolVersion>) {
                std::scoped_lock lock(*mutex);
                output << value.dump() << '\n' << std::flush;
                if (!output) {
                    throw std::runtime_error(
                        "Could not write MCP stdio message");
                }
            },
        .receive = [&input, options] -> std::optional<Json> {
            const auto frame = read_frame(input, options.max_message_bytes);
            if (input.bad() || (input.fail() && !input.eof())) {
                throw std::runtime_error("Could not read MCP stdio message");
            }
            if (!frame.saw_byte) {
                return std::nullopt;
            }
            if (frame.too_large) {
                throw ParseError(
                    "MCP stdio message exceeds configured byte limit");
            }
            return parse_message(frame.line, options.max_json_depth);
        },
        .kind = ClientTransport::Kind::message_stream,
        .discovery_timeout = options.discovery_timeout,
    };
}

#ifndef _WIN32
ClientTransport stdio_client_transport(int input_fd, int output_fd,
                                       StdioOptions options) {
    validate_limits(options);
    const auto nonblocking = [](int descriptor) {
        const int flags = fcntl(descriptor, F_GETFL);
        struct stat info{};
        return flags >= 0 && (flags & O_NONBLOCK) != 0 &&
               ::fstat(descriptor, &info) == 0 &&
               (S_ISFIFO(info.st_mode) || S_ISSOCK(info.st_mode));
    };
    if (options.discovery_timeout.count() <= 0 || input_fd == output_fd ||
        !nonblocking(input_fd) || !nonblocking(output_fd)) {
        throw std::invalid_argument(
            "MCP stdio requires distinct nonblocking POSIX descriptors and a "
            "positive discovery timeout");
    }
    const auto stream =
        std::make_shared<DescriptorStream>(input_fd, output_fd, options);
    return {
        .send =
            [stream](const Json &message, std::optional<ProtocolVersion>) {
                stream->send(message, {});
            },
        .receive = [stream] { return stream->receive({}); },
        .discovery_timeout = options.discovery_timeout,
        .send_controlled =
            [stream](const Json &message, std::optional<ProtocolVersion>,
                     const ClientTransport::CallControl &control) {
                stream->send(message, control);
            },
        .receive_controlled =
            [stream](const ClientTransport::CallControl &control) {
                return stream->receive(control);
            },
    };
}
#endif

int run_stdio(const Server &server, std::istream &input, std::ostream &output,
              StdioOptions options) {
    validate_limits(options);
    server.begin_serving();
    Session session;
    StdioRequests requests(server, output, options.max_concurrent_requests);
    for (;;) {
        const auto frame = read_frame(input, options.max_message_bytes);
        if (!frame.saw_byte) {
            return input.bad() ? 2 : 0;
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
                if (!requests.handle(session, message)) {
                    response = server.dispatch(session, message);
                }
            } catch (const ParseError &e) {
                response = rpc_error(nullptr,
                                     detail::protocol::error_code::parse_error,
                                     e.what());
            }
        }
        if (response) {
            const auto encoded =
                detail::protocol::serialize_response(*response);
            if (encoded.fallback) {
                session = previous_session;
            }
            if (!requests.write(encoded)) {
                return 3;
            }
        }
        if (input.eof()) {
            return 0;
        }
        if (input.bad()) {
            return 2;
        }
    }
}
int run_stdio(const Server &server, StdioOptions options) {
    return run_stdio(server, std::cin, std::cout, options);
}
} // namespace mcp
