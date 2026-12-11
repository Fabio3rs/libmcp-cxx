#include <mcp/client.hpp>
#include <mcp/protocol.hpp>
#include <mcp/server.hpp>
#include <mcp/types.hpp>

#include "protocol_messages.hpp"
#include "schema_compatibility.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <variant>

namespace mcp {
namespace {

namespace protocol = detail::protocol;

bool legacy_probe_rejection(const CallError &error,
                            ClientTransport::Kind transport) {
    if (error.kind() == CallError::Kind::legacy_endpoint) {
        return true;
    }
    const auto code = error.code();
    const bool modern_error = code && protocol::modern_error_code(*code);
    return transport == ClientTransport::Kind::message_stream &&
           error.kind() == CallError::Kind::rpc && !modern_error;
}

} // namespace

// Keep the existing exported signature for compiled clients.
// NOLINTNEXTLINE(performance-unnecessary-value-param)
CallError::CallError(Kind kind, std::string message,
                     std::optional<std::int64_t> code, Json data)
    : std::runtime_error(message), kind_(kind), code_(code),
      data_(std::move(data)) {}

Client::Client(ClientTransport transport) : transport_(std::move(transport)) {
    if (!transport_.send || !transport_.receive) {
        throw std::invalid_argument("Incomplete MCP client transport");
    }
}

void Client::send(const Json &message) {
    try {
        if (call_control_) {
            transport_.send_controlled(message, version_, *call_control_);
        } else {
            transport_.send(message, version_);
        }
    } catch (const CallError &) {
        if (call_control_ && transport_.receive_controlled) {
            failed_ = true;
        }
        throw;
    } catch (const std::exception &error) {
        failed_ = true;
        throw CallError(CallError::Kind::transport, error.what());
    }
}

std::uint64_t Client::request_id() {
    if (failed_ || async_->stop.stop_requested()) {
        throw std::logic_error("MCP client transport is no longer usable");
    }
    auto id = next_id_->load(std::memory_order_relaxed);
    do {
        if (id == std::numeric_limits<std::uint64_t>::max()) {
            throw std::overflow_error("MCP request ID space exhausted");
        }
    } while (!next_id_->compare_exchange_weak(id, id + 1,
                                              std::memory_order_relaxed));
    return id;
}

Json Client::receive_response(const std::stop_token &legacy_handshake) {
    for (;;) {
        std::optional<Json> message;
        try {
            message = call_control_ && transport_.receive_controlled
                          ? transport_.receive_controlled(*call_control_)
                          : transport_.receive();
            if (!message) {
                throw std::runtime_error("MCP server closed the transport");
            }
        } catch (const CallError &) {
            failed_ = true;
            throw;
        } catch (const std::exception &error) {
            failed_ = true;
            throw CallError(CallError::Kind::transport, error.what());
        }
        const auto envelope = protocol::read_envelope(*message);
        if (std::holds_alternative<protocol::Notification>(envelope)) {
            continue;
        }
        if (const auto *request = std::get_if<protocol::Request>(&envelope)) {
            if (legacy_handshake.stop_requested()) {
                version_.reset();
            }
            if (version_ != ProtocolVersion::v2026_07_28 &&
                request->operation.method == protocol::Method::ping &&
                request->operation.params.is_object()) {
                send(protocol::write_success(request->id, Json::object()));
            } else {
                send(rpc_error(protocol::write_id(request->id),
                               detail::protocol::error_code::method_not_found,
                               "Unsupported server request"));
            }
            continue;
        }
        const auto *response = std::get_if<protocol::Response>(&envelope);
        if ((response != nullptr) && abandoned_probe_ &&
            protocol::matches_numeric_id(response->id, *abandoned_probe_)) {
            abandoned_probe_.reset();
            continue;
        }
        return std::move(*message);
    }
}

Json Client::decode_response(const Json &message, std::uint64_t id) {
    const auto envelope = protocol::read_envelope(message);
    const auto *response = std::get_if<protocol::Response>(&envelope);
    if ((response == nullptr) ||
        !protocol::matches_numeric_id(response->id, id) ||
        std::holds_alternative<protocol::InvalidResponse>(response->payload)) {
        failed_ = true;
        throw CallError(CallError::Kind::protocol,
                        "Invalid or mismatched MCP response", {}, message);
    }
    if (const auto *error =
            std::get_if<protocol::RemoteRpcError>(&response->payload)) {
        throw CallError(
            CallError::Kind::rpc, std::string(error->message), error->code,
            (error->data != nullptr) ? *error->data : Json(nullptr));
    }
    return std::get<std::reference_wrapper<const Json>>(response->payload)
        .get();
}

Json Client::exchange(std::string_view method, Json params, bool tasks) {
    const auto id = request_id();
    if (tasks && !tasks_) {
        throw CallError(CallError::Kind::protocol,
                        "Tasks extension unavailable");
    }
    if (version_ == ProtocolVersion::v2026_07_28) {
        auto &meta = *params.emplace("_meta", request_metadata_).first;
        if (tasks) {
            auto &capabilities = meta.at(protocol::capabilities_key);
            auto &extensions =
                *capabilities.emplace("extensions", Json::object()).first;
            extensions.emplace(protocol::tasks_extension, Json::object());
        }
    }
    send(protocol::write_request(id, method, std::move(params)));
    auto message = [&] {
        try {
            return receive_response();
        } catch (const CallError &error) {
            if (call_control_ && transport_.receive_controlled &&
                (error.kind() == CallError::Kind::cancelled ||
                 error.kind() == CallError::Kind::timeout)) {
                try {
                    const ClientTransport::CallControl cancellation{
                        std::chrono::steady_clock::now() +
                            std::chrono::milliseconds(20),
                        {}};
                    auto notification =
                        protocol::write_notification("notifications/cancelled");
                    notification["params"] = {{"requestId", id}};
                    transport_.send_controlled(notification, version_,
                                               cancellation);
                } catch (...) {
                    // The stream was already retired by receive_response.
                }
            }
            throw;
        }
    }();
    auto result = decode_response(message, id);
    if (version_ == ProtocolVersion::v2026_07_28 &&
        (!result.contains("resultType") ||
         (result.at("resultType") != "complete" &&
          !(tasks && method == "tools/call" &&
            result.at("resultType") == "task")))) {
        throw CallError(CallError::Kind::invalid_result,
                        "Expected complete MCP result", {}, result);
    }
    return result;
}

Json Client::accept_initialize(Json result) {
    const auto negotiated = protocol::read_initialize_result(result);
    if (!negotiated) {
        failed_ = true;
        throw CallError(CallError::Kind::protocol,
                        "Invalid or unsupported initialize result", {},
                        std::move(result));
    }
    resources_ = negotiated->capabilities.resources;
    prompts_ = negotiated->capabilities.prompts;
    completions_ = negotiated->capabilities.completions;
    version_ = negotiated->version;
    send(protocol::write_notification("notifications/initialized"));
    tools_ = negotiated->capabilities.tools ? ToolsState::available
                                            : ToolsState::unavailable;
    return result;
}

// Keep the existing exported signature for compiled clients.
// NOLINTNEXTLINE(performance-unnecessary-value-param)
Json Client::initialize(std::string name, std::string version) {
    if (version_) {
        throw std::logic_error("MCP client already initialized");
    }
    return accept_initialize(exchange(
        "initialize", protocol::write_params(protocol::InitializeRequest{
                          .requested_version = protocol_version,
                          .capabilities = {protocol::empty_object()},
                          .client = {.name = name, .version = version},
                      })));
}

void Client::prepare_discovery(std::string_view name,
                               std::string_view version) {
    if (version_) {
        throw std::logic_error("MCP client already connected");
    }
    request_metadata_ = {
        {
            protocol::version_key,
            protocol_version_name(ProtocolVersion::v2026_07_28),
        },
        {protocol::capabilities_key, Json::object()},
    };
    if (!name.empty() || !version.empty()) {
        request_metadata_.emplace(
            protocol::client_info_key,
            protocol::write_implementation({.name = name, .version = version}));
    }
    version_ = ProtocolVersion::v2026_07_28;
}

Json Client::accept_discovery(Json result) {
    const auto versions = result.find("supportedVersions");
    const auto caps = result.find("capabilities");
    if (!result.contains("resultType") ||
        result.at("resultType") != "complete" || versions == result.end() ||
        !versions->is_array() ||
        std::none_of(versions->begin(), versions->end(),
                     [](const Json &item) {
                         return item == protocol_version_name(
                                            ProtocolVersion::v2026_07_28);
                     }) ||
        caps == result.end() || !caps->is_object() ||
        !protocol::optional_object_member(*caps, "tools") ||
        !protocol::optional_object_member(*caps, "resources") ||
        !protocol::optional_object_member(*caps, "prompts") ||
        !protocol::optional_object_member(*caps, "completions")) {
        throw CallError(CallError::Kind::invalid_result,
                        "Invalid server/discover result", {}, result);
    }
    resources_ = caps->contains("resources");
    prompts_ = caps->contains("prompts");
    completions_ = caps->contains("completions");
    tasks_ = protocol::supports_tasks(*caps);
    tools_ = caps->contains("tools") ? ToolsState::available
                                     : ToolsState::unavailable;
    return result;
}

Json Client::connect(ProtocolVersion version, std::string name,
                     std::string client_version) {
    if (version == ProtocolVersion::v2025_11_25) {
        return initialize(std::move(name), std::move(client_version));
    }
    prepare_discovery(name, client_version);
    try {
        return accept_discovery(exchange("server/discover", Json::object()));
    } catch (...) {
        version_.reset();
        throw;
    }
}

Json Client::probe_stream(std::string_view name, std::string_view version) {
    prepare_discovery(name, version);
    try {
        const auto probe_id = request_id();
        const auto init_id = request_id();
        const auto init = protocol::write_request(
            init_id, "initialize",
            protocol::write_params(protocol::InitializeRequest{
                .requested_version = protocol_version,
                .capabilities = {protocol::empty_object()},
                .client = {.name = name, .version = version},
            }));
        send(protocol::write_request(probe_id, "server/discover",
                                     {{"_meta", request_metadata_}}));

        // Only the writer runs on a timer. A silent peer can keep the reader
        // blocked until initialize, even with an ordinary blocking streambuf.
        std::stop_source legacy_handshake;
        std::exception_ptr write_error;
        Json first;
        {
            std::jthread timer([&](const std::stop_token &done) {
                std::mutex mutex;
                std::unique_lock lock(mutex);
                std::condition_variable_any changed;
                changed.wait_for(lock, done, transport_.discovery_timeout,
                                 [] { return false; });
                if (done.stop_requested()) {
                    return;
                }
                try {
                    legacy_handshake.request_stop();
                    transport_.send(init, std::nullopt);
                } catch (...) {
                    write_error = std::current_exception();
                }
            });
            first = receive_response(legacy_handshake.get_token());
        }
        if (write_error) {
            failed_ = true;
            try {
                std::rethrow_exception(write_error);
            } catch (const std::exception &error) {
                throw CallError(CallError::Kind::transport, error.what());
            }
        }
        if (!legacy_handshake.stop_requested()) {
            try {
                return accept_discovery(decode_response(first, probe_id));
            } catch (const CallError &error) {
                if (!legacy_probe_rejection(error, transport_.kind)) {
                    throw;
                }
            }
            version_.reset();
            send(init);
            return accept_initialize(
                decode_response(receive_response(), init_id));
        }

        // The deadline selected legacy and initialize is already on the wire.
        // A late discovery reply may arrive before or after its response.
        version_.reset();
        abandoned_probe_ = probe_id;
        const auto envelope = protocol::read_envelope(first);
        if (const auto *reply = std::get_if<protocol::Response>(&envelope);
            (reply != nullptr) &&
            protocol::matches_numeric_id(reply->id, probe_id)) {
            abandoned_probe_.reset();
            first = receive_response();
        }
        return accept_initialize(decode_response(first, init_id));
    } catch (...) {
        version_.reset();
        throw;
    }
}

Json Client::connect_auto(std::string name, std::string client_version) {
    if (transport_.kind == ClientTransport::Kind::message_stream &&
        transport_.discovery_timeout.count() > 0) {
        return probe_stream(name, client_version);
    }
    try {
        return connect(ProtocolVersion::v2026_07_28, name, client_version);
    } catch (const CallError &error) {
        if (!legacy_probe_rejection(error, transport_.kind)) {
            throw;
        }
    }
    return initialize(std::move(name), std::move(client_version));
}

void Client::set_request_capabilities(Json capabilities) {
    if (version_ != ProtocolVersion::v2026_07_28) {
        throw std::logic_error(
            "Per-request capabilities require a modern connection");
    }
    if (!capabilities.is_object()) {
        throw std::invalid_argument("Client capabilities must be an object");
    }
    if (auto extensions = capabilities.find("extensions");
        extensions != capabilities.end()) {
        if (!extensions->is_object() ||
            !std::ranges::all_of(*extensions, [](const Json &value) {
                return value.is_object();
            })) {
            throw std::invalid_argument("Extension settings must be objects");
        }
        if (extensions->contains(protocol::tasks_extension)) {
            throw std::invalid_argument(
                "Use call_with_tasks to negotiate Tasks");
        }
    }
    request_metadata_.at(protocol::capabilities_key) = std::move(capabilities);
}

void Client::ping() {
    if (version_ == ProtocolVersion::v2026_07_28) {
        throw std::logic_error("ping requires a legacy session");
    }
    (void)exchange("ping", Json::object());
}

ProtocolVersion Client::require_tools() const {
    if (tools_ == ToolsState::not_initialized || !version_) {
        throw std::logic_error("Initialize the MCP client first");
    }
    if (tools_ == ToolsState::unavailable) {
        throw CallError(CallError::Kind::protocol,
                        "MCP server did not advertise the tools capability");
    }
    return *version_;
}

// Keep the existing exported signature for compiled clients.
// NOLINTNEXTLINE(performance-unnecessary-value-param)
ToolListPage Client::list_tools(std::optional<std::string> cursor) {
    (void)require_tools();
    auto result = exchange("tools/list", protocol::write_params({cursor}));
    const auto listing = protocol::read_list_tools_result(result);
    if (!listing) {
        throw CallError(CallError::Kind::invalid_result,
                        "Invalid tools/list result", {}, std::move(result));
    }
    ToolListPage page;
    if (listing->next_cursor) {
        page.next_cursor.emplace(*listing->next_cursor);
    }
    page.tools.reserve(listing->tools.size());
    for (const auto &tool : listing->tools) {
        const auto decoded = protocol::read_listed_tool(tool);
        if (!decoded) {
            throw CallError(CallError::Kind::invalid_result,
                            "Invalid tool descriptor", {}, std::move(result));
        }
        page.tools.push_back({
            .name = std::string(decoded->name),
            .descriptor = decoded->descriptor,
        });
    }
    page.response = std::move(result);
    return page;
}

Json Client::list_resources(const std::optional<std::string> &cursor) {
    if (!resources_) {
        throw CallError(CallError::Kind::protocol,
                        "Resource capability unavailable");
    }
    auto result = exchange("resources/list", protocol::write_params({cursor}));
    const auto resources = result.find("resources");
    if (resources == result.end() || !resources->is_array() ||
        (result.contains("nextCursor") &&
         (protocol::read_string(result, "nextCursor") == nullptr)) ||
        !std::ranges::all_of(*resources, [](const Json &item) {
            return protocol::read_string(item, "name") &&
                   protocol::read_string(item, "uri");
        })) {
        throw CallError(CallError::Kind::invalid_result,
                        "Invalid resources/list result", {}, std::move(result));
    }
    return result;
}

Json Client::list_resource_templates(const std::optional<std::string> &cursor) {
    if (!resources_) {
        throw CallError(CallError::Kind::protocol,
                        "Resource capability unavailable");
    }
    auto result =
        exchange("resources/templates/list", protocol::write_params({cursor}));
    const auto templates = result.find("resourceTemplates");
    if (templates == result.end() || !templates->is_array() ||
        (result.contains("nextCursor") &&
         !protocol::read_string(result, "nextCursor")) ||
        !std::ranges::all_of(*templates, [](const Json &item) {
            return protocol::read_string(item, "name") &&
                   protocol::read_string(item, "uriTemplate");
        })) {
        throw CallError(CallError::Kind::invalid_result,
                        "Invalid resources/templates/list result", {},
                        std::move(result));
    }
    return result;
}

Json Client::read_resource(std::string_view uri) {
    if (!resources_) {
        throw CallError(CallError::Kind::protocol,
                        "Resource capability unavailable");
    }
    auto result = exchange("resources/read", {{"uri", uri}});
    const auto contents = result.find("contents");
    if (contents == result.end() || !contents->is_array() ||
        !std::ranges::all_of(*contents, [](const Json &item) {
            return protocol::read_string(item, "uri") &&
                   protocol::optional_object_member(item, "_meta") &&
                   (!item.contains("mimeType") ||
                    protocol::read_string(item, "mimeType")) &&
                   (protocol::read_string(item, "text") ||
                    protocol::read_string(item, "blob"));
        })) {
        throw CallError(CallError::Kind::invalid_result,
                        "Invalid resources/read result", {}, std::move(result));
    }
    return result;
}

CompletionResult Client::complete(const CompletionRequest &request) {
    if (!completions_) {
        throw CallError(CallError::Kind::protocol,
                        "Completion capability unavailable");
    }
    auto params = protocol::write_params(request);
    if (!protocol::read_completion_request(params)) {
        throw std::invalid_argument("Invalid completion reference or argument");
    }
    auto response = exchange("completion/complete", std::move(params));
    if (auto result = protocol::read_completion_result(response)) {
        return std::move(*result);
    }
    throw CallError(CallError::Kind::invalid_result,
                    "Invalid completion response", {}, std::move(response));
}

Json Client::list_prompts(const std::optional<std::string> &cursor) {
    if (!prompts_) {
        throw CallError(CallError::Kind::protocol,
                        "Prompt capability unavailable");
    }
    auto result = exchange("prompts/list", protocol::write_params({cursor}));
    const auto prompts = result.find("prompts");
    if (prompts == result.end() || !prompts->is_array() ||
        (result.contains("nextCursor") &&
         !protocol::read_string(result, "nextCursor")) ||
        !std::ranges::all_of(*prompts, [](const Json &prompt) {
            return protocol::read_string(prompt, "name") != nullptr;
        })) {
        throw CallError(CallError::Kind::invalid_result,
                        "Invalid prompts/list result", {}, std::move(result));
    }
    return result;
}

Json Client::get_prompt(std::string_view name, Json arguments) {
    if (!prompts_) {
        throw CallError(CallError::Kind::protocol,
                        "Prompt capability unavailable");
    }
    if (name.empty() || !arguments.is_object() ||
        !std::ranges::all_of(arguments, [](const Json &argument) {
            return argument.is_string();
        })) {
        throw std::invalid_argument(
            "Prompt requires a name and an object of string arguments");
    }
    auto result = exchange(
        "prompts/get", {{"name", name}, {"arguments", std::move(arguments)}});
    const auto messages = result.find("messages");
    if (messages == result.end() || !messages->is_array() ||
        (result.contains("description") &&
         !protocol::read_string(result, "description")) ||
        !std::ranges::all_of(*messages, [](const Json &message) {
            const auto *role = protocol::read_string(message, "role");
            if (!role || (*role != "user" && *role != "assistant")) {
                return false;
            }
            const auto content = message.find("content");
            if (content == message.end()) {
                return false;
            }
            const auto *type = protocol::read_string(*content, "type");
            return type &&
                   (*type == "text"
                        ? protocol::read_string(*content, "text") != nullptr
                        : protocol::valid_non_text_content(*content, *type));
        })) {
        throw CallError(CallError::Kind::invalid_result,
                        "Invalid prompts/get result", {}, std::move(result));
    }
    return result;
}

RemoteTool Client::find_tool(std::string_view name) {
    if (name.empty()) {
        throw std::invalid_argument("Binding requires a tool name");
    }
    std::optional<std::string> cursor;
    std::unordered_set<std::string> seen;
    constexpr std::size_t max_pages = 1024;
    std::size_t pages = 0;
    do {
        if (++pages > max_pages) {
            throw CallError(CallError::Kind::protocol,
                            "Tool catalog page limit exceeded");
        }
        auto page = list_tools(std::move(cursor));
        for (auto &tool : page.tools) {
            if (tool.name == name) {
                return std::move(tool);
            }
        }
        cursor = std::move(page.next_cursor);
        if (cursor && !seen.insert(*cursor).second) {
            throw CallError(CallError::Kind::protocol,
                            "tools/list repeated a pagination cursor");
        }
    } while (cursor);
    throw CallError(CallError::Kind::binding,
                    "Remote tool not found: " + std::string(name));
}

ToolCompatibility Client::compare_contract(const RemoteTool &tool,
                                           const Json &input,
                                           const std::optional<Json> &output) {
    ToolCompatibility result{
        .input = detail::compare_schema_subset(
            input, tool.descriptor.at("inputSchema")),
        .output =
            {
                .status = Compatibility::unknown,
                .reason = "Remote or local output schema is absent",
            },
    };
    if (output && tool.descriptor.contains("outputSchema")) {
        result.output = detail::compare_schema_subset(
            tool.descriptor.at("outputSchema"), *output);
    }
    if (result.input.status == Compatibility::incompatible) {
        throw CallError(CallError::Kind::binding,
                        "Input schema: " + result.input.reason);
    }
    if (result.output.status == Compatibility::incompatible) {
        throw CallError(CallError::Kind::binding,
                        "Output schema: " + result.output.reason);
    }
    return result;
}

Json Client::call_dynamic(std::string_view name, Json arguments) {
    return call_tool(name, std::move(arguments), false);
}

Json Client::call_dynamic(std::string_view name, Json arguments,
                          const CallOptions &options) {
    if (!options.timeout && !options.stop_token.stop_possible()) {
        return call_dynamic(name, std::move(arguments));
    }
    if (options.stop_token.stop_requested()) {
        throw CallError(CallError::Kind::cancelled, "MCP call cancelled");
    }
    ClientTransport::CallControl control{.deadline = {},
                                         .stop_token = options.stop_token};
    if (options.timeout) {
        const auto now = std::chrono::steady_clock::now();
        if (options.timeout->count() <= 0 ||
            *options.timeout >=
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::time_point::max() - now)) {
            throw std::invalid_argument(
                "MCP call timeout must be positive and representable");
        }
        control.deadline = now + *options.timeout;
    }
    if (!transport_.send_controlled) {
        throw CallError(CallError::Kind::binding,
                        "MCP transport does not support controlled calls");
    }
    struct RestoreControl {
        const ClientTransport::CallControl *&slot;
        const ClientTransport::CallControl *previous;
        ~RestoreControl() { slot = previous; }
    };
    const RestoreControl restore{call_control_,
                                 std::exchange(call_control_, &control)};
    return call_dynamic(name, std::move(arguments));
}

