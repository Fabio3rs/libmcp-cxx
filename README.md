# libmcp-cxx

**A static-first, type-safe Model Context Protocol SDK for modern C++.**

O SDK oferece servidor e cliente MCP em C++23. Contratos C++ geram schemas e
codecs a partir dos mesmos descritores. O cliente pode usar contratos
compartilhados ou descobrir tools remotas e chamá-las dinamicamente. Os
transportes incluem stdio e Streamable HTTP, com o módulo `mcp` opcional.

A API e a ABI ainda estão em desenvolvimento. O [design](docs/DESIGN.md)
descreve o subconjunto de protocolo implementado, e o
[relatório de validação](docs/VALIDATION.md) registra as configurações
executadas. O [guia de distribuição](docs/PACKAGING.md) cobre CMake, pkg-config,
Conan e a verificação dos arquivos CPack.

## Começar em poucos comandos

Requisitos: compilador com biblioteca padrão C++23 e `std::move_only_function`,
CMake 3.24+ e ferramenta de build. Python 3 é usado apenas nas verificações
de desenvolvimento. GCC e Clang foram usados na validação. O CMake reutiliza dependências disponíveis localmente.
Quando precisa baixar os headers, verifica seus hashes SHA-256.

```sh
cmake -S . -B build/local -DCMAKE_BUILD_TYPE=Release -DMCP_ENABLE_HTTP=ON
cmake --build build/local --parallel 2
ctest --test-dir build/local --output-on-failure
```

Com Ninja instalado também há presets `stdio`, `http` e `shared`:

```sh
cmake --preset http
cmake --build --preset http --parallel 2
ctest --preset http
```

O gerador de múltiplas configurações do Visual Studio exige `--config Release`
no build e `-C Release` no CTest; os binários ficam em `Release/`.
O suporte de Windows/macOS está preparado no build, mas não foi executado nesta
entrega. A validação disponível é Linux x86_64.

Para repetir também a instalação, relocação e consumo externo:

```sh
python3 scripts/verify.py --http
python3 scripts/verify.py --http --shared
```

Se o módulo Python `jsonschema` estiver disponível, esse script verifica os
schemas e respostas com um validador independente Draft 2020-12. A ausência desse
módulo não impede compilar ou executar o SDK; o script informa o teste opcional
ignorado. Não há instalação automática de pacotes nesse script.

## O que comparar nos protótipos

| Protótipo | Arquivo principal | O que demonstra |
| --- | --- | --- |
| Argumentos nomeados | `examples/tools.hpp`, tool `sum` | Tipos explícitos no descritor, callback C++ comum, schema e conversão automáticos |
| Entrada e saída por structs | `examples/tools.hpp`, tool `search` | Membros registrados por ponteiros, defaults, optional e saída estruturada |
| Tipo semântico customizado | `examples/tools.hpp`, `Percent` | Um codec fornece schema, leitura e escrita com faixa de 0 a 100 |
| Acesso direto ao JSON | `examples/tools.hpp`, tool `echo` | A aplicação controla o schema e a validação manualmente |
| Callback com ownership | `examples/tools.hpp`, `count_calls` | Captura de `unique_ptr` com `std::move_only_function` |
| Transporte stdio | `examples/typed_stdio.cpp` | Executável filho com JSON-RPC delimitado por linhas |
| HTTP embarcado | `examples/http_server.cpp` | Montagem de `/mcp` em um `httplib::Server` do consumidor |
| Instalação/consumo | `examples/consumer/` | `find_package` e alvos exportados |
| C++ como script | `examples/cxx_execute_server.cpp` | Consumidor independente usando o pacote `mcp-stdio` |

### 1. Tool com argumentos nomeados

```cpp
#include <mcp/stdio.hpp>
#include <cstdint>

int main() {
    mcp::Server server{"example", "0.1.0"};
    server.tool("sum", "Soma dois inteiros de 32 bits",
        mcp::args("a", "b"),
        [](std::int32_t a, std::int32_t b) {
            return static_cast<std::int64_t>(a) + b;
        });
    return mcp::run_stdio(server);
}
```

Os nomes são explícitos. `server.tool` infere os tipos da assinatura do
callback. Use `add_tool` com `mcp::arguments(mcp::arg<T>(...))` para
lambdas genéricas, overloads ambíguos ou argumentos com metadados adicionais.
O registro monta e guarda os schemas. A chamada converte todos os argumentos
antes de executar o callback. A soma usa resultado de 64 bits para evitar
overflow na operação do exemplo. O retorno escalar aparece como objeto:

