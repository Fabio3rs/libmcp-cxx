#pragma once

#include <mcp/api.hpp>
#include <mcp/arguments.hpp>
#include <mcp/callable.hpp>
#include <mcp/configuration.hpp>
#include <mcp/detail/move_only_function.hpp>
#include <mcp/expected_traits.hpp>
#include <mcp/protocol.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace mcp {

// Throw ToolError for a useful business error safe to show to the client.
// Unexpected std::exceptions become a generic error; what() is not exposed.
class MCP_CORE_API ToolError : public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;
};

// Application error data explicitly approved for the client.
struct ToolErrorDetails {
    std::string code;
    std::optional<std::string> path{};
    Json details = Json::object();
};

// Specialize only to expose data intended for the MCP client. A specialization
// can provide message(error), details(error) returning ToolErrorDetails, or both.
template <class E> struct tool_error_traits {};

template <> struct tool_error_traits<ToolError> {
    static std::string message(const ToolError &error) { return error.what(); }
};

enum class ContentRole { user, assistant };
enum class IconTheme { light, dark };

struct ContentAnnotations {
    std::optional<std::vector<ContentRole>> audience{};
    std::optional<double> priority{};
    std::optional<std::string> last_modified{};
};

struct ContentMetadata {
    std::optional<ContentAnnotations> annotations{};
    std::optional<Json> meta{};
};

struct TextContent {
    std::string text;
    ContentMetadata metadata{};
};
struct ImageContent {
    std::string data;
    std::string mime_type;
    ContentMetadata metadata{};

    [[nodiscard]] static MCP_CORE_API ImageContent
    from_bytes(std::span<const std::byte> bytes, std::string mime_type);
    [[nodiscard]] MCP_CORE_API std::vector<std::byte> decode_bytes(
        std::size_t max_bytes = std::numeric_limits<std::size_t>::max()) const;
    [[nodiscard]] std::size_t encoded_size() const noexcept {
        return data.size();
    }
};
struct AudioContent {
    std::string data;
    std::string mime_type;
    ContentMetadata metadata{};

    [[nodiscard]] static MCP_CORE_API AudioContent
    from_bytes(std::span<const std::byte> bytes, std::string mime_type);
    [[nodiscard]] MCP_CORE_API std::vector<std::byte> decode_bytes(
        std::size_t max_bytes = std::numeric_limits<std::size_t>::max()) const;
    [[nodiscard]] std::size_t encoded_size() const noexcept {
        return data.size();
    }
};

struct Icon {
    std::string src;
    std::optional<std::string> mime_type{};
    std::optional<std::vector<std::string>> sizes{};
    std::optional<IconTheme> theme{};
};

struct ResourceLink {
    std::string uri;
    std::string name;
    std::optional<std::string> title{};
    std::optional<std::string> description{};
    std::optional<std::string> mime_type{};
    std::optional<std::uint64_t> size{};
    std::optional<std::vector<Icon>> icons{};
    ContentMetadata metadata{};
};

struct TextResourceContents {
    std::string uri;
    std::string text;
    std::optional<std::string> mime_type{};
    std::optional<Json> meta{};
};

struct BlobResourceContents {
    std::string uri;
    std::string blob;
    std::optional<std::string> mime_type{};
    std::optional<Json> meta{};

    [[nodiscard]] static MCP_CORE_API BlobResourceContents
    from_bytes(std::string uri, std::span<const std::byte> bytes,
               std::optional<std::string> mime_type = {});
    [[nodiscard]] MCP_CORE_API std::vector<std::byte> decode_bytes(
        std::size_t max_bytes = std::numeric_limits<std::size_t>::max()) const;
    [[nodiscard]] std::size_t encoded_size() const noexcept {
        return blob.size();
    }
};

using ResourceContents =
    std::variant<TextResourceContents, BlobResourceContents>;

struct EmbeddedResource {
    ResourceContents resource;
    ContentMetadata metadata{};
};

using Content = std::variant<TextContent, ImageContent, AudioContent,
                             ResourceLink, EmbeddedResource>;

// Unknown content types return nullopt so callers can retain the original JSON.
// Malformed known content and resource contents throw std::invalid_argument.
[[nodiscard]] MCP_CORE_API std::optional<Content> decode_content(const Json &item);
[[nodiscard]] MCP_CORE_API ResourceContents decode_resource_contents(const Json &item);

