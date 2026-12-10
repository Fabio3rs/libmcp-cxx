# libmcp-cxx

**A static-first, type-safe Model Context Protocol SDK for modern C++.**

This experimental SDK is currently maintained for personal use. It has never
been tested in production. The API and ABI are still evolving. Development
used assistance from large language model (LLM) agents. The project is
licensed under the [MIT License](LICENSE).

libmcp-cxx is an independent project with no affiliation with the official
MCP SDKs. It uses the official Python SDK for interoperability testing.

The C++23 SDK provides an MCP server and client. C++ descriptors define tool
schemas, codecs, and validation. Clients can share typed contracts with the
server or discover and call remote tools dynamically. The SDK supports stdio
and Streamable HTTP, with an optional C++ module.

## Quick start

Build with a compiler and standard library that support C++23 and
`std::move_only_function`, CMake 3.24 or later, and a build tool. Python
is used only for development tests, including interoperability with the
official MCP Python SDK. CMake reuses dependencies found locally and
checks SHA-256 hashes when downloading pinned headers.

```sh
cmake -S . -B build/local -DCMAKE_BUILD_TYPE=Release -DMCP_ENABLE_HTTP=ON
cmake --build build/local --parallel 2
ctest --test-dir build/local --output-on-failure
```

With Ninja, you can also use the `stdio`, `http`, or `shared` preset.

```sh
cmake --preset http
cmake --build --preset http --parallel 2
ctest --preset http
```

The SDK has been validated on Linux with GCC and Clang, on Windows with
WinLibs GCC/MinGW, and on macOS with GCC. See the
[validation report](docs/VALIDATION.md) for the toolchains and test coverage.
For multi-configuration generators, select Release with `--config Release`
when building and `-C Release` when running CTest.

To verify installation, relocation, and consumption by another project:

```sh
python3 scripts/verify.py --http
python3 scripts/verify.py --http --shared
```

When Python's `jsonschema` module is available, the verifier also checks
schemas and wire responses with an independent Draft 2020-12 validator.

## Define a tool

### Named arguments

```cpp
#include <mcp/stdio.hpp>
#include <cstdint>

int main() {
    mcp::Server server{"example", "0.1.0"};
    server.tool("sum", "Add two 32-bit integers",
        mcp::args("a", "b"),
        [](std::int32_t a, std::int32_t b) {
            return static_cast<std::int64_t>(a) + b;
        });
    return mcp::run_stdio(server);
}
```

`server.tool` infers argument types from the callback signature. Use
`add_tool` with `mcp::arguments(mcp::arg<T>(...))` for generic lambdas,
ambiguous overloads, or argument metadata. The server converts arguments
before invoking the callback. Scalar results are wrapped in an object.

```json
{
  "content": [{"type": "text", "text": "{\"value\":42}"}],
  "structuredContent": {"value": 42},
  "isError": false
}
```

### Reflected structs

```cpp
struct SearchArgs {
    std::string query;
    mcp::presence<std::uint16_t> limit;
    bool case_sensitive = false;
};

template<> struct mcp::reflect<SearchArgs> {
    inline static const auto fields = std::tuple{
        mcp::field<&SearchArgs::query>("query"),
        mcp::field<&SearchArgs::limit>("limit"),
        mcp::field<&SearchArgs::case_sensitive>("case_sensitive")
            .default_value(false)
    };
};

// Register a function with signature SearchResult search(const SearchArgs&):
server.add_tool<SearchArgs>("search", "Search the catalog", search);
```

The full example also describes the public fields of `SearchResult`.
Members omitted from the descriptors stay out of the schema and wire format.
C++23 infers the member and return types from the declarations. Field and
argument names are supplied explicitly.

### Presence and defaults

| Declaration | Missing in JSON | JSON `null` |
| --- | --- | --- |
| `int` | Error | Error |
| `std::optional<int>` | Error | `std::nullopt` |
| `std::optional<int>` with `.omittable()` | `std::nullopt` | `std::nullopt` |
| `int` with `.default_value(10)` | `10` | Error |
| `std::optional<int>` with a default of `10` | `10` | `std::nullopt` |
| `mcp::presence<int>` | `is_missing()` | `is_null()` |
| `mcp::presence<int>` with `.require_presence()` | Error | `is_null()` |

Use `mcp::presence<T>` to distinguish a missing field, an explicit null,
and a concrete value. Input defaults come from the descriptor and apply
when the field is absent.

### Custom codecs

The [`Percent` example](examples/tools.hpp) keeps its schema and range
checks together in a codec.

```cpp
static mcp::Json schema();
static Percent decode(const mcp::Json&, const std::string& path);
static mcp::Json encode(const Percent&);
```

For format-independent codecs, see the [Reader/Writer contracts](docs/DESIGN.md).

## Run the examples

| Example | What it shows |
| --- | --- |
| [Minimal stdio server](examples/minimal_stdio.cpp) | Free functions, inferred arguments, and a typed `std::expected` error. Uses `ToolError` when the standard library lacks `std::expected`. |
| [Typed stdio server](examples/typed_stdio.cpp) | Reflected structs, a custom codec, and a stateful tool. |
| [HTTP server](examples/http_server.cpp) | MCP at `/mcp` alongside a `/health` route. |
| [Stdio client](examples/stdio_client.cpp) | Typed calls, binding, and dynamic discovery with `--dynamic`. |
| [HTTP client](examples/http_client.cpp) | Typed Streamable HTTP calls and session shutdown. |
| [CMake module consumer](examples/consumer/module.cpp) | `import mcp;` from an installed package. |
| [cxx_execute server](examples/cxx_execute_module_server.cpp) | An executable C++23 script using modules and pkg-config discovery. |

