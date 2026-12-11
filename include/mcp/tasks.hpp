#pragma once

#include <mcp/tool.hpp>

#include <chrono>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>

namespace mcp {

// Copyable handle for an application worker or external event callback.
class MCP_CORE_API TaskHandle {
  public:
    [[nodiscard]] std::stop_token stop_token() const;
    [[nodiscard]] bool complete(const ToolResult &result) const;
    [[nodiscard]] bool fail(int code, std::string message) const;
    [[nodiscard]] bool request_input(std::string key, Json request) const;
    [[nodiscard]] std::optional<Json> take_response(std::string_view key) const;

  private:
    struct State;
    explicit TaskHandle(std::shared_ptr<State> state)
        : state_(std::move(state)) {}
    std::shared_ptr<State> state_;
    friend class TaskStore;
};

// One store per authorization domain. Handles expire from creation.
class MCP_CORE_API TaskStore {
  public:
    static constexpr std::size_t default_capacity = 256;
    static constexpr auto default_ttl = std::chrono::minutes(10);
    explicit TaskStore(std::size_t capacity = default_capacity,
                       std::chrono::milliseconds ttl = default_ttl);
    ~TaskStore();
    TaskStore(TaskStore &&) = delete;
    TaskStore &operator=(TaskStore &&) = delete;
    TaskStore(const TaskStore &) = delete;
    TaskStore &operator=(const TaskStore &) = delete;

    [[nodiscard]] TaskHandle
    create(const AuthContext *auth = nullptr,
           std::vector<std::string> required_scopes = {},
           std::optional<std::chrono::milliseconds> ttl = std::nullopt);
    [[nodiscard]] Json snapshot(const TaskHandle &handle) const;
    [[nodiscard]] std::optional<Json>
    get(const std::string &id, const AuthContext *auth = nullptr) const;
    bool cancel(const std::string &id, const AuthContext *auth = nullptr);
    bool update(const std::string &id, const Json &responses,
                const AuthContext *auth = nullptr);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mcp
