#include <mcp/stdio.hpp>

#if __has_include(<expected>)
#include <expected>
#endif
#include <string>
#include <string_view>

enum class ReciprocalError { zero };

template <> struct mcp::tool_error_traits<ReciprocalError> {
    static constexpr std::string_view message(ReciprocalError) {
        return "Zero has no reciprocal";
    }
};

#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
std::expected<double, ReciprocalError> reciprocal(int value) {
    if (value == 0) {
        return std::unexpected(ReciprocalError::zero);
    }
    return 1.0 / value;
}
#else
double reciprocal(int value) {
    if (value == 0) {
        throw mcp::ToolError(
            std::string(mcp::tool_error_traits<ReciprocalError>::message(
                ReciprocalError::zero)));
    }
    return 1.0 / value;
}
#endif

// Raw string literals keep Markdown guidance free of escapes. Clients may add
// it to the model context; the tools still enforce their own preconditions.
inline constexpr std::string_view instructions = R"md(
# Minimal

- Call `reciprocal` only with a nonzero integer.
)md";

int main() {
    mcp::Server server{"minimal", "1", mcp::server_args::Title{"Minimal"},
                       mcp::server_args::Instructions{instructions}};
    server.tool("reciprocal", "Return the reciprocal of a nonzero integer",
                mcp::args("value"), reciprocal);
    return mcp::run_stdio(server);
}
