#pragma once

#include <mcp/api.hpp>
#include <mcp/prompts.hpp>
#include <mcp/tasks.hpp>

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace mcp {

struct Session {
    enum class Phase { fresh, initialized, ready };
    Phase phase = Phase::fresh;
    ProtocolVersion version = default_protocol_version;
};

class MCP_CORE_API ParseError : public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;
};

MCP_CORE_API Json rpc_error(Json id, int code, std::string message);
MCP_CORE_API Json parse_message(
    std::string_view bytes, std::size_t max_depth = detail::default_json_depth);

struct ResourceTemplate {
    std::string uri_template;
    std::string name;
    std::optional<std::string> title{};
    std::optional<std::string> description{};
    std::optional<std::string> mime_type{};
};

enum class ToolRegistration : unsigned char { before_serving, while_serving };

namespace detail {
template <class Object, class Member, std::size_t N>
concept BindableMember =
    std::is_member_function_pointer_v<Member> &&
    MatchingArity<function_traits<Member>, N> &&
    std::constructible_from<std::decay_t<Object>, Object> &&
    accepts_decoded_args<Member, std::decay_t<Object> &>(
        typename function_traits<Member>::parameter_types{}) &&
    supports_tool_arguments(
        typename function_traits<Member>::parameter_types{}) &&
    supports_tool_result<typename function_traits<Member>::result_type>();
} // namespace detail

class MCP_CORE_API Server {
  public:
    using Handler = ToolDefinition::Handler;

    Server(std::string name, std::string version);
    Server(std::string name, std::string version,
           ToolRegistration registration);
    ~Server();
    Server(Server &&) noexcept;
    Server &operator=(Server &&) noexcept;
    Server(const Server &) = delete;
    Server &operator=(const Server &) = delete;

    // The raw handler owns validation of its custom schema and return value.
    Server &add_raw_tool(std::string name, std::string description,
                         Json input_schema, Handler handler,
                         std::optional<Json> output_schema = std::nullopt);

    // Configure one task store for each server authorization domain before
    // dispatch.
    void enable_tasks(std::shared_ptr<TaskStore> store);
    void set_catalog_page_size(std::size_t size);
    using TaskStarter = detail::move_only_function<void(
        TaskHandle, const RequestContext &, const Json &)>;
    Server &
    add_task_tool(std::string name, std::string description, Json input_schema,
                  TaskStarter start,
                  std::vector<std::string> required_scopes = {},
                  ToolDefinition::ContextHandler fallback = {},
                  std::optional<std::chrono::milliseconds> ttl = std::nullopt);

    using PromptHandler = detail::move_only_function<PromptResult(
        const RequestContext &, const Json &)>;
    Server &add_raw_prompt(PromptDescriptor descriptor, PromptHandler render,
                           std::vector<std::string> required_scopes = {});

    template <std::size_t N, class F>
        requires detail::PromptCallback<F, N>
    Server &prompt(std::string name, std::string description,
                   argument_names<N> names, F &&callback,
                   std::vector<std::string> required_scopes = {}) {
        if constexpr (detail::nullable_prompt_callback<
                          std::remove_cvref_t<F>>) {
            if (!callback) {
                throw std::invalid_argument("Prompt requires a handler");
            }
        }
        PromptDescriptor descriptor{
            .name = std::move(name),
            .description = std::move(description),
        };
        auto handler = detail::bind_prompt(descriptor, std::move(names),
                                           std::forward<F>(callback),
                                           std::make_index_sequence<N>{});
        return add_raw_prompt(std::move(descriptor), std::move(handler),
                              std::move(required_scopes));
    }

    using ResourceReader =
        detail::move_only_function<std::vector<ResourceContents>(
            const RequestContext &)>;
    Server &add_resource(ResourceLink descriptor, ResourceReader read,
                         std::vector<std::string> required_scopes = {});

    using ResourceTemplateReader =
        detail::move_only_function<std::vector<ResourceContents>(
            const RequestContext &, std::string_view uri,
            const Json &arguments)>;
    Server &
    add_resource_template(ResourceTemplate descriptor,
                          ResourceTemplateReader read,
                          std::vector<std::string> required_scopes = {});

