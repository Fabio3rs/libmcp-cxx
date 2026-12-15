#include "approval_queue.hpp"

#include <mcp/client.hpp>
#include <mcp/server.hpp>

#include <chrono>
#include <exception>
#include <future>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <utility>

namespace {
using namespace std::chrono_literals;
using example::ApprovalQueue;
using example::PendingExport;
using mcp::Json;
using Status = mcp::TaskCompletionStatus;

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void register_export(mcp::Server &server, ApprovalQueue &queue) {
    auto input = mcp::arguments(mcp::arg<std::string>("project")).schema();
    input["properties"]["project"]["minLength"] = 1;
    auto tool = mcp::ToolDefinition::contextual(
        "export_project", std::move(input),
        [](const mcp::RequestContext &, const Json &) {
            // Never bypass approval when the peer cannot receive a Task.
            return mcp::ToolResult::error(
                "Export requires asynchronous approval");
        });
    tool.description("Request approval for an export")
        .output_schema({{"type", "object"},
                        {"properties", {{"exported", {{"type", "string"}}}}},
                        {"required", {"exported"}}})
        .execution(mcp::ToolExecution::Concurrent);

    server.add_task_tool(
        std::move(tool),
        [&queue](mcp::TaskHandle task, const mcp::RequestContext &ctx,
                 const Json &args) {
            const auto project = args.find("project");
            if (args.size() != 1 || project == args.end() ||
                !project->is_string() ||
                project->get_ref<const std::string &>().empty()) {
                throw mcp::ToolError("Expected a project name");
            }
            // The queue owns the handle, client strings and arguments.
            switch (queue.submit(
                {std::move(task), ctx.client().snapshot(), args})) {
            case ApprovalQueue::Admission::queued:
                return;
            case ApprovalQueue::Admission::full:
                throw mcp::ToolError("Approval queue full");
            case ApprovalQueue::Admission::closed:
                throw mcp::ToolError("Approval queue closed");
            }
        },
        30min);
}

// Called by the host when a decision arrives, after the starter has returned.
Status decide(PendingExport operation, bool approved) {
    if (operation.task.stop_token().stop_requested()) {
        return Status::inactive;
    }
    // This synthetic export only constructs a result. A real host must
    // revalidate the operation and coordinate any irreversible effects.
    const auto result =
        approved ? mcp::ToolResult::structured(
                       {{"exported", operation.arguments.at("project")}})
                 : mcp::ToolResult::error("Export declined");
    const auto status = operation.task.complete_with_status(result);
    if (status != Status::completed && status != Status::inactive) {
        if (!operation.task.fail(-32603, "Unable to store export result")) {
            std::cerr << "Could not record export failure\n";
        }
    }
    return status;
}

void exercise(mcp::Server &server, ApprovalQueue &queue, mcp::TaskStore &store,
              mcp::ProtocolVersion version) {
    // In-process transport keeps the example independent of GUI and HTTP.
    mcp::Session session;
    std::optional<Json> response;
    mcp::Client client({
        [&](const Json &message, auto) {
            response = server.dispatch(session, message);
        },
        [&] { return std::exchange(response, std::nullopt); },
    });
    (void)client.connect(version, "editor", "1");
    // Even a modern client can omit Tasks for an individual call.
    try {
        (void)client.call_dynamic("export_project", {{"project", "immediate"}});
        throw std::runtime_error("An immediate export bypassed approval");
    } catch (const mcp::CallError &error) {
        require(error.kind() == mcp::CallError::Kind::tool && !queue.take(),
                "Unexpected fallback result");
    }

    if (version == mcp::ProtocolVersion::v2025_11_25) {
        return;
    }

    const auto submit = [&](const char *name) {
        return client.call_with_tasks("export_project", {{"project", name}})
            .at("taskId")
            .get<std::string>();
    };
    const auto take = [&] {
        auto item = queue.take();
        require(item.has_value(), "Missing pending export");
        return std::move(*item);
    };

    const auto first = submit("assembly");
    require(client.get_task(first).at("status") == "working",
            "Expected pending task");
    const auto busy = submit("overflow");
    require(client.get_task(busy).at("result").at("isError") == true,
            "Queue did not reject overflow");
    auto pending = take();
    require(pending.client && pending.client->name == "editor",
            "Client snapshot was lost");
    const auto handle = pending.task;
    require(decide(std::move(pending), true) == Status::completed,
            "Approval did not complete");
    require(handle.complete_with_status(mcp::ToolResult::error("Late reply")) ==
                    Status::inactive &&
                client.get_task(first)
                        .at("result")
                        .at("structuredContent")
                        .at("exported") == "assembly",
            "Late completion replaced the approved result");

    const auto denied = submit("draft");
    require(decide(take(), false) == Status::completed &&
                client.get_task(denied).at("result").at("isError") == true,
            "A refusal must be a tool error");

    const auto cancelled = submit("cancelled");
    client.cancel_task(cancelled);
    require(decide(take(), true) == Status::inactive &&
                client.get_task(cancelled).at("status") == "cancelled",
            "Late approval after cancellation");

    // Use a short-lived handle from the same store to demonstrate expiry
    // without changing the registered tool's TTL or sleeping in a worker.
    auto expiring = store.create(nullptr, {}, 20ms);
    std::promise<void> stopped;
    auto expired = stopped.get_future();
    std::stop_callback signal(expiring.stop_token(),
                              [&] { stopped.set_value(); });
    require(queue.submit({expiring, {}, {{"project", "expired"}}}) ==
                    ApprovalQueue::Admission::queued &&
                expired.wait_for(3s) == std::future_status::ready &&
                decide(take(), true) == Status::inactive,
            "Expired work was not discarded");

    const auto last = submit("shutdown");
    queue.close();
    require(client.get_task(last).at("status") == "failed" &&
                client.get_task(submit("closed")).at("result").at("isError") ==
                    true &&
                !queue.take(),
            "Shutdown left an export queued");
}
} // namespace

int main() {
    try {
        ApprovalQueue queue{1};
        auto store = std::make_shared<mcp::TaskStore>();
        mcp::Server server{"external-approval", "1"};
        server.enable_tasks(store);
        register_export(server, queue);
        exercise(server, queue, *store, mcp::ProtocolVersion::v2025_11_25);
        exercise(server, queue, *store, mcp::ProtocolVersion::v2026_07_28);
        std::cout << "External approval checks passed\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
