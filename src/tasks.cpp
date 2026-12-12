#include <mcp/tasks.hpp>

#include "bounded_json.hpp"
#include "random_id.hpp"
#include "protocol_messages.hpp"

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

bool valid_task_input_request(std::string_view key, const Json &request) {
    namespace protocol = detail::protocol;
    const auto *method = protocol::read_string(request, "method");
    if (key.empty() || !method || method->empty()) {
        return false;
    }
    if (*method == "roots/list") {
        return protocol::read_roots_request(std::string(key), request).has_value();
    }
    const auto params = request.find("params");
    if (params == request.end() || !params->is_object()) {
        return false;
    }
    if (*method == "sampling/createMessage") {
        return protocol::valid_sampling_params(*params);
    }
    if (*method == "elicitation/create") {
        if (const auto mode = params->find("mode");
            mode != params->end() && *mode == "url") {
            return protocol::read_url_elicitation(std::string(key), request).has_value();
        }
        return protocol::read_form_elicitation(std::string(key), request).has_value();
    }
    return true;
}

struct TaskBudget {
    explicit TaskBudget(TaskStoreOptions config) : options(config) {}

    bool replace(std::size_t previous, std::size_t next) {
        std::scoped_lock lock(mutex);
        const auto retained = used - previous;
        if (next > options.max_stored_bytes - retained) {
            return false;
        }
        used = retained + next;
        return true;
    }

    const TaskStoreOptions options;
    std::mutex mutex;
    std::size_t used = 0;
};

} // namespace

