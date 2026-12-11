#include <mcp/tasks.hpp>

#include "random_id.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <bcrypt.h>
#elifdef __APPLE__
#include <cstdlib>
#endif

#include <array>
#include <chrono>
#include <condition_variable>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

namespace mcp {
namespace {
using Clock = std::chrono::steady_clock;

std::string timestamp() {
    using namespace std::chrono;
    const auto now = floor<milliseconds>(system_clock::now());
    const auto day = floor<days>(now);
    const year_month_day date(day);
    const hh_mm_ss time(now - day);
    std::ostringstream iso;
    iso.imbue(std::locale::classic());
    iso << std::setfill('0') << std::setw(4) << static_cast<int>(date.year())
        << '-' << std::setw(2) << static_cast<unsigned>(date.month()) << '-'
        << std::setw(2) << static_cast<unsigned>(date.day()) << 'T'
        << std::setw(2) << time.hours().count() << ':' << std::setw(2)
        << time.minutes().count() << ':' << std::setw(2)
        << time.seconds().count() << '.' << std::setw(3)
        << time.subseconds().count() << 'Z';
    return std::move(iso).str();
}

} // namespace

std::string detail::random_id() {
    constexpr std::size_t id_bits = 256;
    std::array<std::uint32_t,
               id_bits / std::numeric_limits<std::uint32_t>::digits>
        words{};
#ifdef _WIN32
    if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(words.data()),
                        static_cast<ULONG>(sizeof(words)),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        throw std::runtime_error("BCryptGenRandom failed");
    }
#elifdef __APPLE__
    arc4random_buf(words.data(), sizeof(words));
#else
    std::random_device source;
    // Fail closed on deterministic standard-library implementations.
    if (source.entropy() == 0) {
        throw std::runtime_error("No nondeterministic identifier source");
    }
    std::uniform_int_distribution<std::uint32_t> distribution;
    for (auto &word : words) {
        word = distribution(source);
    }
#endif
    constexpr std::string_view hex = "0123456789abcdef";
    constexpr unsigned nibble_bits = 4;
    constexpr auto word_bits = std::numeric_limits<std::uint32_t>::digits;
    std::string id;
    id.reserve(words.size() * word_bits / nibble_bits);
    for (auto word : words) {
        for (unsigned end = word_bits; end != 0; end -= nibble_bits) {
            id.push_back(
                hex.at((word >> (end - nibble_bits)) & (hex.size() - 1)));
        }
    }
    return id;
}

struct TaskHandle::State {
    State(std::string id, std::chrono::milliseconds ttl)
        : expires(Clock::now() + ttl) {
        const auto created = timestamp();
        wire = {
            {"taskId", std::move(id)},  {"status", "working"},
            {"ttlMs", ttl.count()},     {"createdAt", created},
            {"lastUpdatedAt", created},
        };
    }

    bool active() const {
        return Clock::now() < expires &&
               (wire.at("status") == "working" ||
                wire.at("status") == "input_required");
    }

    void transition(std::string_view status) {
        wire.at("lastUpdatedAt") = timestamp();
        wire.at("status") = status;
        if (status != "input_required") {
            wire.erase("inputRequests");
        }
    }

    std::vector<std::string> required_scopes;
    std::string issuer;
    std::string subject;
    mutable std::mutex mutex;
    Clock::time_point expires;
    std::stop_source stop;
    Json wire;
    Json responses = Json::object();
    std::set<std::string, std::less<>> issued_keys;
};

std::stop_token TaskHandle::stop_token() const {
    return state_->stop.get_token();
}

bool TaskHandle::complete(const ToolResult &result) const {
    auto payload = result.json();
    payload.emplace("resultType", "complete");
    std::scoped_lock lock(state_->mutex);
    if (!state_->active()) {
        return false;
    }
    state_->wire.emplace("result", std::move(payload));
    state_->transition("completed");
    return true;
}

