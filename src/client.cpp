#include "json_string.hpp"
#include <mcp/client.hpp>
#include <mcp/protocol.hpp>
#include <mcp/server.hpp>
#include <mcp/types.hpp>

#include "deadline_scheduler.hpp"
#include "protocol_messages.hpp"
#include "schema_compatibility.hpp"
#include "trace_context.hpp"

#include <algorithm>
#include <cmath>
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

bool retry_modern_discovery(const CallError &error) {
    if (error.kind() != CallError::Kind::rpc ||
        error.code() != protocol::error_code::unsupported_version) {
        return false;
    }
    const auto version = protocol_version_name(ProtocolVersion::v2026_07_28);
    const auto &data = error.data();
    const auto *requested = protocol::read_string(data, "requested");
    const auto supported = data.find("supported");
    return requested && *requested == version && supported != data.end() &&
           supported->is_array() &&
           std::ranges::all_of(*supported, [](const Json &item) {
               return item.is_string();
           }) &&
           std::ranges::any_of(*supported, [version](const Json &item) {
               return detail::json_string_equals(item, version);
           });
}

void validate_request_capabilities(const Json &capabilities) {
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
}

bool handles_input(const CallOptions *options) {
    return options &&
           (options->on_elicitation || options->on_url_elicitation ||
            options->on_roots || options->on_sampling);
}

void receive_progress(const Json &message, std::uint64_t id,
                      const ProgressCallback &callback,
                      std::optional<double> &last) {
    const auto envelope = protocol::read_envelope(message);
    const auto *note = std::get_if<protocol::Notification>(&envelope);
    if (!note || note->operation.name != "notifications/progress") {
        return;
    }
    const auto &params = note->operation.params;
    const auto token = params.find("progressToken");
    const auto progress = params.find("progress");
    if (token == params.end() || progress == params.end() ||
        !progress->is_number()) {
        return;
    }
    const auto parsed_token = protocol::read_id(*token);
    const auto number = progress->get<double>();
    if (!parsed_token || !protocol::matches_numeric_id(*parsed_token, id) ||
        !std::isfinite(number) || (last && number <= *last)) {
        return;
    }
    ProgressUpdate update{.progress = number, .total = {}, .message = {}};
    if (const auto total = params.find("total"); total != params.end()) {
        if (!total->is_number() || !std::isfinite(total->get<double>())) {
            return;
        }
        update.total = total->get<double>();
    }
    if (const auto text = params.find("message"); text != params.end()) {
        if (!text->is_string()) {
            return;
        }
        update.message = text->get<std::string>();
    }
    last = number;
    try {
        callback(update);
    } catch (...) {
        // A host progress observer must not interrupt the RPC exchange.
    }
}

void receive_log(const Json &message, const LogCallback &callback) {
    const auto envelope = protocol::read_envelope(message);
    const auto *note = std::get_if<protocol::Notification>(&envelope);
    if (!note || note->operation.name != "notifications/message") {
        return;
    }
    const auto &params = note->operation.params;
    const auto *name = protocol::read_string(params, "level");
    const auto level = name ? protocol::read_log_level(*name) : std::nullopt;
    const auto data = params.find("data");
    const auto *logger = protocol::read_string(params, "logger");
    if (!level || data == params.end() || (params.contains("logger") && !logger)) {
        return;
    }
    try {
        callback({*level, *data, logger ? std::optional(*logger) : std::nullopt});
    } catch (...) {
        // A host observer must not interrupt the RPC exchange.
    }
}

std::optional<std::chrono::steady_clock::time_point>
call_deadline(const CallOptions &options,
              std::chrono::steady_clock::time_point now) {
    if (!options.timeout) {
        return options.deadline;
    }
    if (options.timeout->count() <= 0 ||
        *options.timeout >= std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::time_point::max() - now)) {
        throw std::invalid_argument(
            "MCP call timeout must be positive and representable");
    }
    const auto relative = now + *options.timeout;
    return options.deadline ? std::min(relative, *options.deadline) : relative;
}

void check_input_control(const ClientTransport::CallControl *control) {
    if (!control) {
        return;
    }
    if (control->stop_token.stop_requested()) {
        throw CallError(CallError::Kind::cancelled, "MCP call cancelled");
    }
    if (control->deadline && *control->deadline <= std::chrono::steady_clock::now()) {
        throw CallError(CallError::Kind::timeout, "MCP call deadline exceeded");
    }
}

Json collect_input_answers(const Json &requests, const Json &result,
                           const CallOptions &options,
                           const ClientTransport::CallControl *control) {
    const auto invalid = [&] {
        return CallError(CallError::Kind::invalid_result,
                         "Invalid or unsupported server input request", {},
                         result);
    };
    std::vector<TaskInputRequest> pending;
    for (const auto &[key, request] : requests.items()) {
        if (auto url = protocol::read_url_elicitation(key, request);
            url && options.on_url_elicitation) {
            pending.emplace_back(std::move(*url));
        } else if (auto form =
                       protocol::read_form_elicitation(key, request);
                   form && options.on_elicitation) {
            pending.emplace_back(std::move(*form));
        } else if (auto roots = protocol::read_roots_request(key, request);
                   roots && options.on_roots) {
            pending.emplace_back(std::move(*roots));
        } else if (auto sampling = protocol::read_sampling_request(key, request);
                   sampling && options.on_sampling &&
                   (options.sampling_tools || !protocol::sampling_needs_tools(sampling->params)) &&
                   (options.sampling_context || !protocol::sampling_needs_context(sampling->params))) {
            pending.emplace_back(std::move(*sampling));
        } else {
            throw invalid();
        }
    }
    auto answers = Json::object();
    for (const auto &request : pending) {
        check_input_control(control);
        std::visit(
            [&](const auto &input) {
                using Input = std::decay_t<decltype(input)>;
                Json answer;
                bool valid;
                if constexpr (std::is_same_v<Input, UrlElicitation>) {
                    answer = protocol::write_elicitation_answer(
                        {options.on_url_elicitation(input)});
                    valid = protocol::valid_url_answer(answer);
                } else if constexpr (std::is_same_v<Input, RootsRequest>) {
                    answer = protocol::write_roots_answer(options.on_roots(input));
                    valid = protocol::valid_roots_answer(answer);
                } else if constexpr (std::is_same_v<Input, SamplingRequest>) {
                    answer = options.on_sampling(input);
                    valid = protocol::valid_sampling_answer(answer, input.params);
                } else {
                    answer = protocol::write_elicitation_answer(
                        options.on_elicitation(input));
                    valid = protocol::valid_form_answer(answer, input.schema);
                }
                if (!valid) {
                    throw CallError(
                        CallError::Kind::binding,
                        "Invalid response from the input callback");
                }
                answers[input.key] = std::move(answer);
            },
            request);
    }
    check_input_control(control);
    return answers;
}