    using CompletionHandler = detail::move_only_function<CompletionResult(
        const RequestContext &, std::string_view prefix,
        const CompletionArguments &)>;
    Server &add_completion(CompletionReference reference, std::string argument,
                           CompletionHandler complete);

    Server &add_tool(ToolDefinition tool);
    Server &add_tools(ToolGroup group);

    template <class Contract = void, class F>
        requires ToolImplementation<
                     std::decay_t<F>,
                     detail::resolved_tool_contract_t<Contract, F>> &&
                 std::constructible_from<std::decay_t<F>, F>
    Server &add_tool(F &&callback) {
        return add_tool(mcp::make_tool<Contract>(std::forward<F>(callback)));
    }

    template <class Args, class F>
        requires(!std::is_void_v<Args>) &&
                detail::ToolCallback<std::decay_t<F>, Args>
    Server &add_tool(std::string name, std::string description, F &&callback) {
        return add_tool(
            mcp::make_tool<Args>(std::move(name), std::forward<F>(callback))
                .description(std::move(description)));
    }

    template <class... D, class F>
        requires detail::ToolCallback<std::decay_t<F>,
                                      typename D::value_type...>
    Server &add_tool(std::string name, std::string description,
                     argument_pack<D...> args, F &&callback) {
        return add_tool(mcp::make_tool(std::move(name), std::move(args),
                                       std::forward<F>(callback))
                            .description(std::move(description)));
    }

    template <std::size_t N, class F>
        requires detail::InferableCallable<F, N>
    Server &tool(std::string name, std::string description,
                 const argument_names<N> &names, F &&callback) {
        return add_tool(
            mcp::make_tool(std::move(name), names, std::forward<F>(callback))
                .description(std::move(description)));
    }

    template <std::size_t N, class F>
        requires detail::InferableCallable<F, N>
    Server &tool(std::string name, const argument_names<N> &names,
                 F &&callback) {
        return tool(std::move(name), {}, names, std::forward<F>(callback));
    }

    template <std::size_t N, class Object, class Member>
        requires detail::BindableMember<Object, Member, N>
    Server &
    tool(std::string name, std::string description,
         // The init-capture forwards the receiver into the bound handler.
         // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward)
         const argument_names<N> &names, Object &&receiver, Member member) {
        detail::require_tool_callback(member);
        using Owner = function_traits<Member>::class_type;
        if constexpr (!std::is_base_of_v<Owner, std::decay_t<Object>> &&
                      requires {
                          { receiver == nullptr } -> std::convertible_to<bool>;
                      }) {
            if (receiver == nullptr) {
                throw std::invalid_argument("tool receiver must not be null");
            }
        }
        auto inferred = detail::inferred_arguments<function_traits<Member>>(
            names, std::make_index_sequence<N>{});
        auto bound =
            [owner = std::decay_t<Object>(std::forward<Object>(receiver)),
             // The invocation forwards each decoded argument to the member.
             // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward)
             member]<class... A>(A &&...args) mutable -> decltype(auto) {
            return std::invoke(member, owner, std::forward<A>(args)...);
        };
        return add_tool(std::move(name), std::move(description),
                        std::move(inferred), std::move(bound));
    }

    // Default registration freezes at first dispatch. Session is caller-owned
    // and must be protected by the transport when requests share that session.
    void seal() const;
    void begin_serving() const;
    // Registered descriptors are immutable for the lifetime of the registry.
    [[nodiscard]] const Json *
    tool_input_schema(std::string_view name) const MCP_LIFETIME_BOUND;
    [[nodiscard]] const Json *
    tool_input_schema(std::string_view name,
                      const AuthContext *auth) const MCP_LIFETIME_BOUND;
    [[nodiscard]] Json list_tools() const;
    [[nodiscard]] Json list_tools(ProtocolVersion version) const;
    std::optional<Json> dispatch(Session &session, const Json &request) const;
    std::optional<Json> dispatch(Session &session, const Json &request,
                                 std::stop_token stop_token) const;
    std::optional<Json> dispatch(Session &session, const Json &request,
                                 std::stop_token stop_token,
                                 const AuthContext *auth) const;

  private:
    [[nodiscard]] Json list_tools(ProtocolVersion version,
                                  const AuthContext *auth) const;
    Server &register_tools(std::span<ToolDefinition> tools);

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mcp