// The value defines the output schema. Content blocks are sent alongside it.
template <class T> struct MultimodalResult {
    T value;
    std::vector<Content> content;

    [[nodiscard]] MultimodalResult block(Content item) && {
        content.push_back(std::move(item));
        return std::move(*this);
    }

    [[nodiscard]] MultimodalResult text(std::string message) && {
        return std::move(*this).block(TextContent{std::move(message)});
    }

    [[nodiscard]] MultimodalResult
    image(std::span<const std::byte> bytes, std::string mime_type) && {
        return std::move(*this).block(
            ImageContent::from_bytes(bytes, std::move(mime_type)));
    }

    [[nodiscard]] MultimodalResult
    audio(std::span<const std::byte> bytes, std::string mime_type) && {
        return std::move(*this).block(
            AudioContent::from_bytes(bytes, std::move(mime_type)));
    }
};

template <class T>
[[nodiscard]] auto multimodal_result(T &&value) {
    return MultimodalResult<std::decay_t<T>>{std::forward<T>(value), {}};
}

// Select the value that defines the schema in a variadic result.
template <class T> struct Structured {
    T value;
};

template <class T, class... Blocks>
    requires(std::constructible_from<Content, Blocks &&> && ...)
[[nodiscard]] auto result(Structured<T> structured, Blocks &&...blocks) {
    auto composed = multimodal_result(std::forward<T>(structured.value));
    composed.content.reserve(sizeof...(Blocks));
    (composed.content.emplace_back(std::forward<Blocks>(blocks)), ...);
    return composed;
}

class MCP_CORE_API ToolResult {
  public:
    static ToolResult structured(Json object);
    static ToolResult structured(Json value, ProtocolVersion version);
    static ToolResult text(std::string text);
    static ToolResult error(std::string text);
    static ToolResult error(std::string text, ToolErrorDetails details);
    static ToolResult from_content(std::vector<Content> content,
                                   bool is_error = false);

    // Retain caller-supplied content blocks alongside structuredContent.
    static ToolResult from_content(std::vector<Content> content,
                                   Json structured, ProtocolVersion version);

    static ToolResult input_required(InputRequired request);
    static ToolResult input_required(std::vector<FormElicitation> forms,
                                     Json state = Json::object());

    [[nodiscard]] const std::vector<Content> &
    content() const noexcept MCP_LIFETIME_BOUND;
    [[nodiscard]] bool is_error() const noexcept;
    [[nodiscard]] bool has_structured_content() const noexcept;
    [[nodiscard]] const Json &json() const MCP_LIFETIME_BOUND;

  private:
    friend class Server;
    friend class TaskHandle;
    static ToolResult deferred(Json snapshot);
    struct State;

    ToolResult(std::vector<Content> content, bool is_error,
               std::optional<Json> structured);
    [[nodiscard]] Json wire_content() const;
    [[nodiscard]] bool is_complete_result() const noexcept;
    [[nodiscard]] bool missing_structured_result() const noexcept {
        return !is_error() && !has_structured_content();
    }
    [[nodiscard]] Json to_wire() const &;
    [[nodiscard]] Json to_wire() &&;
    std::shared_ptr<State> state_;
};

struct ToolAnnotations {
    std::optional<std::string> title;
    std::optional<bool> read_only;
    std::optional<bool> destructive;
    std::optional<bool> idempotent;
    std::optional<bool> open_world;
};

enum class ToolExecution { Serialized, Concurrent };

class ToolDefinition {
  public:
    using Handler = detail::move_only_function<ToolResult(const Json &)>;
    using ContextHandler = detail::move_only_function<ToolResult(
        const RequestContext &, const Json &)>;

    ToolDefinition(std::string name, Json input, Handler handler,
                   std::optional<Json> output = std::nullopt)
        : name_(std::move(name)), input_(std::move(input)),
          output_(std::move(output)), handler_(adapt(std::move(handler))) {}

    static ToolDefinition contextual(std::string name, Json input,
                                     ContextHandler handler,
                                     std::optional<Json> output = std::nullopt,
                                     bool legacy_value_envelope = false) {
        ToolDefinition tool(std::move(name), std::move(input),
                            std::move(output), std::move(handler));
        tool.legacy_value_envelope_ = legacy_value_envelope;
        return tool;
    }

