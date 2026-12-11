#pragma once

#include <mcp/api.hpp>
#include <mcp/detail/move_only_function.hpp>
#include <mcp/protocol.hpp>
#include <mcp/tool.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mcp {

struct CallOptions {
    std::optional<std::chrono::milliseconds> timeout;
    std::stop_token stop_token{};
};

// Synchronous message transport. Implementations own framing and timeouts.
// receive returns nullopt at EOF. The version is absent before negotiation.
struct ClientTransport {
    struct CallControl {
        std::optional<std::chrono::steady_clock::time_point> deadline;
        std::stop_token stop_token;
    };
    enum class Kind : unsigned char { message_stream, streamable_http };
    detail::move_only_function<void(const Json &,
                                    std::optional<ProtocolVersion>)>
        send;
    detail::move_only_function<std::optional<Json>()> receive;
    Kind kind = Kind::message_stream;
    // A positive deadline enables a legacy handshake on silence. Such streams
    // must support sending a frame while the calling thread waits for input.
    std::chrono::milliseconds discovery_timeout{};
    // Transports that mirror schema annotations can request a tool lookup
    // before its first invocation. list_tools populates their descriptor cache.
    detail::move_only_function<bool(std::string_view)> needs_tool_schema{};
    // Interruptible I/O. For transports with synchronous exchange submission,
    // send_controlled includes receiving the reply. Stream transports supply
    // both hooks; interruption retires the stream to avoid stale responses.
    detail::move_only_function<void(
        const Json &, std::optional<ProtocolVersion>, const CallControl &)>
        send_controlled{};
    detail::move_only_function<std::optional<Json>(const CallControl &)>
        receive_controlled{};
    std::function<ClientTransport()> fork_exchange{};
    detail::move_only_function<void(const CallControl &)> close_exchange{};
    std::size_t max_async_requests = 0;
};

class MCP_CORE_API CallError : public std::runtime_error {
  public:
    enum class Kind {
        transport,
        protocol,
        rpc,
        tool,
        invalid_result,
        binding,
        legacy_endpoint,
        cancelled,
        timeout,
    };
    CallError(Kind kind, std::string message,
              std::optional<std::int64_t> code = {}, Json data = nullptr);

    [[nodiscard]] Kind kind() const noexcept { return kind_; }
    [[nodiscard]] std::optional<std::int64_t> code() const noexcept {
        return code_;
    }
    [[nodiscard]] const Json &data() const noexcept MCP_LIFETIME_BOUND {
        return data_;
    }

  private:
    Kind kind_;
    std::optional<std::int64_t> code_;
    Json data_;
};

struct RemoteTool {
    std::string name;
    Json descriptor;
};

struct ToolListPage {
    std::vector<RemoteTool> tools;
    std::optional<std::string> next_cursor;
    Json response;
};

template <class T> struct TypedCallResult {
    T value;
    Json response;
};

template <> struct TypedCallResult<void> {
    Json response;
};

enum class Compatibility { compatible, incompatible, unknown };

struct SchemaCompatibility {
    Compatibility status;
    std::string reason;
};

struct ToolCompatibility {
    SchemaCompatibility input;
    SchemaCompatibility output;
};

namespace detail {

template <class Input, class Output>
concept ClientToolTypes =
    JsonWritableContract<SchemaDirection::Input, Input> &&
    !std::same_as<std::remove_cvref_t<Output>, ToolResult> &&
    JsonReadableContract<SchemaDirection::Output, Output>;

} // namespace detail

class Client;

template <class Input, class Output> class BoundTool {
  public:
    [[nodiscard]] const ToolCompatibility &
    compatibility() const noexcept MCP_LIFETIME_BOUND {
        return compatibility_;
    }

    template <class Args = Input>
        requires(!std::is_void_v<Args> && std::same_as<Args, Input>)
    [[nodiscard]] TypedCallResult<Output> operator()(const Args &args) const;

    [[nodiscard]] TypedCallResult<Output> operator()() const
        requires std::is_void_v<Input>;

  private:
    friend class Client;
    BoundTool(Client &client, RemoteTool tool, ToolCompatibility compatibility)
        : client_(client), tool_(std::move(tool)),
          compatibility_(std::move(compatibility)) {}

    // Bound tools borrow their original client for every invocation.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members)
    Client &client_;
    RemoteTool tool_;
    ToolCompatibility compatibility_;
};

