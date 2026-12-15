#include "approval_queue.hpp"

#include <iostream>
#include <utility>

namespace example {

ApprovalQueue::Admission ApprovalQueue::submit(PendingExport operation) {
    std::scoped_lock lock(mutex_);
    if (closed_) {
        return Admission::closed;
    }
    if (pending_.size() >= capacity_) {
        return Admission::full;
    }
    pending_.push_back(std::move(operation));
    return Admission::queued;
}

std::optional<PendingExport> ApprovalQueue::take() {
    std::scoped_lock lock(mutex_);
    if (pending_.empty()) {
        return std::nullopt;
    }
    auto operation = std::move(pending_.front());
    pending_.pop_front();
    return operation;
}

void ApprovalQueue::close() {
    std::deque<PendingExport> remaining;
    {
        std::scoped_lock lock(mutex_);
        closed_ = true;
        remaining.swap(pending_);
    }
    // Call the storage provider only after releasing the queue lock.
    for (const auto &operation : remaining) {
        if (!operation.task.fail(-32603, "Application shutting down") &&
            !operation.task.stop_token().stop_requested()) {
            std::cerr << "Could not record shutdown for a pending export\n";
        }
    }
}

} // namespace example
