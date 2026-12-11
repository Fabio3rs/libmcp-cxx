#include <mcp/client.hpp>
#include <mcp/protocol.hpp>
#include <mcp/server.hpp>
#include <mcp/stdio.hpp>
#include <mcp/types.hpp>

#include "protocol_messages.hpp"

#include <atomic>
#include <cstddef>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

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
        for (auto &[id, worker] : workers_) {
            worker.thread.request_stop();
        }
        workers_.clear();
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
        std::erase_if(workers_, [](const auto &pair) {
            return pair.second.finished.load();
        });
        auto envelope = protocol::read_envelope(message);
        if (auto *note = std::get_if<protocol::Notification>(&envelope)) {
            if (note->operation.name != "notifications/cancelled") {
                return false;
            }
            const auto &params = note->operation.params;
            const auto id = params.find("requestId");
            if (id != params.end() && protocol::read_id(*id)) {
                const auto active = workers_.find(*id);
                if (active != workers_.end()) {
                    {
                        std::scoped_lock lock(output_mutex_);
                        active->second.cancelled = true;
                    }
                    active->second.thread.request_stop();
                }
            }
            return true;
        }
        auto *call = std::get_if<protocol::Request>(&envelope);
        if (call == nullptr) {
            return false;
        }
        auto id = protocol::write_id(call->id);
        if (workers_.contains(id)) {
            write(protocol::serialize_response(
                rpc_error(id, detail::protocol::error_code::invalid_request,
                          "Request ID is already active")));
            return true;
        }
        if (call->operation.method != protocol::Method::call_tool &&
            call->operation.method != protocol::Method::read_resource &&
            call->operation.method != protocol::Method::get_prompt) {
            return false;
        }
        if (workers_.size() >= limit_) {
            write(protocol::serialize_response(
                rpc_error(id, detail::protocol::error_code::internal_error,
                          "Concurrent request limit reached")));
            return true;
        }
        auto worker = workers_.try_emplace(id).first;
        try {
            worker->second.thread =
                std::jthread([this, &state = worker->second, session,
                              request = std::move(message),
                              id](std::stop_token stop) mutable {
                    std::optional<Json> reply;
                    try {
                        reply =
                            server_.dispatch(session, request, std::move(stop));
                    } catch (const std::exception &) {
                        reply = rpc_error(
                            id, detail::protocol::error_code::internal_error,
                            "Could not process request");
                    }
                    if (reply) {
                        const auto encoded =
                            protocol::serialize_response(*reply);
                        std::scoped_lock lock(output_mutex_);
                        if (!state.cancelled) {
                            output_ << encoded.text << '\n' << std::flush;
                        }
                    }
                    state.finished.store(true);
                });
        } catch (const std::system_error &) {
            workers_.erase(worker);
            write(protocol::serialize_response(
                rpc_error(id, detail::protocol::error_code::internal_error,
                          "Could not start request worker")));
        }
        return true;
    }

  private:
    struct Worker {
        std::atomic<bool> finished = false;
        bool cancelled = false;
        std::jthread thread;
    };
    const Server &server_;
    std::ostream &output_;
    std::size_t limit_;
    std::mutex output_mutex_;
    std::map<Json, Worker> workers_;
};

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