bool TaskHandle::fail(int code, std::string message) const {
    std::scoped_lock lock(state_->mutex);
    if (!state_->active()) {
        return false;
    }
    state_->wire.emplace("error",
                         Json{{"code", code}, {"message", std::move(message)}});
    state_->transition("failed");
    return true;
}

bool TaskHandle::request_input(std::string key, Json request) const {
    if (key.empty() || !request.is_object() || !request.contains("method") ||
        !request.at("method").is_string() || !request.contains("params") ||
        !request.at("params").is_object()) {
        throw std::invalid_argument(
            "Task input requires a key, method and params");
    }
    std::scoped_lock lock(state_->mutex);
    if (!state_->active() || !state_->issued_keys.insert(key).second) {
        return false;
    }
    auto &pending =
        *state_->wire.emplace("inputRequests", Json::object()).first;
    pending.emplace(key, std::move(request));
    state_->transition("input_required");
    return true;
}

std::optional<Json> TaskHandle::take_response(std::string_view key) const {
    std::scoped_lock lock(state_->mutex);
    const auto it = state_->responses.find(key);
    if (it == state_->responses.end()) {
        return std::nullopt;
    }
    auto response = std::move(*it);
    state_->responses.erase(it);
    return response;
}

struct TaskStore::Impl {
    std::mutex mutex;
    std::map<std::string, TaskHandle> entries;
    const std::size_t capacity;
    const std::chrono::milliseconds ttl;

    Impl(std::size_t capacity, std::chrono::milliseconds ttl)
        : capacity(capacity), ttl(ttl) {}

    std::condition_variable_any changed;
    std::jthread expiry_worker;
    bool closing = false;

    std::optional<TaskHandle> extract_expired(Clock::time_point now) {
        for (auto it = entries.begin(); it != entries.end(); ++it) {
            if (it->second.state_->expires <= now) {
                return std::move(entries.extract(it).mapped());
            }
        }
        return std::nullopt;
    }

    static void stop_expired(const TaskHandle &task) {
        auto &state = *task.state_;
        {
            std::scoped_lock lock(state.mutex);
            const auto &status = state.wire.at("status");
            if (status != "working" && status != "input_required") {
                return;
            }
        }
        state.stop.request_stop();
    }

    void expire(std::stop_token stop) {
        std::unique_lock lock(mutex);
        while (!stop.stop_requested()) {
            if (auto task = extract_expired(Clock::now())) {
                lock.unlock();
                stop_expired(*task);
                lock.lock();
                continue;
            }
            if (entries.empty()) {
                changed.wait(lock, stop, [this] { return !entries.empty(); });
                continue;
            }
            auto deadline = Clock::time_point::max();
            for (const auto &entry : entries) {
                deadline = std::min(deadline, entry.second.state_->expires);
            }
            // A new entry can have an earlier deadline than all current
            // entries.
            changed.wait_until(lock, stop, deadline, [&] {
                return std::ranges::any_of(
                    entries, [deadline](const auto &entry) {
                        return entry.second.state_->expires < deadline;
                    });
            });
        }
    }

    std::optional<TaskHandle> lookup(const std::string &id,
                                     const AuthContext *auth) {
        std::scoped_lock lock(mutex);
        const auto it = entries.find(id);
        if (it == entries.end() || Clock::now() >= it->second.state_->expires) {
            return std::nullopt;
        }
        const auto &state = *it->second.state_;
        if (state.issuer !=
                (auth ? std::string_view(auth->issuer) : std::string_view{}) ||
            state.subject !=
                (auth ? std::string_view(auth->subject) : std::string_view{}) ||
            !detail::permits_scopes(auth, state.required_scopes)) {
            return std::nullopt;
        }
        return it->second;
    }
};