std::string detail::random_id() {
    constexpr std::size_t id_bits = detail::random_id_hex_size * 4;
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

struct TaskHandle::State final : TaskExecution {
    State(std::string id, std::chrono::milliseconds ttl,
          std::shared_ptr<TaskBudget> storage_budget)
        : expires(Clock::now() + ttl), budget(std::move(storage_budget)) {
        const auto created = timestamp();
        wire = {
            {"taskId", std::move(id)},  {"status", "working"},
            {"ttlMs", ttl.count()},     {"createdAt", created},
            {"lastUpdatedAt", created},
        };
    }

    ~State() override { budget->replace(stored_bytes, 0); }

    // Measure each JSON value without materializing a serialized copy.
    bool reserve(const Json &snapshot, const Json &answers,
                 std::size_t key_bytes) {
        using detail::protocol::bounded_json_size;
        const auto limit = budget->options.max_stored_bytes;
        if (key_bytes > limit) {
            return false;
        }
        auto remaining = limit - key_bytes;
        try {
            for (const auto *field : {"result", "error", "inputRequests"}) {
                if (const auto item = snapshot.find(field); item != snapshot.end()) {
                    remaining -= bounded_json_size(*item, remaining);
                }
            }
            if (!answers.empty()) {
                remaining -= bounded_json_size(answers, remaining);
            }
        } catch (const detail::protocol::ResponseSizeLimit &) {
            return false;
        } catch (const Json::type_error &) {
            return false;
        }
        const auto bytes = limit - remaining;
        if (!budget->replace(stored_bytes, bytes)) {
            return false;
        }
        stored_bytes = bytes;
        return true;
    }

    std::stop_token stop_token() const override { return stop.get_token(); }

    Json snapshot() const override {
        std::scoped_lock lock(mutex);
        return wire;
    }

    bool complete(Json result) override;
    TaskCompletionStatus complete_with_status(Json result);
    bool fail(int code, std::string message) override;
    bool request_input(std::string key, Json request) override;
    std::optional<Json> take_response(std::string_view key) override;

    bool active() const {
        return !closed && Clock::now() < expires &&
               (wire.at("status") == "working" ||
                wire.at("status") == "input_required");
    }

    static void transition(Json &wire, std::string_view status) {
        wire.at("lastUpdatedAt") = timestamp();
        wire.at("status") = status;
        if (status != "input_required") {
            wire.erase("inputRequests");
        }
    }

    std::vector<std::string> required_scopes;
    std::string issuer;
    std::string subject;
    bool has_identity = false;
    mutable std::mutex mutex;
    Clock::time_point expires;
    bool closed = false;
    std::stop_source stop;
    Json wire;
    Json responses = Json::object();
    std::set<std::string, std::less<>> issued_keys;
    std::shared_ptr<TaskBudget> budget;
    std::size_t stored_bytes = 0;
    std::size_t issued_key_bytes = 0;
};

TaskHandle::TaskHandle(std::shared_ptr<TaskExecution> execution)
    : execution_(std::move(execution)) {
    if (!execution_) {
        throw std::invalid_argument("Task handle requires an execution provider");
    }
}

std::stop_token TaskHandle::stop_token() const {
    return execution_->stop_token();
}

Json TaskHandle::snapshot() const {
    return execution_->snapshot();
}

bool TaskHandle::complete(const ToolResult &result) const {
    return complete_with_status(result) == TaskCompletionStatus::completed;
}

TaskCompletionStatus TaskHandle::complete_with_status(const ToolResult &result) const {
    if (!result.is_complete_result() ||
        (requires_structured_result_ && result.missing_structured_result())) {
        return TaskCompletionStatus::invalid_result;
    }
    auto payload = result.json();
    payload.emplace("resultType", "complete");
    if (auto *state = dynamic_cast<State *>(execution_.get())) {
        return state->complete_with_status(std::move(payload));
    }
    return execution_->complete(std::move(payload))
               ? TaskCompletionStatus::completed
               : TaskCompletionStatus::provider_rejected;
}

bool TaskHandle::fail(int code, std::string message) const {
    return execution_->fail(code, std::move(message));
}

bool valid_task_input_response(const Json &request, const Json &response) {
    if (!response.is_object() || !valid_task_input_request("task-input", request)) {
        return false;
    }
    const auto &method = request.at("method");
    return (method != "roots/list" && method != "sampling/createMessage" &&
            method != "elicitation/create") ||
           detail::protocol::valid_input_answer(request, response);
}

bool TaskHandle::request_input(TaskInputRequest request) const {
    InputRequired input;
    std::visit([&]<class T>(T &value) {
        if constexpr (std::same_as<T, FormElicitation>) {
            input.forms.emplace_back(std::move(value));
        } else if constexpr (std::same_as<T, UrlElicitation>) {
            input.urls.emplace_back(std::move(value));
        } else if constexpr (std::same_as<T, RootsRequest>) {
            input.roots.emplace_back(std::move(value));
        } else {
            input.sampling.emplace_back(std::move(value));
        }
    }, request);
    auto requests = detail::protocol::write_input_requests(input);
    auto entry = requests.begin();
    return execution_->request_input(entry.key(), std::move(*entry));
}

bool TaskHandle::request_input(std::string key, Json request) const {
    if (!valid_task_input_request(key, request)) {
        throw std::invalid_argument("Invalid task input request");
    }
    return execution_->request_input(std::move(key), std::move(request));
}

std::optional<Json> TaskHandle::take_response(std::string_view key) const {
    return execution_->take_response(key);
}

bool TaskHandle::State::complete(Json result) {
    return complete_with_status(std::move(result)) == TaskCompletionStatus::completed;
}

TaskCompletionStatus TaskHandle::State::complete_with_status(Json result) {
    std::scoped_lock lock(mutex);
    if (!active()) {
        return TaskCompletionStatus::inactive;
    }
    try {
        (void)detail::protocol::bounded_json_size(
            result, budget->options.max_result_bytes);
    } catch (const detail::protocol::ResponseSizeLimit &) {
        return TaskCompletionStatus::result_limit;
    } catch (const Json::type_error &) {
        return TaskCompletionStatus::invalid_result;
    }
    auto next = wire;
    next.emplace("result", std::move(result));
    transition(next, "completed");
    if (!reserve(next, responses, issued_key_bytes)) {
        return TaskCompletionStatus::storage_limit;
    }
    wire.swap(next);
    return TaskCompletionStatus::completed;
}

bool TaskHandle::State::fail(int code, std::string message) {
    std::scoped_lock lock(mutex);
    if (!active()) {
        return false;
    }
    auto next = wire;
    next.emplace("error", Json{{"code", code}, {"message", std::move(message)}});
    transition(next, "failed");
    if (!reserve(next, responses, issued_key_bytes)) {
        return false;
    }
    wire.swap(next);
    return true;
}

bool TaskHandle::State::request_input(std::string key, Json request) {
    std::scoped_lock lock(mutex);
    if (!active() || issued_keys.size() >= budget->options.max_input_requests ||
        key.size() > budget->options.max_stored_bytes - issued_key_bytes) {
        return false;
    }
    if (issued_keys.contains(key)) {
        return false;
    }
    auto next = wire;
    auto &pending = *next.emplace("inputRequests", Json::object()).first;
    pending.emplace(key, std::move(request));
    transition(next, "input_required");
    const auto bytes = issued_key_bytes + key.size();
    // Allocate the key before charging the budget.
    const auto entry = issued_keys.insert(std::move(key)).first;
    try {
        if (!reserve(next, responses, bytes)) {
            issued_keys.erase(entry);
            return false;
        }
    } catch (...) {
        issued_keys.erase(entry);
        throw;
    }
    issued_key_bytes = bytes;
    wire.swap(next);
    return true;
}

std::optional<Json> TaskHandle::State::take_response(std::string_view key) {
    std::scoped_lock lock(mutex);
    auto &answers = responses.get_ref<Json::object_t &>();
    const auto it = answers.find(key);
    if (it == answers.end()) {
        return std::nullopt;
    }

    // Transfer the value without copying it and keep the node available for
    // rollback if measuring the remaining payload fails.
    auto consumed = answers.extract(it);
    try {
        if (reserve(wire, responses, issued_key_bytes)) {
            return std::move(consumed.mapped());
        }
    } catch (...) {
        answers.insert(std::move(consumed));
        throw;
    }
    answers.insert(std::move(consumed));
    return std::nullopt;
}

struct TaskStore::Impl {
    std::mutex mutex;
    std::map<std::string, std::shared_ptr<TaskHandle::State>> entries;
    const std::shared_ptr<TaskBudget> budget;

    explicit Impl(TaskStoreOptions options)
        : budget(std::make_shared<TaskBudget>(options)) {}

    std::condition_variable_any changed;
    std::jthread expiry_worker;
    bool closing = false;

    std::shared_ptr<TaskHandle::State> extract_expired(Clock::time_point now) {
        for (auto it = entries.begin(); it != entries.end(); ++it) {
            if (it->second->expires <= now) {
                return std::move(entries.extract(it).mapped());
            }
        }
        return {};
    }

    static void stop_expired(TaskHandle::State &state) {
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
                deadline = std::min(deadline, entry.second->expires);
            }
            // A new entry can have an earlier deadline than all current
            // entries.
            changed.wait_until(lock, stop, deadline, [&] {
                return std::ranges::any_of(
                    entries, [deadline](const auto &entry) {
                        return entry.second->expires < deadline;
                    });
            });
        }
    }

    std::shared_ptr<TaskHandle::State> lookup(const std::string &id,
                                     const AuthContext *auth) {
        std::scoped_lock lock(mutex);
        const auto it = entries.find(id);
        if (it == entries.end() || Clock::now() >= it->second->expires ||
            detail::identity_expired(auth)) {
            return {};
        }
        const auto &state = *it->second;
        if (state.has_identity != (auth != nullptr) ||
            (auth && (state.issuer != auth->issuer || state.subject != auth->subject)) ||
            !detail::permits_scopes(auth, state.required_scopes)) {
            return {};
        }
        return it->second;
    }
};

