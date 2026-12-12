#include "deadline_scheduler.hpp"

#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>

namespace mcp::detail {

struct DeadlineScheduler::Queue {
    std::mutex mutex;
    std::condition_variable_any changed;
    std::map<Key, std::function<void()>> pending;
    std::uint64_t next_id = 0;

    void run(std::stop_token stop) {
        std::unique_lock lock(mutex);
        while (!stop.stop_requested()) {
            if (pending.empty()) {
                changed.wait(lock, stop, [&] { return !pending.empty(); });
                continue;
            }
            const auto key = pending.begin()->first;
            if (changed.wait_until(lock, stop, key.first, [&] {
                    return pending.empty() || pending.begin()->first != key;
                }) || stop.stop_requested()) {
                continue;
            }

            auto expire = std::move(pending.begin()->second);
            pending.erase(pending.begin());
            lock.unlock();
            expire();
            lock.lock();
        }
    }
};

void DeadlineScheduler::Cancellation::operator()() const {
    if (auto queue = queue_.lock()) {
        {
            std::scoped_lock lock(queue->mutex);
            queue->pending.erase(key_);
        }
        queue->changed.notify_one();
    }
}

DeadlineScheduler::DeadlineScheduler()
    : queue_(std::make_shared<Queue>()),
      worker_([queue = queue_](std::stop_token stop) { queue->run(stop); }) {}

DeadlineScheduler::~DeadlineScheduler() {
    // Expiration can release the last operation from the worker itself.
    // Its captured queue remains alive until the stop request is observed.
    if (worker_.get_id() == std::this_thread::get_id()) {
        worker_.request_stop();
        worker_.detach();
    }
}

DeadlineScheduler::Cancellation DeadlineScheduler::schedule(
    std::chrono::steady_clock::time_point deadline, std::function<void()> expire) {
    Cancellation cancellation;
    cancellation.queue_ = queue_;
    {
        std::scoped_lock lock(queue_->mutex);
        cancellation.key_ = {deadline, queue_->next_id++};
        queue_->pending.emplace(cancellation.key_, std::move(expire));
    }
    queue_->changed.notify_one();
    return cancellation;
}

std::shared_ptr<DeadlineScheduler> acquire_deadline_scheduler() {
    static std::mutex mutex;
    static std::weak_ptr<DeadlineScheduler> current;
    std::scoped_lock lock(mutex);
    auto scheduler = current.lock();
    if (!scheduler) {
        scheduler = std::make_shared<DeadlineScheduler>();
        current = scheduler;
    }
    return scheduler;
}

} // namespace mcp::detail
