#!/usr/bin/env -S cxx_execute --auto-link --modules --static --cxxflag=-std=c++23
#include <cstdint>

import mcp;

int main() {
    mcp::Server server{"cxx-execute-module", "0.1.0"};
    server.tool("sum", mcp::args("a", "b"), [](std::int32_t a, std::int32_t b) {
        return std::int64_t{a} + b;
    });
    return mcp::run_stdio(server);
}
