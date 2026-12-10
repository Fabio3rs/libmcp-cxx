// After installation:
// cxx_execute --cxxflag=-std=c++23 --package=mcp-stdio examples/cxx_execute_server.cpp
// Package flags explicitly supplied; this file is independent of the other examples.
#include <mcp/stdio.hpp>
#include <cstdint>

int main() {
    mcp::Server server{"cxx-execute-demo", "0.1.0"};
    server.add_tool("sum", "Add two int32 values",
        mcp::arguments(mcp::arg<std::int32_t>("a"), mcp::arg<std::int32_t>("b")),
        [](std::int32_t a, std::int32_t b) { return static_cast<std::int64_t>(a) + b; });
    return mcp::run_stdio(server);
}
