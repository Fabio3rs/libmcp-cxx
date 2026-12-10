#pragma once

#include <mcp/api.hpp>
#include <mcp/arguments.hpp>
#include <mcp/callable.hpp>

#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace mcp {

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

struct ToolAnnotations {
    std::optional<std::string> title;
    std::optional<bool> read_only;
    std::optional<bool> destructive;
    std::optional<bool> idempotent;
    std::optional<bool> open_world;
};

class ToolDefinition {
public:
    using Handler = std::move_only_function<ToolResult(const Json&)>;

    ToolDefinition(std::string name, Json input, Handler handler, std::optional<Json> output = std::nullopt)
        : name_(std::move(name)), input_(std::move(input)), output_(std::move(output)),
          handler_(std::move(handler)) {}

    ToolDefinition& description(std::string value) & {
        description_ = std::move(value);
        return *this;
    }
    ToolDefinition description(std::string value) && {
        description_ = std::move(value);
        return std::move(*this);
    }
    ToolDefinition& title(std::string value) & {
        title_ = std::move(value);
        return *this;
    }
    ToolDefinition title(std::string value) && {
        title_ = std::move(value);
        return std::move(*this);
    }
    ToolDefinition& annotations(ToolAnnotations value) & {
        annotations_ = std::move(value);
        return *this;
    }
    ToolDefinition annotations(ToolAnnotations value) && {
        annotations_ = std::move(value);
        return std::move(*this);
    }
    ToolDefinition& read_only(bool value = true) & {
        annotations_.read_only = value;
        return *this;
    }
    ToolDefinition read_only(bool value = true) && {
        annotations_.read_only = value;
        return std::move(*this);
    }

private:
    friend class Server;
    std::string name_;
    std::string description_;
    std::optional<std::string> title_;
    Json input_;
    std::optional<Json> output_;
    ToolAnnotations annotations_;
    Handler handler_;
};

class ToolGroup {
public:
    ToolGroup() = default;
    ToolGroup(ToolGroup&&) noexcept = default;
    ToolGroup& operator=(ToolGroup&&) noexcept = default;
    ToolGroup(const ToolGroup&) = delete;
    ToolGroup& operator=(const ToolGroup&) = delete;

    ToolGroup& add(ToolDefinition tool) {
        tools_.push_back(std::move(tool));
        return *this;
    }

    ToolGroup& append(ToolGroup group) {
        tools_.reserve(tools_.size() + group.tools_.size());
        for (auto& tool : group.tools_) tools_.push_back(std::move(tool));
        return *this;
    }

private:
    friend class Server;
    std::vector<ToolDefinition> tools_;
};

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

template<class Args, class F>
    requires std::invocable<std::decay_t<F>&, Args>
[[nodiscard]] ToolDefinition make_tool(std::string name, F&& callback) {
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
    return {std::move(name), std::move(input), std::move(handler), std::move(output.schema)};
}

template<class... D, class F>
    requires std::invocable<std::decay_t<F>&, typename D::value_type...>
[[nodiscard]] ToolDefinition make_tool(std::string name, argument_pack<D...> args, F&& callback) {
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
    return {std::move(name), std::move(input), std::move(handler), std::move(output.schema)};
}

template<std::size_t N, class F>
    requires detail::InferableCallable<F, N>
[[nodiscard]] ToolDefinition make_tool(std::string name, const argument_names<N>& names, F&& callback) {
    if constexpr (std::is_pointer_v<std::remove_cvref_t<F>>) {
        if (callback == nullptr) throw std::invalid_argument("tool callback must not be null");
    }
    auto inferred = detail::inferred_arguments<callable_traits<F>>(names, std::make_index_sequence<N>{});
    return mcp::make_tool(std::move(name), std::move(inferred), std::forward<F>(callback));
}

} // namespace mcp