    // Supply a missing dynamic contract once. Inferred schemas and explicit
    // constructor arguments cannot be replaced by a subsequent modifier.
    ToolDefinition &output_schema(Json schema) & {
        if (output_ || legacy_value_envelope_) {
            throw std::logic_error("Tool output schema already defined");
        }
        validate_output_schema(schema);
        output_ = std::move(schema);
        return *this;
    }
    ToolDefinition output_schema(Json schema) && {
        output_schema(std::move(schema));
        return std::move(*this);
    }

    ToolDefinition &description(std::string value) & {
        description_ = std::move(value);
        return *this;
    }
    ToolDefinition description(std::string value) && {
        description_ = std::move(value);
        return std::move(*this);
    }
    ToolDefinition &title(std::string value) & {
        title_ = std::move(value);
        return *this;
    }
    ToolDefinition title(std::string value) && {
        title_ = std::move(value);
        return std::move(*this);
    }
    [[nodiscard]] const ToolAnnotations &annotations() const & noexcept {
        return annotations_;
    }
    ToolDefinition &annotations(ToolAnnotations value) & {
        annotations_ = std::move(value);
        return *this;
    }
    ToolDefinition annotations(ToolAnnotations value) && {
        annotations_ = std::move(value);
        return std::move(*this);
    }
    ToolDefinition &read_only(bool value = true) & {
        annotations_.read_only = value;
        return *this;
    }
    ToolDefinition read_only(bool value = true) && {
        annotations_.read_only = value;
        return std::move(*this);
    }

    ToolDefinition &require_scope(std::string scope) & {
        if (scope.empty()) {
            throw std::invalid_argument("Required scope must not be empty");
        }
        required_scopes_.push_back(std::move(scope));
        return *this;
    }
    ToolDefinition require_scope(std::string scope) && {
        require_scope(std::move(scope));
        return std::move(*this);
    }

    ToolDefinition &require_client_capability(std::string capability) & {
        if (capability.empty() || capability == "extensions") {
            throw std::invalid_argument("Expected a top-level client capability");
        }
        required_client_capabilities_.push_back(std::move(capability));
        return *this;
    }
    ToolDefinition require_client_capability(std::string capability) && {
        require_client_capability(std::move(capability));
        return std::move(*this);
    }

    ToolDefinition &require_client_extension(std::string id) & {
        if (id.empty()) {
            throw std::invalid_argument("Expected a client extension ID");
        }
        required_client_extensions_.push_back(std::move(id));
        return *this;
    }
    ToolDefinition require_client_extension(std::string id) && {
        require_client_extension(std::move(id));
        return std::move(*this);
    }

    ToolDefinition &icons(std::vector<Icon> value) & {
        icons_ = std::move(value);
        return *this;
    }

    [[nodiscard]] const std::optional<Json> &metadata() const noexcept MCP_LIFETIME_BOUND {
        return metadata_;
    }

    ToolDefinition &metadata(Json value) & {
        if (!value.is_object()) {
            throw std::invalid_argument("Tool metadata must be an object");
        }
        metadata_ = std::move(value);
        return *this;
    }

    // Concurrent callbacks must synchronize their own state.
    ToolDefinition &execution(ToolExecution policy) & noexcept {
        execution_ = policy;
        return *this;
    }
    ToolDefinition execution(ToolExecution policy) && {
        execution_ = policy;
        return std::move(*this);
    }

  private:
    friend class Server;

    ToolDefinition(std::string name, Json input, std::optional<Json> output,
                   ContextHandler handler)
        : name_(std::move(name)), input_(std::move(input)),
          output_(std::move(output)), handler_(std::move(handler)) {}

    static void validate_output_schema(const Json &schema) {
        if (!schema.is_object()) {
            throw std::invalid_argument("outputSchema must be a schema object");
        }
    }

    static ContextHandler adapt(Handler handler) {
        if (!handler) {
            return {};
        }
        return [handler = std::move(handler)](const RequestContext &,
                                              const Json &args) mutable {
            return handler(args);
        };
    }

    std::string name_;
    std::string description_;
    std::optional<std::string> title_;
    Json input_;
    std::optional<Json> output_;
    ToolAnnotations annotations_;
    std::vector<Icon> icons_;
    std::optional<Json> metadata_;
    bool legacy_value_envelope_ = false;
    ContextHandler handler_;
    std::vector<std::string> required_scopes_;
    std::vector<std::string> required_client_capabilities_;
    std::vector<std::string> required_client_extensions_;
    ToolExecution execution_ = ToolExecution::Serialized;
};

