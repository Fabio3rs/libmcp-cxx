#pragma once

#include <mcp/api.hpp>
#include <mcp/arguments.hpp>
#include <mcp/callable.hpp>

#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace mcp {

inline constexpr std::string_view protocol_version = "2025-11-25";

struct Session {
    enum class Phase { fresh, initialized, ready };
    Phase phase = Phase::fresh;
};

class ParseError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Throw ToolError for a useful business error safe to show to the client.
// Unexpected std::exceptions become a generic error; what() is not exposed.
class ToolError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class MCP_CORE_API ToolResult {
public:
    static ToolResult structured(Json object);
    static ToolResult text(std::string text);
    static ToolResult error(std::string text);
    const Json& json() const noexcept { return value_; }
private:
    explicit ToolResult(Json value) : value_(std::move(value)) {}
    Json value_;
};

MCP_CORE_API Json rpc_error(Json id, int code, std::string message);
MCP_CORE_API Json parse_message(std::string_view bytes, std::size_t max_depth = 64);

namespace detail {

template<class F, std::size_t N>
concept InferableCallable = MatchingArity<callable_traits<F>, N>
    && std::constructible_from<std::decay_t<F>, F>
    && accepts_decoded_args<std::decay_t<F>&>(typename callable_traits<F>::parameter_types{});

struct ResultContract {
    std::optional<Json> schema;
    bool wrap = false;
};

template<class R>
ResultContract result_contract() {
    using Value = std::remove_cvref_t<R>;
    if constexpr (std::is_same_v<Value, ToolResult>) {
        return {};
    } else if constexpr (std::is_void_v<Value>) {
        return {Json{{"type", "object"}, {"properties", Json::object()},
                     {"additionalProperties", false}}, false};
    } else {
        auto inner = mcp::schema<Value>(SchemaDirection::Output);
        if (inner.contains("type") && inner["type"] == "object") return {std::move(inner), false};
        return {Json{{"type", "object"}, {"properties", {{"value", std::move(inner)}}},
                     {"required", Json::array({"value"})}, {"additionalProperties", false}}, true};
    }
}

template<class R>
ToolResult make_result(R&& result, bool wrap) {
    using Value = std::remove_cvref_t<R>;
    if constexpr (std::is_same_v<Value, ToolResult>) {
        return std::forward<R>(result);
    } else {
        Json output = mcp::encode<Value>(result);
        if (wrap) output = Json{{"value", std::move(output)}};
        return ToolResult::structured(std::move(output));
    }
}

} // namespace detail

class MCP_CORE_API Server {
public:
    using Handler = std::move_only_function<ToolResult(const Json&)>;

    Server(std::string name, std::string version);
    ~Server();
    Server(Server&&) noexcept;
    Server& operator=(Server&&) noexcept;
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    // The raw handler owns validation of its custom schema and return value.
    Server& add_raw_tool(std::string name, std::string description, Json input_schema,
                         Handler handler, std::optional<Json> output_schema = std::nullopt);

    template<class Args, class F>
        requires std::invocable<std::decay_t<F>&, Args>
    Server& add_tool(std::string name, std::string description, F&& callback) {
        using Fn = std::decay_t<F>;
        using R = std::invoke_result_t<Fn&, Args>;
        auto input = mcp::schema<Args>(SchemaDirection::Input);
        auto output = detail::result_contract<R>();
        auto handler = [fn = Fn(std::forward<F>(callback)), wrap = output.wrap](const Json& args) mutable {
            auto decoded = mcp::decode<Args>(args, "$.arguments");
            if constexpr (std::is_void_v<R>) {
                std::invoke(fn, std::move(decoded));
                return ToolResult::structured(Json::object());
            } else {
                return detail::make_result(std::invoke(fn, std::move(decoded)), wrap);
            }
        };
        return add_raw_tool(std::move(name), std::move(description), std::move(input),
                            std::move(handler), std::move(output.schema));
    }

    template<class... D, class F>
        requires std::invocable<std::decay_t<F>&, typename D::value_type...>
    Server& add_tool(std::string name, std::string description,
                     argument_pack<D...> args, F&& callback) {
        using Fn = std::decay_t<F>;
        using R = std::invoke_result_t<Fn&, typename D::value_type...>;
        auto input = args.schema();
        auto output = detail::result_contract<R>();
        auto handler = [fn = Fn(std::forward<F>(callback)), args = std::move(args), wrap = output.wrap]
                       (const Json& json) mutable {
            auto values = args.decode(json, "$.arguments");
            if constexpr (std::is_void_v<R>) {
                std::apply(fn, std::move(values));
                return ToolResult::structured(Json::object());
            } else {
                return detail::make_result(std::apply(fn, std::move(values)), wrap);
            }
        };
        return add_raw_tool(std::move(name), std::move(description), std::move(input),
                            std::move(handler), std::move(output.schema));
    }

    template<std::size_t N, class F>
        requires detail::InferableCallable<F, N>
    Server& tool(std::string name, std::string description, const argument_names<N>& names, F&& callback) {
        if constexpr (std::is_pointer_v<std::remove_cvref_t<F>>) {
            if (callback == nullptr) throw std::invalid_argument("tool callback must not be null");
        }
        auto inferred = detail::inferred_arguments<callable_traits<F>>(names, std::make_index_sequence<N>{});
        return add_tool(std::move(name), std::move(description), std::move(inferred),
                        std::forward<F>(callback));
    }

    template<std::size_t N, class F>
        requires detail::InferableCallable<F, N>
    Server& tool(std::string name, const argument_names<N>& names, F&& callback) {
        return tool(std::move(name), {}, names, std::forward<F>(callback));
    }

    template<std::size_t N, class Object, class Member>
        requires std::is_member_function_pointer_v<Member>
            && detail::MatchingArity<function_traits<Member>, N>
            && std::constructible_from<std::decay_t<Object>, Object>
            && (detail::accepts_decoded_args<Member, std::decay_t<Object>&>(
                typename function_traits<Member>::parameter_types{}))
    Server& tool(std::string name, std::string description, const argument_names<N>& names,
                 Object&& receiver, Member member) {
        if (member == nullptr) throw std::invalid_argument("tool callback must not be null");
        using Owner = typename function_traits<Member>::class_type;
        if constexpr (!std::is_base_of_v<Owner, std::decay_t<Object>>
                      && requires { { receiver == nullptr } -> std::convertible_to<bool>; }) {
            if (receiver == nullptr) throw std::invalid_argument("tool receiver must not be null");
        }
        auto inferred = detail::inferred_arguments<function_traits<Member>>(names, std::make_index_sequence<N>{});
        return add_tool(std::move(name), std::move(description), std::move(inferred),
                        std::bind_front(member, std::forward<Object>(receiver)));
    }

    // Registration freezes at the first dispatch. Session is caller-owned and
    // must be protected by the transport when requests share that session.
    void seal() const;
    Json list_tools() const;
    std::optional<Json> dispatch(Session& session, const Json& request) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mcp
