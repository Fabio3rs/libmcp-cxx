#pragma once
#include <chrono>
#include <cstddef>
#include <functional>
#include <iosfwd>
#include <optional>
#include <mcp/api.hpp>
#include <mcp/client.hpp>
#include <mcp/server.hpp>

namespace mcp {
// Accept a request by taking ownership of its work and returning true.
// A rejected submission must leave the work uninvoked. Accepted work can
// be run inline or scheduled once by the host.
using StdioExecutor = std::function<bool(std::function<void()>)>;
using StdioAuthorization = std::function<bool(const AuthContext *, const Json &)>;

enum class StdioRequestOutcome { completed, rejected, cancelled, write_failed };

struct StdioRequestObservation {
    StdioRequestOutcome outcome;
    std::size_t input_bytes;
    std::size_t response_bytes;
    std::optional<std::chrono::nanoseconds> queue_time{};
};

using StdioRequestObserver = std::function<void(const StdioRequestObservation &)>;

struct StdioOptions {
    // Per-message limit for incoming JSON and outgoing client JSON, excluding LF.
    std::size_t max_message_bytes = detail::default_message_bytes;
    std::size_t max_json_depth = detail::default_json_depth;
    // Nonzero lets tools/call and resources/read run concurrently while the
    // reader handles cancellations. Workers are created on demand and reused.
    std::size_t max_concurrent_requests = 0;
    std::chrono::milliseconds discovery_timeout{std::chrono::seconds(3)};
    StdioExecutor executor{};
    // Positive timeout enables requests back to a legacy stdio client.
    // Requires the built-in worker pool with max_concurrent_requests > 0.
    std::chrono::milliseconds legacy_input_timeout{};
    // Optional identity authenticated by the host before starting the server.
    std::optional<AuthContext> identity{};
    // Optional request policy. With concurrent dispatch, it can run on
    // multiple threads. A null identity represents an anonymous stream.
    StdioAuthorization authorize{};
    // Server output limit per JSON message, excluding the terminating newline.
    // Defaults to max_message_bytes.
    std::optional<std::size_t> max_response_bytes{};
    // Cumulative input-frame bytes for admitted concurrent requests.
    std::size_t max_in_flight_bytes = 16 * detail::default_message_bytes;
    // Opt in to concurrent client calls on one descriptor-backed connection.
    std::size_t max_parallel_client_requests = 0;
    // Concurrent server requests only. Invoked inline and potentially concurrently.
    StdioRequestObserver request_observer{};
};

template <class Modifier>
concept StdioModifier = ConfigurationModifier<Modifier, StdioOptions>;

namespace stdio_args {

struct ObserveRequests {
    StdioRequestObserver value;
    void operator()(StdioOptions &options) const & { options.request_observer = value; }
    void operator()(StdioOptions &options) && {
        options.request_observer = std::move(value);
    }
};

struct Executor {
    StdioExecutor value;
    void operator()(StdioOptions &options) const & { options.executor = value; }
    void operator()(StdioOptions &options) && {
        options.executor = std::move(value);
    }
};

struct Authorize {
    StdioAuthorization value;
    void operator()(StdioOptions &options) const & { options.authorize = value; }
    void operator()(StdioOptions &options) && {
        options.authorize = std::move(value);
    }
};

struct Identity {
    AuthContext value;
    void operator()(StdioOptions &options) const & { options.identity = value; }
    void operator()(StdioOptions &options) && {
        options.identity = std::move(value);
    }
};

struct MaxMessageBytes {
    std::size_t value;
    void operator()(StdioOptions &options) const {
        options.max_message_bytes = value;
    }
};

struct MaxResponseBytes {
    std::size_t value;
    void operator()(StdioOptions &options) const {
        options.max_response_bytes = value;
    }
};

struct MaxJsonDepth {
    std::size_t value;
    void operator()(StdioOptions &options) const {
        options.max_json_depth = value;
    }
};

struct MaxInFlightBytes {
    std::size_t value;
    void operator()(StdioOptions &options) const {
        options.max_in_flight_bytes = value;
    }
};

struct MaxConcurrentRequests {
    std::size_t value;
    void operator()(StdioOptions &options) const {
        options.max_concurrent_requests = value;
    }
};

struct MaxParallelClientRequests {
    std::size_t value;
    void operator()(StdioOptions &options) const {
        options.max_parallel_client_requests = value;
    }
};

struct DiscoveryTimeout {
    std::chrono::milliseconds value;
    void operator()(StdioOptions &options) const {
        options.discovery_timeout = value;
    }
};

struct LegacyInputTimeout {
    std::chrono::milliseconds value;
    void operator()(StdioOptions &options) const {
        options.legacy_input_timeout = value;
    }
};

} // namespace stdio_args

// Streams must outlive the transport. The caller owns process startup and
// pipes.
MCP_STDIO_API ClientTransport stdio_client_transport(
    std::istream &input MCP_LIFETIME_BOUND,
    std::ostream &output MCP_LIFETIME_BOUND, StdioOptions options = {});
#ifdef _WIN32
// Borrow distinct Windows byte-mode named pipe HANDLEs created with
// FILE_FLAG_OVERLAPPED. The caller keeps them open and exclusively available.
MCP_STDIO_API ClientTransport stdio_client_transport(void *input_pipe,
                                                     void *output_pipe,
                                                     StdioOptions options = {});
#else
// Borrow distinct nonblocking POSIX pipe or socket descriptors. The caller
// retains ownership and must not use them concurrently with the adapter.
MCP_STDIO_API ClientTransport stdio_client_transport(int input_fd,
                                                     int output_fd,
                                                     StdioOptions options = {});
#endif
// Returns 3 on a reply write failure, including replies sent by workers.
// A caller-owned blocking input stream must unblock before the reader can exit.
MCP_STDIO_API int run_stdio(const Server &server, std::istream &input,
                            std::ostream &output, StdioOptions options = {});
MCP_STDIO_API int run_stdio(const Server &server, StdioOptions options = {});

template <StdioModifier... Modifiers>
    requires(sizeof...(Modifiers) > 0)
ClientTransport stdio_client_transport(std::istream &input MCP_LIFETIME_BOUND,
                                       std::ostream &output MCP_LIFETIME_BOUND,
                                       Modifiers &&...modifiers) {
    return stdio_client_transport(input, output,
                                  detail::compose_configuration<StdioOptions>(
                                      std::forward<Modifiers>(modifiers)...));
}

template <StdioModifier... Modifiers>
    requires(sizeof...(Modifiers) > 0)
#ifdef _WIN32
ClientTransport stdio_client_transport(void *input_fd, void *output_fd,
                                       Modifiers &&...modifiers) {
#else
ClientTransport stdio_client_transport(int input_fd, int output_fd,
                                       Modifiers &&...modifiers) {
#endif
    return stdio_client_transport(input_fd, output_fd,
                                  detail::compose_configuration<StdioOptions>(
                                      std::forward<Modifiers>(modifiers)...));
}

template <StdioModifier... Modifiers>
    requires(sizeof...(Modifiers) > 0)
int run_stdio(const Server &server, std::istream &input, std::ostream &output,
              Modifiers &&...modifiers) {
    return run_stdio(server, input, output,
                     detail::compose_configuration<StdioOptions>(
                         std::forward<Modifiers>(modifiers)...));
}

template <StdioModifier... Modifiers>
    requires(sizeof...(Modifiers) > 0)
int run_stdio(const Server &server, Modifiers &&...modifiers) {
    return run_stdio(server, detail::compose_configuration<StdioOptions>(
                                 std::forward<Modifiers>(modifiers)...));
}
} // namespace mcp