void prepare_input_retry(Json &params, const Json &result,
                         const CallOptions &options,
                         const ClientTransport::CallControl *control) {
    const auto requests = result.find("inputRequests");
    const auto state = result.find("requestState");
    if ((state == result.end() && requests == result.end()) ||
        (state != result.end() && !state->is_string()) ||
        (requests != result.end() && !requests->is_object())) {
        throw CallError(CallError::Kind::invalid_result,
                        "Invalid MRTR continuation", {}, result);
    }
    params.erase("inputResponses");
    params.erase("requestState");
    if (state != result.end()) {
        params["requestState"] = *state;
    }
    if (requests != result.end()) {
        params["inputResponses"] = collect_input_answers(*requests, result,
                                                          options, control);
    }
}

Json write_subscription_filter(const SubscriptionFilter &filter) {
    auto wire = Json::object();
    if (filter.tools_list_changed) {
        wire["toolsListChanged"] = true;
    }
    if (filter.prompts_list_changed) {
        wire["promptsListChanged"] = true;
    }
    if (filter.resources_list_changed) {
        wire["resourcesListChanged"] = true;
    }
    if (!filter.resource_subscriptions.empty()) {
        wire["resourceSubscriptions"] = filter.resource_subscriptions;
    }
    return wire;
}

bool matches_subscription(const Json &payload, std::uint64_t id) {
    const auto meta = payload.find("_meta");
    if (meta == payload.end() || !meta->is_object()) {
        return false;
    }
    const auto token = meta->find(protocol::subscription_id_key);
    const auto parsed =
        token == meta->end() ? std::nullopt : protocol::read_id(*token);
    return parsed && protocol::matches_numeric_id(*parsed, id);
}

std::optional<SubscriptionFilter>
read_subscription_filter(const Json &wire,
                         const SubscriptionFilter &requested) {
    if (!protocol::valid_subscription_filter(
            wire, requested.resource_subscriptions.size())) {
        return std::nullopt;
    }
    SubscriptionFilter honored{
        .tools_list_changed = wire.value("toolsListChanged", false),
        .prompts_list_changed = wire.value("promptsListChanged", false),
        .resources_list_changed = wire.value("resourcesListChanged", false),
        .resource_subscriptions =
            wire.value("resourceSubscriptions", std::vector<std::string>{}),
    };
    if ((honored.tools_list_changed && !requested.tools_list_changed) ||
        (honored.prompts_list_changed && !requested.prompts_list_changed) ||
        (honored.resources_list_changed && !requested.resources_list_changed) ||
        !std::ranges::all_of(
            honored.resource_subscriptions, [&](const auto &uri) {
                return std::ranges::find(requested.resource_subscriptions,
                                         uri) !=
                       requested.resource_subscriptions.end();
            })) {
        return std::nullopt;
    }
    return honored;
}

std::optional<SubscriptionEvent>
subscription_event(std::string_view method, const Json &params,
                   const SubscriptionFilter &honored) {
    if (method == "notifications/tools/list_changed" &&
        honored.tools_list_changed) {
        return ToolsListChanged{};
    }
    if (method == "notifications/prompts/list_changed" &&
        honored.prompts_list_changed) {
        return PromptsListChanged{};
    }
    if (method == "notifications/resources/list_changed" &&
        honored.resources_list_changed) {
        return ResourcesListChanged{};
    }
    if (method == "notifications/resources/updated") {
        const auto *uri = protocol::read_string(params, "uri");
        if (uri && std::ranges::find(honored.resource_subscriptions, *uri) !=
                       honored.resource_subscriptions.end()) {
            return ResourceUpdated{*uri};
        }
    }
    return std::nullopt;
}

const Json *tool_error_detail(const CallError &error) {
    if (error.kind() != CallError::Kind::tool) {
        return nullptr;
    }
    const auto meta = error.data().find("_meta");
    if (meta == error.data().end() || !meta->is_object()) {
        return nullptr;
    }
    const auto detail = meta->find(protocol::tool_error_details_key);
    if (detail == meta->end() || !detail->is_object()) {
        return nullptr;
    }
    const auto *code = protocol::read_string(*detail, "code");
    if (!code || code->empty() ||
        (detail->contains("path") && !protocol::read_string(*detail, "path"))) {
        return nullptr;
    }
    return &*detail;
}

} // namespace

// Keep the existing exported signature for compiled clients.
// NOLINTNEXTLINE(performance-unnecessary-value-param)
CallError::CallError(Kind kind, std::string message,
                     std::optional<std::int64_t> code, Json data)
    : std::runtime_error(message), kind_(kind), code_(code),
      data_(std::move(data)) {}

CallError::CallError(Kind kind, std::string message,
                     std::optional<std::int64_t> code, Json data, std::string path)
    : std::runtime_error(message), kind_(kind), code_(code),
      data_(std::move(data)), path_(std::move(path)) {}

std::optional<std::string> CallError::error_path() const {
    if (!path_.empty()) {
        return path_;
    }
    if (const auto *detail = tool_error_detail(*this)) {
        if (const auto *path = protocol::read_string(*detail, "path")) {
            return *path;
        }
    }
    return std::nullopt;
}

std::optional<ToolErrorDetails> CallError::tool_error_details() const {
    const auto *detail = tool_error_detail(*this);
    if (!detail) {
        return std::nullopt;
    }
    ToolErrorDetails result{.code = *protocol::read_string(*detail, "code")};
    if (const auto *path = protocol::read_string(*detail, "path")) {
        result.path = *path;
    }
    if (const auto body = detail->find("details"); body != detail->end()) {
        result.details = *body;
    }
    return result;
}

std::optional<CacheHint> read_cache_hint(const Json &result) {
    const auto type = protocol::read_string(result, "resultType");
    const auto scope = protocol::read_string(result, "cacheScope");
    const auto ttl = result.find("ttlMs");
    if (!type || *type != "complete" || !scope ||
        (*scope != "private" && *scope != "public") || ttl == result.end() ||
        !ttl->is_number_integer() || *ttl < 0) {
        return std::nullopt;
    }
    using Rep = std::chrono::milliseconds::rep;
    const auto value = ttl->get<std::uint64_t>();
    if (value > static_cast<std::uint64_t>(std::numeric_limits<Rep>::max())) {
        return std::nullopt;
    }
    return CacheHint{std::chrono::milliseconds{static_cast<Rep>(value)},
                     *scope == "public" ? CacheScope::public_ : CacheScope::private_};
}