template <class Modifier>
concept ToolModifier = ConfigurationModifier<Modifier, ToolDefinition>;

namespace tool_args {

struct Title {
    std::string value;
    void operator()(ToolDefinition &tool) const & { tool.title(value); }
    void operator()(ToolDefinition &tool) && { tool.title(std::move(value)); }

    template <class Descriptor>
        requires requires(Descriptor &descriptor, decltype(value) data) {
            descriptor.title = std::move(data);
        }
    void operator()(Descriptor &descriptor) const & { descriptor.title = value; }

    template <class Descriptor>
        requires requires(Descriptor &descriptor, decltype(value) data) {
            descriptor.title = std::move(data);
        }
    void operator()(Descriptor &descriptor) && { descriptor.title = std::move(value); }
};

struct Description {
    std::string value;
    void operator()(ToolDefinition &tool) const & { tool.description(value); }
    void operator()(ToolDefinition &tool) && {
        tool.description(std::move(value));
    }

    template <class Descriptor>
        requires requires(Descriptor &descriptor, decltype(value) data) {
            descriptor.description = std::move(data);
        }
    void operator()(Descriptor &descriptor) const & { descriptor.description = value; }

    template <class Descriptor>
        requires requires(Descriptor &descriptor, decltype(value) data) {
            descriptor.description = std::move(data);
        }
    void operator()(Descriptor &descriptor) && { descriptor.description = std::move(value); }
};

struct RequireScope {
    std::string value;
    void operator()(ToolDefinition &tool) const & { tool.require_scope(value); }
    void operator()(ToolDefinition &tool) && {
        tool.require_scope(std::move(value));
    }
    void operator()(std::vector<std::string> &scopes) const & {
        scopes.push_back(value);
    }
    void operator()(std::vector<std::string> &scopes) && {
        scopes.push_back(std::move(value));
    }
};

struct RequireClientCapability {
    std::string value;
    void operator()(ToolDefinition &tool) const & {
        tool.require_client_capability(value);
    }
    void operator()(ToolDefinition &tool) && {
        tool.require_client_capability(std::move(value));
    }
};

struct RequireClientExtension {
    std::string id;
    void operator()(ToolDefinition &tool) const & {
        tool.require_client_extension(id);
    }
    void operator()(ToolDefinition &tool) && {
        tool.require_client_extension(std::move(id));
    }
};

template <std::optional<bool> ToolAnnotations::*Field> struct AnnotationFlag {
    bool value = true;
    void operator()(ToolDefinition &tool) const {
        auto annotations = tool.annotations();
        annotations.*Field = value;
        tool.annotations(std::move(annotations));
    }
};

using ReadOnly = AnnotationFlag<&ToolAnnotations::read_only>;
using Destructive = AnnotationFlag<&ToolAnnotations::destructive>;
using Idempotent = AnnotationFlag<&ToolAnnotations::idempotent>;
using OpenWorld = AnnotationFlag<&ToolAnnotations::open_world>;

struct Execution {
    ToolExecution value;
    void operator()(ToolDefinition &tool) const { tool.execution(value); }
};

struct Concurrent {
    void operator()(ToolDefinition &tool) const {
        tool.execution(ToolExecution::Concurrent);
    }
};

struct Icons {
    std::vector<Icon> value;
    void operator()(ToolDefinition &tool) const & { tool.icons(value); }
    void operator()(ToolDefinition &tool) && { tool.icons(std::move(value)); }

    template <class Descriptor>
        requires requires(Descriptor &descriptor, decltype(value) data) {
            descriptor.icons = std::move(data);
        }
    void operator()(Descriptor &descriptor) const & { descriptor.icons = value; }

    template <class Descriptor>
        requires requires(Descriptor &descriptor, decltype(value) data) {
            descriptor.icons = std::move(data);
        }
    void operator()(Descriptor &descriptor) && { descriptor.icons = std::move(value); }
};

struct Metadata {
    Json value;
    void operator()(ToolDefinition &tool) const & { tool.metadata(value); }
    void operator()(ToolDefinition &tool) && {
        tool.metadata(std::move(value));
    }

    void operator()(ResourceLink &resource) const & { resource.metadata.meta = value; }
    void operator()(ResourceLink &resource) && {
        resource.metadata.meta = std::move(value);
    }
};

} // namespace tool_args

