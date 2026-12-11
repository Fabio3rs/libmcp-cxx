// After installation, run the following command from the project root.
// clang-format off
// cxx_execute --cxxflag=-std=c++23 --package=mcp-stdio examples/cxx_execute_server.cpp
// clang-format on
#include <cstdint>
#include <mcp/stdio.hpp>

int main() {
    mcp::Server server{"cxx-execute-demo", "0.1.0"};
    server.add_tool("sum", "Add two int32 values",
                    mcp::arguments(mcp::arg<std::int32_t>("a"),
                                   mcp::arg<std::int32_t>("b")),
                    [](std::int32_t a, std::int32_t b) {
                        return static_cast<std::int64_t>(a) + b;
                    });
    return mcp::run_stdio(server);
}
