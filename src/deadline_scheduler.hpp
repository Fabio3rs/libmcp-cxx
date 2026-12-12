#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <thread>
#include <utility>

namespace mcp::detail {

class DeadlineScheduler {
    struct Queue;
    using Key = std::pair<std::chrono::steady_clock::time_point, std::uint64_t>;
    std::shared_ptr<Queue> queue_;
    std::jthread worker_;

  public:
    class Cancellation {
        std::weak_ptr<Queue> queue_;
        Key key_;
        friend class DeadlineScheduler;

      public:
        void operator()() const;
    };

    DeadlineScheduler();
    ~DeadlineScheduler();
    Cancellation schedule(std::chrono::steady_clock::time_point deadline,
                          std::function<void()> expire);
};

std::shared_ptr<DeadlineScheduler> acquire_deadline_scheduler();

} // namespace mcp::detail