`mcp_schema_demo` prints the five tool definitions and their schemas.

```sh
./build/local/mcp_schema_demo
./build/local/mcp_minimal_stdio
./build/local/mcp_typed_stdio
./build/local/mcp_http_server 8080
```

The stdio server expects one JSON-RPC message per line. This sequence
initializes a session and calls the `sum` tool.

```jsonl
{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"manual","version":"1"}}}
{"jsonrpc":"2.0","method":"notifications/initialized"}
{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"sum","arguments":{"a":20,"b":22}}}
```

The HTTP example listens on `127.0.0.1`. Pass `0` to select a free
port, printed as `MCP_HTTP_PORT=...` on stderr. Run
`./build/local/mcp_http_client_demo 8080` in another terminal to call
the server on port 8080. To mount MCP in an existing HTTP server:

```cpp
auto core = std::make_shared<mcp::Server>("embedded", "0.1.0");
demo::register_tools(*core); // example tools
httplib::Server http;
mcp::HttpTransport transport{core};
transport.mount(http, "/mcp");
http.listen("127.0.0.1", 8080);
```

The handlers share ownership of the MCP server and transport state.
The host controls the listener and can register additional routes.
Run `./build/local/mcp_http_server 8080 /integrations/mcp` to try a custom
mount alongside the example's `/health` route.

## Use as a library

```sh
cmake --install build/local --prefix "$PWD/install"
cmake -S examples/consumer -B build/consumer \
  -DCMAKE_PREFIX_PATH="$PWD/install" -DCONSUMER_WITH_HTTP=ON
cmake --build build/consumer
```

```cmake
find_package(mcp_cpp 0.1 CONFIG REQUIRED COMPONENTS stdio)
target_link_libraries(my_server PRIVATE mcp::stdio)
```

The installed package provides `mcp::core` and `mcp::stdio`.
Enable `MCP_ENABLE_HTTP` for `mcp::http`, or `MCP_ENABLE_MODULES` for
`mcp::module` and `import mcp;`. The pkg-config names are `mcp-core`,
`mcp-stdio`, and `mcp-http`. See the [packaging guide](docs/PACKAGING.md)
for CMake subprojects, Conan, CPack, and cxx_execute.

### Import the C++ module

Build and install the SDK with modules enabled. Use Ninja and a Clang
toolchain that provides `clang-scan-deps`. Keep the same toolchain for the SDK
and its consumer.

```sh
export CXX=clang++
cmake -S . -B build/module -G Ninja -DMCP_ENABLE_MODULES=ON
cmake --build build/module
cmake --install build/module --prefix "$PWD/install-module"
```

In a separate consumer directory, save this as `main.cpp`:

```cpp
import mcp;

int main() {
    mcp::Server server{"module-example", "0.1.0"};
    server.tool("sum", mcp::args("a", "b"), [](int a, int b) {
        return static_cast<long long>(a) + b;
    });
    return mcp::run_stdio(server);
}
```

Save this as `CMakeLists.txt` in the same directory:

```cmake
cmake_minimum_required(VERSION 3.28)
project(module_example LANGUAGES CXX)

find_package(mcp_cpp 0.1 CONFIG REQUIRED COMPONENTS module)
add_executable(module_example main.cpp)
target_link_libraries(module_example PRIVATE mcp::module)
```

Configure the consumer with `-DCMAKE_PREFIX_PATH=/path/to/install-module`
and build it with Ninja. The example starts an MCP stdio server.

The installed module and the [cxx_execute script](examples/cxx_execute_module_server.cpp)
were tested with Clang. The [validation report](docs/VALIDATION.md)
records the static and shared package tests and the GCC 14 module limitation.

## Current protocol scope

- Implements `initialize`, `notifications/initialized`, `ping`,
  `tools/list`, and `tools/call` for MCP revision **2025-11-25**.
- Streamable HTTP supports JSON responses, expiring sessions, and DELETE.
  The client accepts finite SSE streams from POST. Long-lived GET streams
  and resumption are outside the current transport scope.
- Callbacks run synchronously. A host can pass in a `std::stop_token`.
  Transport-driven cancellation, tasks, sampling, elicitation, resources,
  and prompts are outside the current implementation.
- Tool registration freezes when the server starts dispatching. Callbacks
  are serialized per tool by default. `ToolExecution::Concurrent` is an
  opt-in for thread-safe callbacks.
- The module and cxx_execute examples have been verified with Clang.
  See the [validation report](docs/VALIDATION.md) for toolchain details.
- The SDK pins nlohmann/json 3.12.0 and cpp-httplib 0.20.1. Consumers
  exchanging these types across the SDK boundary need compatible versions
  and feature macros.

See the [design](docs/DESIGN.md), [performance results](docs/PERFORMANCE.md),
and [third-party notices](NOTICE.md) for more detail.