```json
{
  "content": [{"type": "text", "text": "{\"value\":42}"}],
  "structuredContent": {"value": 42},
  "isError": false
}
```

### 2. Tool por struct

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

// Uma função SearchResult search(const SearchArgs&) pode ser registrada assim:
server.add_tool<SearchArgs>("search", "Busca no catálogo", search);
```

O exemplo completo define também os campos públicos de `SearchResult`. O membro
`internal_note` fica fora dos metadados e não aparece no schema nem no JSON.
Não é necessário um codec para membros que não são expostos.

Os nomes continuam explícitos. C++23 permite inferir os tipos dos membros e do
retorno, mas este protótipo não descobre automaticamente o nome de todo membro de
uma struct ou o nome original dos parâmetros de uma lambda.

### Optional, ausência e default

| Declaração | Ausente no JSON | `null` no JSON |
| --- | --- | --- |
| `field<int>(...)` via membro ou `arg<int>` | Erro | Erro |
| Tipo `optional<int>` | Erro | `nullopt` |
| Tipo `optional<int>` + `.omittable()` | `nullopt` | `nullopt` |
| Tipo `int` + `.default_value(10)` | `10` | Erro |
| Tipo `optional<int>` + default `10` | `10` | `nullopt` |
| Tipo `mcp::presence<int>` | `is_missing()` | `is_null()` |
| Tipo `mcp::presence<int>` + `.require_presence()` | Erro | `is_null()` |

Na primeira coluna, o descritor de membro tem a forma real
`field<&Tipo::membro>("nome")`; seu tipo é inferido do ponteiro.
Um default do inicializador da struct só é aplicado como política de entrada se
for declarado no descritor. O atributo JSON Schema `default` sozinho não executa
nenhuma transformação em validadores externos.

Em um descritor de `std::optional<T>` com `.omittable()`, ausência e null
explícito se tornam o mesmo `nullopt`. Use `mcp::presence<T>` quando a
aplicação precisar distinguir os dois estados. Um valor concreto pode ser
consultado com `has_value()` e acessado com `value()`.

### 3. Tipos customizados

`mcp::codec<Percent>` possui três funções:

```cpp
static mcp::Json schema();
static Percent decode(const mcp::Json&, const std::string& path);
static mcp::Json encode(const Percent&);
```

O exemplo valida faixa tanto na entrada quanto na saída. Esse é o ponto de
extensão para identificadores, datas, enums ou caminhos validados pela aplicação.
O autor de um codec deve manter as três funções coerentes. Não existe um
validador universal de JSON Schema arbitrário embutido nesta versão.

## Rodar os exemplos

| Exemplo | O que exercita |
| --- | --- |
| [Servidor stdio mínimo](examples/minimal_stdio.cpp) | Função livre, argumentos inferidos e erro de domínio com `ToolError`. |
| [Servidor stdio tipado](examples/typed_stdio.cpp) | Structs refletidas, codec customizado e tool com estado, definidos em [tools.hpp](examples/tools.hpp). |
| [Servidor HTTP](examples/http_server.cpp) | MCP montado em `/mcp` no mesmo host que atende `/health`. |
| [Cliente stdio](examples/stdio_client.cpp) | Chamada tipada e binding. Use `--dynamic` para descoberta e chamada sem contrato C++ local. |
| [Cliente HTTP](examples/http_client.cpp) | Chamada tipada por Streamable HTTP e encerramento da sessão. |
| [Consumidor CMake de módulo](examples/consumer/module.cpp) | `import mcp;` a partir do pacote instalado. |
| [Servidor via cxx_execute](examples/cxx_execute_module_server.cpp) | Script C++23 executável com `import mcp;` e descoberta via pkg-config. |

`mcp_schema_demo` imprime as cinco definições de tools, incluindo inputSchema e
outputSchema gerados. Esse executável é um utilitário de inspeção.

```sh
./build/local/mcp_schema_demo
./build/local/mcp_minimal_stdio
./build/local/mcp_typed_stdio
./build/local/mcp_http_server 8080
```

O executável stdio espera um cliente MCP. Um fluxo manual mínimo pode ser salvo
em um arquivo e redirecionado para stdin, com **uma mensagem por linha**:

```jsonl
{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"manual","version":"1"}}}
{"jsonrpc":"2.0","method":"notifications/initialized"}
{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"sum","arguments":{"a":20,"b":22}}}
```

O exemplo HTTP escuta em `127.0.0.1`. Com argumento `0` ele escolhe uma porta
livre e informa `MCP_HTTP_PORT=...` em stderr. O caminho é `/mcp`. Para testar
o cliente C++ contra esse servidor, rode `./build/local/mcp_http_client_demo 8080`
em outro terminal. O teste
`tests/http_smoke.py` é também um cliente HTTP pequeno e executável que mostra o
handshake, os cabeçalhos e o uso de sessões.

Para montagem em um servidor já existente:

```cpp
auto core = std::make_shared<mcp::Server>("embedded", "0.1.0");
demo::register_tools(*core); // função dos exemplos; substitua pelos seus registros
httplib::Server http;
mcp::HttpTransport transport{core};
transport.mount(http, "/mcp");
http.listen("127.0.0.1", 8080);
```

Os handlers mantêm o core e o estado do transporte vivos por `shared_ptr`.
É possível acrescentar outras rotas do host. O adaptador não inicia a thread de
escuta nem altera opções globais de I/O do processo.

## Consumo como biblioteca

```sh
cmake --install build/local --prefix "$PWD/install"
cmake -S examples/consumer -B build/consumer \
  -DCMAKE_PREFIX_PATH="$PWD/install" -DCONSUMER_WITH_HTTP=ON
