#pragma once

#include <mcp/tasks.hpp>

#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>

namespace example {

struct PendingExport {
    mcp::TaskHandle task;
    std::optional<mcp::ClientInfo> client;
    mcp::Json arguments;
};

// Multiple MCP starters may submit. The application owns the decision loop.
class ApprovalQueue {
  public:
    explicit ApprovalQueue(std::size_t capacity) : capacity_(capacity) {}

    enum class Admission { queued, full, closed };
    [[nodiscard]] Admission submit(PendingExport operation);
    [[nodiscard]] std::optional<PendingExport> take();
    void close();

  private:
    std::mutex mutex_;
    std::deque<PendingExport> pending_;
    const std::size_t capacity_;
    bool closed_ = false;
};

} // namespace example
