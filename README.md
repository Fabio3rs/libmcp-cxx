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

[Consumption profiles and experimental release notes](docs/RELEASE.md).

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
| [Minimal stdio server](examples/minimal_stdio.cpp) | Free functions, inferred arguments, a typed `std::expected` error, and Markdown server instructions. Uses `ToolError` when the standard library lacks `std::expected`. |
| [Typed stdio server](examples/typed_stdio.cpp) | Reflected structs, a custom codec, and a stateful tool. |
| [HTTP server](examples/http_server.cpp) | MCP at `/mcp` alongside a `/health` route. |
| [Stdio client](examples/stdio_client.cpp) | Typed calls, binding, and dynamic discovery with `--dynamic`. |
| [HTTP client](examples/http_client.cpp) | Typed Streamable HTTP calls and session shutdown. |
| [External approval](examples/external_approval/README.md) | Dynamic Task tool, bounded queue, application decisions, cancellation, expiry and shutdown. |
| [Synthetic consumer examples](examples/representative/README.md) | Dynamic catalogs, external Task approval, typed evidence, MCP Apps, resource subscriptions and binary waveforms. |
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
listener e pela implantação TLS. Para TLS direto, o SDK exige uma build com
OpenSSL e um listener `httplib::SSLServer` válido ao montar o endpoint.
Para Bearer estático com rotação, inclua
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

O servidor pagina tools, resources, Resource Templates e prompts em ambas as revisões.
Antes de servir requisições, use `Server::set_catalog_limits({100, 512 * 1024})`
ou combine `catalog_args::MaxItemsPerPage` e `MaxBytesPerPage`. O orçamento de bytes
mede a resposta JSON-RPC compacta em UTF-8, incluindo envelope e cursor.
Quando um descritor não cabe sozinho, a listagem retorna erro JSON-RPC.
`Server::set_catalog_page_size(size)` altera somente o limite de itens
(100 por padrão). Passe o `nextCursor` da resposta como `cursor`
na próxima chamada da mesma listagem. Os cursores expiram em cinco
minutos e são vinculados à identidade, aos scopes, às capabilities e
aos metadados de aplicação da primeira página. Mudanças no catálogo
também os invalidam. O servidor pode descartar cursores antigos quando
atinge seu limite de entradas ou bytes. Em MCP 2026-07-28, o TTL de
cache de uma página que usa ou emite um cursor fica limitado ao tempo
restante de validade dos cursores. Reinicie a listagem se um cursor
for rejeitado.

O cliente C++ oferece `Client::list_prompts(cursor)` e
`Client::get_prompt(name, arguments)`, preservando os campos da resposta.
Para `prompts/get`, os argumentos são um objeto JSON com valores string.

### Resource Templates

