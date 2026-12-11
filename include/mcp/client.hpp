#pragma once

#include <mcp/api.hpp>
#include <mcp/detail/move_only_function.hpp>
#include <mcp/protocol.hpp>
#include <mcp/tool.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mcp {

// Synchronous message transport. Implementations own framing and timeouts.
// receive returns nullopt at EOF. The version is absent before negotiation.
struct ClientTransport {
    detail::move_only_function<void(const Json&, std::optional<ProtocolVersion>)> send;
    detail::move_only_function<std::optional<Json>()> receive;
};

class MCP_CORE_API CallError : public std::runtime_error {
public:
    enum class Kind { transport, protocol, rpc, tool, invalid_result, binding };
    CallError(Kind kind, std::string message, std::optional<std::int64_t> code = {}, Json data = nullptr);

    [[nodiscard]] Kind kind() const noexcept { return kind_; }
    [[nodiscard]] std::optional<std::int64_t> code() const noexcept { return code_; }
    [[nodiscard]] const Json& data() const noexcept MCP_LIFETIME_BOUND { return data_; }

private:
    Kind kind_;
    std::optional<std::int64_t> code_;
    Json data_;
};

struct RemoteTool {
    std::string name;
    Json descriptor;
};

struct ToolListPage {
    std::vector<RemoteTool> tools;
    std::optional<std::string> next_cursor;
    Json response;
};

template<class T>
struct TypedCallResult {
    T value;
    Json response;
};

template<>
struct TypedCallResult<void> {
    Json response;
};

enum class Compatibility { compatible, incompatible, unknown };

struct SchemaCompatibility {
    Compatibility status;
    std::string reason;
};

struct ToolCompatibility {
    SchemaCompatibility input;
    SchemaCompatibility output;
};

namespace detail {

template<class Input, class Output>
concept ClientToolTypes = JsonWritableContract<SchemaDirection::Input, Input>
    && !std::same_as<std::remove_cvref_t<Output>, ToolResult>
    && JsonReadableContract<SchemaDirection::Output, Output>;

} // namespace detail

class Client;

template<class Input, class Output>
class BoundTool {
public:
    [[nodiscard]] const ToolCompatibility& compatibility() const noexcept MCP_LIFETIME_BOUND { return compatibility_; }

    template<class Args = Input>
        requires (!std::is_void_v<Args> && std::same_as<Args, Input>)
    [[nodiscard]] TypedCallResult<Output> operator()(const Args& args) const;

    [[nodiscard]] TypedCallResult<Output> operator()() const requires std::is_void_v<Input>;

private:
    friend class Client;
    BoundTool(Client& client, RemoteTool tool, ToolCompatibility compatibility)
        : client_(client), tool_(std::move(tool)), compatibility_(std::move(compatibility)) {}

    Client& client_; // The binding borrows its client.
    RemoteTool tool_;
    ToolCompatibility compatibility_;
};

class MCP_CORE_API Client {
public:
    explicit Client(ClientTransport transport);
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    // One in-flight request per client. Initialize before discovering or calling tools.
    [[nodiscard]] Json initialize(std::string name, std::string version);
    void ping();
    [[nodiscard]] ToolListPage list_tools(std::optional<std::string> cursor = {});
    [[nodiscard]] Json call_dynamic(std::string_view name, Json arguments = Json::object());

    template<ToolContract Contract>
        requires (!std::is_void_v<typename Contract::Input> &&
                  detail::ClientToolTypes<typename Contract::Input, typename Contract::Output>)
    [[nodiscard]] TypedCallResult<typename Contract::Output> call(const typename Contract::Input& arguments) {
        return call_as<typename Contract::Output>(std::string_view(Contract::name), mcp::encode_input(arguments));
    }

    template<ToolContract Contract>
        requires (std::is_void_v<typename Contract::Input> &&
                  detail::ClientToolTypes<typename Contract::Input, typename Contract::Output>)
    [[nodiscard]] TypedCallResult<typename Contract::Output> call() {
        return call_as<typename Contract::Output>(std::string_view(Contract::name), Json::object());
    }

    template<class Input, class Output>
        requires detail::ClientToolTypes<Input, Output>
    [[nodiscard]] BoundTool<Input, Output> bind(std::string_view name) & MCP_LIFETIME_BOUND {
        const auto input = [] {
            if constexpr (std::is_void_v<Input>) return mcp::arguments().schema();
            else return mcp::schema<Input>(SchemaDirection::Input);
        }();
        auto tool = find_tool(name);
        auto comparison = compare_contract(tool, input, detail::result_contract<Output>().schema);
        return BoundTool<Input, Output>(*this, std::move(tool), std::move(comparison));
    }

private:
    template<class, class> friend class BoundTool;

    [[nodiscard]] RemoteTool find_tool(std::string_view name);
    [[nodiscard]] static ToolCompatibility compare_contract(const RemoteTool& tool, const Json& input,
                                                             const std::optional<Json>& output);

    template<class Output>
    TypedCallResult<Output> call_as(std::string_view name, Json arguments) {
        auto response = call_dynamic(name, std::move(arguments));
        try {
            const auto value = response.find("structuredContent");
            if (value == response.end()) throw ValidationError("$", "missing structuredContent");
            if constexpr (std::is_void_v<Output>) {
                if (!value->empty()) throw ValidationError("$.structuredContent", "expected an empty object");
                return {std::move(response)};
            } else {
                static const bool wrap = detail::result_contract<Output>().wrap;
                if (wrap && (value->size() != 1 || !value->contains("value"))) {
                    throw ValidationError("$.structuredContent", "expected exactly one field named 'value'");
                }
                auto decoded = wrap ? mcp::decode_output<Output>(value->at("value"), "$.structuredContent.value")
                                    : mcp::decode_output<Output>(*value, "$.structuredContent");
                return {std::move(decoded), std::move(response)};
            }
        } catch (const ValidationError& error) {
            throw CallError(CallError::Kind::invalid_result, error.what(), {}, std::move(response));
        } catch (const Json::exception& error) {
            throw CallError(CallError::Kind::invalid_result, error.what(), {}, std::move(response));
        }
    }

    [[nodiscard]] Json exchange(std::string_view method, Json params);
    void send(const Json& message);
    [[nodiscard]] Json receive();
    void require_tools() const;

    enum class ToolsState : unsigned char { not_initialized, unavailable, available };
    ClientTransport transport_;
    std::uint64_t next_id_ = 1;
    std::optional<ProtocolVersion> version_;
    ToolsState tools_ = ToolsState::not_initialized;
    bool failed_ = false;
};

template<class Input, class Output>
template<class Args> requires (!std::is_void_v<Args> && std::same_as<Args, Input>)
TypedCallResult<Output> BoundTool<Input, Output>::operator()(const Args& args) const {
    return client_.call_as<Output>(tool_.name, mcp::encode_input(args));
}

template<class Input, class Output>
TypedCallResult<Output> BoundTool<Input, Output>::operator()() const requires std::is_void_v<Input> {
    return client_.call_as<Output>(tool_.name, Json::object());
}

} // namespace mcp
