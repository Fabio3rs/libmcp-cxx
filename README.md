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

Build with a C++23 compiler and standard library, CMake 3.24 or later,
and a build tool. Python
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
mcp::HttpTransport transport{
    core, {.access = mcp::HttpOptions::Access::InsecureLocalDevelopment}};
transport.mount(http, "/mcp");
http.listen("127.0.0.1", 8080);
```

O exemplo usa o modo de desenvolvimento, restrito a peers de loopback. Para
migrar uma aplicação HTTP, forneça um callback `HttpOptions::authenticate`
que valide a credencial e retorne `AuthContext` com emissor e sujeito, ou
`std::nullopt` em caso de rejeição. O modo padrão, `LocalOnly`, exige esse
callback e limita o acesso a loopback. O modo `Remote` exige autenticação,
`allowed_hosts` e uma declaração de TLS direto ou de terminação TLS por proxy
com `trusted_proxy_peers` explícitos. O consumidor continua responsável pelo
listener e pela implantação TLS. Para Bearer estático com rotação, inclua
`<mcp/http_bearer.hpp>`, vincule `OpenSSL::Crypto` e atribua ao callback o
resultado de `mcp::auth::bearer_token(token, identity)`. As cópias do provider
compartilham a credencial atualizada por `rotate`. Use `.require_scope()`
no registro de tools. Prompts, resources e Task tools aceitam uma lista de
scopes no registro. O callback `HttpOptions::authorize` permite aplicar
políticas adicionais por requisição. Provedores que retornam
`AuthContext::expires_at` delegam ao transporte a checagem da expiração. Mantenha a reescrita de peer do cpp-httplib
desabilitada e configure o proxy para preservar o Host autorizado e remover
`Forwarded` e `X-Forwarded-For` antes de encaminhar ao endpoint MCP.


The handlers share ownership of the MCP server and transport state.
The host controls the listener and can register additional routes.
Run `./build/local/mcp_http_server 8080 /integrations/mcp` to try a custom
mount alongside the example's `/health` route.

### Paginação e prompts no cliente

O servidor pagina tools, resources e prompts em ambas as revisões.
`Server::set_catalog_page_size(size)` configura o limite antes de servir
requisições (100 por padrão). Passe o `nextCursor` da resposta como `cursor`
na próxima chamada da mesma listagem. Os cursores expiram em cinco
minutos, são vinculados à identidade e são invalidados se o catálogo
mudar. Reinicie a listagem se um cursor for rejeitado.

O cliente C++ oferece `Client::list_prompts(cursor)` e
`Client::get_prompt(name, arguments)`, preservando os campos da resposta.
Para `prompts/get`, os argumentos são um objeto JSON com valores string.

### Resource Templates

Registre com `Server::add_resource_template` e descubra com
`Client::list_resource_templates(cursor)`. O registro aceita expressões
escalares simples, como `test://objects/{id}/data`, separadas por
delimitadores de URI. O callback recebe a URI concreta e os argumentos
decodificados. As listagens respeitam a paginação e os scopes configurados.
Recursos registrados com URI exata têm precedência.

### Completion

Associe um callback a um argumento de Prompt ou Resource Template com
`Server::add_completion`. O callback recebe o prefixo, os argumentos
anteriores e o `RequestContext`. A operação usa os mesmos scopes do
objeto referenciado. O servidor devolve no máximo 100 sugestões.

```cpp
server.add_completion(mcp::PromptReference{"review"}, "language",
    [](const mcp::RequestContext&, std::string_view prefix,
       const mcp::CompletionArguments&) {
        mcp::CompletionResult result;
        if (std::string_view("python").starts_with(prefix)) {
            result.values.emplace_back("python");
        }
        return result;
    });

// Após conectar o cliente
auto result = client.complete({
    mcp::PromptReference{"review"}, "language", "py", {}
});
```

### Chamadas HTTP simultâneas