TaskStore::TaskStore(std::size_t capacity, std::chrono::milliseconds ttl)
    : impl_(std::make_unique<Impl>(capacity, ttl)) {
    if ((capacity == 0U) || ttl.count() <= 0 ||
        ttl >= std::chrono::duration_cast<std::chrono::milliseconds>(
                   Clock::time_point::max() - Clock::now())) {
        throw std::invalid_argument(
            "Task capacity and TTL must be positive and representable");
    }
    impl_->expiry_worker = std::jthread(
        [state = impl_.get()](std::stop_token stop) { state->expire(stop); });
}

TaskStore::~TaskStore() {
    {
        std::scoped_lock lock(impl_->mutex);
        impl_->closing = true;
    }
    impl_->expiry_worker.request_stop();
    impl_->expiry_worker.join();
    const auto remaining = std::exchange(impl_->entries, {});
    for (const auto &entry : remaining) {
        entry.second.state_->stop.request_stop();
    }
}

TaskHandle TaskStore::create(const AuthContext *auth,
                             std::vector<std::string> required_scopes,
                             std::optional<std::chrono::milliseconds> ttl) {
    const auto lifetime = ttl.value_or(impl_->ttl);
    if (lifetime.count() <= 0 ||
        lifetime >= std::chrono::duration_cast<std::chrono::milliseconds>(
                        Clock::time_point::max() - Clock::now())) {
        throw std::invalid_argument(
            "Task TTL must be positive and representable");
    }
    std::unique_lock lock(impl_->mutex);
    while (auto expired = impl_->extract_expired(Clock::now())) {
        lock.unlock();
        Impl::stop_expired(*expired);
        lock.lock();
    }
    if (impl_->closing) {
        throw std::runtime_error("Task store is shutting down");
    }
    if (impl_->entries.size() >= impl_->capacity) {
        throw std::runtime_error("Task store is full");
    }
    auto id = detail::random_id();
    TaskHandle handle(std::make_shared<TaskHandle::State>(id, lifetime));
    handle.state_->required_scopes = std::move(required_scopes);
    if (auth) {
        handle.state_->issuer = auth->issuer;
        handle.state_->subject = auth->subject;
    }
    if (!impl_->entries.emplace(std::move(id), handle).second) {
        throw std::runtime_error("Task identifier collision");
    }
    lock.unlock();
    impl_->changed.notify_one();
    return handle;
}

Json TaskStore::snapshot(const TaskHandle &handle) const {
    std::scoped_lock lock(handle.state_->mutex);
    return handle.state_->wire;
}

std::optional<Json> TaskStore::get(const std::string &id,
                                   const AuthContext *auth) const {
    if (auto handle = impl_->lookup(id, auth)) {
        return snapshot(*handle);
    }
    return std::nullopt;
}

bool TaskStore::cancel(const std::string &id, const AuthContext *auth) {
    auto handle = impl_->lookup(id, auth);
    if (!handle) {
        return false;
    }
    auto &state = *handle->state_;
    {
        std::scoped_lock lock(state.mutex);
        if (!state.active()) {
            return true;
        }
        state.transition("cancelled");
    }
    state.stop.request_stop();
    return true;
}

bool TaskStore::update(const std::string &id, const Json &responses,
                       const AuthContext *auth) {
    if (!responses.is_object()) {
        return false;
    }
    for (const auto &item : responses) {
        if (!item.is_object()) {
            return false;
        }
    }
    auto handle = impl_->lookup(id, auth);
    if (!handle) {
        return false;
    }
    auto &state = *handle->state_;
    std::scoped_lock lock(state.mutex);
    if (!state.active() || !state.wire.contains("inputRequests")) {
        return true;
    }
    auto &pending = state.wire.at("inputRequests");
    for (const auto &[key, value] : responses.items()) {
        if (pending.contains(key)) {
            state.responses.emplace(key, value);
            pending.erase(key);
        }
    }
    state.transition(pending.empty() ? "working" : "input_required");
    return true;
}
} // namespace mcp