TaskStore::TaskStore(std::size_t capacity, std::chrono::milliseconds ttl)
    : TaskStore(TaskStoreOptions{.capacity = capacity, .ttl = ttl}) {}

TaskStore::TaskStore(TaskStoreOptions options)
    : impl_(std::make_unique<Impl>(options)) {
    validate_ttl(options.ttl);
    if (options.capacity == 0 || options.max_result_bytes == 0 ||
        options.max_stored_bytes == 0) {
        throw std::invalid_argument("Task capacity and byte limits must be positive");
    }
    impl_->expiry_worker = std::jthread(
        [state = impl_.get()](std::stop_token stop) { state->expire(stop); });
}

TaskStore::~TaskStore() {
    {
        std::scoped_lock lock(impl_->mutex);
        impl_->closing = true;
        for (const auto &entry : impl_->entries) {
            auto &state = *entry.second;
            std::scoped_lock state_lock(state.mutex);
            state.closed = true;
        }
    }
    impl_->expiry_worker.request_stop();
    impl_->expiry_worker.join();
    const auto remaining = std::exchange(impl_->entries, {});
    for (const auto &entry : remaining) {
        entry.second->stop.request_stop();
    }
}

void TaskStore::validate_ttl(std::chrono::milliseconds lifetime) {
    if (lifetime.count() <= 0 ||
        lifetime >= std::chrono::duration_cast<std::chrono::milliseconds>(
                        Clock::time_point::max() - Clock::now())) {
        throw std::invalid_argument(
            "Task TTL must be positive and representable");
    }
}