Crie `HttpClientTransport` com uma factory de conexões e invoque
`Client::call_async` após conectar. Cada chamada usa uma conexão própria,
com IDs únicos no cliente lógico, e aceita `CallOptions`. A factory deve
sempre usar o mesmo endpoint e a mesma política de credenciais e TLS.
`HttpClientOptions::max_async_requests` limita as chamadas assíncronas
em voo. Use um único coordenador para iniciar chamadas e fechar o cliente.
`Client::close(timeout)` interrompe chamadas em voo, aguarda suas conexões
e encerra a sessão legada. Se o prazo expirar, a operação retorna `false`
e pode ser repetida. O prazo de uma chamada individual começa quando ela
entra em execução.

### mTLS opcional do libmcp-cxx

O mTLS autentica clientes no transporte HTTPS usando certificados X.509.
É uma opção de implantação do SDK para ambientes que exigem identidade por
certificado, como serviços internos com CA privada. A autorização HTTP da
especificação MCP descreve OAuth. O suporte aqui usa a camada TLS do host e
mantém as mensagens MCP das duas revisões. Outros clientes podem usar o
endpoint se o transporte HTTP deles estiver configurado para apresentar
certificado de cliente. O SDK Python oficial, por exemplo, admite mTLS por
meio de um cliente HTTP personalizado.
[Autorização MCP](https://modelcontextprotocol.io/specification/2026-07-28/basic/authorization) ·
[Transportes do SDK Python](https://github.com/modelcontextprotocol/python-sdk/blob/main/docs/client/transports.md)

Configure com `-DMCP_ENABLE_HTTP=ON -DMCP_ENABLE_HTTP_MTLS=ON` e vincule
`mcp::http`. Com OpenSSL 3, `<mcp/http_mtls.hpp>` fornece
`make_mtls_server` e `make_mtls_client`. Cada factory recebe caminhos para o
certificado, a chave privada e a CA usada para verificar o peer. Passe a URL
HTTPS ao cliente e monte o transporte no listener criado pelo host.

Configure `HttpOptions::tls` como `TlsDeployment::direct` e use
`mcp::auth::mtls(mapper)` como callback de autenticação. O mapper só deve
retornar identidade para SANs autorizados e atribui os scopes da aplicação.
Use um identificador estável para manter a identidade quando o certificado
for rotacionado. O build stdio-only continua sem OpenSSL.

O teste `http_mtls` usa o executável `openssl` para gerar em diretório
temporário uma CA e certificados válidos por 3653 dias, além de credenciais
inválidas para os cenários negativos. As chaves são descartadas ao fim do teste.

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

## User-local installation (Linux, no root required)

Use `~/.local` as a reusable prefix for the SDK and the
[cxx_execute launcher](https://github.com/Fabio3rs/cxx_execute). Add this
Bash snippet to `~/.bashrc`, or adapt it to your shell. Reloading it keeps
existing entries and adds each missing directory only once.

```bash
_mcp_prepend_path() {
    local name=$1 entry=$2 old
    old=${!name-}
    case ":$old:" in
        *":$entry:"*) ;;
        *) export "$name=$entry${old:+:$old}" ;;
    esac
}
_mcp_prepend_path PATH "$HOME/.local/bin"
_mcp_prepend_path CMAKE_PREFIX_PATH "$HOME/.local"
_mcp_prepend_path PKG_CONFIG_PATH "$HOME/.local/share/pkgconfig"
_mcp_prepend_path PKG_CONFIG_PATH "$HOME/.local/lib/pkgconfig"
unset -f _mcp_prepend_path
```

`PATH` finds the launcher and other user tools. `CMAKE_PREFIX_PATH` lets
`find_package` discover the SDK. `PKG_CONFIG_PATH` lets pkg-config and
cxx_execute find the SDK metadata while retaining their default search paths.

### Select a toolchain and install

The reference workflow uses Clang 23.1.2 with libc++, CMake 3.28 or newer
with C++ module support, Ninja, pkg-config, and the matching
`clang-scan-deps`. For `import std;`, use libc++ with its installed module
interface and manifest. Choose a cxx_execute build that supports both
standard-library modules and pkg-config module discovery.
[LLVMUP](https://github.com/Fabio3rs/llvmup) is an optional way to install
and activate the toolchain. With LLVMUP installed, the reference version
can be selected in a subshell:

```bash
llvmup install llvmorg-23.1.2
llvmup shell llvmorg-23.1.2
```

An equivalent toolchain installed separately can be selected on `PATH`.

Build and consume the SDK with compatible compiler versions, C++ standard
library and ABI settings. In particular, use `-stdlib=libc++` on both sides.
Keep nlohmann/json 3.12.0 and its configuration consistent across the
boundary. The HTTP component also uses cpp-httplib 0.65.0 with compatible
feature macros. The build can discover matching dependencies or download
the pinned files.

From the SDK checkout, configure a fresh build directory and install the
static libraries. The build runtime path lets CTest use this toolchain's
libc++ when it lives outside the system loader paths. Reuse it for external
CMake consumers when needed.

```bash
libcxx_runtime="$(clang++ -stdlib=libc++ -print-file-name=libc++.so.1)"
cmake -S . -B build/user-local -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$HOME/.local" \
    -DCMAKE_INSTALL_LIBDIR=lib \
    -DCMAKE_CXX_COMPILER="$(command -v clang++)" \
    -DCMAKE_CXX_FLAGS="-stdlib=libc++" \
    -DCMAKE_BUILD_RPATH="$(dirname "$libcxx_runtime")" \
    -DMCP_BUILD_SHARED=OFF \
    -DMCP_ENABLE_MODULES=ON \
    -DMCP_ENABLE_HTTP=ON \
    -DMCP_BUILD_TESTS=ON \
    -DMCP_BUILD_EXAMPLES=ON

cmake --build build/user-local --parallel
ctest --test-dir build/user-local --output-on-failure --no-tests=error
cmake --install build/user-local
```

Set `MCP_ENABLE_HTTP=OFF` for stdio only. For a conventional headers build,
set `MCP_ENABLE_MODULES=OFF` and use the compiler and standard library
that your consumers use. A conventional CMake consumer can call
`find_package(mcp_cpp CONFIG REQUIRED COMPONENTS stdio)`, link
`mcp::stdio`, and include `<mcp/stdio.hpp>`. The same installation commands
accept another prefix, including a temporary directory for testing.

### Check package and module discovery

```bash
pkg-config --modversion mcp-core
pkg-config --modversion mcp-stdio
pkg-config --modversion mcp-http  # if installed
pkg-config --print-variables mcp-stdio
pkg-config --variable=pcfiledir mcp-stdio
pkg-config --variable=cxx_module_mcp mcp-stdio
pkg-config --cflags --libs mcp-stdio
pkg-config --static --libs mcp-stdio
pkg-config --print-requires mcp-stdio

cxx_execute modules paths
cxx_execute modules capabilities
cxx_execute modules find mcp
```

This excerpt shows discovery in the temporary test installation. The temporary
prefix is abbreviated as `<prefix>` and paths are normalized for readability.

```text
mcp:
  <prefix>/include/mcp/modules/mcp.cppm
    from: pkg-config mcp-stdio (<prefix>/lib/pkgconfig/mcp-stdio.pc, cxx_module_mcp)
    packages: mcp-stdio
    cflags: -I<prefix>/include -I<prefix>/include/mcp_cpp/vendor
    libs: -L<prefix>/lib -lmcp_stdio -lmcp_core

$ pkg-config --print-requires mcp-stdio
mcp-core = 0.1.0
$ pkg-config --static --libs mcp-stdio
-L<prefix>/lib -lmcp_stdio -lmcp_core -pthread
```

The pkg-config entry points to the installed source interface. It also
provides includes and link flags for stdio and the transitive core library.
cxx_execute compiles the interface with the script's toolchain. It uses
the pkg-config search path and requires no recursive scan of the prefix.

### Run an independent script

In a directory outside the SDK checkout, create a `.cxx.conf` beside the
script. This configuration selects libc++ for both compilation and linking.
Use the same Clang on `PATH` used for the installation. If `CXX` is set,
ensure that it selects that compiler too.

```toml
compiler = "clang++"
modules = true
auto_link = true
standard = "c++23"
cxxflags = ["-stdlib=libc++"]
ldflags = ["-stdlib=libc++"]
```

Copy the [standalone module server](examples/cxx_execute_module_server.cpp)
as `server.cpp`, or save the following script.

```cpp
#!/usr/bin/env -S cxx_execute
import std;
import mcp;

int main() {
    mcp::Server server{"cxx-execute-module", "0.1.0"};
    server.tool("sum", mcp::args("a", "b"), [](std::int32_t a, std::int32_t b) {
        return std::int64_t{a} + b;
    });
    return mcp::run_stdio(server);
}
```

```bash
chmod +x server.cpp
./server.cpp
```

The server waits for MCP messages on stdin and writes JSON-RPC on stdout.
Launch it from an MCP client for an interactive test. With the official
Python SDK installed in the project's test venv, the existing integration
test opens two sessions, lists the tool and calls it in each session.

```bash
/path/to/libmcp-cxx/.venv/bin/python \
    /path/to/libmcp-cxx/tests/cxx_execute_sdk.py ./server.cpp
```

### Troubleshooting user-local installs

```bash
type -a cxx_execute clang++ clang-scan-deps cmake
clang++ --version
cmake --version
llvmup status --explain  # if using LLVMUP
pkg-config --variable=pc_path pkg-config
pkg-config --print-requires mcp-stdio
pkg-config --static --libs mcp-stdio
cxx_execute modules capabilities
cxx_execute modules find mcp
```

- For a missing executable or package, check `PATH`, `PKG_CONFIG_PATH`
  and the actual library directory chosen by GNUInstallDirs.
- For a missing `mcp`, check whether `cxx_module_mcp` points to a readable
  interface. For a missing `std`, check the compiler's libc++ module
  manifest with `clang++ -stdlib=libc++ -print-library-module-manifest-path`.
- For scanner or CMake errors, verify the matching `clang-scan-deps` and
  reconfigure in a fresh Ninja build directory with a module-capable CMake.
- For unresolved symbols, inspect pkg-config's transitive flags and check
  for mixed libc++ and libstdc++ objects or mismatched nlohmann/json
  headers. The launcher supports explicit `--compiler` and
  `--package=mcp-stdio` for diagnostics. Use `--static` to request
  private static-link flags explicitly.
- If a shared library is missing at runtime, inspect the executable with
  `ldd`. Restore the required library to the expected loader location,
  configure a consumer-specific runtime path, or use the static SDK build.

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

The experimental server exposes the same registered tools, resources and
prompts in both dated revisions. The existing client `initialize(name, version)` uses the 2025-11-25
handshake. Use `connect(ProtocolVersion::v2026_07_28, name, version)` for
modern discovery or `connect_auto(name, version)` to probe first. On stdio,
`StdioOptions::discovery_timeout` defaults to three seconds. A silent peer
then receives one legacy handshake. On modern HTTP, the client looks up a
tool's schema before its first call and mirrors parameters annotated with
`x-mcp-header` into `Mcp-Param-*` headers. A typed
integer returned as `{"value":42}` in a legacy session becomes `42` on a
modern request. Both decode to the same C++ value. Raw tools can declare a
scalar or composite output schema and return its semantic value with
`ToolResult::structured(value, ProtocolVersion::v2026_07_28)`. The registry
projects that schema and value into the legacy envelope when needed.

Register a prompt before serving. The argument names come from `mcp::args`.
A `std::string` parameter is required. An omitted `std::optional<std::string>`
arrives as `std::nullopt`.

```cpp
server.prompt("review_code", "Review a source file", mcp::args("code"),
              [](std::string code) {
                  return mcp::user_message("Review this C++ code:\n" + code);
              });
```

For a runtime descriptor, use `Server::add_raw_prompt(PromptDescriptor, handler)`.
The handler receives `const RequestContext&` and the validated JSON arguments.
It returns a `PromptResult` with ordered user and assistant messages. Each
message carries a `Content` block. Clients discover the templates through
`prompts/list` and render them through `prompts/get`.

- Register resources with `Server::add_resource`. Its reader receives the
  request context and returns a vector of text or blob contents. Clients use
  `list_resources` and `read_resource`.
- Use `ToolRegistration::while_serving` in the server constructor to allow
  tools to be added during dispatch. The default freezes registration at the
  first dispatch. Explicit `seal()` freezes either kind of registry.
- Set `StdioOptions::max_concurrent_requests` to a positive bound to process
  tool calls, resource reads and prompt rendering on reusable workers. A `notifications/cancelled`
  message requests the matching worker's stop token and suppresses its reply.
- For a modern HTTP tool call, resource read or prompt request, the server monitors the
  connection and signals the callback on disconnect. Another thread may call
  `HttpClientTransport::cancel_in_flight()` on a dedicated HTTP client.
  For a synchronous HTTP tool call, pass `mcp::CallOptions` to
  `Client::call_dynamic`. The deadline also covers any tool-schema lookup.
  `CallError::Kind::timeout` and `CallError::Kind::cancelled` distinguish
  the two outcomes. The adapter interrupts the HTTP socket. OS operations
  such as name resolution can still delay its return. A raw stdio stream
  does not provide interruptible reads. On POSIX use
  `stdio_client_transport(read_fd, write_fd)` with distinct nonblocking
  descriptors for interruptible tool calls. After timeout or cancellation
  during a read, the client attempts a cancellation notification and retires
  that stream. The application owns the descriptors and can reconnect with a
  new transport.
- Enable modern Tasks with a `TaskStore` scoped to the caller's authorization
  domain. A task tool receives a copyable `TaskHandle`. An external callback
  can complete it, report a protocol failure, or request input. The client can
  poll, provide input, and cancel. Task state is held in process until expiry.
  The default store accepts 256 tasks and retains each for ten minutes.
  Set a per-tool lifetime in `add_task_tool` or a per-task lifetime in
  `TaskStore::create`. Expiration removes the record and requests cooperative
  stop on unfinished work. The application owns any changes made by that work.

```cpp
server.enable_tasks(std::make_shared<mcp::TaskStore>());
server.add_task_tool("refresh", "Refresh the catalog", mcp::arguments().schema(),
    [&](mcp::TaskHandle task, const mcp::RequestContext&, const mcp::Json&) {
        catalog.on_refreshed([task] { task.complete(mcp::ToolResult::text("Ready")); });
    });
```

Here `catalog.on_refreshed` is an application-provided event source. The
starter must copy any arguments it needs after returning. The caller can
pass client capabilities such as elicitation through
`Client::set_request_capabilities`. Use `call_with_tasks` when prepared to
handle both a complete result and a task handle. Supply a synchronous
fallback to `add_task_tool` to support callers without the extension, including
legacy peers. See the
[support matrix and transport limits](docs/STATUS.md).

- O [baseline de conformidade oficial](tests/conformance/README.md) cobre as
  duas revisões, nos papéis de cliente e servidor.

- The module and cxx_execute examples have been verified with Clang.
  See the [validation report](docs/VALIDATION.md) for toolchain details.
- The SDK pins nlohmann/json 3.12.0 and cpp-httplib 0.65.0. Consumers
  exchanging these types across the SDK boundary need compatible versions
  and feature macros.

See the [design](docs/DESIGN.md), [performance results](docs/PERFORMANCE.md),
and [third-party notices](NOTICE.md) for more detail.