class MCP_CORE_API Client {
  public:
    explicit Client(ClientTransport transport);
    ~Client() = default;
    Client(Client &&) = delete;
    Client &operator=(Client &&) = delete;
    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;

    // Stop parallel calls, await their cleanup and close the transport.
    // Returns false on deadline expiration. The client stops accepting calls
    // immediately; close may be retried to finish draining.
    [[nodiscard]] bool
    close(std::chrono::milliseconds timeout = std::chrono::seconds(5));

    // One in-flight request per client. Initialize before discovering or
    // calling tools.
    [[nodiscard]] Json initialize(std::string name, std::string version);
    [[nodiscard]] Json connect(ProtocolVersion version, std::string name,
                               std::string client_version);
    [[nodiscard]] Json connect_auto(std::string name,
                                    std::string client_version);
    // Applied to subsequent modern requests. Task negotiation is managed by
    // call_with_tasks and the task operations.
    void set_request_capabilities(Json capabilities);
    void ping();
    [[nodiscard]] Json
    list_resources(const std::optional<std::string> &cursor = {});
    [[nodiscard]] Json read_resource(std::string_view uri);
    [[nodiscard]] Json
    list_resource_templates(const std::optional<std::string> &cursor = {});
    [[nodiscard]] Json
    list_prompts(const std::optional<std::string> &cursor = {});
    [[nodiscard]] CompletionResult complete(const CompletionRequest &request);
    [[nodiscard]] Json get_prompt(std::string_view name,
                                  Json arguments = Json::object());
    [[nodiscard]] ToolListPage
    list_tools(std::optional<std::string> cursor = {});
    [[nodiscard]] Json call_with_tasks(std::string_view name,
                                       Json arguments = Json::object());
    [[nodiscard]] Json get_task(std::string_view id);
    void update_task(std::string_view id, Json input_responses);
    void cancel_task(std::string_view id);
    [[nodiscard]] Json call_dynamic(std::string_view name,
                                    Json arguments = Json::object());
    [[nodiscard]] Json call_dynamic(std::string_view name, Json arguments,
                                    const CallOptions &options);

    // Start one call on an independent exchange. This client still has a
    // single coordinating caller. Keep futures until their calls finish.
    [[nodiscard]] std::future<Json> call_async(std::string name,
                                               Json arguments = Json::object(),
                                               CallOptions options = {});

    template <ToolContract Contract>
        requires(!std::is_void_v<typename Contract::Input> &&
                 detail::ClientToolTypes<typename Contract::Input,
                                         typename Contract::Output>)
    [[nodiscard]] TypedCallResult<typename Contract::Output>
    call(const Contract::Input &arguments) {
        return call_as<typename Contract::Output>(
            std::string_view(Contract::name), mcp::encode_input(arguments));
    }

    template <ToolContract Contract>
        requires(std::is_void_v<typename Contract::Input> &&
                 detail::ClientToolTypes<typename Contract::Input,
                                         typename Contract::Output>)
    [[nodiscard]] TypedCallResult<typename Contract::Output> call() {
        return call_as<typename Contract::Output>(
            std::string_view(Contract::name), Json::object());
    }

    template <class Input, class Output>
        requires detail::ClientToolTypes<Input, Output>
    [[nodiscard]] BoundTool<Input, Output>
    bind(std::string_view name) & MCP_LIFETIME_BOUND {
        const auto input = [] {
            if constexpr (std::is_void_v<Input>) {
                return mcp::arguments().schema();
            } else {
                return mcp::schema<Input>(SchemaDirection::Input);
            }
        }();
        auto tool = find_tool(name);
        auto comparison = compare_contract(
            tool, input, detail::result_contract<Output>(*version_).schema);
        return BoundTool<Input, Output>(*this, std::move(tool),
                                        std::move(comparison));
    }

