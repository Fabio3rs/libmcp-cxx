#pragma once

#include <mcp/api.hpp>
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
    std::move_only_function<void(const Json&, std::optional<ProtocolVersion>)> send;
    std::move_only_function<std::optional<Json>()> receive;
};

class MCP_CORE_API CallError : public std::runtime_error {
public:
    enum class Kind { transport, protocol, rpc, tool, invalid_result };
    CallError(Kind kind, std::string message, std::optional<std::int64_t> code = {}, Json data = nullptr);

    [[nodiscard]] Kind kind() const noexcept { return kind_; }
    [[nodiscard]] std::optional<std::int64_t> code() const noexcept { return code_; }
    [[nodiscard]] const Json& data() const noexcept { return data_; }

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
                  !std::same_as<typename Contract::Output, ToolResult>)
    [[nodiscard]] TypedCallResult<typename Contract::Output> call(const typename Contract::Input& arguments) {
        return call_as<typename Contract::Output>(std::string_view(Contract::name), mcp::encode_input(arguments));
    }

    template<ToolContract Contract>
        requires (std::is_void_v<typename Contract::Input> &&
                  !std::same_as<typename Contract::Output, ToolResult>)
    [[nodiscard]] TypedCallResult<typename Contract::Output> call() {
        return call_as<typename Contract::Output>(std::string_view(Contract::name), Json::object());
    }

private:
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
    void require_ready() const;

    ClientTransport transport_;
    std::uint64_t next_id_ = 1;
    std::optional<ProtocolVersion> version_;
    bool ready_ = false;
    bool failed_ = false;
};

} // namespace mcp
