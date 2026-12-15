#include "protocol_test_fixtures.hpp"

#include <mcp/client.hpp>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace mcp_test {

void test_typed_task_input_stage() {
    mcp::Server server{"typed-task-input", "1"};
    server.enable_tasks(std::make_shared<mcp::TaskStore>(1));
    unsigned stages = 0;
    unsigned starts = 0;
    server.add_task_tool<SeparateContract>(
        [&](mcp::TypedTaskHandle<int> task, const mcp::RequestContext &ctx,
            ExplicitCallbackInput input) {
            ++starts;
            const auto &answer = ctx.input_responses->at("check");
            const bool accepted = answer.at("content").at("ok").get<bool>();
            check(task.complete_with_status(accepted ? input.value + 1 : input.value) ==
                      mcp::TaskCompletionStatus::completed,
                  "Typed completion reports a stored result");
        },
        nullptr, {}, {},
        [&](const mcp::RequestContext &ctx, const ExplicitCallbackInput &input)
            -> std::optional<mcp::InputRequired> {
            ++stages;
            if (ctx.input_responses) {
                return std::nullopt;
            }
            const mcp::Json schema{
                {"type", "object"}, {"properties", {{"ok", {{"type", "boolean"}}}}},
                {"required", {"ok"}}};
            return mcp::InputRequired{
                {{"check", "Approve " + std::to_string(input.value), schema}},
                mcp::Json::object()};
        });
    mcp::Session session;
    std::optional<mcp::Json> reply;
    mcp::Client client({
        [&](const mcp::Json &message, auto) { reply = server.dispatch(session, message); },
        [&] { return std::exchange(reply, std::nullopt); },
    });
    (void)client.connect(mcp::ProtocolVersion::v2026_07_28, "test", "1");
    const auto result = client.call_with_tasks<SeparateContract>(
        {.value = 41}, mcp::call_args::OnElicitation{
            [&](const mcp::FormElicitation &form) {
                check(form.message == "Approve 41" && starts == 0,
                      "The input stage saw decoded arguments before task creation");
                return mcp::ElicitationAnswer{
                    mcp::ElicitationAnswer::Action::Accept, mcp::Json{{"ok", true}}};
            }});
    const auto &task = std::get<mcp::RemoteTask>(result);
    check(client.get_task<SeparateContract>(task.id).result.value().value == 42 &&
              stages == 2 && starts == 1,
          "Typed input advances to a single task and preserves its typed result");
}

void test_task_store_budget() {
    using namespace mcp::task_store_args;
    using Status = mcp::TaskCompletionStatus;
    const auto result = mcp::ToolResult::text(std::string(350, 'x'));
    auto wire = result.json();
    wire.emplace("resultType", "complete");
    const auto bytes = wire.dump().size();

    {
        mcp::TaskStore store(MaxResultBytes{bytes}, MaxStoredBytes{bytes});
        const auto first = store.create();
        const auto second = store.create();
        std::counting_semaphore<2> start(0);
        auto first_status = Status::inactive;
        auto second_status = Status::inactive;
        std::jthread worker([&] {
            start.acquire();
            first_status = first.complete_with_status(result);
        });
        std::jthread other([&] {
            start.acquire();
            second_status = second.complete_with_status(result);
        });
        start.release(2);
        worker.join();
        other.join();
        const bool first_completed = first_status == Status::completed;
        check((first_completed && second_status == Status::storage_limit) ||
                  (second_status == Status::completed && first_status == Status::storage_limit),
              "Concurrent tasks compete for one exact-size result budget");
        const auto &winner = first_completed ? first : second;
        const auto &loser = first_completed ? second : first;
        check(winner.snapshot().at("result") == wire &&
                  loser.snapshot().at("status") == "working" &&
                  !loser.snapshot().contains("result"),
              "A rejected concurrent completion preserves the task state");
        check(winner.complete_with_status(result) == Status::inactive,
              "An already completed task reports an inactive state");
    }
    {
        mcp::TaskStore store(MaxResultBytes{bytes - 1}, MaxStoredBytes{bytes});
        const auto task = store.create();
        check(task.complete_with_status(result) == Status::result_limit &&
                  !task.complete(result) && task.snapshot().at("status") == "working",
              "A result one byte above the individual limit is rejected");
    }
    {
        mcp::TaskStore store;
        const auto task = store.create();
        const auto invalid_json = mcp::ToolResult::text(std::string(1, '\xff'));
        const auto unfinished = mcp::ToolResult::input_required(
            mcp::InputRequired{.roots = {{"workspace"}}});
        check(task.complete_with_status(invalid_json) == Status::invalid_result &&
                  task.complete_with_status(unfinished) == Status::invalid_result &&
                  !task.complete(unfinished) && task.snapshot().at("status") == "working",
              "Invalid UTF-8 and unfinished results are rejected without a transition");
        const auto id = task.snapshot().at("taskId").get<std::string>();
        check(store.cancel(id) && task.complete_with_status(result) == Status::inactive,
              "Cancelled tasks report an inactive state");
    }
    {
        // The issued key is retained for correlation after its answer is consumed.
        constexpr std::string_view key = "answer";
        mcp::TaskStore store(MaxResultBytes{bytes}, MaxStoredBytes{bytes + key.size()});
        const auto awaiting = store.create();
        const auto finishing = store.create();
        const auto id = awaiting.snapshot().at("taskId").get<std::string>();
        const mcp::Json answer{{"value", std::string(120, 'y')}};
        check(awaiting.request_input(std::string(key), {
                  {"method", "test/input"}, {"params", mcp::Json::object()}}) &&
                  store.update(id, {{std::string(key), answer}}) &&
                  !finishing.complete(result),
              "An accepted input response consumes aggregate storage");
        check(awaiting.take_response(key) == answer && !awaiting.take_response(key) &&
                  finishing.complete(result),
              "Consuming an input response makes its budget available exactly once");
    }
}