  private:
    template <class, class> friend class BoundTool;

    [[nodiscard]] RemoteTool find_tool(std::string_view name);
    [[nodiscard]] static ToolCompatibility
    compare_contract(const RemoteTool &tool, const Json &input,
                     const std::optional<Json> &output);

    template <class Output>
    TypedCallResult<Output> call_as(std::string_view name, Json arguments) {
        auto response = call_dynamic(name, std::move(arguments));
        try {
            const auto value = response.find("structuredContent");
            if (value == response.end()) {
                throw ValidationError("$", "missing structuredContent");
            }
            if constexpr (std::is_void_v<Output>) {
                if (!value->is_object() || !value->empty()) {
                    throw ValidationError("$.structuredContent",
                                          "expected an empty object");
                }
                return {std::move(response)};
            } else {
                static const bool legacy_wrap =
                    detail::result_contract<Output>().wrap;
                const bool wrap =
                    version_ == ProtocolVersion::v2025_11_25 && legacy_wrap;
                if (wrap && (value->size() != 1 || !value->contains("value"))) {
                    throw ValidationError(
                        "$.structuredContent",
                        "expected exactly one field named 'value'");
                }
                auto decoded =
                    wrap ? mcp::decode_output<Output>(
                               value->at("value"), "$.structuredContent.value")
                         : mcp::decode_output<Output>(*value,
                                                      "$.structuredContent");
                return {std::move(decoded), std::move(response)};
            }
        } catch (const ValidationError &error) {
            throw CallError(CallError::Kind::invalid_result, error.what(), {},
                            std::move(response));
        } catch (const Json::exception &error) {
            throw CallError(CallError::Kind::invalid_result, error.what(), {},
                            std::move(response));
        }
    }

    [[nodiscard]] Json exchange(std::string_view method, Json params,
                                bool tasks = false);
    Json call_tool(std::string_view name, Json arguments, bool tasks);
    void send(const Json &message);
    [[nodiscard]] Json
    receive_response(const std::stop_token &legacy_handshake = {});
    Json decode_response(const Json &message, std::uint64_t id);
    std::uint64_t request_id();
    void prepare_discovery(std::string_view name, std::string_view version);
    Json accept_discovery(Json result);
    Json accept_initialize(Json result);
    Json probe_stream(std::string_view name, std::string_view version);
    [[nodiscard]] ProtocolVersion require_tools() const;

    enum class ToolsState : unsigned char {
        not_initialized,
        unavailable,
        available,
    };
    ClientTransport transport_;
    const ClientTransport::CallControl *call_control_ = nullptr;
    std::shared_ptr<std::atomic_uint64_t> next_id_ =
        std::make_shared<std::atomic_uint64_t>(1);
    struct AsyncState {
        std::mutex mutex;
        std::condition_variable changed;
        std::stop_source stop;
        std::size_t active = 0;
        void release();
    };
    std::shared_ptr<AsyncState> async_ = std::make_shared<AsyncState>();
    bool transport_closed_ = false;
    std::optional<std::uint64_t> abandoned_probe_;
    std::optional<ProtocolVersion> version_;
    ToolsState tools_ = ToolsState::not_initialized;
    Json request_metadata_;
    bool resources_ = false;
    bool prompts_ = false;
    bool completions_ = false;
    bool tasks_ = false;
    bool failed_ = false;
};

template <class Input, class Output>
template <class Args>
    requires(!std::is_void_v<Args> && std::same_as<Args, Input>)
TypedCallResult<Output>
BoundTool<Input, Output>::operator()(const Args &args) const {
    return client_.call_as<Output>(tool_.name, mcp::encode_input(args));
}

template <class Input, class Output>
TypedCallResult<Output> BoundTool<Input, Output>::operator()() const
    requires std::is_void_v<Input>
{
    return client_.call_as<Output>(tool_.name, Json::object());
}

} // namespace mcp
