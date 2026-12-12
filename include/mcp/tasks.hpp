#pragma once

#include <mcp/tool.hpp>

#include <chrono>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace mcp {

using TaskInputRequest =
    std::variant<FormElicitation, UrlElicitation, RootsRequest, SamplingRequest>;

enum class TaskCompletionStatus {
    completed,
    inactive,
    invalid_result,
    result_limit,
    storage_limit,
    provider_rejected,
};

// Validate a response against the matching outstanding input request.
// Custom methods require an object response and define their own semantics.
[[nodiscard]] MCP_CORE_API bool valid_task_input_response(
    const Json &request, const Json &response);

// A live task in a storage provider. Implementations may be called concurrently
// by request handlers and application workers. Snapshot is an MCP task object.
class TaskExecution {
  public:
    virtual ~TaskExecution() = default;
    [[nodiscard]] virtual std::stop_token stop_token() const = 0;
    [[nodiscard]] virtual Json snapshot() const = 0;
    // The SDK supplies a complete, serialized MCP tool result.
    [[nodiscard]] virtual bool complete(Json result) = 0;
    [[nodiscard]] virtual bool fail(int code, std::string message) = 0;
    [[nodiscard]] virtual bool request_input(std::string key, Json request) = 0;
    [[nodiscard]] virtual std::optional<Json>
    take_response(std::string_view key) = 0;
};

// Copyable handle for an application worker or external event callback.
class MCP_CORE_API TaskHandle {
  public:
    explicit TaskHandle(std::shared_ptr<TaskExecution> execution);
    [[nodiscard]] std::stop_token stop_token() const;
    [[nodiscard]] Json snapshot() const;
    [[nodiscard]] bool complete(const ToolResult &result) const;
    [[nodiscard]] TaskCompletionStatus
    complete_with_status(const ToolResult &result) const;
    [[nodiscard]] bool fail(int code, std::string message) const;
    [[nodiscard]] bool request_input(TaskInputRequest request) const;
    [[nodiscard]] bool request_input(std::string key, Json request) const;
    [[nodiscard]] std::optional<Json> take_response(std::string_view key) const;

  private:
    struct State;
    std::shared_ptr<TaskExecution> execution_;
    bool requires_structured_result_ = false;
    friend class Server;
    friend class TaskStore;
};

template <class Output> class TypedTaskHandle {
  public:
    [[nodiscard]] std::stop_token stop_token() const {
        return handle_.stop_token();
    }

    template <class Value = Output>
        requires(!std::is_void_v<Output> && std::same_as<Value, Output>)
    [[nodiscard]] bool complete(const Value &value) const {
        return complete_with_status(value) == TaskCompletionStatus::completed;
    }

    template <class Result>
        requires(expected_traits<Result>::value &&
                 std::same_as<typename expected_traits<Result>::value_type,
                              Output>)
    [[nodiscard]] bool complete(Result &&result) const {
        return complete_with_status(std::forward<Result>(result)) ==
               TaskCompletionStatus::completed;
    }

    template <class Value>
        requires(!std::is_void_v<Output> && std::same_as<Value, Output>)
    [[nodiscard]] bool complete(MultimodalResult<Value> result) const {
        return complete_with_status(std::move(result)) ==
               TaskCompletionStatus::completed;
    }

    [[nodiscard]] bool complete() const
        requires std::is_void_v<Output>
    {
        return complete_with_status() == TaskCompletionStatus::completed;
    }

    template <class Value = Output>
        requires(!std::is_void_v<Output> && std::same_as<Value, Output>)
    [[nodiscard]] TaskCompletionStatus complete_with_status(const Value &value) const {
        return handle_.complete_with_status(
            detail::make_result(value, false, ProtocolVersion::v2026_07_28));
    }

    template <class Result>
        requires(expected_traits<Result>::value &&
                 std::same_as<typename expected_traits<Result>::value_type,
                              Output>)
    [[nodiscard]] TaskCompletionStatus complete_with_status(Result &&result) const {
        return handle_.complete_with_status(detail::make_result(
            std::forward<Result>(result), false, ProtocolVersion::v2026_07_28));
    }

    template <class Value>
        requires(!std::is_void_v<Output> && std::same_as<Value, Output>)
    [[nodiscard]] TaskCompletionStatus
    complete_with_status(MultimodalResult<Value> result) const {
        return handle_.complete_with_status(detail::make_result(
            std::move(result), false, ProtocolVersion::v2026_07_28));
    }

    [[nodiscard]] TaskCompletionStatus complete_with_status() const
        requires std::is_void_v<Output>
    {
        return handle_.complete_with_status(ToolResult::structured(Json::object()));
    }

    [[nodiscard]] bool fail(int code, std::string message) const {
        return handle_.fail(code, std::move(message));
    }

    [[nodiscard]] bool request_input(TaskInputRequest request) const {
        return handle_.request_input(std::move(request));
    }

    [[nodiscard]] bool request_input(std::string key, Json request) const {
        return handle_.request_input(std::move(key), std::move(request));
    }

    [[nodiscard]] std::optional<Json>
    take_response(std::string_view key) const {
        return handle_.take_response(key);
    }

  private:
    friend class Server;
    explicit TypedTaskHandle(TaskHandle handle) : handle_(std::move(handle)) {}
    TaskHandle handle_;
};