void test_task_lifecycle() {
    using namespace std::chrono_literals;
    using mcp::Json;
    class PausedStore final : public mcp::TaskStore {
      public:
        mcp::TaskHandle
        create(const mcp::AuthContext *auth, std::vector<std::string> scopes,
               std::optional<std::chrono::milliseconds> ttl) override {
            auto task = TaskStore::create(auth, std::move(scopes), ttl);
            id = task.snapshot().at("taskId").get<std::string>();
            created.release();
            if (!resume.try_acquire_for(5s)) {
                throw std::runtime_error("Timed out waiting for cancellation");
            }
            return task;
        }
        std::string id;
        std::binary_semaphore created{0}, resume{0};
    };
    auto store = std::make_shared<PausedStore>();
    mcp::Server server{"lifecycle", "1"};
    server.enable_tasks(store);
    unsigned starts = 0;
    server.add_task_tool("job", "", mcp::arguments().schema(),
                         [&](mcp::TaskHandle, const mcp::RequestContext &,
                             const Json &) { ++starts; });
    const Json meta{{"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
                    {"io.modelcontextprotocol/clientCapabilities",
                     {{"extensions",
                       {{"io.modelcontextprotocol/tasks", Json::object()}}}}}};
    const auto call = request("tools/call", {{"name", "job"}, {"_meta", meta}});
    for (bool cancel_request : {true, false}) {
        std::stop_source stop;
        auto response = std::async(std::launch::async, [&] {
            mcp::Session session;
            return server.dispatch(session, call, stop.get_token());
        });
        check(store->created.try_acquire_for(3s),
              "Task creation reached the provider");
        if (cancel_request) {
            stop.request_stop();
        } else {
            check(store->cancel(store->id),
                  "Cancel the task before the starter runs");
        }
        store->resume.release();
        const auto reply = response.get();
        const auto stored = store->get(store->id);
        check(reply && reply->at("result").at("isError") == true &&
                  starts == 0 && stored && stored->at("status") == "cancelled",
              "Cancellation during creation must prevent domain work and "
              "retire the task");
    }

    mcp::TaskStore tasks;
    const auto handle = tasks.create();
    const auto id = handle.snapshot().at("taskId").get<std::string>();
    std::binary_semaphore ready{0}, go{0};
    auto finish = std::async(std::launch::async, [&, copy = handle] {
        ready.release();
        return go.try_acquire_for(5s) &&
               copy.complete(mcp::ToolResult::text("done"));
    });
    check(ready.try_acquire_for(3s), "Completion worker started");
    go.release();
    check(tasks.cancel(id), "Cancellation is idempotent for a terminal task");
    const bool completed = finish.get();
    const auto final = handle.snapshot();
    check(final.at("status") == (completed ? "completed" : "cancelled") &&
              final.contains("result") == completed &&
              handle.stop_token().stop_requested() == !completed &&
              !handle.fail(-32603, "late") &&
              !handle.complete(mcp::ToolResult::text("late")) &&
              tasks.get(id) == final,
          "Concurrent completion and cancellation publish one stable terminal "
          "state");
}

void test_tasks() {
    {
        using namespace mcp::task_store_args;
        mcp::TaskStore store(MaxResultBytes{512}, MaxStoredBytes{650},
                             MaxInputRequests{1});
        const auto first = store.create();
        const auto second = store.create();
        const auto text = mcp::ToolResult::text(std::string(350, 'x'));
        check(!first.complete(mcp::ToolResult::text(std::string(512, 'x'))) &&
                  first.snapshot().at("status") == "working" &&
                  first.complete(text) &&
                  !second.complete(text) &&
                  second.snapshot().at("status") == "working",
              "Task completion respects per-result and aggregate JSON limits");
        check(second.request_input(mcp::RootsRequest{"root"}) &&
                  !second.request_input(mcp::RootsRequest{"extra"}) &&
                  second.snapshot().at("inputRequests").size() == 1,
              "Task input limits preserve the outstanding requests");
    }

    {
        auto store = std::make_unique<mcp::TaskStore>();
        const auto task = store->create();
        bool rejected_during_stop = false;
        const std::stop_callback attempt(task.stop_token(), [&] {
            rejected_during_stop =
                !task.complete(mcp::ToolResult::text("late"));
        });
        store.reset();
        check(
            task.stop_token().stop_requested() && rejected_during_stop &&
                !task.fail(-1, "late") &&
                !task.request_input(mcp::RootsRequest{"late"}),
            "task handles cannot advance once their store closes");
    }

    {
        using namespace std::chrono_literals;
        mcp::TaskStore store(mcp::task_store_args::Capacity{2},
                             mcp::task_store_args::Ttl{30s});
        const auto later = store.create();
        const auto early = store.create(nullptr, {}, 25ms);
        const auto id = store.snapshot(early).at("taskId").get<std::string>();
        std::promise<void> expired;
        auto completion = expired.get_future();
        const std::stop_callback notify(early.stop_token(),
                                        [&] { expired.set_value(); });
        check(completion.wait_for(3s) == std::future_status::ready &&
                  !later.stop_token().stop_requested() && !store.get(id) &&
                  !early.complete(mcp::ToolResult::text("late")),
              "task TTL expires independently of other store operations");
        (void)store.create();
    }

    {
        mcp::TaskStore store;
        mcp::AuthContext owner{
            .subject = "alice", .issuer = "fixture", .scopes = {"tasks:write"}};
        const auto task = store.create(&owner, {"tasks:write"});
        const auto id = store.snapshot(task).at("taskId").get<std::string>();
        auto expired = owner;
        expired.expires_at = std::chrono::system_clock::now() - std::chrono::seconds(1);
        check(!store.get(id, &expired) &&
                  !store.update(id, mcp::Json::object(), &expired) &&
                  !store.cancel(id, &expired) && !task.stop_token().stop_requested(),
              "Credential expiration prevents access without cancelling the task");
        auto reduced = owner;
        reduced.scopes.clear();
        auto other = owner;
        other.subject = "bob";
        check(
            !store.get(id, &other) && !store.get(id, &reduced) &&
                !store.update(id, mcp::Json::object(), &reduced) &&
                !store.cancel(id, &reduced) && store.get(id, &owner) &&
                store.cancel(id, &owner),
            "task access requires the owner and the original operation scopes");
        const auto anonymous = store.snapshot(store.create())
                                   .at("taskId").get<std::string>();
        const mcp::AuthContext empty_identity{};
        check(!store.get(anonymous, &empty_identity) && store.get(anonymous),
              "An empty supplied identity cannot access an anonymous task");
    }

    mcp::Server server{"jobs", "1"};
    server.enable_tasks(
        std::make_shared<mcp::TaskStore>(8, std::chrono::minutes(2)));
    std::optional<mcp::TaskHandle> event;
    server.add_task_tool("wait", "", mcp::arguments().schema(),
                         [&](mcp::TaskHandle task, const mcp::RequestContext &,
                             const mcp::Json &) { event = std::move(task); });
    server.add_task_tool(
        "optional_task", "", mcp::arguments().schema(),
        [&](mcp::TaskHandle task, const mcp::RequestContext &,
            const mcp::Json &) {
            (void)task.complete(mcp::ToolResult::text("deferred"));
        },
        {},
        [](const mcp::RequestContext &, const mcp::Json &) {
            return mcp::ToolResult::text("immediate");
        });
    std::optional<mcp::TypedTaskHandle<int>> typed_event;
    int typed_input = 0;
    server.add_task_tool<SeparateContract>(
        [&](mcp::TypedTaskHandle<int> task, const mcp::RequestContext &,
            ExplicitCallbackInput input) {
            typed_input = input.value;
            typed_event = std::move(task);
        },
        [](ExplicitCallbackInput input) { return input.value + 1; });
    bool completed_void = false;
    server.add_task_tool<EmptyResultContract>(
        [&](mcp::TypedTaskHandle<void> task, const mcp::RequestContext &) {
            completed_void = task.complete();
        });
    server.add_tool(MalformedResultContract{});
    server.add_tool("inline", "", mcp::arguments(), [] { return 2; });
    mcp::Session session;
    std::optional<mcp::Json> reply;
    mcp::Client client({
        .send = [&](const mcp::Json &msg, auto) {
            reply = server.dispatch(session, msg);
        },
        .receive = [&] { return std::exchange(reply, std::nullopt); },
        .send_controlled = [&](const mcp::Json &msg, auto,
                               const mcp::ClientTransport::CallControl &control) {
            reply = server.dispatch(session, msg, control.stop_token);
        },
    });
    (void)client.connect_auto("tasks", "1");
    try {
        (void)client.call_dynamic("wait");
        check(false, "created task without negotiated extension");
    } catch (const mcp::CallError &error) {
        check(error.code() == -32021 && !event,
              "missing capability checked before invoking starter");
    }
    check(
        client.call_dynamic("optional_task").at("content").at(0).at("text") ==
                "immediate" &&
            client.call_with_tasks("optional_task").at("resultType") == "task",
        "task tool selects its fallback when the extension was not negotiated");
    check(client.call_with_tasks("inline").at("structuredContent") == 2,
          "inline tool under tasks capability");
    client.set_request_capabilities(
        {{"elicitation", {{"form", mcp::Json::object()}}}});
    const auto seed = client.call_with_tasks(
        "wait", mcp::Json::object(),
        mcp::call_args::RequestCapabilities{
            {{"extensions", {{"example.com/workflow", mcp::Json::object()}}}}});
    const auto id = seed.at("taskId").get<std::string>();
    check(seed.at("resultType") == "task" &&
              client.get_task(id).at("status") == "working" &&
              !client.answer_task_inputs(seed),
          "Published task needs no input before the starter requests any");
    const mcp::Json schema{{"type", "object"},
                           {"properties", {{"ok", {{"type", "boolean"}}}}},
                           {"required", {"ok"}}};
    const mcp::Json input{
        {"method", "elicitation/create"},
        {"params", {{"mode", "form"}, {"message", "Choose"},
                    {"requestedSchema", schema}}}};
    check(event->request_input(mcp::FormElicitation{"choice", "Choose", schema}) &&
              event->request_input(mcp::RootsRequest{"files"}),
          "Task publishes typed form and roots requests");
    check(client.get_task(id).at("inputRequests").at("choice") == input,
          "Typed form follows the MRTR wire format");
    const mcp::Json answer{{"action", "accept"}, {"content", {{"ok", true}}}};
    const mcp::Json invalid_roots{{"roots", {{{"uri", "https://wrong.example/"}}}}};
    bool rejected = false;
    try {
        client.update_task(id, {{"choice", answer}, {"files", invalid_roots}});
    } catch (const mcp::CallError &error) {
        rejected = error.code() == -32602;
    }
    check(rejected && !event->take_response("choice") &&
              client.get_task(id).at("inputRequests").size() == 2,
          "An invalid matched response cannot consume any responses in the batch");
    client.update_task(id, {{"choice", answer}, {"unknown", mcp::Json::object()}});
    check(client.get_task(id).at("status") == "input_required" &&
              client.get_task(id).at("inputRequests").size() == 1 &&
              !event->take_response("unknown"),
          "Partial answers preserve outstanding input and ignore unknown keys");
    const auto delivered = event->take_response("choice");
    check(delivered == answer && !event->take_response("choice"),
          "Task input is delivered once");
    check(!event->request_input("choice", input), "Input keys remain unique");
    const mcp::Json roots{{"roots", {{{"uri", "file:///workspace"}}}}};
    const auto pending = client.get_task(id);
    bool unsupported = false;
    try {
        (void)client.answer_task_inputs(pending);
    } catch (const mcp::CallError &error) {
        unsupported = error.kind() == mcp::CallError::Kind::invalid_result;
    }
    check(unsupported && client.get_task(id).at("inputRequests").contains("files"),
          "A missing task input handler does not submit responses");
    std::stop_source stop;
    bool cancelled = false;
    try {
        (void)client.answer_task_inputs(
            pending, mcp::call_args::StopToken{stop.get_token()},
            mcp::call_args::OnRoots{[&](const mcp::RootsRequest &) {
                stop.request_stop();
                return std::vector<mcp::Root>{{"file:///workspace"}};
            }});
    } catch (const mcp::CallError &error) {
        cancelled = error.kind() == mcp::CallError::Kind::cancelled;
    }
    check(cancelled && !event->take_response("files") &&
              client.get_task(id).at("inputRequests").contains("files"),
          "Cancellation inside the callback prevents the update");
    unsigned prompts = 0;
    check(client.answer_task_inputs(
              pending, mcp::call_args::OnRoots{[&](const mcp::RootsRequest &input) {
                  ++prompts;
                  check(input.key == "files", "Task input callback receives its key");
                  return std::vector<mcp::Root>{{"file:///workspace"}};
              }}) &&
              prompts == 1 && client.get_task(id).at("status") == "working" &&
              event->take_response("files") == roots,
          "The client submits a typed response for the selected task snapshot");
    check(event->complete(mcp::ToolResult::text("done")),
          "external event completes task");
    check(client.get_task(id).at("result").at("content").at(0).at("text") ==
              "done",
          "final task result");
    const auto other =
        client.call_with_tasks("wait").at("taskId").get<std::string>();
    client.cancel_task(other);
    check(event->stop_token().stop_requested() &&
              !event->complete(mcp::ToolResult::text("late")) &&
              client.get_task(other).at("status") == "cancelled",
          "terminal cancellation wins");
    try {
        (void)client.get_task("missing");
        check(false, "nonexistent task accepted");
    } catch (const mcp::CallError &error) {
        check(error.code() == -32602, "unknown task identifier");
    }

    for (int retry = 0; retry < 5; ++retry) {
        bool rejected = false;
        try {
            (void)client.call_with_tasks("separate", {{"value", "invalid"}});
        } catch (const mcp::CallError &error) {
            rejected = error.kind() == mcp::CallError::Kind::tool;
        }
        check(rejected && !typed_event,
              "typed task validates arguments before allocating a task");
    }
    auto typed_call = client.call_with_tasks<SeparateContract>(
        {.value = 41}, mcp::call_args::StopToken{std::stop_token{}});
    const auto &typed_task = std::get<mcp::RemoteTask>(typed_call);
    const auto working = client.get_task<SeparateContract>(typed_task.id);
    check(!working.result && working.response.at("status") == "working",
          "typed polling preserves an unfinished snapshot");
    check(typed_input == 41 && typed_event &&
              typed_event->complete(mcp::result(
                  mcp::Structured{typed_input + 1}, mcp::TextContent{"computed"})),
          "external worker completes a task using its typed output");
    const auto completed = client.get_task<SeparateContract>(typed_task.id);
    check(completed.result && completed.result->value == 42 &&
              completed.result->response.at("content").at(0).at("text") == "computed" &&
              completed.response.at("status") == "completed",
          "typed polling decodes the scalar and preserves its content");
    bool wrong_contract = false;
    try {
        (void)client.get_task<EmptyResultContract>(typed_task.id);
    } catch (const mcp::CallError &error) {
        wrong_contract = error.kind() == mcp::CallError::Kind::invalid_result;
    }
    check(wrong_contract, "typed polling rejects an incompatible result");
    const auto inline_call = client.call_with_tasks<MalformedResultContract>();
    check(std::get<mcp::TypedCallResult<int>>(inline_call).value == 0,
          "typed task negotiation decodes an immediate result");
    check(client.call<SeparateContract>({.value = 41}).value == 42,
          "typed task fallback returns the same contract without negotiation");

    const auto void_call = client.call_with_tasks<EmptyResultContract>();
    const auto &void_task = std::get<mcp::RemoteTask>(void_call);
    const auto empty = client.get_task<EmptyResultContract>(void_task.id);
    check(completed_void && empty.result &&
              empty.result->response.at("structuredContent") ==
                  mcp::Json::object(),
          "a typed task supports void input and output");

    const auto failed_id =
        client.call_with_tasks("wait").at("taskId").get<std::string>();
    check(event->fail(-32603, "execution failed"),
          "fixture records a task error");
    const auto failed = client.get_task<SeparateContract>(failed_id);
    check(!failed.result && failed.response.at("status") == "failed" &&
              failed.response.at("error").at("code") == -32603,
          "typed polling preserves a task protocol error");

    const auto tool_error_id =
        client.call_with_tasks("wait").at("taskId").get<std::string>();
    check(event->complete(mcp::ToolResult::error(
              "rejected input", {.code = "approval_denied"})),
          "fixture records a completed tool error");
    bool tool_error = false;
    try {
        (void)client.get_task<SeparateContract>(tool_error_id);
    } catch (const mcp::CallError &error) {
        const auto detail = error.tool_error_details();
        tool_error = error.kind() == mcp::CallError::Kind::tool &&
                     std::string_view(error.what()) == "rejected input" &&
                     detail && detail->code == "approval_denied";
    }
    check(tool_error,
          "typed polling reports a completed tool error distinctly");

#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
    const auto domain_call =
        client.call_with_tasks<SeparateContract>({.value = -1});
    const auto &domain_task = std::get<mcp::RemoteTask>(domain_call);
    check(typed_event && typed_event->complete(std::expected<int, ArithmeticError>{
                             std::unexpected(ArithmeticError::negative)}),
          "typed Task completes with an application error");
    bool domain_error = false;
    try {
        (void)client.get_task<SeparateContract>(domain_task.id);
    } catch (const mcp::CallError &error) {
        const auto details = error.tool_error_details();
        domain_error = error.kind() == mcp::CallError::Kind::tool &&
                       std::string_view(error.what()) == "Use a nonnegative value" &&
                       details && details->code == "negative_value" &&
                       details->path == "/value" &&
                       details->details.at("minimum") == 0;
    }
    check(domain_error, "typed Task preserves the public error traits");
#endif

    mcp::Session legacy_session;
    mcp::Client legacy({[&](const mcp::Json &msg, auto) {
                            reply = server.dispatch(legacy_session, msg);
                        },
                        [&] { return std::exchange(reply, std::nullopt); }});
    (void)legacy.initialize("legacy-tasks", "1");
    check(legacy.call_dynamic("optional_task").at("content").at(0).at("text") ==
              "immediate",
          "legacy client receives the synchronous task fallback");
    check(legacy.call<SeparateContract>({.value = 41}).value == 42,
          "legacy typed task fallback wraps the scalar result for the client");
}

void test_dynamic_task_definition() {
    using namespace std::chrono_literals;
    mcp::Server server{"task-definition", "1"};
    server.enable_tasks(std::make_shared<mcp::TaskStore>());
    std::optional<mcp::TaskHandle> handle;
    unsigned submissions = 0;
    const auto input = mcp::arguments().schema();
    const mcp::Json output{{"type", "object"}, {"required", {"state"}},
                           {"properties", {{"state", {{"type", "string"}}}}}};
    const mcp::Json metadata{{"example/approval", true}};
    auto tool = mcp::ToolDefinition::contextual(
        "defer", input,
        [&, state = std::make_unique<std::string>("pending")](
            const mcp::RequestContext &, const mcp::Json &) {
            ++submissions;
            return mcp::ToolResult::structured({{"state", *state}});
        });
    tool.output_schema(output).title("Submit proposal").description("Request approval")
        .read_only(false).metadata(metadata).require_scope("tasks:write");
    tool.icons({mcp::Icon{.src = "https://example.com/approval.png"}});
    std::optional<mcp::ClientInfo> starter_client;
    const auto start = [&](mcp::TaskHandle task, const mcp::RequestContext &ctx,
                           const mcp::Json &) {
        if (ctx.capabilities().supports_tasks() && !ctx.can_report_progress()) {
            starter_client = ctx.client().snapshot();
        }
        ++submissions;
        handle = std::move(task);
    };
    for (auto ttl : {0ms, -1ms, std::chrono::milliseconds::max()}) {
        bool rejected = false;
        try {
            server.add_task_tool(mcp::ToolDefinition::contextual("invalid", input, {}),
                                 start, ttl);
        } catch (const std::invalid_argument &) {
            rejected = true;
        }
        check(rejected, "The built-in store rejects invalid TTLs at registration");
    }
    server.add_task_tool(std::move(tool), start, 22s);
    const mcp::AuthContext alice{
        .subject = "alice", .issuer = "host", .scopes = {"tasks:write"}};
    auto reduced = alice;
    reduced.scopes.clear();
    mcp::Session session;
    const auto invoke = [&](std::string method, mcp::Json params,
                            const mcp::AuthContext &auth, bool tasks = true) {
        params["_meta"] = {
            {"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
            {"io.modelcontextprotocol/clientInfo", {{"name", "test"}, {"version", "1"}}},
            {"io.modelcontextprotocol/clientCapabilities", mcp::Json::object()}};
        if (tasks) {
            params["_meta"]["io.modelcontextprotocol/clientCapabilities"] = {
                {"extensions", {{"io.modelcontextprotocol/tasks", mcp::Json::object()}}}};
        }
        return *server.dispatch(session, request(std::move(method), std::move(params)),
                                {}, &auth);
    };
    const auto listed = invoke("tools/list", mcp::Json::object(), alice)
                            .at("result").at("tools").at(0);
    check(listed.at("name") == "defer" && listed.at("title") == "Submit proposal" &&
              listed.at("description") == "Request approval" &&
              listed.at("inputSchema") == input && listed.at("outputSchema") == output &&
              listed.at("annotations").at("readOnlyHint") == false &&
              listed.at("_meta") == metadata &&
              listed.at("icons").at(0).at("src") == "https://example.com/approval.png",
          "Task registration preserves the full tool descriptor");
    const auto fallback = invoke("tools/call", {{"name", "defer"}}, alice, false)
                              .at("result");
    check(fallback.at("resultType") == "complete" &&
              fallback.at("structuredContent").at("state") == "pending" &&
              submissions == 1 && !handle,
          "The definition handler supplies the immediate result without creating a task");
    mcp::Session legacy_session;
    auto init = request("initialize", {
        {"protocolVersion", "2025-11-25"},
        {"clientInfo", {{"name", "legacy"}, {"version", "1"}}},
        {"capabilities", {{"extensions", {
            {"io.modelcontextprotocol/tasks", mcp::Json::object()}}}}}});
    init["id"] = 0;
    check(server.dispatch(legacy_session, init, {}, &alice)->contains("result"),
          "Legacy initialization accepts extra extension settings");
    (void)server.dispatch(legacy_session, {{"jsonrpc", "2.0"},
                          {"method", "notifications/initialized"}}, {}, &alice);
    const auto legacy_result = server.dispatch(
        legacy_session, request("tools/call", {{"name", "defer"}}), {}, &alice)->at("result");
    check(!legacy_result.contains("resultType") &&
              legacy_result.at("structuredContent").at("state") == "pending" &&
              submissions == 2 && !handle,
          "Legacy initialization cannot negotiate modern Tasks");
    const auto created = invoke("tools/call", {{"name", "defer"}}, alice).at("result");
    const auto id = created.at("taskId").get<std::string>();
    check(starter_client && starter_client->name == "test" && starter_client->version == "1",
          "task starter can retain modern client information after dispatch");
    check(created.at("resultType") == "task" && created.at("ttlMs") == 22000 &&
              handle && submissions == 3,
          "Negotiation starts exactly one task with the configured TTL");
    check(handle->request_input(mcp::FormElicitation{
              "confirm", "Continue?",
              {{"type", "object"}, {"properties", mcp::Json::object()}}}) &&
              invoke("tasks/get", {{"taskId", id}}, alice).at("result")
                  .at("status") == "input_required",
          "The built-in store exposes intermediate state through tasks/get");
    const mcp::Json update{
        {"taskId", id},
        {"inputResponses", {{"confirm", {{"action", "accept"},
                                         {"content", mcp::Json::object()}}}}}};
    check(invoke("tasks/get", {{"taskId", id}}, reduced).contains("error") &&
              invoke("tasks/update", update, reduced).contains("error") &&
              invoke("tasks/cancel", {{"taskId", id}}, reduced).contains("error") &&
              !handle->stop_token().stop_requested(),
          "Task operations recheck the scopes from the tool definition");
    check(invoke("tasks/update", update, alice).contains("result"),
          "The owner can still respond after a denied request");
    const auto copy = *handle;
    check(copy.complete_with_status(mcp::ToolResult::text("missing data")) ==
              mcp::TaskCompletionStatus::invalid_result &&
              handle->snapshot().at("status") == "working",
          "A copied handle rejects unstructured success without consuming the task");
    check(handle->complete(mcp::ToolResult::structured({{"state", "applied"}})) &&
              invoke("tasks/get", {{"taskId", id}}, alice).at("result").at("result")
                  .at("structuredContent").at("state") == "applied",
          "A valid structured result can complete the same task");
    const auto next = invoke("tools/call", {{"name", "defer"}}, alice).at("result");
    check(submissions == 4 && handle->complete(mcp::ToolResult::error("Rejected")),
          "Domain errors can complete a task with an output schema");
    const auto failed = invoke("tasks/get", {{"taskId", next.at("taskId")}}, alice)
                            .at("result");
    check(failed.at("status") == "completed" && failed.at("result").at("isError") == true,
          "Domain errors remain completed tool results");
}

void test_custom_task_storage() {
    using namespace std::chrono_literals;
    class Execution final : public mcp::TaskExecution {
      public:
        std::stop_token stop_token() const override { return stop.get_token(); }
        mcp::Json snapshot() const override { return wire; }
        bool complete(mcp::Json result) override {
            if (stop.stop_requested() || wire.at("status") != "working") {
                return false;
            }
            wire["status"] = "completed";
            wire["result"] = std::move(result);
            return true;
        }
        bool fail(int code, std::string message) override {
            wire["status"] = "failed";
            wire["error"] = {{"code", code}, {"message", std::move(message)}};
            return true;
        }
        bool request_input(std::string key, mcp::Json request) override {
            wire["status"] = "input_required";
            wire["inputRequests"] = {{std::move(key), std::move(request)}};
            return true;
        }
        std::optional<mcp::Json> take_response(std::string_view key) override {
            const auto it = responses.find(key);
            if (it == responses.end()) {
                return std::nullopt;
            }
            auto response = std::move(*it);
            responses.erase(it);
            return response;
        }
        mcp::Json wire;
        mcp::Json responses = mcp::Json::object();
        std::stop_source stop;
    };
    class Storage final : public mcp::TaskStorage {
      public:
        mcp::TaskHandle create(const mcp::AuthContext *auth,
                               std::vector<std::string> required_scopes,
                               std::optional<std::chrono::milliseconds> ttl) override {
            owner = auth->subject;
            issuer = auth->issuer;
            scopes = std::move(required_scopes);
            observed_ttl = ttl;
            execution = std::make_shared<Execution>();
            execution->wire = {
                {"taskId", "external-" + std::to_string(++count)},
                {"status", "working"}, {"ttlMs", ttl.value_or(1s).count()},
                {"createdAt", "2026-12-01T00:00:00Z"},
                {"lastUpdatedAt", "2026-12-01T00:00:00Z"}};
            return mcp::TaskHandle(execution);
        }
        std::optional<mcp::Json> get(const std::string &id,
                                     const mcp::AuthContext *auth) const override {
            if (fail_reads) {
                throw std::runtime_error("private storage details");
            }
            return permits(id, auth) ? std::optional{execution->snapshot()}
                                     : std::nullopt;
        }
        bool cancel(const std::string &id, const mcp::AuthContext *auth) override {
            if (!permits(id, auth)) {
                return false;
            }
            execution->wire["status"] = "cancelled";
            execution->stop.request_stop();
            return true;
        }
        bool update(const std::string &id, const mcp::Json &responses,
                    const mcp::AuthContext *auth) override {
            if (!permits(id, auth)) {
                return false;
            }
            execution->responses = responses;
            execution->wire.erase("inputRequests");
            execution->wire["status"] = "working";
            return true;
        }

        std::shared_ptr<Execution> execution;
        std::optional<std::chrono::milliseconds> observed_ttl;
        std::string owner;
        std::string issuer;
        std::vector<std::string> scopes;
        unsigned count = 0;
        bool fail_reads = false;

      private:
        bool permits(const std::string &id, const mcp::AuthContext *auth) const {
            return execution && execution->wire.at("taskId") == id &&
                   auth && auth->subject == owner && auth->issuer == issuer &&
                   mcp::detail::permits_scopes(auth, scopes);
        }
    };
    auto storage = std::make_shared<Storage>();
    mcp::Server server{"custom-tasks", "1"};
    server.enable_task_storage(storage);
    std::optional<mcp::TaskHandle> handle;
    const auto start = [&](mcp::TaskHandle task, const mcp::RequestContext &,
                           const mcp::Json &) { handle = std::move(task); };
    server.add_task_tool("defer", "", mcp::arguments().schema(), start,
                         {"tasks:write"}, {}, 22s);
    auto definition = mcp::ToolDefinition::contextual(
        "structured", mcp::arguments().schema(), {}, mcp::Json{{"type", "object"}});
    definition.require_scope("tasks:write");
    server.add_task_tool(std::move(definition), start);
    const mcp::AuthContext alice{
        .subject = "alice", .issuer = "host", .scopes = {"tasks:write"}};
    auto bob = alice;
    bob.subject = "bob";
    mcp::Session session;
    const auto invoke = [&](std::string method, mcp::Json params,
                            const mcp::AuthContext &auth) {
        params["_meta"] = {
            {"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
            {"io.modelcontextprotocol/clientCapabilities",
             {{"extensions", {{"io.modelcontextprotocol/tasks", mcp::Json::object()}}}}}};
        return *server.dispatch(session, request(std::move(method), std::move(params)),
                                {}, &auth);
    };
    const auto created = invoke("tools/call", {{"name", "defer"}}, alice).at("result");
    const auto id = created.at("taskId").get<std::string>();
    check(created.at("resultType") == "task" && handle &&
              storage->observed_ttl == 22s && storage->owner == "alice" &&
              storage->scopes == std::vector<std::string>{"tasks:write"},
          "The server forwards task ownership, scopes and TTL to custom storage");
    check(handle->request_input(mcp::FormElicitation{
              "confirm", "Continue?",
              {{"type", "object"}, {"properties", mcp::Json::object()}}}) &&
              invoke("tasks/get", {{"taskId", id}}, alice).at("result")
                  .at("status") == "input_required",
          "A custom handle exposes intermediate state through tasks/get");
    const mcp::Json update{
        {"taskId", id},
        {"inputResponses", {{"confirm", {{"action", "accept"},
                                         {"content", mcp::Json::object()}}}}}};
    check(invoke("tasks/update", update, bob).contains("error") &&
              !handle->take_response("confirm") &&
              invoke("tasks/update", update, alice).contains("result") &&
              handle->take_response("confirm")->at("action") == "accept",
          "Input responses reach the custom handle only for its owner");
    check(handle->complete(mcp::ToolResult::text("stored")) &&
              invoke("tasks/get", {{"taskId", id}}, alice).at("result").at("result")
                  .at("resultType") == "complete",
          "The custom execution provider receives a complete MCP tool result");
    check(handle->complete_with_status(mcp::ToolResult::text("duplicate")) ==
              mcp::TaskCompletionStatus::provider_rejected,
          "Legacy custom providers keep their boolean rejection contract");
    storage->fail_reads = true;
    const auto failure = invoke("tasks/get", {{"taskId", id}}, alice).at("error");
    check(failure.at("code") == -32603 && failure.at("message") == "Task provider failed",
          "Custom task backend failures return a sanitized protocol error");
    storage->fail_reads = false;
    const auto next = invoke("tools/call", {{"name", "defer"}}, alice).at("result");
    check(invoke("tasks/cancel", {{"taskId", next.at("taskId")}}, alice)
                  .contains("result") &&
              handle->stop_token().stop_requested() &&
              !handle->complete(mcp::ToolResult::text("too late")),
          "Custom task cancellation reaches application workers");
    const auto structured = invoke("tools/call", {{"name", "structured"}}, alice).at("result");
    check(structured.at("resultType") == "task" &&
              storage->scopes == std::vector<std::string>{"tasks:write"} &&
              handle->complete_with_status(mcp::ToolResult::text("missing data")) ==
                  mcp::TaskCompletionStatus::invalid_result &&
              storage->execution->wire.at("status") == "working" &&
              handle->complete(mcp::ToolResult::structured(mcp::Json::object())),
          "Custom storage receives only the valid completion for a structured tool");
}

} // namespace mcp_test
