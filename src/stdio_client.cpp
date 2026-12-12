#include <mcp/client.hpp>
#include <mcp/protocol.hpp>
#include <mcp/stdio.hpp>
#include <mcp/types.hpp>

#include "bounded_json.hpp"
#include "protocol_messages.hpp"
#include "stdio_frame.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>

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

using detail::read_frame;
using detail::validate_limits;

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
} // namespace mcp
