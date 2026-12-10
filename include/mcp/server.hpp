#pragma once

#include <mcp/api.hpp>
#include <mcp/arguments.hpp>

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

template<class R>
std::optional<Json> result_schema() {
    using Value = std::remove_cvref_t<R>;
    if constexpr (std::is_same_v<Value, ToolResult>) {
        return std::nullopt;
    } else if constexpr (std::is_void_v<Value>) {
        return Json{{"type", "object"}, {"properties", Json::object()},
                    {"additionalProperties", false}};
    } else {
        auto inner = mcp::schema<Value>();
        if (inner.contains("type") && inner["type"] == "object") return inner;
        return Json{{"type", "object"}, {"properties", {{"value", std::move(inner)}}},
                    {"required", Json::array({"value"})}, {"additionalProperties", false}};
    }
}

template<class R>
bool wrap_result() {
    using Value = std::remove_cvref_t<R>;
    if constexpr (std::is_void_v<Value> || std::is_same_v<Value, ToolResult>) {
        return false;
    } else {
        auto inner = mcp::schema<Value>();
        return !inner.contains("type") || inner["type"] != "object";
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
        auto input = mcp::schema<Args>();
        auto output = detail::result_schema<R>();
        const bool wrap = detail::wrap_result<R>();
        auto handler = [fn = Fn(std::forward<F>(callback)), wrap](const Json& args) mutable {
            auto decoded = mcp::decode<Args>(args, "$.arguments");
            if constexpr (std::is_void_v<R>) {
                std::invoke(fn, std::move(decoded));
                return ToolResult::structured(Json::object());
            } else {
                return detail::make_result(std::invoke(fn, std::move(decoded)), wrap);
            }
        };
        return add_raw_tool(std::move(name), std::move(description), std::move(input),
                            std::move(handler), std::move(output));
    }

    template<class... D, class F>
        requires std::invocable<std::decay_t<F>&, typename D::value_type...>
    Server& add_tool(std::string name, std::string description,
                     argument_pack<D...> args, F&& callback) {
        using Fn = std::decay_t<F>;
        using R = std::invoke_result_t<Fn&, typename D::value_type...>;
        auto input = args.schema();
        auto output = detail::result_schema<R>();
        const bool wrap = detail::wrap_result<R>();
        auto handler = [fn = Fn(std::forward<F>(callback)), args = std::move(args), wrap]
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
                            std::move(handler), std::move(output));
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