cmake --build build/consumer
```

```cmake
find_package(mcp_cpp 0.1 CONFIG REQUIRED COMPONENTS stdio)
target_link_libraries(meu_servidor PRIVATE mcp::stdio)
```

Alvos: `mcp::core`, `mcp::stdio`, `mcp::http`. Para `import mcp;`, use `mcp::module` com `MCP_ENABLE_MODULES=ON`. Os dois transportes usam o mesmo
core; o alvo HTTP só existe quando `MCP_ENABLE_HTTP=ON`. O pacote instalado
carrega as dependências dos componentes pedidos.

Pacotes pkg-config: `mcp-core`, `mcp-stdio`, `mcp-http`. A localização real de
`lib/pkgconfig` pode variar conforme `GNUInstallDirs`. Consulte
`docs/PACKAGING.md` para CMake como subdiretório/submódulo, dependências já
definidas pelo host, Conan 2, CPack e cxx_execute.

## Limites deste protótipo

- Implementa `initialize`, `notifications/initialized`, `ping`, `tools/list`
  e `tools/call` para a revisão **2025-11-25**.
- O servidor HTTP retorna JSON e usa sessões com expiração e DELETE. O cliente
  também recebe SSE finito no POST. Streams permanentes por GET e retomada
  ainda estão fora do escopo do transporte síncrono.
- O host pode fornecer `std::stop_token` aos callbacks. Os transportes atuais
  processam chamadas sincronamente e não conectam notificações de cancelamento
  a esse token. Tasks, sampling, elicitation, resources e prompts ficam fora
  das operações implementadas.
- O registro é congelado ao começar a atender. A política padrão serializa os
  callbacks de cada tool. `ToolExecution::Concurrent` permite sobreposição
  quando o callback for thread-safe.
- Schemas recursivos usam `$defs` e `$ref`. A metadata pode ser escrita
  manualmente ou gerada por uma ferramenta opcional. Um frontend de AST do
  Clang ainda não faz parte do SDK.
- `import mcp;` e o exemplo cxx_execute foram validados com Clang em C++23.
  Consulte a [validação](docs/VALIDATION.md) para os resultados de GCC e as
  versões do launcher testadas.
- `nlohmann/json` **3.12.0** e `cpp-httplib` **0.20.1** estão fixados neste
  experimento. Ambos atravessam a API pública; host e biblioteca precisam usar
  versões e configurações de macros compatíveis. O build verifica as versões.
- A receita Conan é local; nenhum pacote/repositório foi publicado. A licença do
  projeto definitivo e o nome final ainda precisam ser definidos. As licenças
  MIT acompanham os headers baixados nas instalações do SDK.

Mais detalhes: `docs/DESIGN.md`, `docs/PACKAGING.md`, `docs/VALIDATION.md`,
`docs/SOURCES.md`.