class ToolGroup {
  public:
    ToolGroup() = default;
    ToolGroup(ToolGroup &&) noexcept = default;
    ToolGroup &operator=(ToolGroup &&) noexcept = default;
    ~ToolGroup() = default;
    ToolGroup(const ToolGroup &) = delete;
    ToolGroup &operator=(const ToolGroup &) = delete;

    ToolGroup &add(ToolDefinition tool) {
        tools_.push_back(std::move(tool));
        return *this;
    }

    template <ToolModifier... Modifiers>
        requires(sizeof...(Modifiers) > 0)
    ToolGroup &add(ToolDefinition tool, Modifiers &&...modifiers) {
        detail::apply_modifiers(tool, std::forward<Modifiers>(modifiers)...);
        return add(std::move(tool));
    }

    ToolGroup &append(ToolGroup group) {
        tools_.reserve(tools_.size() + group.tools_.size());
        for (auto &tool : group.tools_) {
            tools_.push_back(std::move(tool));
        }
        return *this;
    }

  private:
    friend class Server;
    std::vector<ToolDefinition> tools_;
};

template <class T>
concept ToolInput = detail::JsonReadableContract<SchemaDirection::Input, T>;

template <class T>
concept ToolOutput = std::same_as<std::remove_cvref_t<T>, ToolResult> ||
                     detail::JsonWritableContract<SchemaDirection::Output, T>;