Client::Client(ClientTransport transport) : Client(std::move(transport), {}) {}

Client::Client(ClientTransport transport, ClientExecutor executor)
    : transport_(std::move(transport)), executor_(std::move(executor)) {
    if (!transport_.send || !transport_.receive) {
        throw std::invalid_argument("Incomplete MCP client transport");
    }
}

void Client::send(const Json &message,
                  const ClientTransport::CallControl *exchange_control) {
    const auto *control = exchange_control ? exchange_control : call_control_;
    try {
        if (control && transport_.send_controlled) {
            transport_.send_controlled(message, version_, *control);
        } else {
            transport_.send(message, version_);
        }
    } catch (const CallError &error) {
        const bool transient_http_reply =
            transport_.kind == ClientTransport::Kind::streamable_http &&
            error.kind() == CallError::Kind::unavailable;
        if (!transient_http_reply && call_control_ && transport_.receive_controlled) {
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

Json Client::receive_response(
    const std::stop_token &legacy_handshake,
    const std::function<void(const Json &)> &on_notification) {
    for (;;) {
        std::optional<Json> message;
        try {
            message = call_control_ && transport_.receive_controlled
                          ? transport_.receive_controlled(*call_control_)
                          : transport_.receive();
            if (!message) {
                throw std::runtime_error("MCP server closed the transport");
            }
            if (call_control_ && call_control_->response_budget &&
                !transport_.accounts_response_bytes &&
                !call_control_->consume_response_bytes(message->dump().size())) {
                throw CallError(CallError::Kind::response_too_large,
                                "MCP call response exceeds its byte budget");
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
            if (on_notification) {
                on_notification(*message);
            }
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
            } else if (version_ == ProtocolVersion::v2025_11_25 &&
                       transport_.kind == ClientTransport::Kind::message_stream) {
                send(answer_legacy_input(request->id, request->operation.name,
                                         request->operation.params));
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

void Client::set_legacy_input_handlers(LegacyInputHandlers handlers) {
    if (version_ || (transport_.kind != ClientTransport::Kind::message_stream &&
                     !transport_.supports_legacy_reverse_requests)) {
        throw std::logic_error("Configure legacy input before connecting a supported transport");
    }
    legacy_input_options_.on_elicitation = std::move(handlers.on_elicitation);
    legacy_input_options_.on_roots = std::move(handlers.on_roots);
    legacy_input_options_.on_sampling = std::move(handlers.on_sampling);
    legacy_input_options_.sampling_tools = handlers.sampling_tools;
    legacy_input_options_.sampling_context = handlers.sampling_context;
}

ClientMetadata Client::metadata() const { return metadata_; }

Client &Client::set_metadata(ClientMetadata metadata) {
    if (version_) {
        throw std::logic_error("Configure client metadata before connecting");
    }
    if ((metadata.website_url && metadata.website_url->empty()) ||
        (metadata.icons &&
         std::ranges::any_of(*metadata.icons, [](const Icon &icon) {
             return icon.src.empty();
         }))) {
        throw std::invalid_argument(
            "Client websiteUrl and icon sources cannot be empty");
    }
    metadata_ = std::move(metadata);
    return *this;
}

namespace {
// Borrows name, version and the metadata until the message is serialized.
protocol::Implementation client_implementation(std::string_view name,
                                               std::string_view version,
                                               const ClientMetadata &metadata) {
    return {
        .name = name,
        .version = version,
        .title = metadata.title,
        .description = metadata.description,
        .website_url = metadata.website_url,
        .icons = metadata.icons ? &*metadata.icons : nullptr,
    };
}
} // namespace

void Client::set_client_extensions(Json extensions) {
    if (version_) {
        throw std::logic_error("Configure client extensions before connecting");
    }
    Json capabilities{{"extensions", std::move(extensions)}};
    validate_request_capabilities(capabilities);
    auto &settings = capabilities.at("extensions");
    if (settings.contains("")) {
        throw std::invalid_argument("Client extension ID must not be empty");
    }
    client_extensions_ = std::move(settings);
}

Json Client::legacy_input_capabilities() const {
    auto caps = Json::object();
    if (!client_extensions_.empty()) {
        caps["extensions"] = client_extensions_;
    }
    if (legacy_input_options_.on_elicitation) {
        caps["elicitation"] = {{"form", Json::object()}};
    }
    if (legacy_input_options_.on_roots) {
        caps["roots"] = Json::object();
    }
    if (legacy_input_options_.on_sampling) {
        auto &sampling = caps["sampling"] = Json::object();
        if (legacy_input_options_.sampling_tools) {
            sampling["tools"] = Json::object();
        }
        if (legacy_input_options_.sampling_context) {
            sampling["context"] = Json::object();
        }
    }
    return caps;
}

Json Client::answer_legacy_input(const RequestId &id, std::string_view method,
                                 const Json &params) const {
    const auto &options = legacy_input_options_;
    if (!((method == "elicitation/create" && options.on_elicitation) ||
          (method == "sampling/createMessage" && options.on_sampling) ||
          (method == "roots/list" && options.on_roots))) {
        return rpc_error(protocol::write_id(id), protocol::error_code::method_not_found,
                         "Unsupported server request");
    }
    Json response;
    try {
        const auto key = protocol::write_id(id).dump();
        const Json requests{{key, {{"method", method}, {"params", params}}}};
        auto answers = collect_input_answers(requests, requests, options, call_control_);
        response = protocol::write_success(id, std::move(answers.at(key)));
    } catch (const CallError &error) {
        response = rpc_error(
            protocol::write_id(id),
            error.kind() == CallError::Kind::invalid_result
                ? protocol::error_code::invalid_params
                : protocol::error_code::internal_error,
            "Could not answer server request");
    } catch (...) {
        response = rpc_error(protocol::write_id(id), protocol::error_code::internal_error,
                             "Could not answer server request");
    }
    return response;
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

Json Client::exchange(std::string_view method, Json params, bool tasks,
                      const NotificationObserver &observer) {
    if (tasks && !tasks_) {
        throw CallError(CallError::Kind::protocol,
                        "Tasks extension unavailable");
    }
    const bool eliciting =
        handles_input(call_options_) &&
        protocol::supports_input_required(protocol::read_method(method)) &&
        version_ == ProtocolVersion::v2026_07_28;
    const bool modern_logging =
        logging_ && version_ == ProtocolVersion::v2026_07_28 &&
        call_options_ && call_options_->log_level &&
        !observer && protocol::supports_input_required(protocol::read_method(method));
    if (version_ == ProtocolVersion::v2026_07_28 && !params.contains("_meta")) {
        auto &meta = *params.emplace("_meta", request_metadata_).first;
        auto &capabilities = meta.at(protocol::capabilities_key);
        if (call_options_ && call_options_->request_capabilities) {
            capabilities = *call_options_->request_capabilities;
        }
        if (modern_logging) {
            meta[protocol::log_level_key] =
                protocol::log_levels[static_cast<std::size_t>(*call_options_->log_level)];
        }
        if (eliciting) {
            if (call_options_->on_roots) {
                capabilities["roots"] = Json::object();
            }
            if (call_options_->on_sampling) {
                auto sampling = Json::object();
                if (call_options_->sampling_tools) {
                    sampling["tools"] = Json::object();
                }
                if (call_options_->sampling_context) {
                    sampling["context"] = Json::object();
                }
                capabilities["sampling"] = std::move(sampling);
            }
            if (call_options_->on_elicitation ||
                call_options_->on_url_elicitation) {
                auto &elicitation = capabilities["elicitation"];
                if (!elicitation.is_object()) {
                    elicitation = Json::object();
                }
                if (call_options_->on_elicitation) {
                    elicitation["form"] = Json::object();
                }
                if (call_options_->on_url_elicitation) {
                    elicitation["url"] = Json::object();
                }
            }
        }
        if (tasks) {
            auto &extensions =
                *capabilities.emplace("extensions", Json::object()).first;
            extensions.emplace(protocol::tasks_extension, Json::object());
        }
    }
    if (call_options_ && call_options_->trace) {
        const auto &trace = *call_options_->trace;
        auto &meta = *params.emplace("_meta", Json::object()).first;
        if (trace.traceparent) {
            meta["traceparent"] = *trace.traceparent;
        }
        if (trace.tracestate) {
            meta["tracestate"] = *trace.tracestate;
        }
        if (trace.baggage) {
            meta["baggage"] = *trace.baggage;
        }
    }
    if (call_options_ && call_options_->metadata) {
        auto &meta = *params.emplace("_meta", Json::object()).first;
        for (const auto &[key, value] : call_options_->metadata->items()) {
            meta.emplace(key, value);
        }
    }
    if (version_ == ProtocolVersion::v2026_07_28 && method == "tools/call" &&
        transport_.needs_tool_schema_for_request) {
        const auto &name = params.at("name").get_ref<const std::string &>();
        const auto &metadata = params.at("_meta");
        if (transport_.needs_tool_schema_for_request(name, metadata)) {
            (void)find_tool(name, &metadata);
        }
    }
    const auto id = request_id();
    std::optional<double> last_progress;
    ClientTransport::CallControl observed;
    const auto *options = call_options_;
    const bool progress = options && options->on_progress && !observer;
    const bool log = options && options->on_log &&
        (modern_logging || (logging_ && version_ == ProtocolVersion::v2025_11_25));
    const bool notify = options && options->on_notification;
    if (observer || progress || log || notify) {
        if (call_control_) {
            observed = *call_control_;
        }
        if (progress) {
            params["_meta"]["progressToken"] = id;
        }
        observed.on_notification = [id, &observer, options, progress, log,
                                    notify, &last_progress](const Json &note) {
            if (observer) {
                observer(id, note);
            } else if (progress) {
                receive_progress(note, id, options->on_progress, last_progress);
            }
            if (log) {
                receive_log(note, options->on_log);
            }
            if (notify) {
                try {
                    options->on_notification(note);
                } catch (...) {
                    // A host observer must not interrupt the RPC exchange.
                }
            }
        };
    }
    if (version_ == ProtocolVersion::v2025_11_25 &&
        transport_.supports_legacy_reverse_requests &&
        (legacy_input_options_.on_elicitation || legacy_input_options_.on_roots ||
         legacy_input_options_.on_sampling)) {
        if (call_control_ && !observed.on_notification) {
            observed = *call_control_;
        }
        observed.on_legacy_request = [this](const Json &message) {
            const auto envelope = protocol::read_envelope(message);
            const auto &request = std::get<protocol::Request>(envelope);
            if (request.operation.method == protocol::Method::ping &&
                request.operation.params.is_object()) {
                return protocol::write_success(request.id, Json::object());
            }
            return answer_legacy_input(request.id, request.operation.name,
                                       request.operation.params);
        };
    }
    send(protocol::write_request(id, method, std::move(params)),
         observed.on_notification || observed.on_legacy_request ? &observed : nullptr);
    auto message = [&] {
        try {
            return receive_response({}, observed.on_notification);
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
          !(eliciting && result.at("resultType") == "input_required") &&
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
    legacy_resource_subscriptions_ = negotiated->capabilities.resource_subscriptions;
    prompts_ = negotiated->capabilities.prompts;
    completions_ = negotiated->capabilities.completions;
    logging_ = negotiated->capabilities.logging;
    version_ = negotiated->version;
    // Copy the borrowed fields before the acknowledgement can fail.
    auto server_info = result.at("serverInfo");
    std::optional<std::string> instructions;
    if (negotiated->instructions) {
        instructions.emplace(*negotiated->instructions);
    }
    send(protocol::write_notification("notifications/initialized"));
    tools_ = negotiated->capabilities.tools ? ToolsState::available
                                            : ToolsState::unavailable;
    server_info_ = std::move(server_info);
    instructions_ = std::move(instructions);
    return result;
}

ServerInfoView Client::server_info() const noexcept {
    return ServerInfoView{server_info_.is_null() ? nullptr : &server_info_};
}

std::optional<std::string_view> Client::instructions() const noexcept {
    if (instructions_) {
        return *instructions_;
    }
    return std::nullopt;
}

// Keep the existing exported signature for compiled clients.
// NOLINTNEXTLINE(performance-unnecessary-value-param)
Json Client::initialize(std::string name, std::string version) {
    if (version_) {
        throw std::logic_error("MCP client already initialized");
    }
    const auto capabilities = legacy_input_capabilities();
    return accept_initialize(
        exchange("initialize",
                 protocol::write_params(protocol::InitializeRequest{
                     .requested_version = protocol_version,
                     .capabilities = {capabilities},
                     .client = client_implementation(name, version, metadata_),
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
    if (!client_extensions_.empty()) {
        request_metadata_.at(protocol::capabilities_key)["extensions"] =
            client_extensions_;
    }
    if (!name.empty() || !version.empty()) {
        request_metadata_.emplace(
            protocol::client_info_key,
            protocol::write_implementation(
                client_implementation(name, version, metadata_)));
    }
    version_ = ProtocolVersion::v2026_07_28;
}

Json Client::accept_discovery(Json result) {
    const auto discovered = protocol::read_discover_result(result);
    if (!discovered) {
        throw CallError(CallError::Kind::invalid_result,
                        "Invalid server/discover result", {}, result);
    }
    const auto *caps = discovered->capabilities;
    auto server_info =
        discovered->server_info ? *discovered->server_info : Json(nullptr);
    std::optional<std::string> instructions;
    if (discovered->instructions) {
        instructions.emplace(*discovered->instructions);
    }
    resources_ = caps->contains("resources");
    prompts_ = caps->contains("prompts");
    completions_ = caps->contains("completions");
    logging_ = caps->contains("logging");
    tasks_ = protocol::supports_tasks(*caps);
    tools_ = caps->contains("tools") ? ToolsState::available
                                     : ToolsState::unavailable;
    server_info_ = std::move(server_info);
    instructions_ = std::move(instructions);
    return result;
}

Json Client::connect(ProtocolVersion version, std::string name,
                     std::string client_version) {
    if (version == ProtocolVersion::v2025_11_25) {
        return initialize(std::move(name), std::move(client_version));
    }
    prepare_discovery(name, client_version);
    try {
        try {
            return accept_discovery(exchange("server/discover", Json::object()));
        } catch (const CallError &error) {
            if (!retry_modern_discovery(error)) {
                throw;
            }
        }
        try {
            return accept_discovery(exchange("server/discover", Json::object()));
        } catch (const CallError &error) {
            if (!legacy_probe_rejection(error, transport_.kind)) {
                throw;
            }
            throw CallError(CallError::Kind::protocol, error.what(),
                            error.code(), error.data());
        }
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
        const auto capabilities = legacy_input_capabilities();
        const auto init = protocol::write_request(
            init_id, "initialize",
            protocol::write_params(protocol::InitializeRequest{
                .requested_version = protocol_version,
                .capabilities = {capabilities},
                .client = client_implementation(name, version, metadata_),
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
                if (retry_modern_discovery(error)) {
                    return accept_discovery(exchange("server/discover", Json::object()));
                }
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
    validate_request_capabilities(capabilities);
    request_metadata_.at(protocol::capabilities_key) = std::move(capabilities);
}

void Client::set_log_level(LogLevel level) {
    if (!logging_ || version_ != ProtocolVersion::v2025_11_25) {
        throw CallError(CallError::Kind::protocol, "Legacy logging capability unavailable");
    }
    const auto index = static_cast<std::size_t>(level);
    if (index >= protocol::log_levels.size()) {
        throw std::invalid_argument("Invalid logging level");
    }
    (void)exchange("logging/setLevel", {{"level", protocol::log_levels[index]}});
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
    return list_tools(std::move(cursor), CallOptions{});
}

ToolListPage Client::list_tools(std::optional<std::string> cursor,
                                const CallOptions &options) {
    const ScopedCallControl control(*this, options);
    return list_tools_page(std::move(cursor));
}

ToolListPage Client::list_tools_page(std::optional<std::string> cursor,
                                     const Json *metadata) {
    (void)require_tools();
    auto params = protocol::write_params({cursor});
    if (metadata) {
        params["_meta"] = *metadata;
        params["_meta"].erase(std::string(protocol::log_level_key));
    }
    auto result = exchange("tools/list", std::move(params));
    const auto listing = protocol::read_list_tools_result(result);
    if (!listing) {
        throw CallError(CallError::Kind::invalid_result,
                        "Invalid tools/list result", {}, std::move(result));
    }
    ToolListPage page;
    page.cache_hint = read_cache_hint(result);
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
    return list_resources(cursor, CallOptions{});
}

Json Client::list_resources(const std::optional<std::string> &cursor,
                            const CallOptions &options) {
    const ScopedCallControl control(*this, options);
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
    return list_resource_templates(cursor, CallOptions{});
}

Json Client::list_resource_templates(const std::optional<std::string> &cursor,
                                     const CallOptions &options) {
    const ScopedCallControl control(*this, options);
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
    return read_resource(uri, CallOptions{});
}

Json Client::read_resource(std::string_view uri, const CallOptions &options) {
    const ScopedCallControl control(*this, options);
    if (!resources_) {
        throw CallError(CallError::Kind::protocol,
                        "Resource capability unavailable");
    }
    auto result = exchange_interactive("resources/read", {{"uri", uri}});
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

ResourceReadResult Client::read_resource_typed(std::string_view uri,
                                               const CallOptions &options) {
    auto response = read_resource(uri, options);
    const auto &items = response.at("contents");
    std::vector<ResourceContents> contents;
    contents.reserve(items.size());
    try {
        for (const auto &item : items) {
            contents.push_back(decode_resource_contents(item));
        }
    } catch (const std::invalid_argument &error) {
        throw CallError(CallError::Kind::invalid_result, error.what(), {},
                        std::move(response));
    }
    return {std::move(contents), std::move(response)};
}

CompletionResult Client::complete(const CompletionRequest &request) {
    return complete(request, CallOptions{});
}

CompletionResult Client::complete(const CompletionRequest &request,
                                  const CallOptions &options) {
    const ScopedCallControl control(*this, options);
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
    return list_prompts(cursor, CallOptions{});
}

Json Client::list_prompts(const std::optional<std::string> &cursor,
                          const CallOptions &options) {
    const ScopedCallControl control(*this, options);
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
    return get_prompt(name, std::move(arguments), CallOptions{});
}

Json Client::get_prompt(std::string_view name, Json arguments,
                        const CallOptions &options) {
    const ScopedCallControl control(*this, options);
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
    auto result = exchange_interactive(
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

PromptReadResult Client::get_prompt_typed(std::string_view name, Json arguments,
                                          const CallOptions &options) {
    auto response = get_prompt(name, std::move(arguments), options);
    const auto &items = response.at("messages");
    PromptReadResult result;
    result.messages.reserve(items.size());
    if (const auto *description = protocol::read_string(response, "description")) {
        result.description = *description;
    }
    try {
        for (const auto &item : items) {
            auto role = item.at("role") == "user" ? ContentRole::user
                                                  : ContentRole::assistant;
            result.messages.push_back({role, decode_content(item.at("content"))});
        }
    } catch (const std::invalid_argument &error) {
        throw CallError(CallError::Kind::invalid_result, error.what(), {},
                        std::move(response));
    }
    result.response = std::move(response);
    return result;
}

RemoteTool Client::find_tool(std::string_view name, const CallOptions &options) {
    const ScopedCallControl control(*this, options);
    return find_tool(name);
}

RemoteTool Client::find_tool(std::string_view name, const Json *metadata) {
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
        auto page = list_tools_page(std::move(cursor), metadata);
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

void Client::require_legacy_resource_subscriptions() const {
    if (version_ != ProtocolVersion::v2025_11_25 ||
        !legacy_resource_subscriptions_ ||
        !transport_.listen_legacy_notifications || failed_ ||
        async_->stop.stop_requested()) {
        throw CallError(CallError::Kind::binding,
                        "Legacy HTTP resource subscriptions unavailable");
    }
}

void Client::change_resource_subscription(std::string_view method,
                                          std::string_view uri,
                                          const CallOptions &options) {
    require_legacy_resource_subscriptions();
    if (uri.empty()) {
        throw std::invalid_argument("Resource subscription URI is required");
    }
    const ScopedCallControl control(*this, options);
    (void)exchange(method, {{"uri", uri}});
}

void Client::subscribe_resource(std::string_view uri, const CallOptions &options) {
    change_resource_subscription("resources/subscribe", uri, options);
}

void Client::unsubscribe_resource(std::string_view uri, const CallOptions &options) {
    change_resource_subscription("resources/unsubscribe", uri, options);
}

SubscriptionEnd Client::listen_resource_updates(ResourceUpdateCallback on_update,
                                                 const CallOptions &options) {
    require_legacy_resource_subscriptions();
    if (!on_update) {
        throw std::invalid_argument("Resource subscriptions require a callback");
    }
    try {
        const ScopedCallControl scoped(*this, options);
        auto control = call_control_ ? *call_control_ : ClientTransport::CallControl{};
        control.on_notification = [&](const Json &message) {
            if (options.stop_token.stop_requested()) {
                return;
            }
            const auto envelope = protocol::read_envelope(message);
            const auto *note = std::get_if<protocol::Notification>(&envelope);
            if (!note || note->operation.name != "notifications/resources/updated") {
                return;
            }
            const auto *uri = protocol::read_string(note->operation.params, "uri");
            if (!uri || uri->empty()) {
                throw CallError(CallError::Kind::protocol,
                                "Invalid legacy resource notification");
            }
            try {
                on_update(ResourceUpdated{*uri});
            } catch (...) {
                throw CallError(CallError::Kind::binding,
                                "Resource subscription observer failed");
            }
        };
        transport_.listen_legacy_notifications(control);
        return SubscriptionEnd::complete;
    } catch (const CallError &error) {
        if (error.kind() == CallError::Kind::cancelled &&
            options.stop_token.stop_requested()) {
            return SubscriptionEnd::stopped;
        }
        throw;
    } catch (const std::exception &error) {
        throw CallError(CallError::Kind::transport, error.what());
    }
}

SubscriptionEnd Client::listen(const SubscriptionFilter &filter,
                               SubscriptionCallback on_event,
                               const CallOptions &options) {
    if (version_ != ProtocolVersion::v2026_07_28 ||
        transport_.kind != ClientTransport::Kind::streamable_http ||
        !transport_.send_controlled) {
        throw CallError(
            CallError::Kind::binding,
            "Subscriptions require a modern Streamable HTTP connection");
    }
    if (!on_event) {
        throw std::invalid_argument("Subscriptions require an event callback");
    }
    auto wire = write_subscription_filter(filter);
    if (!protocol::valid_subscription_filter(
            wire, filter.resource_subscriptions.size())) {
        throw std::invalid_argument("Invalid subscription filter");
    }
    std::optional<SubscriptionFilter> honored;
    std::optional<std::uint64_t> acknowledged_id;
    const auto observer = [&](std::uint64_t id, const Json &message) {
        if (options.stop_token.stop_requested()) {
            return;
        }
        const auto envelope = protocol::read_envelope(message);
        const auto *note = std::get_if<protocol::Notification>(&envelope);
        if (!note || !matches_subscription(note->operation.params, id)) {
            throw CallError(CallError::Kind::protocol,
                            "Wrong or missing subscription ID");
        }
        const auto &operation = note->operation;
        std::optional<SubscriptionEvent> event;
        if (!honored) {
            const auto accepted = operation.params.find("notifications");
            if (operation.name != "notifications/subscriptions/acknowledged" ||
                accepted == operation.params.end() ||
                !(honored = read_subscription_filter(*accepted, filter))) {
                throw CallError(CallError::Kind::protocol,
                                "Invalid subscription acknowledgment");
            }
            acknowledged_id = id;
            event = SubscriptionAcknowledged{*honored};
        } else {
            event =
                subscription_event(operation.name, operation.params, *honored);
            if (!event) {
                throw CallError(CallError::Kind::protocol,
                                "Unexpected event on the subscription stream");
            }
        }
        try {
            on_event(*event);
        } catch (...) {
            throw CallError(CallError::Kind::binding,
                            "Subscription observer failed");
        }
    };
    try {
        const ScopedCallControl control(*this, options);
        const auto result =
            exchange("subscriptions/listen",
                     {{"notifications", std::move(wire)}}, false, observer);
        if (!acknowledged_id ||
            !matches_subscription(result, *acknowledged_id)) {
            throw CallError(CallError::Kind::protocol,
                            "Invalid subscription completion");
        }
        return SubscriptionEnd::complete;
    } catch (const CallError &error) {
        if (error.kind() == CallError::Kind::cancelled &&
            options.stop_token.stop_requested()) {
            return SubscriptionEnd::stopped;
        }
        throw;
    }
}

Json Client::call_dynamic(std::string_view name, Json arguments) {
    return call_tool(name, std::move(arguments), false);
}

Json Client::call_dynamic(std::string_view name, Json arguments,
                          const CallOptions &options) {
    const ScopedCallControl control(*this, options);
    return call_dynamic(name, std::move(arguments));
}

Client::ScopedCallControl::ScopedCallControl(Client &client,
                                             const CallOptions &options)
    : client_(client), previous_(client.call_control_),
      previous_options_(client.call_options_),
      control_{.deadline = options.deadline, .stop_token = options.stop_token} {
    if (options.trace && !detail::trace::valid(*options.trace)) {
        throw std::invalid_argument("Invalid MCP trace context");
    }
    if (options.request_capabilities) {
        if (client.version_ != ProtocolVersion::v2026_07_28) {
            throw std::logic_error(
                "Per-request capabilities require a modern connection");
        }
        validate_request_capabilities(*options.request_capabilities);
    }
    if (options.metadata) {
        if (!options.metadata->is_object()) {
            throw std::invalid_argument("MCP call metadata must be an object");
        }
        for (const auto &[key, value] : options.metadata->items()) {
            if (protocol::reserved_meta_key(key)) {
                throw std::invalid_argument("Reserved MCP call metadata key");
            }
        }
    }
    if (options.log_level &&
        static_cast<std::size_t>(*options.log_level) >= protocol::log_levels.size()) {
        throw std::invalid_argument("Invalid logging level");
    }
    if (options.max_response_bytes) {
        if (*options.max_response_bytes == 0) {
            throw std::invalid_argument("MCP response byte budget must be positive");
        }
        response_budget_.store(*options.max_response_bytes, std::memory_order_relaxed);
        control_.response_budget = &response_budget_;
    }
    if (!options.timeout && !options.deadline &&
        !options.stop_token.stop_possible()) {
        if (control_.response_budget) {
            client.call_control_ = &control_;
        }
        client.call_options_ = &options;
        return;
    }
    if (options.stop_token.stop_requested()) {
        throw CallError(CallError::Kind::cancelled, "MCP call cancelled");
    }
    const auto now = std::chrono::steady_clock::now();
    control_.deadline = call_deadline(options, now);
    if (control_.deadline && *control_.deadline <= now) {
        throw CallError(CallError::Kind::timeout, "MCP call deadline expired");
    }
    if (!client.transport_.send_controlled) {
        throw CallError(CallError::Kind::binding,
                        "MCP transport does not support controlled calls");
    }
    client.call_control_ = &control_;
    client.call_options_ = &options;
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
    if (Clock::now() >= deadline) {
        return false;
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
    return Clock::now() < deadline;
}

struct Client::AsyncExchange {
    struct Slot {
        std::shared_ptr<AsyncState> state;

        explicit Slot(std::shared_ptr<AsyncState> state)
            : state(std::move(state)) {
            std::scoped_lock lock(this->state->mutex);
            ++this->state->active;
        }

        ~Slot() { state->release(); }
        Slot(const Slot &) = delete;
        Slot &operator=(const Slot &) = delete;
    };

    // Destroy the transport before releasing the slot observed by close().
    Slot slot;
    std::unique_ptr<Client> client;
    std::function<ClientTransport()> fork;
    std::shared_ptr<std::atomic_uint64_t> next_id;
    std::optional<ProtocolVersion> version;
    ToolsState tools;
    bool logging;
    Json metadata;
    Json extensions;
    CallOptions legacy_input_options;

    AsyncExchange(std::shared_ptr<AsyncState> owner, const Client &parent)
        : slot(std::move(owner)), next_id(parent.next_id_),
          version(parent.version_), tools(parent.tools_), logging(parent.logging_),
          metadata(parent.request_metadata_), extensions(parent.client_extensions_),
          legacy_input_options(parent.legacy_input_options_) {}

    void open(ClientTransport transport) {
        client = std::make_unique<Client>(std::move(transport));
        client->next_id_ = next_id;
        client->version_ = version;
        client->tools_ = tools;
        client->logging_ = logging;
        client->request_metadata_ = std::move(metadata);
        client->client_extensions_ = std::move(extensions);
        client->legacy_input_options_ = std::move(legacy_input_options);
    }
};

std::future<Json> Client::call_async(std::string name, Json arguments,
                                     CallOptions options) {
    return launch_call(std::move(name), std::move(arguments),
                       std::move(options),
                       [](Json result, ProtocolVersion) { return result; });
}

std::shared_ptr<Client::AsyncExchange> Client::prepare_async_exchange() {
    (void)require_tools();
    if (failed_ || async_->stop.stop_requested()) {
        throw std::logic_error("MCP client transport is no longer usable");
    }
    if ((!transport_.fork_exchange &&
         !(executor_ && transport_.prepare_fork_exchange)) ||
        transport_.max_async_requests == 0) {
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
    auto exchange = std::make_shared<AsyncExchange>(async_, *this);
    if (executor_ && transport_.prepare_fork_exchange) {
        exchange->fork = transport_.prepare_fork_exchange();
        if (!exchange->fork) {
            throw CallError(CallError::Kind::binding,
                            "MCP transport did not prepare a connection");
        }
    } else {
        exchange->open(transport_.fork_exchange());
    }
    return exchange;
}

void Client::submit_async(std::function<void(std::exception_ptr)> work,
                          std::stop_token caller_stop,
                          std::optional<std::chrono::steady_clock::time_point> deadline) {
    struct Scheduled {
        std::atomic_bool claimed = false;
        std::stop_source timer_stop;
        std::optional<std::stop_callback<detail::DeadlineScheduler::Cancellation>> timer;
        std::function<void(std::exception_ptr)> work;
        std::optional<std::stop_callback<std::function<void()>>> caller;
        std::optional<std::stop_callback<std::function<void()>>> shutdown;

        explicit Scheduled(std::function<void(std::exception_ptr)> operation)
            : work(std::move(operation)) {}

        ~Scheduled() { timer_stop.request_stop(); }

        void complete(std::exception_ptr failure) {
            if (!claimed.exchange(true)) {
                timer_stop.request_stop();
                auto operation = std::move(work);
                operation(std::move(failure));
            }
        }
    };
    auto scheduled = std::make_shared<Scheduled>(std::move(work));
    const auto cancelled = std::make_exception_ptr(CallError(
        CallError::Kind::cancelled, "MCP call cancelled before execution"));
    const auto rejected = std::make_exception_ptr(CallError(
        CallError::Kind::binding, "MCP client executor rejected the call"));
    auto cancel = [pending = std::weak_ptr<Scheduled>(scheduled), cancelled] {
        if (auto operation = pending.lock()) {
            operation->complete(cancelled);
        }
    };
    scheduled->caller.emplace(caller_stop, cancel);
    scheduled->shutdown.emplace(async_->stop.get_token(), std::move(cancel));
    if (scheduled->claimed) {
        return;
    }
    try {
        std::exception_ptr expired;
        if (deadline) {
            expired = std::make_exception_ptr(CallError(
                CallError::Kind::timeout, "MCP call deadline expired in executor queue"));
            if (*deadline <= std::chrono::steady_clock::now()) {
                scheduled->complete(expired);
                return;
            }
            if (!async_->deadlines) {
                async_->deadlines = detail::acquire_deadline_scheduler();
            }
            scheduled->timer.emplace(
                scheduled->timer_stop.get_token(),
                async_->deadlines->schedule(
                    *deadline, [pending = std::weak_ptr<Scheduled>(scheduled), expired] {
                        if (auto operation = pending.lock()) {
                            operation->complete(expired);
                        }
                    }));
        }
        if (executor_([scheduled, deadline, expired] {
                scheduled->complete(
                    deadline && *deadline <= std::chrono::steady_clock::now()
                        ? expired : std::exception_ptr{});
            })) {
            return;
        }
    } catch (...) {
        // A failed submission is a rejection if the work did not start.
    }
    scheduled->complete(rejected);
}

Json Client::run_async_exchange(AsyncExchange &exchange, std::string_view name,
                                Json arguments, CallOptions options) {
    std::stop_source stop;
    const auto request_stop = [&stop] { stop.request_stop(); };
    const std::stop_callback caller_cancel(options.stop_token, request_stop);
    const std::stop_callback shutdown(exchange.slot.state->stop.get_token(),
                                      request_stop);
    options.stop_token = stop.get_token();
    if (exchange.fork) {
        if (stop.stop_requested()) {
            throw CallError(CallError::Kind::cancelled, "MCP call cancelled");
        }
        const auto now = std::chrono::steady_clock::now();
        options.deadline = call_deadline(options, now);
        options.timeout.reset();
        if (options.deadline && *options.deadline <= now) {
            throw CallError(CallError::Kind::timeout,
                            "MCP call deadline expired");
        }
        exchange.open(exchange.fork());
    }
    return exchange.client->call_dynamic(name, std::move(arguments), options);
}

Json Client::call_with_tasks(std::string_view name, Json arguments) {
    return call_with_tasks(name, std::move(arguments), CallOptions{});
}

Json Client::call_with_tasks(std::string_view name, Json arguments,
                             const CallOptions &options) {
    const ScopedCallControl control(*this, options);
    return call_tool(name, std::move(arguments), true);
}

Json Client::get_task(std::string_view id) {
    return get_task(id, CallOptions{});
}

Json Client::get_task(std::string_view id, const CallOptions &options) {
    const ScopedCallControl control(*this, options);
    auto result = exchange("tasks/get", {{"taskId", id}}, true);
    if (!protocol::valid_task(result, true) ||
        !detail::json_string_equals(result.at("taskId"), id)) {
        throw CallError(CallError::Kind::invalid_result,
                        "Invalid tasks/get result", {}, std::move(result));
    }
    return result;
}

void Client::update_task(std::string_view id, Json responses) {
    return update_task(id, std::move(responses), CallOptions{});
}

void Client::update_task(std::string_view id, Json responses,
                         const CallOptions &options) {
    const ScopedCallControl control(*this, options);
    if (!responses.is_object()) {
        throw std::invalid_argument("Task input responses must be an object");
    }
    submit_task_responses(id, std::move(responses));
}

void Client::submit_task_responses(std::string_view id, Json responses) {
    (void)exchange("tasks/update",
                   {{"taskId", id}, {"inputResponses", std::move(responses)}},
                   true);
}

bool Client::answer_task_inputs(const Json &snapshot, const CallOptions &options) {
    const ScopedCallControl control(*this, options);
    if (version_ != ProtocolVersion::v2026_07_28 || !tasks_) {
        throw CallError(CallError::Kind::protocol, "Tasks extension unavailable");
    }
    if (!protocol::valid_task(snapshot, true)) {
        throw CallError(CallError::Kind::invalid_result,
                        "Invalid task snapshot", {}, snapshot);
    }
    if (snapshot.at("status") != "input_required" ||
        snapshot.at("inputRequests").empty()) {
        return false;
    }
    const auto id = snapshot.at("taskId").get<std::string>();
    auto answers = collect_input_answers(snapshot.at("inputRequests"),
                                         snapshot, options, call_control_);
    submit_task_responses(id, std::move(answers));
    return true;
}

void Client::cancel_task(std::string_view id) {
    return cancel_task(id, CallOptions{});
}

void Client::cancel_task(std::string_view id, const CallOptions &options) {
    const ScopedCallControl control(*this, options);
    (void)exchange("tasks/cancel", {{"taskId", id}}, true);
}

Json Client::exchange_interactive(std::string_view method, Json params,
                                  bool tasks) {
    const bool eliciting =
        handles_input(call_options_) && version_ == ProtocolVersion::v2026_07_28;
    Json result;
    for (std::size_t round = 0;; ++round) {
        result =
            exchange(method, eliciting ? params : std::move(params), tasks);
        if (!eliciting || result.at("resultType") != "input_required") {
            break;
        }
        if (round >= call_options_->max_input_rounds) {
            throw CallError(CallError::Kind::invalid_result,
                            "MCP input round limit reached", {},
                            std::move(result));
        }
        prepare_input_retry(params, result, *call_options_, call_control_);
    }
    return result;
}

Json Client::call_tool(std::string_view name, Json arguments, bool tasks) {
    const auto version = require_tools();
    if (name.empty() || !arguments.is_object()) {
        throw std::invalid_argument(
            "Tool calls require a name and object arguments");
    }
    if (version_ == ProtocolVersion::v2026_07_28 &&
        !transport_.needs_tool_schema_for_request && transport_.needs_tool_schema &&
        transport_.needs_tool_schema(name)) {
        (void)find_tool(name);
    }
    auto result = exchange_interactive(
        "tools/call", {{"name", name}, {"arguments", std::move(arguments)}},
        tasks);
    if (tasks && result.at("resultType") == "task") {
        if (!protocol::valid_task(result, false)) {
            throw CallError(CallError::Kind::invalid_result,
                            "Invalid task handle", {}, std::move(result));
        }
        return result;
    }
    return validate_tool_result(std::move(result), version);
}

Json Client::validate_tool_result(Json result, ProtocolVersion version) {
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