void Client::AsyncState::release() {
    {
        std::scoped_lock lock(mutex);
        --active;
    }
    changed.notify_all();
}

bool Client::close(std::chrono::milliseconds timeout) {
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    if (timeout.count() <= 0 ||
        timeout >= std::chrono::duration_cast<std::chrono::milliseconds>(
                       Clock::time_point::max() - now)) {
        throw std::invalid_argument(
            "MCP close timeout must be positive and representable");
    }
    if (transport_closed_) {
        return true;
    }
    const auto deadline = now + timeout;
    async_->stop.request_stop();
    {
        std::unique_lock lock(async_->mutex);
        if (!async_->changed.wait_until(lock, deadline,
                                        [&] { return async_->active == 0; })) {
            return false;
        }
    }
    if (transport_.close_exchange) {
        try {
            transport_.close_exchange({deadline, {}});
        } catch (const CallError &error) {
            if (error.kind() == CallError::Kind::timeout) {
                return false;
            }
            throw;
        }
    }
    transport_closed_ = true;
    return true;
}

std::future<Json> Client::call_async(std::string name, Json arguments,
                                     CallOptions options) {
    (void)require_tools();
    if (failed_ || async_->stop.stop_requested()) {
        throw std::logic_error("MCP client transport is no longer usable");
    }
    if (!transport_.fork_exchange || transport_.max_async_requests == 0) {
        throw CallError(CallError::Kind::binding,
                        "MCP transport does not support parallel exchanges");
    }
    {
        std::scoped_lock lock(async_->mutex);
        if (async_->active >= transport_.max_async_requests) {
            throw CallError(CallError::Kind::binding,
                            "Concurrent MCP call limit reached");
        }
    }
    auto call = std::make_unique<Client>(transport_.fork_exchange());
    call->next_id_ = next_id_;
    call->version_ = version_;
    call->tools_ = tools_;
    call->request_metadata_ = request_metadata_;
    {
        std::scoped_lock lock(async_->mutex);
        ++async_->active;
    }
    try {
        return std::async(std::launch::async, [call = std::move(call),
                                               state = async_,
                                               name = std::move(name),
                                               arguments = std::move(arguments),
                                               options]() mutable {
            struct ReleaseSlot {
                AsyncState &state;
                ~ReleaseSlot() { state.release(); }
            };
            const ReleaseSlot release{*state};
            auto client = std::move(call);
            std::stop_source stop;
            const auto request_stop = [&stop] { stop.request_stop(); };
            const std::stop_callback caller_cancel(options.stop_token,
                                                   request_stop);
            const std::stop_callback shutdown(state->stop.get_token(),
                                              request_stop);
            options.stop_token = stop.get_token();
            return client->call_dynamic(name, std::move(arguments), options);
        });
    } catch (...) {
        async_->release();
        throw;
    }
}

