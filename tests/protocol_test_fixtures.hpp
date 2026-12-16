#pragma once

#include <mcp/server.hpp>

#include <atomic>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>

namespace mcp_test {
struct ExplicitCallbackInput {
    int value;
};
} // namespace mcp_test

template <> struct mcp::reflect<mcp_test::ExplicitCallbackInput> {
    inline static const auto fields =
        std::tuple{mcp::field<&mcp_test::ExplicitCallbackInput::value>("value")};
};

#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L

namespace mcp_test {
struct CheckedInput {
    int value;
};
enum class ArithmeticError { negative };
} // namespace mcp_test

template <> struct mcp::reflect<mcp_test::CheckedInput> {
    inline static const auto fields =
        std::tuple{mcp::field<&mcp_test::CheckedInput::value>("value")};
};

template <> struct mcp::tool_error_traits<mcp_test::ArithmeticError> {
    static std::string_view message(mcp_test::ArithmeticError) {
        return "Use a nonnegative value";
    }
    static mcp::ToolErrorDetails details(mcp_test::ArithmeticError) {
        return {.code = "negative_value", .path = "/value",
                .details = {{"minimum", 0}}};
    }
};

#endif

namespace mcp_test {

inline std::atomic_uint checks = 0;
inline void check(bool value, const char *message) {
    ++checks;
    if (!value) {
        throw std::runtime_error(message);
    }
}
inline mcp::Json request(std::string method, mcp::Json params = mcp::Json::object()) {
    return {{"jsonrpc", "2.0"},
            {"id", 1},
            {"method", std::move(method)},
            {"params", std::move(params)}};
}
inline void ready(mcp::Server &server, mcp::Session &session) {
    auto init = server.dispatch(
        session,
        request("initialize",
                {{"protocolVersion", "future-version"},
                 {"capabilities", mcp::Json::object()},
                 {"clientInfo", {{"name", "test"}, {"version", "1"}}}}));
    check((*init)["result"]["protocolVersion"].get<std::string>() == mcp::protocol_version,
          "version negotiation");
    check(!server.dispatch(session, {{"jsonrpc", "2.0"},
                                     {"method", "notifications/initialized"}}),
          "notification response");
}

struct MalformedResultContract {
    using Input = void;
    using Output = int;
    using Error = void;
    static constexpr auto name = "malformed";
    static constexpr auto description = "Return a number";
    int operator()() const { return 0; }
};

struct EmptyResultContract {
    using Input = void;
    using Output = void;
    using Error = void;
    static constexpr auto name = "empty";
    static constexpr auto description = "Return an empty result";
};

struct SeparateContract {
    using Input = ExplicitCallbackInput;
    using Output = int;
    using Error = void;
    static constexpr auto name = "separate";
    static constexpr auto description = "Register a callback separately";
};

void test_input_continuation_limits();
void test_tool_elicitation();
void test_modern_sampling();
void test_modern_roots();
void test_url_elicitation();
void test_prompt_and_resource_elicitation();
void test_typed_task_input_stage();
void test_task_store_budget();
void test_tasks();
void test_task_lifecycle();
void test_dynamic_task_definition();
void test_custom_task_storage();
void test_server_instructions();
void test_server_metadata_configuration();
void test_client_server_metadata();
void test_client_metadata_validation();
void test_client_info_configuration();
void test_server_result_metadata();

} // namespace mcp_test