Registre com `Server::add_resource_template` e descubra com
`Client::list_resource_templates(cursor)`. O SDK faz matching de URIs
concretas para o subconjunto escalar `{var}`, `{/var}`, `{?var}` e
`{&var}`. Por exemplo, `test://objects{/id}{?q}{&lang}` aceita
`test://objects/a%2Fb?q=caf%C3%A9&lang=pt`. O callback recebe a URI
original e os valores decodificados em UTF-8. [RFC 6570](https://www.rfc-editor.org/rfc/rfc6570.html#section-3.2)

O cliente fornece a URI expandida com todos os parâmetros na ordem
declarada. Valores vazios são aceitos. Ocorrências de uma mesma variável
precisam decodificar para o mesmo valor. Expressões com múltiplas
variáveis, compostos, modificadores de prefixo e operadores `+`, `#`,
`.` e `;` ficam fora do subconjunto. Recursos com URI exata têm
precedência. Se duas templates autorizadas casarem com a URI, a leitura
retorna um erro de parâmetros inválidos. As listagens respeitam a
paginação e os scopes configurados.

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

### Configuração de transportes

```cpp
mcp::HttpTransport transport{
    server,
    mcp::http_args::LocalOnly{},
    mcp::http_args::AllowedHosts{"localhost:8080"},
    mcp::http_args::Authenticate{provider}};
```

Os modificadores de HTTP e stdio preenchem `HttpOptions` e `StdioOptions`
da esquerda para a direita. As duas formas passam pela mesma validação.
Os modificadores incluídos substituem o valor anterior de cada campo
que configuram. `TrustedProxy` configura a opção de TLS e a lista de peers
do proxy. Para configuração própria, receba o struct correspondente por
referência mutável e retorne `void`.

```cpp
mcp::run_stdio(server, mcp::stdio_args::MaxConcurrentRequests{4});
```

Um host que já autenticou o peer pode passar um `AuthContext` em
`StdioOptions::identity` ou usar `mcp::stdio_args::Identity{identity}`.
A identidade vale para aquele stream. Ela é usada nas verificações de
scope e de propriedade de Tasks. Se houver expiração, o servidor verifica
o prazo antes de cada dispatch, inclusive nas requisições enfileiradas.
Operações já iniciadas preservam o cancelamento cooperativo. O host é
responsável por autenticar a origem antes de fornecer a identidade.
Transportes próprios que chamam `Server::dispatch` diretamente também
têm a expiração do `AuthContext` verificada antes da operação. Em
MCP 2025-11-25, o dispatcher vincula a sessão ao issuer e ao subject
do `initialize`, ou ao modo anônimo quando o host não fornece identidade.
Os scopes são avaliados em cada requisição.

O host também pode definir `StdioOptions::authorize` ou usar
`mcp::stdio_args::Authorize` para decidir por requisição. O callback
recebe a identidade fornecida pelo host, ou um ponteiro nulo para um
stream anônimo, e o envelope JSON-RPC. Uma decisão negativa impede o
dispatch. Uma exceção resulta em erro interno sem expor detalhes do
provedor. A política pode ser chamada em workers diferentes e precisa
ser segura para uso concorrente quando o pool está habilitado.

`StdioOptions::executor` ou `mcp::stdio_args::Executor` permite usar o
executor do host. Configure também `max_concurrent_requests` com um
valor positivo. O limite inclui as requisições aceitas que ainda estão
na fila do host. O executor recebe trabalho sem locks internos do
runtime e retorna `true` ao aceitar ou `false` ao rejeitar. Se executar
inline, o leitor fica ocupado até o callback retornar.

Ao encerrar a entrada, o runtime deixa de iniciar trabalho agendado,
sinaliza o cancelamento das operações em execução e aguarda essas
operações antes de retornar. O host pode descartar o trabalho pendente ou
executar depois as funções que já estavam em sua fila. Uma falha de
escrita também fecha a admissão e sinaliza os workers, mesmo enquanto
a entrada continua bloqueada. Se o stream pertence ao host, o retorno
de `run_stdio` ainda depende de a leitura desbloquear.

### Metadados e instruções do servidor

O nome e a versão continuam obrigatórios no construtor. Título, descrição,
site, ícones e instruções são opcionais e ficam em `mcp::ServerMetadata`.
As instruções são texto livre que o cliente pode incluir no contexto do
modelo; a decisão é do cliente, e as tools continuam responsáveis por
validar suas próprias invariantes. Um raw string literal mantém Markdown
legível sem escapes:

```cpp
namespace cad {
inline constexpr std::string_view instructions = R"md(
# Example CAD

- Inspect the document before editing.
- Resolve positioning through constraints.
)md";
}

using namespace mcp::server_args;
mcp::Server server{"example-cad", "1.0.0",
                   Title{"Example CAD"},
                   Description{"Parametric CAD editor"},
                   WebsiteUrl{"https://example.test/cad"},
                   Instructions{cad::instructions}};

// Forma simples equivalente, também encadeável:
server.set_instructions(cad::instructions);
```

Os modificadores de `server_args` e os callables da aplicação que recebem
`mcp::ServerMetadata&` alimentam a mesma configuração. Eles executam na
ordem dos argumentos e a última repetição prevalece. `server.configure(...)`
aplica modificadores sobre a configuração atual, `set_metadata` substitui
tudo e `metadata()` devolve uma cópia. O texto é copiado pelo servidor,
inclusive quando vem de `std::string_view` ou de uma string temporária.

```cpp
struct CadDefaults {
    void operator()(mcp::ServerMetadata &metadata) const {
        metadata.title = "Example CAD";
        metadata.instructions = std::string{cad::instructions};
    }
};
mcp::Server dev{"example-cad", "1.0.0", CadDefaults{},
                mcp::server_args::Title{"Example CAD (dev)"}};
```

| Situação | Comportamento |
| --- | --- |
| Campo opcional omitido | Ausente no JSON. |
| `Instructions{""}` ou `Title{""}` | String vazia explícita. |
| `Icons{}` | Array vazio explícito. |
| `WebsiteUrl{""}` ou ícone com `src` vazio | `std::invalid_argument`; a configuração anterior é preservada. |
| Modificador que lança exceção | A exceção é propagada e a configuração anterior é preservada. |
| Configuração após `seal()` ou após o primeiro dispatch | `std::logic_error`, também com `ToolRegistration::while_serving`. |
| `Metadata{...}` que não é objeto ou usa chave reservada do MCP | `std::invalid_argument`; a configuração anterior é preservada. |

Em MCP 2025-11-25 os campos aparecem em `InitializeResult.serverInfo` e as
instruções em `InitializeResult.instructions`. Em MCP 2026-07-28 as
instruções aparecem somente em `server/discover`, enquanto
`_meta["io.modelcontextprotocol/serverInfo"]` acompanha toda resposta
moderna. Prefira ícones por URL: um ícone em data URI é repetido em cada
resposta moderna. [Custos medidos](docs/PERFORMANCE.md#server-metadata).

Dois modificadores ajustam a publicação. `Metadata{json}` acrescenta `_meta`
da aplicação aos resultados de `initialize` e `server/discover`, sem chaves
reservadas como `io.modelcontextprotocol/...` ou `progressToken`; em
2026-07-28 o `serverInfo` é inserido no mesmo objeto. Como a especificação
2026-07-28 permite que o servidor seja configurado para não repetir
`serverInfo`, `PublishServerInfo{mcp::ServerInfoPublication::discovery_only}`
o mantém somente em `server/discover`. O `initialize` legado sempre o envia,
porque o campo é obrigatório ali.

```cpp
mcp::Server cad{"example-cad", "1.0.0",
                Title{"Example CAD"},
                Icons{{mcp::Icon{.src = large_data_uri, .mime_type = "image/png"}}},
                Metadata{{{"com.example/build", "2026.12"}}},
                PublishServerInfo{mcp::ServerInfoPublication::discovery_only}};
```

### Modificadores de registro

```cpp
server.add_tool(
    mcp::make_tool<GetProjectContract>(get_project),
    mcp::tool_args::RequireScope{"project:read"},
    mcp::tool_args::ReadOnly{},
    mcp::tool_args::Concurrent{});
```

`Server::add_tool` e `ToolGroup::add` aceitam modificadores que recebem
`ToolDefinition&` e retornam `void`. Eles são aplicados da esquerda para a
direita antes do registro. `RequireScope` acumula requisitos. Título,
descrição, ícones, metadados e política de execução substituem o valor
anterior. Cada modificador de annotation altera seu próprio campo.
Annotations descrevem a ferramenta. A autorização usa os scopes e as
políticas do host. `tool_args::RequireScope` também pode ser passado ao
registrar Prompts, resources e Resource Templates, incluindo variantes
interativas. Vários modificadores acumulam scopes na mesma lista usada
pela forma posicional. Esses registros também aceitam modificadores
que recebem o descritor e retornam `void`. `Title` e `Description` valem
para os três descritores. `Icons` vale para Prompts e resources, e
`Metadata` preenche o campo `_meta` dos resources.

Antes de servir, `Server::register_extension(id, settings)` publica a
capability de uma extensão implementada pelo host. Ela aparece em
`initialize` no protocolo legado e em `server/discover` no moderno.
Tasks continuam configuradas pela API de Tasks.

Antes de conectar, use `Client::set_client_extensions()` para anunciar
um mapa de IDs de extensão e seus objetos de configuração. O cliente
envia esse mapa no `initialize` legado ou nas capabilities padrão por
requisição moderna. Na revisão moderna, `RequestCapabilities` continua
podendo substituir os padrões para uma chamada.

Para exigir uma extensão ao executar uma tool, use
`tool_args::RequireClientExtension{id}`. O servidor verifica o anúncio
do cliente no handshake legado ou na própria chamada moderna.
A autorização continua sendo aplicada pelas políticas e scopes da operação.

### Opções por chamada

Chamadas tipadas, `BoundTool` e operações de Resources, Prompts,
Completion e Tasks aceitam `CallOptions` ou modificadores. Chamadas
dinâmicas síncronas e assíncronas também aceitam as duas formas.
`client.bind<Input, Output>(name, ...)` aceita opções para a busca no
catálogo. O prazo e o limite de bytes abrangem todas as páginas dessa
busca. As chamadas posteriores pelo `BoundTool` recebem suas próprias
opções. Quando o transporte consulta o catálogo antes de uma chamada,
essa consulta usa os metadados, as capabilities por requisição, o prazo
e o orçamento de resposta da própria chamada.

```cpp
using namespace std::chrono_literals;

auto result = client.call<GetProjectContract>(
    arguments, mcp::call_args::Timeout{5s},
    mcp::call_args::StopToken{stop_source.get_token()});
```

Um modificador próprio recebe `mcp::CallOptions&` e retorna `void`.
Os modificadores recebem uma configuração local, na ordem dos argumentos.
`Timeout`, `Deadline` e `StopToken` substituem o valor anterior do seu
campo. Quando há timeout e deadline, vale o prazo que expirar primeiro. A
composição acontece antes de iniciar a chamada, inclusive nas chamadas
assíncronas, e permite modificadores móveis e de cópia desabilitada.

`mcp::compose_configuration<Options>(modifiers...)` cria uma configuração
inicializada com `Options{}`. Use `mcp::apply_modifiers(options, modifiers...)`
para aplicar os mesmos modificadores sobre uma configuração existente.
As duas funções executam os modificadores na ordem dos argumentos e
propagam suas exceções. Em `apply_modifiers`, alterações feitas antes de
uma exceção permanecem em `options`. Essas funções estão disponíveis em
`<mcp/configuration.hpp>` e por `import mcp;`.

Use `mcp::call_args::MaxResponseSize{bytes}` ou
`CallOptions::max_response_bytes` para limitar os bytes recebidos pela
chamada, incluindo notificações e rodadas MRTR. O limite é cumulativo
para as requisições do mesmo método do cliente, como a travessia de um
catálogo. Em HTTP, conta bytes do corpo, inclusive o framing SSE. Em
stdio, conta os bytes de cada mensagem JSON até o delimitador de linha.
Transportes customizados podem contabilizar no leitor. Quando não o
fazem, o cliente usa o tamanho do JSON serializado após o recebimento.
O limite por chamada se soma aos limites do transporte e o excesso
gera `CallError::Kind::response_too_large`.

Use `mcp::call_args::Metadata` para enviar um objeto de metadados da
aplicação em `_meta` nas duas revisões. O cliente rejeita chaves
reservadas pelo protocolo antes de enviar a chamada.
`mcp::call_args::OnNotification` recebe o envelope JSON das notificações
encontradas durante a chamada e pode ser combinado com os callbacks tipados
de progresso e log. O callback é síncrono, deve retornar sem reentrar no
mesmo cliente e suas exceções são isoladas da chamada.

No MCP `2026-07-28`, `mcp::call_args::RequestCapabilities` ou
`CallOptions::request_capabilities` substitui as capabilities configuradas
por `Client::set_request_capabilities` para a operação. Um objeto vazio
suprime os defaults. O SDK complementa esse objeto com as capabilities
dos callbacks instalados para a chamada e com a extensão de Tasks quando
a operação a negocia. No MCP `2025-11-25`, as capabilities são
negociadas na inicialização.

Em chamadas dinâmicas, `param` codifica o valor imediatamente e possui
o nome e o JSON resultante. `params` reúne os parâmetros em um objeto.
Nomes vazios e duplicados são rejeitados, inclusive quando um valor
duplicado seria omitido. `std::optional` vazio e `presence<T>` ausente
omitem o campo. Passe `nullptr`, um JSON nulo ou `presence<T>{nullptr}`
para enviar `null` explicitamente.

```cpp
auto result = client.call_dynamic(
    "parameter.set_value",
    mcp::params(mcp::param("parameter", parameter_id), mcp::param("value", 900)),
    mcp::call_args::Timeout{5s});
```

### Erros de domínio

Uma tool tipada pode retornar `std::expected<Output, Error>`.
Especialize `tool_error_traits<Error>` com `message(error)` e,
opcionalmente, `details(error)` retornando `mcp::ToolErrorDetails`.
Para uma tool dinâmica ou uma Task, passe os mesmos dados explicitamente
em `ToolResult::error(message, details)`.

O resultado mantém `isError` e um bloco de texto. O código de domínio,
o caminho opcional e os dados escolhidos pela aplicação seguem em
`_meta["io.github.fabio3rs.libmcp-cxx/toolError"]`, fora do schema de
sucesso. Em C++, use `CallError::tool_error_details()` para ler esses
dados. As exceções inesperadas continuam usando a mensagem genérica.

`CallError::error_path()` devolve o caminho publicado pelo peer ou
produzido pelo codec local ao validar uma resposta tipada. O caminho
conserva a notação de origem, como `$.arguments["value"]` para o codec
do SDK e `/value` para um erro de domínio expresso em JSON Pointer.
A validação de argumentos feita pelo servidor C++ publica o código
`validation_error` e o caminho quando disponível. `kind()` identifica
a categoria, `code()` expõe o código numérico quando presente e
`what()` continua disponível como mensagem legível.

### Validade de catálogos e recursos

No MCP `2026-07-28`, use
`Server::set_cache_hint(operation, {.ttl = duration, .scope = scope})`
antes de servir para anunciar a validade de resultados completos de
descoberta, listagem e leitura de recursos. O default é TTL zero e scope
privado. O host só deve escolher scope público quando o resultado for
compartilhável entre clientes. Respostas vinculadas a uma identidade
permanecem privadas e o TTL é limitado pela expiração da credencial.
Resultados de leituras retomadas por MRTR usam TTL zero.

O cliente expõe o aviso em `ToolListPage::cache_hint` e em
`read_cache_hint(result)` para resultados JSON. A aplicação decide se
e onde armazena os resultados. Respostas legadas não incluem esses campos.
[Particionamento e invalidação de cache](docs/DESIGN.md#cache-de-resultados).
[MCP 2026-07-28](https://modelcontextprotocol.io/specification/2026-07-28/changelog).

### Tracing

Use `mcp::call_args::Trace{context}` ou `CallOptions::trace` para enviar
`traceparent`, `tracestate` e `baggage` em `_meta`. O handler lê os
campos validados em `RequestContext::trace`. Essa projeção descarta campos
inválidos, e aceita `tracestate` apenas junto com um
`traceparent` válido. O host continua responsável por criar spans e
escolher quais dados de `baggage` podem cruzar o transporte.
Para baggage, o SDK aceita até 64 membros e 8192 bytes.
[MCP 2026-07-28](https://modelcontextprotocol.io/specification/2026-07-28/basic#_meta).

### Inicialização de uma sessão legada

Configure `Server::on_initialized` antes de servir. O exemplo abaixo copia
os dados de apresentação para uso posterior.

```cpp
std::mutex mutex;
std::optional<mcp::ClientInfo> last_client;

server.on_initialized([&](const mcp::SessionContext& session) {
    auto client = session.client().snapshot();
    std::scoped_lock lock(mutex);
    last_client = std::move(client);
});
```

O servidor chama o observer quando aceita `notifications/initialized` e a
sessão passa a `ready`. Uma repetição não dispara outro evento. Se
`params` ou `params._meta` estiver presente, deve ser um objeto. Uma
notificação inválida deixa a sessão aguardando a próxima notificação válida.
`session.capabilities()` consulta o anúncio do handshake. Para MCP
2026-07-28, use `ctx.client()` e `ctx.capabilities()` no handler de cada chamada.

O callback executa na thread do despacho. Mantenha os objetos capturados
vivos até o fim do atendimento. Sessões independentes podem
chamá-lo simultaneamente. As views valem durante o callback. Para atualizar
uma interface gráfica, encaminhe um snapshot para a thread da aplicação.
Exceções do observer são isoladas. Antes de servir, uma nova chamada substitui
o callback e `server.on_initialized({})` o remove.

### Métricas do dispatcher

Configure `Server::set_request_observer(callback)` antes de servir.
O callback recebe o método MCP, a revisão, a duração, o desfecho, o
código JSON-RPC quando existe e o estado do stop token. O evento contém
apenas dados do dispatcher. Rejeições feitas pelo transporte, antes
do dispatch, ficam fora dessa medição.

O callback executa na thread que despachou a requisição. Pode executar
simultaneamente em várias threads e deve copiar os campos que guardar
além do callback. Exceções do observador são isoladas. O host pode encaminhar
as medições ao backend que já usa.

Para o servidor stdio concorrente, configure `StdioOptions::request_observer`
ou passe `mcp::stdio_args::ObserveRequests`. O evento do transporte mede
bytes do frame de entrada, bytes da resposta final escrita com sucesso
e tempo de fila quando a execução começa. As contagens excluem a quebra
de linha, notificações e I/O de pedidos reversos. O desfecho registra
conclusão do transporte, rejeição de admissão, cancelamento ou falha
de escrita. Uma resposta JSON-RPC de erro também pode ser escrita com
sucesso. O dispatcher continua informando o resultado protocolar.
Uma rejeição de admissão conserva esse desfecho se a escrita da resposta
falhar, com zero bytes confirmados. O cancelamento cobre trabalho
descartado antes de executar e respostas suprimidas após cancelamento.

O observador stdio roda na thread que detecta a conclusão ou descarte,
fora dos locks de requisição e escrita. Pode ser chamado concorrentemente.
Exceções são isoladas. O hook se aplica ao caminho concorrente de tools,
resources, prompts e completions, incluindo suas rejeições de admissão.

### Logging em MCP

Ative `Server::enable_logging()` antes de atender requisições. O cliente
define o nível mínimo da sessão com `logging/setLevel`. Durante uma
operação, `RequestContext::log(level, data, logger)` emite uma notificação
estruturada em stdio ou no stream HTTP daquela requisição. O método devolve
`false` quando a notificação é filtrada ou a requisição já terminou.
No cliente C++, use `Client::set_log_level()` e passe
`mcp::call_args::OnLog` à chamada para receber mensagens tipadas.
Em MCP 2026-07-28, passe o nível na própria chamada, por exemplo,
`mcp::call_args::OnLog{callback, mcp::LogLevel::Warning}`. Também é
possível combinar `OnLog{callback}` e `call_args::LogLevel{level}` em
qualquer ordem. `call_args::LogLevel{std::nullopt}` limpa o nível. Sem nível
na requisição, o servidor moderno suprime os logs dessa operação.
Esse mecanismo está depreciado na revisão moderna.

### Chamadas stdio simultâneas

Em um transporte stdio por descritores POSIX nonblocking ou handles Windows
overlapped, defina `StdioOptions::max_parallel_client_requests` ou passe
`mcp::stdio_args::MaxParallelClientRequests{limite}` ao construir o transporte. `Client::call_async` e sua variante tipada compartilham os mesmos
pipes e o leitor correlaciona respostas pelo ID numérico JSON-RPC e progresso
pelo `progressToken`. Respostas sem um ID numérico em voo são descartadas.
O limite vale para chamadas assíncronas em voo, e `max_in_flight_bytes`
limita os frames recebidos que aguardam consumo.
Um único coordenador deve iniciar chamadas e fechar o cliente. Os descritores
ou handles emprestados devem permanecer abertos até o encerramento do cliente
e de suas operações.

Notificações e requisições do servidor sem correlação são entregues
apenas quando há um único pedido aguardando resposta. Para
operações legadas que dependem de requisições reversas, use uma chamada
por vez. O adaptador para `std::istream` e `std::ostream` continua síncrono.

### Chamadas HTTP simultâneas

Em MCP 2026-07-28, `HttpClientOptions::max_tool_catalog_bytes` limita a
16 MiB, por padrão, a soma dos descritores de tools serializados em uma
travessia paginada. Uma primeira página válida reinicia essa contagem.
O limite por resposta continua em `HttpClientOptions::max_body_bytes`.
O cliente reutiliza os schemas enquanto as capabilities e os metadados
de aplicação da chamada corresponderem aos usados para consultar o
catálogo. Campos de progresso, tracing e logging podem variar entre
chamadas com o mesmo catálogo.

Crie `HttpClientTransport` com uma factory de conexões e invoque
`Client::call_async` ou `Client::call_async<Contract>` após conectar.
A forma tipada devolve um `std::future<TypedCallResult<Output>>` e aplica
o mesmo decoder da chamada síncrona. Cada chamada usa uma conexão própria,
com IDs únicos no cliente lógico, e aceita `CallOptions`. A factory deve
sempre usar o mesmo endpoint e a mesma política de credenciais e TLS.
`HttpClientOptions::max_async_requests` limita as chamadas assíncronas
em voo. Use um único coordenador para iniciar chamadas e fechar o cliente.
Mantenha os futures até as operações terminarem. Descartar o último future
de uma chamada em execução pode bloquear.
`Client` também aceita um `ClientExecutor` no construtor. O executor
recebe uma função, retorna `true` ao aceitar e pode executá-la inline ou
colocá-la em sua fila. Nesse modo, descartar o future não espera a tarefa.
Com esse executor, `Client::call_async_then` e
`Client::call_async_then<Contract>` entregam um `CallOutcome<T>` ao callback.
Passe `CallOptions` ou os modificadores da chamada, como `Timeout` e
`StopToken`, depois do callback.
O resultado é uma variante com o valor da operação ou um `std::exception_ptr`.
Com uma STL que ofereça `std::expected` de C++23, use
`mcp::call_outcome_as_expected(std::move(outcome))` no callback para
consumir o resultado como `std::expected<T, std::exception_ptr>`.
O adaptador transfere valores move-only e conserva a exceção original,
incluindo a categoria e os dados de `CallError`.
A conclusão pode ocorrer inline, na tarefa agendada ou na thread que cancela
ou expira uma chamada em fila. Para atualizar uma interface, encaminhe o resultado ao
event loop da aplicação. O callback não deve reentrar no mesmo cliente.
Falhas anteriores à submissão são lançadas ao chamador. Exceções do
callback ficam contidas. O encerramento aguarda as conexões, e um callback
já iniciado pode continuar após o retorno de `close()`. Cancelar uma
chamada em fila pode executar o callback antes de retornar de
`request_stop()` ou de `close()`. Para corrotinas, adapte a conclusão ao
scheduler da aplicação, que controla a thread e o momento de retomada.
O limite inclui chamadas em fila. Cancelamento ou `close()` resolve os
futures das chamadas pendentes mesmo se o executor ainda não tiver
executado as funções. Com HTTP, a factory abre a conexão na tarefa
agendada e deve estar preparada para executar em paralelo.
`Client::close(timeout)` interrompe chamadas em voo, aguarda suas conexões
e encerra a sessão legada. Se o prazo expirar, a operação retorna `false`
e pode ser repetida. Callbacks síncronos do host precisam devolver o
controle antes que o SDK possa reportar a expiração. Se um deles consumir
o prazo, o SDK adia o início do encerramento do transporte para a próxima
tentativa. O timeout relativo começa quando a chamada entra em execução.
Quando a factory de conexão roda na tarefa agendada, seu tempo também
conta. Um `Deadline` absoluto expira enquanto a chamada aguarda o executor.
O SDK inicializa uma única thread de temporização compartilhada na primeira
submissão com deadline absoluto futuro. Os callbacks disparados por essa
thread devem devolver o controle rapidamente para permitir outras expirações.
Chamadas síncronas não inicializam esse scheduler.

### Descoberta OAuth no servidor HTTP

Os modificadores HTTP `ProtectedResource`, `VerifyAccessToken`,
`RequiredOAuthScopes` e `ValidationCache` configuram a proteção OAuth no
mesmo `HttpOptions` usado pelo construtor direto.

Em um endpoint HTTPS protegido, configure `HttpOptions::oauth_resource`
com a URL pública do endpoint, as URLs HTTPS dos authorization servers e,
opcionalmente, os scopes. O caminho da URL pública deve corresponder ao
caminho passado para `mount`. Use URLs canônicas com caminho simples, sem
query, fragmento ou segmentos relativos.

O transporte publica o documento em
`/.well-known/oauth-protected-resource` seguido pelo caminho do endpoint.
A rota de descoberta aceita requisições sem credenciais e aplica a política
de implantação HTTP. Respostas 401 incluem `resource_metadata` no desafio
Bearer e podem anunciar `initial_scopes`. Com `HttpOptions::oauth_verify_token`,
um provider externo valida a autenticidade e o estado ativo do token usando
JWT/JWKS ou introspecção. O callback devolve `OAuthTokenClaims` e a biblioteca
confere o issuer contra `authorization_servers`, a audiência contra a URL
exata do recurso, a expiração obrigatória, o início da validade quando
presente, o subject e o formato dos scopes. O callback recebe uma view do
token válida apenas durante a chamada.

O cache de validação fica desabilitado por padrão. Para habilitá-lo,
configure `HttpOptions::oauth_validation_cache` com TTL positivo, limite de
entradas e um callback de fingerprint criptográfico. O cache é privado de cada
transporte e guarda identidades validadas até o TTL ou a expiração do token,
o que ocorrer primeiro. Falhas voltam ao provedor na próxima chamada e a
autorização da operação continua sendo avaliada a cada requisição. Escolha
o TTL de acordo com o prazo tolerável para detectar uma revogação.
[RFC 7662 §4](https://www.rfc-editor.org/rfc/rfc7662.html#section-4).

Uma operação já admitida recebe o contexto de identidade da requisição.
Revogar um token ou retirar um scope afeta as próximas operações após a
revalidação. Se a aplicação precisa interromper trabalho de domínio já
iniciado, deve sinalizá-lo cooperativamente. Para consultar ou modificar uma
Task por ID, a nova requisição passa pela autenticação e pela autorização,
e o store confere o proprietário e os scopes gravados na criação.
O `TaskStore` também rejeita uma identidade expirada em acessos diretos
por ID. A validade da credencial limita o acesso, e a Task segue sua
própria política de cancelamento e expiração.

Como alternativa, `HttpOptions::authenticate` permite que o host faça toda
a validação da credencial e devolva o `AuthContext`. Configure um único
provider no endpoint.

Para step-up no servidor, `HttpOptions::oauth_required_scopes` recebe a
identidade e o envelope de um POST e devolve todos os scopes exigidos para
a operação. Se algum faltar, o transporte retorna `403` com
`insufficient_scope` e os scopes exigidos, antes do dispatch.
`HttpOptions::authorize` é aplicado primeiro e pode negar a operação
sem revelar scopes.

No cliente HTTP, `401` ou uma recusa HTTP `403` gera
`HttpAuthorizationError`. Se o `403` carregar um erro JSON-RPC moderno
válido e não trouxer um desafio `insufficient_scope`, o cliente preserva
o erro JSON-RPC. A exceção HTTP expõe o status e os desafios Bearer
analisados, com `resource_metadata`,
scopes e código de erro quando presentes. Trate as URLs do desafio como
entrada externa e aplique a política de rede antes de acessá-las.
Depois de obter novas credenciais, a aplicação decide se deve repetir a
operação.

Inclua `<mcp/http_oauth.hpp>` para descoberta explícita no cliente.
`discover_oauth_resource` usa a URL do desafio quando presente ou consulta
os caminhos well-known. `discover_oauth_authorization_server` aceita um
emissor anunciado pelo recurso e tenta OAuth Metadata e OpenID Connect
Discovery na ordem do MCP. O SDK confere os identificadores por igualdade
exata e rejeita metadados assinados cuja assinatura ele não pode validar.

`OAuthDiscoveryOptions` exige uma política de URLs e um adaptador para
GET sem credenciais. O adaptador verifica o certificado e o hostname,
aplica a política aos endereços resolvidos e ao peer efetivo, limita o
corpo recebido e desabilita redirecionamentos. O SDK também verifica o
status, o MIME type e o tamanho do documento. As funções retornam
metadados para a aplicação iniciar a autorização.

`OAuthCodeFlow` cria uma tentativa de Authorization Code com PKCE S256
para um cliente público com ID conhecido. A aplicação abre
`authorization_url()` e recebe o callback no redirect URI registrado.
Use `parse_oauth_code_response()` com a query bruta, sem o prefixo `?`,
para rejeitar parâmetros duplicados e encaminhar os campos a `exchange()`.
O SDK vincula o código ao
estado e ao emissor, inclui o resource indicator tanto na autorização
quanto na troca e consome a tentativa antes do POST de tokens. A troca
usa um adaptador fornecido pelo host, com TLS verificado e sem redirects.

O redirect URI pode usar HTTPS ou HTTP em loopback literal. Para o
hash SHA-256, use a build com OpenSSL ou forneça o callback de uma
biblioteca criptográfica da aplicação.

`exchange_credentials()` devolve os tokens vinculados ao emissor,
recurso, client ID e token endpoint usados na troca. Passe o registro
e os metadados atuais a `refresh_oauth_credentials()`. A função retorna
um novo registro após uma troca bem-sucedida, preservando o refresh
token anterior quando a resposta omite esse campo. Se o emissor deixar
de ser anunciado, ou se o token endpoint mudar, inicie uma nova autorização.
`OAuthTokenError::invalid_grant()` permite distinguir um grant rejeitado
de outras falhas HTTP. Em caso de resposta incerta, a biblioteca deixa
a decisão sobre uma nova autorização com a aplicação.

Para solicitar acesso offline, configure `OAuthCodeOptions::request_offline_access`
e declare `OAuthPublicClientMetadata::request_refresh` ao preparar o cadastro ou
o documento do cliente. O SDK inclui `offline_access` na autorização e na
troca de código somente se o emissor o anunciar. O refresh token, quando
emitido, é retornado com os demais tokens.

Clientes confidenciais pré-registrados podem fornecer
`OAuthTokenExchangeOptions::client_secret` na troca do código e no refresh.
Configure o emissor, o client ID, o endpoint exato e o método do cadastro.
O método `Basic` usa `post_with_authorization`, enquanto `Post` envia o
segredo no formulário pelo adaptador `post`. Mantenha o segredo no
armazenamento seguro da aplicação e use um adaptador TLS sem redirects.
`register_oauth_confidential_client()` também permite fazer cadastro dinâmico
legado opt-in com um desses métodos. Persista o registro e o segredo retornado
no armazenamento seguro. O SDK verifica o método e os redirects confirmados
pelo emissor e aplica a expiração do segredo quando informada.

Para um desafio `insufficient_scope` do recurso atual, passe o desafio e
as credenciais a `oauth_step_up_resource()`. O resultado pode ser usado
em um novo `OAuthCodeFlow` com o emissor original e a união dos scopes
solicitados anteriormente com os scopes do desafio. Persista
`OAuthCredentials::requested_scopes` junto das credenciais. A aplicação
decide quando pedir autorização ao usuário e se pode repetir a operação MCP.

`OAuthCredentialStore` é uma interface para o armazenamento seguro do
host. A aplicação fornece uma instância por conta, coordena refreshes
concorrentes e salva os tokens rotacionados.

Em uma build HTTP com OpenSSL, `make_oauth_http_client_transport()`
cria conexões HTTPS para a URL do recurso na chave. O transporte consulta
o store antes de cada envio, inclusive nas chamadas paralelas e ao
encerrar uma sessão legada. Ele recusa credenciais incompatíveis ou
expiradas e envia o token no header `Authorization`. Redirecionamentos
ficam desabilitados. O host ainda controla quando renovar a credencial
e quando repetir uma chamada. No cliente moderno, os descritores do
catálogo são vinculados à credencial usada para obtê-los. A troca do
token invalida os schemas em cache, inclusive nos transportes usados
por chamadas assíncronas. Se o token mudar entre a consulta e o envio
da tool, a chamada falha localmente antes de enviar a operação.
Se o recurso OAuth identifica a origem inteira e o MCP atende em outro
caminho, configure `OAuthHttpClientOptions::endpoint` com a URL HTTPS
desse endpoint na mesma origem. A chave da credencial continua usando o
identificador do recurso. No servidor, um recurso de origem inteira
publica os metadados no caminho `/.well-known/oauth-protected-resource`.

A factory aceita `OAuthHttpClientOptions` ou os modificadores de
`oauth_http_args` para configurar o transporte, o arquivo de CA e o
endpoint. Ambas as formas validam o endpoint contra o recurso associado
à credencial.

`make_oauth_client_metadata_document()` gera o JSON que a aplicação
publica na própria URL HTTPS. `resolve_oauth_public_client()` usa primeiro
um cadastro prévio do emissor atual, depois um Client ID Metadata Document
quando anunciado pelo servidor e, por último, Dynamic Client Registration
(DCR) quando a aplicação fornece o adaptador POST. DCR envia o tipo de
aplicação `native` ou `web` e valida os redirect URIs retornados.
O cadastro pode ser passado a `OAuthCodeFlow`, que confere o emissor e o
redirect URI antes de gerar a URL de autorização.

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
then receives one legacy handshake. If a modern discovery error explicitly
lists the requested revision as supported, the client retries discovery
once with a fresh request ID. On modern HTTP, the client looks up a
tool's schema before its first call and mirrors parameters annotated with
`x-mcp-header` into `Mcp-Param-*` headers. A typed
integer returned as `{"value":42}` in a legacy session becomes `42` on a
modern request. Both decode to the same C++ value. Raw tools can declare a
scalar or composite output schema and return its semantic value with
`ToolResult::structured(value, ProtocolVersion::v2026_07_28)`. The registry
projects that schema and value into the legacy envelope when needed.

### Informações do cliente no servidor

Em stdio e Streamable HTTP, o mesmo handler lê os dados do `initialize`
em 2025-11-25 e os da requisição atual em 2026-07-28. A identificação
moderna é opcional.

```cpp
server.add_tool("whoami", "Return the client name", mcp::arguments(),
                [](const mcp::RequestContext &ctx) {
                    return std::string{ctx.client().name().value_or("MCP client")};
                });
```

`ctx.client()` retorna uma `ClientInfoView`. Os métodos `name()`, `version()`,
`title()`, `description()` e `website_url()` devolvem
`std::optional<std::string_view>`; `icons()` devolve uma cópia tipada dos
ícones bem formados. Uma string vazia continua presente.
`display_name()` escolhe o primeiro texto não vazio entre título e nome.
`ctx.client_name()` e `ctx.client_version()` são atalhos. Use `ctx.auth`
para a identidade autenticada. O próprio cliente declara os dados de apresentação.

As views, os ponteiros e as strings emprestadas valem durante o callback,
mesmo que se copie o contexto. Para enfileirar trabalho, capture
`ctx.client().snapshot()` por valor. O resultado é um
`std::optional<mcp::ClientInfo>` com strings próprias. Para reter também
campos desconhecidos, use `copy_json()`, que devolve JSON null se o cliente
omitiu `clientInfo`. `raw()` permite consultar o JSON sem copiá-lo.

`ctx.capabilities()` consulta o anúncio do cliente. Use `supports_sampling()`,
`supports_roots()`, `supports_elicitation()`, `supports_form_elicitation()`
e `supports_url_elicitation()` para selecionar pedidos de entrada.
O SDK aceita formulários nas duas revisões e pedidos por URL somente em
2026-07-28. Em 2025-11-25, um anúncio exclusivo de URL permanece acessível
em `raw()`, mas `supports_elicitation()` devolve `false`.
`supports_tasks()` exige a extensão na revisão moderna e `supports_apps()`
verifica o MIME do MCP Apps nas duas revisões. Para outras extensões,
`supports_extension(id)` verifica a presença de um objeto de configuração
e `extension(id)` devolve seu ponteiro emprestado ou `nullptr`.
O servidor ainda precisa habilitar o recurso e o transporte correspondente.

Ao atualizar para a alpha.3, veja a [migração de Session](docs/PACKAGING.md#migração-de-session-na-alpha3).

### Informações do cliente

O nome e a versão continuam nos argumentos de `connect`, `connect_auto` e
`initialize`. Título, descrição, site e ícones ficam em `mcp::ClientMetadata`
e são enviados no `clientInfo` do `initialize` (2025-11-25) e no
`_meta["io.modelcontextprotocol/clientInfo"]` de cada requisição moderna.
Os modificadores de `mcp::client_args` seguem as regras de
`server_args`: ordem dos argumentos, última repetição prevalece, campos
omitidos ficam ausentes, strings e arrays vazios são explícitos, e site ou
`src` vazio lança `std::invalid_argument` preservando o valor anterior.
Configure antes de conectar; depois disso `configure` e `set_metadata`
lançam `std::logic_error`.

```cpp
mcp::Client client(std::move(transport));
client.configure(mcp::client_args::Title{"My Agent"},
                 mcp::client_args::WebsiteUrl{"https://example.test/agent"});
auto result = client.connect_auto("my-agent", "1.0");
```

Um servidor recebe esses campos em `ctx.client()` (`ClientInfoView`). Eles
são declarados pelo cliente e não substituem a autenticação.

### Informações do servidor no cliente

Depois de `connect`, `connect_auto` ou `initialize`, o cliente expõe o que o
servidor declarou. Os dados pertencem ao `Client` e as views valem enquanto
ele existir. Antes da conexão ou após uma tentativa rejeitada, ambos estão
vazios. Não chame esses métodos em paralelo com uma conexão.

```cpp
auto result = client.connect_auto("my-agent", "1.0");
if (auto instructions = client.instructions()) {
    agent.add_system_context(*instructions);
}
auto server = client.server_info();
std::println("{} {}", server.display_name().value_or("MCP server"),
             server.version().value_or("?"));
```

`ServerInfoView` tem os mesmos métodos de `ClientInfoView`, incluindo
`icons()`, `snapshot()` (`std::optional<mcp::ServerInfo>`), `raw()` e
`copy_json()`, que preserva campos desconhecidos. Em 2026-07-28 a view usa o
`serverInfo` do resultado da descoberta e fica vazia se o servidor o omitiu;
resultados posteriores sem `serverInfo` não a alteram. O cliente rejeita
`instructions`, `_meta` que não seja objeto ou campos conhecidos de
`serverInfo` com tipo inválido, e mantém o JSON original, inclusive o `_meta`
da aplicação, no retorno da conexão. Os dados são
declarados pelo próprio servidor; use-os para exibição e diagnóstico, não
para autorização.

### Progresso por requisição

`ctx.can_report_progress()` e `ctx.can_log()` indicam se há callbacks
instalados. Consulte o retorno de cada envio para saber se ele teve sucesso.
Use `ctx.report_progress(25, "Aguardando aprovação")` quando o total for
desconhecido e `ctx.report_percent(75, "Processando")` para um total de 100.
O segundo método recusa valores fora de 0 a 100 e valores não finitos.
`ctx.stop_requested()` consulta `ctx.stop_token`. Uma notificação de progresso
não garante que o cliente vá estender o prazo da chamada.

Em um handler, `RequestContext::report_progress(progress, total, message)`
emite `notifications/progress` quando a requisição traz
`params._meta.progressToken`. `total` e `message` são opcionais. O retorno
indica se a atualização foi enviada. O progresso deve aumentar a cada
atualização e termina com a resposta ou o cancelamento. A escrita usa o
mesmo fluxo serializado das respostas e respeita o limite de mensagem de
stdio. No Streamable HTTP, a primeira notificação abre uma resposta SSE
no próprio POST. Se o handler termina sem emitir progresso, a resposta
continua sendo JSON. O servidor usa um slot de saída por requisição e
limita o tamanho de cada evento de progresso a `HttpOptions::max_body_bytes`.
Se a conexão cair durante o stream, o transporte sinaliza o stop token
do handler.
[Progresso em 2025-11-25](https://modelcontextprotocol.io/specification/2025-11-25/basic/utilities/progress)
e [em 2026-07-28](https://modelcontextprotocol.io/specification/2026-07-28/basic/patterns/progress).

O cliente C++ pode solicitar progresso com `CallOptions::on_progress` ou
com `mcp::call_args::OnProgress`. Cada chamada gera seu próprio token.
O callback recebe `ProgressUpdate` em ordem, na thread da chamada
síncrona ou no worker da chamada assíncrona. No HTTP a entrega ocorre
à medida que os eventos SSE chegam. O callback deve retornar sem reentrar
no mesmo cliente. O deadline da chamada continua valendo durante o stream,
e o limite de resposta HTTP é cumulativo.

Ao configurar o HTTP por modificadores, use `MaxBodyBytes`,
`MaxSessions` e `SessionTtl` para os limites de corpo e de sessões, e
`AllowedOrigins` e `Authorize` para as políticas do endpoint.
Em stdio, `stdio_args::LegacyInputTimeout` configura o prazo de pedidos
reversos quando o servidor usa seu pool de workers.

O servidor HTTP limita a profundidade do JSON recebido a 64 por padrão.
Use `HttpOptions::max_json_depth` ou `http_args::MaxJsonDepth` para ajustar
esse limite por transporte. O parser rejeita mensagens acima do limite
antes do dispatch.

O servidor Streamable HTTP limita cada corpo JSON-RPC e cada frame SSE
com `HttpOptions::max_response_bytes` ou `http_args::MaxResponseBytes`.
Quando a opção é omitida, vale `max_body_bytes`. Se o resultado exceder
o limite, o transporte tenta devolver um erro JSON-RPC com o mesmo ID.
Quando nem esse erro cabe, o HTTP responde com corpo vazio ou encerra
o stream SSE já aberto. Em stdio, `StdioOptions::max_response_bytes` ou
`stdio_args::MaxResponseBytes` limita cada mensagem enviada pelo servidor,
sem contar a quebra de linha. O padrão é `max_message_bytes`. Se nem o erro
JSON-RPC couber, o servidor encerra com status 3, o mesmo usado para falhas
de escrita.

Com execução concorrente em stdio, `max_in_flight_bytes` ou
`stdio_args::MaxInFlightBytes` limita a soma dos bytes de entrada das
requisições admitidas, sem contar os delimitadores de linha. O padrão é
16 MiB. O limite complementa o número máximo de requisições em voo.

O servidor HTTP admite até 64 operações POST MCP em andamento por
transporte. Configure `HttpOptions::max_in_flight_requests` ou
`http_args::MaxInFlightRequests` para ajustar o limite. Streams SSE
abertos por POST ocupam uma vaga enquanto a operação está em execução. Quando o limite é atingido, novas
operações recebem HTTP 503. Respostas autenticadas a pedidos reversos
em sessões legadas ainda podem concluir operações em andamento.
O cliente C++ reporta HTTP 429 e 503 em POST como
`CallError::Kind::unavailable`, com o status em `code()`.
A próxima chamada pode usar o mesmo cliente. O SDK não reenvia o POST.
GET, DELETE e o listener continuam sob a política de implantação do host.

### Subscriptions em HTTP

Antes de servir, habilite `Server::enable_subscriptions()` para aceitar
`subscriptions/listen` no Streamable HTTP do MCP `2026-07-28`. O primeiro
evento do POST SSE confirma os tipos e URIs aceitos. O servidor aplica
os scopes do recurso e, se configurada, a política HTTP de leitura para
cada URI. O SDK encerra o stream quando a credencial expira.
Passe `SubscriptionOptions` ou os modificadores de `subscription_args` a
`enable_subscriptions` para configurar inscrições ativas, URIs por filtro
e o orçamento da fila de eventos em itens e bytes. `MaxActive` é um
limite por servidor, compartilhado por streams modernos e sessões legadas
com pelo menos uma URI inscrita.

A aplicação publica mudanças com `notify_tools_changed()`,
`notify_prompts_changed()`, `notify_resources_changed()` e
`notify_resource_updated(uri)`. `SubscriptionOptions` limita streams
ativos, URIs por filtro e eventos pendentes por quantidade e bytes.
Quando a fila satura, o stream moderno termina com um erro JSON-RPC cujo
`data.reason` é `subscription_queue_overflow`. O GET legado é interrompido
com erro de transporte. Trate os eventos como avisos de alteração. Após
overflow, invalide o estado local coberto pelo filtro, restabeleça a
inscrição (em uma nova sessão para o GET legado) e consulte novamente os
catálogos ou recursos relevantes. Durante a consulta, registre avisos da
nova inscrição e releia os itens sinalizados antes de usar a cópia local.
Antes de parar o listener HTTP, chame
`close_subscriptions()` para concluir os streams e fechar a admissão.
Antes de cada entrega, a escuta moderna consulta novamente a política
de autorização do host. Se ela revogar a assinatura, o stream termina.
Se ela revogar apenas a leitura de um recurso, atualizações desse recurso
são omitidas, e as outras notificações continuam. A identidade e o prazo
de validade usados são os que foram autenticados na abertura do stream.
Use `http_args::SubscriptionIdentityActive` para consultar revogações ou
invalidar essa identidade após mudanças de permissões. O callback é
avaliado na abertura, antes da entrega de eventos e uma vez por segundo
em streams ociosos. Uma exceção encerra a entrega. Por padrão, quando o
limite de POST é maior que um, uma vaga fica reservada para pedidos
comuns. Ajuste essa reserva com
`http_args::ReservedNonSubscriptionRequests`.
[Subscriptions no MCP 2026-07-28](https://modelcontextprotocol.io/specification/2026-07-28/basic/patterns/subscriptions).

No MCP `2025-11-25`, a mesma configuração habilita
`resources/subscribe` e `resources/unsubscribe` no servidor HTTP. O cliente
abre um GET SSE autenticado com o ID da sessão negociada para receber
`notifications/resources/updated`. Cada sessão admite um listener. A fila
é limitada e a entrega termina quando a sessão ou a credencial expira.
[Subscriptions no MCP 2025-11-25](https://modelcontextprotocol.io/specification/2025-11-25/server/resources#subscriptions).

No cliente C++, use `subscribe_resource(uri)` e
`unsubscribe_resource(uri)` para alterar as assinaturas dessa sessão.
`listen_resource_updates(callback, options)` abre o GET e entrega eventos
`ResourceUpdated`. Cancele a escuta com `CallOptions::stop_token` antes
de voltar a usar o cliente. O encerramento da escuta deixa as assinaturas
ativas até que sejam removidas ou que a sessão expire.

O cliente C++ expõe `Client::listen(filter, callback, options)`.
O callback recebe primeiro `SubscriptionAcknowledged` com o filtro aceito,
seguido de eventos tipados como `ToolsListChanged` e `ResourceUpdated`.
A chamada ocupa a conexão HTTP até encerrar. Use uma conexão separada
para outras operações e um `stop_token` para cancelar. A conclusão
normal retorna `SubscriptionEnd::complete`. O cancelamento local retorna
`SubscriptionEnd::stopped`. Uma desconexão sem conclusão gera erro.
Durante a assinatura, o limite de resposta HTTP vale por evento SSE.

### Elicitação via MRTR

Em MCP `2026-07-28`, uma tool pode retornar
`ToolResult::input_required(forms, state)`. Cada `FormElicitation` identifica
o formulário, explica a solicitação e fornece seu JSON Schema. O SDK
mantém o estado da aplicação no servidor e envia um identificador opaco.
A retomada valida a identidade, o método, o alvo, os argumentos e os
metadados de aplicação originais. O contexto de tracing pode mudar
entre rodadas.
Cada identificador expira após cinco minutos e é consumido antes de
invocar o handler com todas as respostas. O servidor mantém até 128
identificadores ativos e limita o estado serializado de cada rodada.
Respostas parciais retornam apenas os formulários pendentes.

Antes de servir, use `Server::set_input_continuation_limits` para
ajustar capacidade, TTL e orçamentos por continuação e agregado.
Os padrões são 1 MiB por estado e 128 MiB agregados, incluindo as
respostas parciais retidas. Os limites medem valores serializados e
campos de correlação. A configuração também aceita limites opcionais
de inputs por rodada e rodadas por operação. Reenviar respostas
parciais para o mesmo identificador conserva a rodada e o prazo originais.
As solicitações de input mantidas por uma Task usam os limites do
armazenamento de Tasks.

Prompts e recursos podem retornar `InputRequired` como alternativa ao
resultado final em `InteractiveResult<T>`. Use `interactive_prompt`
para declarar argumentos tipados, ou `add_interactive_prompt` com um
descritor dinâmico. Para leitura, use `add_interactive_resource` ou
`add_interactive_resource_template`. O cliente usa a mesma opção
`OnElicitation` em `get_prompt`, `read_resource` e chamadas de tools.

O handler retomado recebe `RequestContext::request_state` e
`RequestContext::input_responses`. A biblioteca valida o envelope de cada
resposta. Valide os valores do formulário antes de usá-los na operação.
Formulários servem para dados comuns, como opções ou confirmação. Para
segredos e credenciais, o protocolo requer elicitação por URL.

No cliente, forneça `CallOptions::on_elicitation` ou
`mcp::call_args::OnElicitation` para apresentar o formulário e recolher
uma decisão de aceitar, recusar ou cancelar. O cliente anuncia suporte
a formulário e repete a chamada com um novo ID e o estado recebido.
São permitidas até dez rodadas por padrão. O callback pertence à aplicação,
que fornece a interface de interação. O handler pode retornar
um resultado alternativo na revisão `2025-11-25`.
[MRTR](https://modelcontextprotocol.io/specification/2026-07-28/basic/patterns/mrtr)
e [Elicitação](https://modelcontextprotocol.io/specification/2026-07-28/client/elicitation).

Para elicitação por URL, inclua uma `UrlElicitation` em
`InputRequired::urls`. O cliente habilita esse modo com `OnUrlElicitation`,
cujo callback retorna somente aceitar, recusar ou cancelar. O SDK valida
a URL HTTPS e entrega o endereço completo à aplicação, sem fazer
requisição ou abrir o navegador. Antes de navegar, a aplicação deve
mostrar o endereço completo, identificar o servidor e obter consentimento
explícito. A página externa deve confirmar que seu usuário é o mesmo que
iniciou a operação MCP. O handler deve verificar a conclusão externa antes
de prosseguir. O aceite confirma apenas o consentimento para navegação.
[Regras de segurança da elicitação por URL](https://modelcontextprotocol.io/specification/2026-07-28/client/elicitation#safe-url-handling).

### Resources de MCP Apps

Inclua `<mcp/apps.hpp>` ou use `import mcp`. Use
`mcp::apps::add_resource` para publicar HTML fornecido pela aplicação
em uma URI `ui://`, com o MIME da extensão e scopes de leitura.
A aplicação pode fornecer uma string HTML ou um `mcp::apps::ResourceRenderer`
que recebe o contexto de cada leitura autorizada. Nos dois casos,
a metadata do descritor acompanha a resposta.
`mcp::apps::read_resource` lê HTML e metadados e permite limitar os bytes
decodificados. CSP, permissões e apresentação são aplicadas pelo host.
Registre a extensão com `server.register_extension(std::string(mcp::apps::extension_id))`
e associe a tool ao resource com o modificador
`mcp::apps::ToolUi{.resource_uri = "ui://example/panel"}`.
No cliente, anuncie `mcp::apps::client_extensions()` com
`set_client_extensions` e leia a associação com `mcp::apps::read_tool_ui`.
Clientes sem a extensão recebem o catálogo sem associações de UI e podem
chamar as tools visíveis ao modelo para obter o resultado comum, incluindo
texto e conteúdo estruturado. Use scopes para controlar acesso.
[Exemplo interativo com o host de referência](examples/mcp_apps/README.md) ·
[Referência fixada de MCP Apps](docs/SOURCES.md#mcp-apps).

### Conteúdo multimodal

`ImageContent::from_bytes`, `AudioContent::from_bytes` e
`BlobResourceContents::from_bytes` recebem bytes do formato já produzido
pela aplicação, como PNG ou WAV. `encoded_size()` mede o campo Base64
sem o envelope JSON. `decode_bytes(max_bytes)` rejeita Base64 inválido
com `std::invalid_argument` e verifica o limite do resultado antes de
alocar, lançando `std::length_error` se necessário.
[RFC 4648](https://www.rfc-editor.org/rfc/rfc4648.html#section-4).

Uma tool tipada pode retornar `MultimodalResult<T>`, com `T` como tipo
de saída do contrato. O schema descreve `T` e o cliente tipado continua
a recebê-lo como `value`. Os blocos de conteúdo permanecem na resposta:

```cpp
return mcp::multimodal_result(view_metadata)
    .text("Isometric view")
    .image(png_bytes, "image/png");
```

Para compor vários blocos de uma vez, use `mcp::result` com
`mcp::Structured` e os tipos de conteúdo existentes.

```cpp
return mcp::result(
    mcp::Structured{view_metadata},
    mcp::TextContent{"Isometric and detail views"},
    mcp::ImageContent::from_bytes(png_bytes, "image/png"),
    mcp::ImageContent::from_bytes(detail_png_bytes, "image/png"));
```

Os blocos mantêm a ordem dos argumentos. `from_bytes` aceita spans
e contêineres contíguos de `std::byte` e produz conteúdo com ownership
próprio. O resultado pode sobreviver aos buffers usados na construção.

No cliente, `result.content_at(index)` projeta o bloco de uma chamada
tipada. A ordem e o JSON original continuam disponíveis em `response`.
Para resources, `client.read_resource_typed(uri, ...)` devolve os itens
tipados em `contents` e preserva o JSON recebido em `response`.
Para Prompts, `client.get_prompt_typed(name, arguments, ...)` preserva
o papel e a ordem de cada mensagem. Se o conteúdo de uma mensagem for
desconhecido, o campo tipado fica vazio e o JSON permanece em `response`.
Para respostas dinâmicas, `decode_content(block)` converte um bloco JSON em
`Content`, e `decode_resource_contents(item)` converte a entrada de
`resources/read` em `ResourceContents`. Tipos de bloco desconhecidos
retornam `std::nullopt`, mantendo o JSON original disponível. Blocos
conhecidos malformados lançam `std::invalid_argument`. Use
`decode_bytes(max_bytes)` para obter os bytes com um limite de alocação.

Para uma tool dinâmica, use
`ToolResult::from_content(blocks, structured, version)`.
Na revisão de 2025, a forma tipada inclui um bloco de texto com o valor
estruturado serializado. A aplicação continua responsável por gerar ou
interpretar o formato de mídia.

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
  descriptors. On Windows, pass distinct byte-mode named pipe `HANDLE`s
  opened with `FILE_FLAG_OVERLAPPED` on the SDK side. The application
  owns the pipe handles and the child process. After timeout or cancellation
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
auto refresh = mcp::ToolDefinition::contextual(
    "refresh", mcp::arguments().schema(),
    [&](const mcp::RequestContext&, const mcp::Json&) {
        catalog.refresh();
        return mcp::ToolResult::text("Ready");
    });
refresh.description("Refresh the catalog");
server.add_task_tool(std::move(refresh),
    [&](mcp::TaskHandle task, const mcp::RequestContext&, const mcp::Json&) {
        catalog.refresh_async([task] {
            (void)task.complete(mcp::ToolResult::text("Ready"));
        });
    });
```

Here the application starts a refresh with `catalog.refresh_async` and
invokes the callback when that refresh finishes. The
starter must copy any arguments it needs after returning. The caller can
pass client capabilities such as elicitation through
`Client::set_request_capabilities`. Use `call_with_tasks` when prepared to
handle both a complete result and a task handle. When registering a
`ToolDefinition` with a `Server::TaskStarter`, the definition's handler supplies the
immediate fallback for callers without the extension, including legacy peers.
The definition's required scopes also apply to subsequent Task operations.
If the tool advertises an output schema, successful structured results from
both paths must satisfy it. The SDK checks for the presence of
`structuredContent`. The application validates its value against the schema.
The built-in store checks explicit tool TTLs at registration and again at
creation. Custom storage providers apply their own TTL policy. See the
[support matrix and transport limits](docs/STATUS.md).

For a dynamic definition without an output schema, call
`tool.output_schema(schema)` before registration. The builder accepts an
object, owns its value and supports chaining on named or temporary tools.
An existing schema supplied by the constructor, inferred from a return type
or assigned by the builder cannot be replaced. The
[external approval example](examples/external_approval/README.md) applies
the same contract to a Task tool and its immediate fallback.

Para armazenamento externo, implemente `TaskStorage` e registre a
instância com `Server::enable_task_storage(storage)`. A criação devolve
um `TaskHandle` construído com o `TaskExecution` do provedor. O handle
continua disponível para conclusão externa, cancelamento cooperativo e
troca de input. O SDK fornece a representação de um resultado MCP
completo ao chamar `TaskExecution::complete`.

Use `TaskHandle::request_input(FormElicitation{...})`, ou os tipos
`UrlElicitation`, `RootsRequest` e `SamplingRequest`, para publicar
inputs no formato MCP. No armazenamento em memória, uma resposta
inválida para uma chave pendente rejeita o lote inteiro. Respostas
parciais válidas mantêm as outras solicitações pendentes, e chaves
desconhecidas ou já atendidas são ignoradas.

No cliente, passe um snapshot de `get_task()` para
`answer_task_inputs(snapshot, modifiers...)`. Use os callbacks
`OnElicitation`, `OnUrlElicitation`, `OnRoots` e `OnSampling` para
responder aos tipos pendentes. O cliente valida o conjunto antes de
enviar um único `tasks/update`. A aplicação escolhe quando consultar a
Task e deve deduplicar os inputs que já apresentou. Para enviar apenas
algumas respostas, use `update_task`.

O provedor deve aplicar propriedade e scopes em operações por ID, além
de implementar TTL, cancelamento, sincronização e consumo de respostas
uma única vez. Use `valid_task_input_response(request, response)` para
reutilizar a validação dos inputs padrão. As chamadas podem ocorrer em paralelo. `TaskStore`
continua sendo o armazenamento em memória incluído no SDK.

Tools may declare a top-level capability with
`ToolDefinition::require_client_capability()` or
`mcp::tool_args::RequireClientCapability`. MCP 2026-07-28 rejects a missing
declaration before invoking the tool.

For form elicitation, the SDK checks accepted content against required
fields, types, lengths, numeric bounds and enum choices before sending
or resuming the request. Applications can still apply domain validation
and validate string formats such as email addresses.

The MCP 2026-07-28 compatibility path supports `roots/list` inside MRTR.
Use `InputRequired::roots` on the server and `mcp::call_args::OnRoots` on
the client. The host chooses which directories to disclose. The SDK validates
file URIs without opening or authorizing filesystem paths. Roots is deprecated
in this revision.

For modern sampling, the server includes a `SamplingRequest` in
`InputRequired::sampling`. The client handles it with
`mcp::call_args::OnSampling`, whose callback receives the request key and
JSON parameters and returns a sampling result. The application controls
approval and model execution. Tool use and context inclusion require
explicit callback options. Sampling is deprecated in MCP 2026-07-28.

On MCP 2025-11-25 stdio, install `LegacyInputHandlers` with
`Client::set_legacy_input_handlers()` before connecting. The client
advertises the installed form elicitation, roots and sampling handlers
and answers server requests while waiting for the original RPC result.
On the stdio server, set a positive `StdioOptions::legacy_input_timeout`
and enable the built-in worker pool with `max_concurrent_requests`.
Tools can then return `InputRequired` for a legacy client that advertised
the relevant capabilities. The server waits up to the configured timeout
for each reverse request and resumes the tool after validating the reply.
On the legacy HTTP server, `HttpOptions::legacy_input_timeout` similarly
opts in to reverse requests on the tool's POST SSE stream. Configure the
host's HTTP workers to service response POSTs while streams are open.
`max_legacy_input_streams` bounds concurrent input streams per session.
For the legacy C++ HTTP client, install the same handlers and construct
`HttpClientTransport` with a connection factory. The client uses a fresh
connection with the same endpoint and credentials for each reverse-response
POST. This handles requests on the original POST stream. Set
`HttpClientOptions::legacy_input_get_stream` to also open a separate GET
stream for the duration of a call. Callbacks can run on the listener
thread and must not re-enter the same client.

When a legacy POST SSE stream drops after delivering an event ID, the
client can resume via GET and `Last-Event-ID` after the advertised
`retry` interval. `max_legacy_stream_reconnects` defaults to two. The
original POST is sent once, and the call deadline still applies.

Configure o store em memória com `TaskStoreOptions` ou com
`task_store_args::Capacity` e `task_store_args::Ttl`. A capacidade e o
TTL padrão mantêm os mesmos valores do construtor posicional.
`MaxResultBytes` limita cada resultado a 8 MiB e `MaxStoredBytes` limita
a 64 MiB o total de payloads JSON, incluindo respostas de input e erros.
Os limites medem o tamanho serializado, incluindo Base64. Handles retidos
continuam contando para o orçamento enquanto mantiverem seus payloads.
`MaxInputRequests` admite 64 identificadores distintos por Task.
Transições que excedem um limite são rejeitadas e a Task permanece no
estado anterior. `take_response` devolve ao orçamento os bytes da resposta
consumida. O identificador emitido continua registrado para preservar
a correlação e impedir seu reaproveitamento na mesma Task.

`TaskHandle::complete_with_status` e `TypedTaskHandle::complete_with_status`
devolvem `TaskCompletionStatus`. O store em memória distingue
`completed`, `inactive` (estado terminal, expirado ou store fechado),
`invalid_result`, `result_limit` e `storage_limit`. Se a tool anuncia
`outputSchema`, o handle rejeita uma conclusão de sucesso sem
`structuredContent` com `invalid_result` antes de chamar o provedor.
O mesmo handle admite uma nova tentativa enquanto a Task estiver ativa. Um resultado de
tool com `isError` ainda é uma conclusão. Para solicitar novos inputs,
use `request_input`. Cada rejeição preserva o estado anterior.
Provedores externos com a interface booleana retornam `provider_rejected`
quando recusam a conclusão. `complete` continua devolvendo `bool`.
Exceções de codecs ou do provedor podem propagar ao chamador.

For a synchronous MRTR phase before task creation, use
`Server::add_interactive_task_tool` or pass an input stage as the last
argument to `add_task_tool<Contract>`. The typed stage receives
`const RequestContext&` and `const Contract::Input&` after decoding.
For a no-argument contract, the stage receives only the context.
Return `InputRequired` to collect input before allocating a Task, or
`std::nullopt` to start it.
The starter can read the final round from `RequestContext::input_responses`.
Copy any data needed by the worker before returning from the starter.

Use `Server::add_task_tool<Contract>(starter, fallback)` for a typed
tool. The starter receives `TypedTaskHandle<Contract::Output>`, the request
context and the decoded `Contract::Input` by value. A contract with void
input omits that argument. Input decoding happens before the task is
allocated. The handle can be retained and completed with
`complete(output)`, or `complete()` for a void output.
`complete(std::expected<Output, E>)` uses the same `tool_error_traits<E>`
as a synchronous tool. An error completes the Task with a tool error result.
Use `fail(code, message)` for a Task-level failure. For a non-void output,
`complete(MultimodalResult<Output>)` preserves the content blocks alongside
the typed value. The optional
fallback is a synchronous implementation of the same contract and applies
the usual result encoding for the client's protocol revision.

On the client, `call_with_tasks<Contract>` returns a variant containing
either an immediate `TypedCallResult<Output>` or a `RemoteTask` with an
ID. Pass the ID to `get_task<Contract>` to obtain a snapshot. It preserves
the original task response for status, input requests, and task errors.
A completed successful tool call also provides a decoded result. A
completed tool-level error raises `CallError::Kind::tool`, as in a
synchronous call. The caller controls when to poll.
[Tasks extension, 2026-07-28](https://modelcontextprotocol.github.io/ext-tasks/specification/2026-07-28/tasks.html).

- O [baseline de conformidade oficial](tests/conformance/README.md) cobre as
  duas revisões, nos papéis de cliente e servidor.

- The module and cxx_execute examples have been verified with Clang.
  See the [validation report](docs/VALIDATION.md) for toolchain details.
- The SDK pins nlohmann/json 3.12.0 and cpp-httplib 0.65.0. Consumers
  exchanging these types across the SDK boundary need compatible versions
  and feature macros.

See the [design](docs/DESIGN.md), [performance results](docs/PERFORMANCE.md),
and [third-party notices](NOTICE.md) for more detail.