namespace detail {

template <class T> struct multimodal_value {
    using type = T;
};

template <class T> struct multimodal_value<MultimodalResult<T>> {
    using type = T;
};

template <class T>
using multimodal_value_t = typename multimodal_value<T>::type;

template <class T> consteval bool supports_tool_result() {
    using Value = std::remove_cvref_t<T>;
    if constexpr (expected_traits<Value>::value) {
        return supports_tool_result<
            typename expected_traits<Value>::value_type>();
    } else if constexpr (!std::is_same_v<Value, multimodal_value_t<Value>>) {
        return !std::is_void_v<multimodal_value_t<Value>> &&
               detail::JsonWritableContract<SchemaDirection::Output,
                                            multimodal_value_t<Value>>;
    } else {
        return ToolOutput<Value>;
    }
}

struct ResultContract {
    std::optional<Json> schema;
    bool wrap = false;
};

template <class R>
ResultContract
result_contract(ProtocolVersion version = default_protocol_version) {
    using Value = std::remove_cvref_t<R>;
    if constexpr (expected_traits<Value>::value) {
        return result_contract<typename expected_traits<Value>::value_type>(
            version);
    } else if constexpr (!std::is_same_v<Value, multimodal_value_t<Value>>) {
        return result_contract<multimodal_value_t<Value>>(version);
    } else if constexpr (std::is_same_v<Value, ToolResult>) {
        return {};
    } else if constexpr (std::is_void_v<Value>) {
        return {
            .schema =
                Json{
                    {"type", "object"},
                    {"properties", Json::object()},
                    {"additionalProperties", false},
                },
            .wrap = false,
        };
    } else {
        bool wrap = false;
        auto output = schema_document(SchemaDirection::Output, [&] {
            auto inner = mcp::schema<Value>(SchemaDirection::Output);
            if (version == ProtocolVersion::v2026_07_28) {
                if (inner.is_boolean()) {
                    return inner.template get<bool>()
                               ? Json::object()
                               : Json{{"not", Json::object()}};
                }
                return inner;
            }
            if (inner.contains("type") && inner.at("type") == "object") {
                return inner;
            }
            wrap = true;
            return Json{
                {"type", "object"},
                {"properties", {{"value", std::move(inner)}}},
                {"required", Json::array({"value"})},
                {"additionalProperties", false},
            };
        });
        return {std::move(output), wrap};
    }
}

template <class R>
ToolResult make_result(R &&result, bool wrap, ProtocolVersion version) {
    using Value = std::remove_cvref_t<R>;
    if constexpr (expected_traits<Value>::value) {
        if (!result.has_value()) {
            using Error = expected_traits<Value>::error_type;
            const auto &error = result.error();
            auto message = [&] {
                if constexpr (requires {
                                  std::string(tool_error_traits<Error>::message(error));
                              }) {
                    return std::string(tool_error_traits<Error>::message(error));
                } else {
                    return std::string("Tool execution failed");
                }
            }();
            if constexpr (requires {
                              { tool_error_traits<Error>::details(error) }
                                  -> std::same_as<ToolErrorDetails>;
                          }) {
                return ToolResult::error(std::move(message),
                                         tool_error_traits<Error>::details(error));
            } else {
                return ToolResult::error(std::move(message));
            }
        }
        if constexpr (std::is_void_v<
                          typename expected_traits<Value>::value_type>) {
            return ToolResult::structured(Json::object());
        } else {
            return make_result(*std::forward<R>(result), wrap, version);
        }
    } else if constexpr (!std::is_same_v<Value, multimodal_value_t<Value>>) {
        auto output = mcp::encode<multimodal_value_t<Value>>(result.value);
        auto content = std::forward<R>(result).content;
        if (version == ProtocolVersion::v2025_11_25) {
            if (wrap) {
                output = Json{{"value", std::move(output)}};
            }
            content.emplace_back(TextContent{output.dump()});
        }
        return ToolResult::from_content(std::move(content), std::move(output),
                                        version);
    } else if constexpr (std::is_same_v<Value, ToolResult>) {
        return std::forward<R>(result);
    } else {
        Json output = mcp::encode<Value>(result);
        if (wrap && version == ProtocolVersion::v2025_11_25) {
            output = Json{{"value", std::move(output)}};
        }
        return ToolResult::structured(std::move(output), version);
    }
}

template <class F, class... Args>
concept ToolCallable = std::invocable<F &, Args...> ||
                       std::invocable<F &, const RequestContext &, Args...>;

template <class F> void require_tool_callback(const F &callback) {
    if constexpr (std::is_pointer_v<F> || std::is_member_pointer_v<F>) {
        if (callback == nullptr) {
            throw std::invalid_argument("tool callback must not be null");
        }
    }
}

template <class F, class... Args>
    requires ToolCallable<F, Args...>
decltype(auto) invoke_tool(F &fn, const RequestContext &context,
                           Args &&...args) {
    if constexpr (std::invocable<F &, Args...>) {
        return std::invoke(fn, std::forward<Args>(args)...);
    } else {
        return std::invoke(fn, context, std::forward<Args>(args)...);
    }
}

template <class F, class... Args>
using tool_result_t =
    decltype(invoke_tool(std::declval<F &>(),
                         std::declval<const RequestContext &>(),
                         std::declval<Args>()...));

template <class F, class... Args>
concept ToolCallback = ToolCallable<F, Args...> && (ToolInput<Args> && ...) &&
                       supports_tool_result<tool_result_t<F, Args...>>();

template <class... Args>
consteval bool supports_tool_arguments(type_list<Args...> /*unused*/) {
    return (ToolInput<std::remove_cvref_t<Args>> && ...);
}

template <class F, class... Args>
consteval bool supports_inferred_tool(type_list<Args...> /*unused*/) {
    return ToolCallback<F, std::remove_cvref_t<Args>...>;
}

template <class F, std::size_t N>
concept InferableCallable = MatchingArity<callable_traits<F>, N> &&
                            std::constructible_from<std::decay_t<F>, F> &&
                            supports_inferred_tool<std::decay_t<F>>(
                                typename callable_traits<F>::parameter_types{});

template <class Tool, class F, class... Args>
consteval bool matches_tool_signature(type_list<Args...> /*unused*/) {
    if constexpr (ToolCallable<F, Args...>) {
        using Result = std::remove_cvref_t<tool_result_t<F, Args...>>;
        if constexpr (std::is_void_v<typename Tool::Error>) {
            return std::same_as<multimodal_value_t<Result>,
                                typename Tool::Output>;
        } else if constexpr (expected_traits<Result>::value) {
            return std::same_as<multimodal_value_t<typename expected_traits<
                                    Result>::value_type>,
                                typename Tool::Output> &&
                   std::same_as<typename expected_traits<Result>::error_type,
                                typename Tool::Error>;
        }
    }
    return false;
}

} // namespace detail

template <class T>
concept ToolContract =
    requires {
        typename T::Input;
        typename T::Output;
        typename T::Error;
        std::string_view{T::name};
        std::string_view{T::description};
    } &&
    std::same_as<typename T::Input, std::remove_cvref_t<typename T::Input>> &&
    std::same_as<typename T::Output, std::remove_cvref_t<typename T::Output>>;