// Storage is responsible for TTL, cancellation, request/response correlation,
// and enforcing the owner and required scopes on every operation by ID.
// Calls may run concurrently. The authorization context is borrowed for the
// duration of each call. Missing and unauthorized IDs share the same result.
// Validate responses against outstanding requests before applying an update.
class TaskStorage {
  public:
    virtual ~TaskStorage() = default;
    [[nodiscard]] virtual TaskHandle
    create(const AuthContext *auth, std::vector<std::string> required_scopes,
           std::optional<std::chrono::milliseconds> ttl) = 0;
    [[nodiscard]] virtual std::optional<Json>
    get(const std::string &id, const AuthContext *auth) const = 0;
    virtual bool cancel(const std::string &id, const AuthContext *auth) = 0;
    virtual bool update(const std::string &id, const Json &responses,
                        const AuthContext *auth) = 0;
};

struct TaskStoreOptions {
    static constexpr std::size_t default_capacity = 256;
    static constexpr auto default_ttl = std::chrono::minutes(10);

    std::size_t capacity = default_capacity;
    std::chrono::milliseconds ttl{default_ttl};
    std::size_t max_result_bytes = 8 * 1024 * 1024;
    std::size_t max_stored_bytes = 64 * 1024 * 1024;
    std::size_t max_input_requests = 64;
};

template <class Modifier>
concept TaskStoreModifier = ConfigurationModifier<Modifier, TaskStoreOptions>;

namespace task_store_args {

struct Capacity {
    std::size_t value;
    void operator()(TaskStoreOptions &options) const { options.capacity = value; }
};

struct Ttl {
    std::chrono::milliseconds value;
    void operator()(TaskStoreOptions &options) const { options.ttl = value; }
};

struct MaxResultBytes {
    std::size_t value;
    void operator()(TaskStoreOptions &options) const { options.max_result_bytes = value; }
};

struct MaxStoredBytes {
    std::size_t value;
    void operator()(TaskStoreOptions &options) const { options.max_stored_bytes = value; }
};

struct MaxInputRequests {
    std::size_t value;
    void operator()(TaskStoreOptions &options) const { options.max_input_requests = value; }
};

} // namespace task_store_args

// One store per authorization domain. Handles expire from creation.
class MCP_CORE_API TaskStore : public TaskStorage {
  public:
    // MinGW must emit these inline data exports even if the DLL does not
    // take their addresses. A consumer can ODR-use either constant.
#if defined(__MINGW32__) && defined(MCP_CORE_SHARED) && defined(MCP_CORE_BUILD)
    [[gnu::used]]
#endif
    static constexpr std::size_t default_capacity = TaskStoreOptions::default_capacity;
#if defined(__MINGW32__) && defined(MCP_CORE_SHARED) && defined(MCP_CORE_BUILD)
    [[gnu::used]]
#endif
    static constexpr auto default_ttl = TaskStoreOptions::default_ttl;
    explicit TaskStore(std::size_t capacity = default_capacity,
                       std::chrono::milliseconds ttl = default_ttl);
    explicit TaskStore(TaskStoreOptions options);

    template <TaskStoreModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    explicit TaskStore(Modifiers &&...modifiers)
        : TaskStore(detail::compose_configuration<TaskStoreOptions>(
              std::forward<Modifiers>(modifiers)...)) {}

    ~TaskStore() override;
    TaskStore(TaskStore &&) = delete;
    TaskStore &operator=(TaskStore &&) = delete;
    TaskStore(const TaskStore &) = delete;
    TaskStore &operator=(const TaskStore &) = delete;

    [[nodiscard]] TaskHandle
    create(const AuthContext *auth = nullptr,
           std::vector<std::string> required_scopes = {},
           std::optional<std::chrono::milliseconds> ttl = std::nullopt) override;
    [[nodiscard]] Json snapshot(const TaskHandle &handle) const;
    [[nodiscard]] std::optional<Json>
    get(const std::string &id, const AuthContext *auth = nullptr) const override;
    bool cancel(const std::string &id, const AuthContext *auth = nullptr) override;
    bool update(const std::string &id, const Json &responses,
                const AuthContext *auth = nullptr) override;

  private:
    friend class Server;
    static void validate_ttl(std::chrono::milliseconds ttl);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mcp