Json Client::call_with_tasks(std::string_view name, Json arguments) {
    return call_tool(name, std::move(arguments), true);
}

Json Client::get_task(std::string_view id) {
    auto result = exchange("tasks/get", {{"taskId", id}}, true);
    if (!protocol::valid_task(result, true) || result.at("taskId") != id) {
        throw CallError(CallError::Kind::invalid_result,
                        "Invalid tasks/get result", {}, std::move(result));
    }
    return result;
}

void Client::update_task(std::string_view id, Json responses) {
    if (!responses.is_object()) {
        throw std::invalid_argument("Task input responses must be an object");
    }
    (void)exchange("tasks/update",
                   {{"taskId", id}, {"inputResponses", std::move(responses)}},
                   true);
}

void Client::cancel_task(std::string_view id) {
    (void)exchange("tasks/cancel", {{"taskId", id}}, true);
}

Json Client::call_tool(std::string_view name, Json arguments, bool tasks) {
    const auto version = require_tools();
    if (name.empty() || !arguments.is_object()) {
        throw std::invalid_argument(
            "Tool calls require a name and object arguments");
    }
    if (version_ == ProtocolVersion::v2026_07_28 &&
        transport_.needs_tool_schema && transport_.needs_tool_schema(name)) {
        (void)find_tool(name);
    }
    auto result =
        exchange("tools/call",
                 {{"name", name}, {"arguments", std::move(arguments)}}, tasks);
    if (tasks && result.at("resultType") == "task") {
        if (!protocol::valid_task(result, false)) {
            throw CallError(CallError::Kind::invalid_result,
                            "Invalid task handle", {}, std::move(result));
        }
        return result;
    }
    const auto decoded = protocol::read_call_tool_result(result, version);
    if (const auto *invalid =
            std::get_if<protocol::InvalidToolCallResult>(&decoded)) {
        const auto *message =
            *invalid == protocol::InvalidToolCallResult::content
                ? "Invalid tool content"
                : "Invalid tools/call result";
        throw CallError(CallError::Kind::invalid_result, message, {},
                        std::move(result));
    }
    if (const auto *failure =
            std::get_if<protocol::ToolCallFailure>(&decoded)) {
        // Copy the borrowed message before moving the result into the
        // exception.
        auto message = std::string(failure->message);
        throw CallError(CallError::Kind::tool, std::move(message), {},
                        std::move(result));
    }
    return result;
}

} // namespace mcp