TaskHandle TaskStore::create(const AuthContext *auth,
                             std::vector<std::string> required_scopes,
                             std::optional<std::chrono::milliseconds> ttl) {
    const auto lifetime = ttl.value_or(impl_->budget->options.ttl);
    validate_ttl(lifetime);
    std::unique_lock lock(impl_->mutex);
    while (auto expired = impl_->extract_expired(Clock::now())) {
        lock.unlock();
        Impl::stop_expired(*expired);
        lock.lock();
    }
    if (impl_->closing) {
        throw std::runtime_error("Task store is shutting down");
    }
    if (impl_->entries.size() >= impl_->budget->options.capacity) {
        throw std::runtime_error("Task store is full");
    }
    auto id = detail::random_id();
    auto state = std::make_shared<TaskHandle::State>(id, lifetime, impl_->budget);
    state->required_scopes = std::move(required_scopes);
    if (auth) {
        state->has_identity = true;
        state->issuer = auth->issuer;
        state->subject = auth->subject;
    }
    if (!impl_->entries.emplace(std::move(id), state).second) {
        throw std::runtime_error("Task identifier collision");
    }
    lock.unlock();
    impl_->changed.notify_one();
    return TaskHandle(std::move(state));
}

Json TaskStore::snapshot(const TaskHandle &handle) const {
    return handle.snapshot();
}

std::optional<Json> TaskStore::get(const std::string &id,
                                   const AuthContext *auth) const {
    if (auto handle = impl_->lookup(id, auth)) {
        return handle->snapshot();
    }
    return std::nullopt;
}

bool TaskStore::cancel(const std::string &id, const AuthContext *auth) {
    auto handle = impl_->lookup(id, auth);
    if (!handle) {
        return false;
    }
    auto &state = *handle;
    {
        std::scoped_lock lock(state.mutex);
        if (!state.active()) {
            return true;
        }
        TaskHandle::State::transition(state.wire, "cancelled");
        (void)state.reserve(state.wire, state.responses, state.issued_key_bytes);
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
    auto &state = *handle;
    std::scoped_lock lock(state.mutex);
    if (!state.active() || !state.wire.contains("inputRequests")) {
        return true;
    }
    auto &pending = state.wire.at("inputRequests");
    bool matched = false;
    for (const auto &[key, value] : responses.items()) {
        const auto request = pending.find(key);
        if (request != pending.end()) {
            if (!valid_task_input_response(*request, value)) {
                return false;
            }
            matched = true;
        }
    }
    if (!matched) {
        return true;
    }

    // Build the new state before publishing either half of the update.
    auto next = state.wire;
    auto &remaining = next.at("inputRequests");
    auto accepted = state.responses;
    for (const auto &[key, value] : responses.items()) {
        if (remaining.erase(key) != 0) {
            accepted.emplace(key, value);
        }
    }
    const auto status = remaining.empty() ? "working" : "input_required";
    TaskHandle::State::transition(next, status);
    if (!state.reserve(next, accepted, state.issued_key_bytes)) {
        return false;
    }
    state.wire.swap(next);
    state.responses.swap(accepted);
    return true;
}
} // namespace mcp