template <class F, class Contract>
concept ToolImplementation =
    ToolContract<Contract> && ToolInput<typename Contract::Input> &&
    detail::supports_tool_result<typename Contract::Output>() &&
    detail::matches_tool_signature<Contract, F>(
        std::conditional_t<std::is_void_v<typename Contract::Input>,
                           type_list<>, type_list<typename Contract::Input>>{});

namespace detail {

template <class Contract, class F>
using resolved_tool_contract_t =
    std::conditional_t<std::is_void_v<Contract>, std::decay_t<F>, Contract>;

} // namespace detail

template <class Args, class F>
    requires(!std::is_void_v<Args>) &&
            detail::ToolCallback<std::decay_t<F>, Args>
// The handler init-capture forwards the callback into owned storage.
// NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward)
[[nodiscard]] ToolDefinition make_tool(std::string name, F &&callback) {
    detail::require_tool_callback(callback);
    using Fn = std::decay_t<F>;
    using R = detail::tool_result_t<Fn, Args>;
    auto input = mcp::schema<Args>(SchemaDirection::Input);
    auto output = detail::result_contract<R>();
    auto handler = [fn = Fn(std::forward<F>(callback)),
                    wrap = output.wrap](const RequestContext &context,
                                        const Json &args) mutable {
        auto decoded = mcp::decode<Args>(args, "$.arguments");
        if constexpr (std::is_void_v<R>) {
            detail::invoke_tool(fn, context, std::move(decoded));
            return ToolResult::structured(Json::object());
        } else {
            return detail::make_result(
                detail::invoke_tool(fn, context, std::move(decoded)), wrap,
                context.version);
        }
    };
    return ToolDefinition::contextual(std::move(name), std::move(input),
                                      std::move(handler),
                                      std::move(output.schema), output.wrap);
}

template <class... D, class F>
    requires detail::ToolCallback<std::decay_t<F>, typename D::value_type...>
[[nodiscard]] ToolDefinition
make_tool(std::string name,
          // The handler init-capture forwards the callback into owned storage.
          // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward)
          argument_pack<D...> args, F &&callback) {
    detail::require_tool_callback(callback);
    using Fn = std::decay_t<F>;
    using R = detail::tool_result_t<Fn, typename D::value_type...>;
    auto input = args.schema();
    auto output = detail::result_contract<R>();
    auto handler = [fn = Fn(std::forward<F>(callback)), args = std::move(args),
                    wrap = output.wrap](const RequestContext &context,
                                        const Json &json) mutable {
        auto values = args.decode(json, "$.arguments");
        const auto invoke = [&](auto &&...values) -> decltype(auto) {
            return detail::invoke_tool(fn, context, std::move(values)...);
        };
        if constexpr (std::is_void_v<R>) {
            std::apply(invoke, std::move(values));
            return ToolResult::structured(Json::object());
        } else {
            return detail::make_result(std::apply(invoke, std::move(values)),
                                       wrap, context.version);
        }
    };
    return ToolDefinition::contextual(std::move(name), std::move(input),
                                      std::move(handler),
                                      std::move(output.schema), output.wrap);
}

template <std::size_t N, class F>
    requires detail::InferableCallable<F, N>
[[nodiscard]] ToolDefinition
make_tool(std::string name, const argument_names<N> &names, F &&callback) {
    auto inferred = detail::inferred_arguments<callable_traits<F>>(
        names, std::make_index_sequence<N>{});
    return mcp::make_tool(std::move(name), std::move(inferred),
                          std::forward<F>(callback));
}

template <class Specification = void, class F>
    requires ToolImplementation<
                 std::decay_t<F>,
                 detail::resolved_tool_contract_t<Specification, F>> &&
             std::constructible_from<std::decay_t<F>, F>
[[nodiscard]] ToolDefinition make_tool(F &&callback) {
    using Contract = detail::resolved_tool_contract_t<Specification, F>;
    auto name = std::string(std::string_view(Contract::name));
    auto description = std::string(std::string_view(Contract::description));
    if constexpr (std::is_void_v<typename Contract::Input>) {
        return mcp::make_tool(std::move(name), mcp::arguments(),
                              std::forward<F>(callback))
            .description(std::move(description));
    } else {
        return mcp::make_tool<typename Contract::Input>(
                   std::move(name), std::forward<F>(callback))
            .description(std::move(description));
    }
}

} // namespace mcp
