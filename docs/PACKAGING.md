# Empacotamento e consumo

Este protótipo usa CMake 3.24 ou superior e C++23. O nome provisório do pacote é
`mcp_cpp`, versão `0.1.0`; os nomes públicos dos alvos são `mcp::core`,
`mcp::stdio` e, quando habilitado, `mcp::http`.

Os tipos de Tasks são exportados pelos headers e por `import mcp;`. O store
mantém os dados em memória e só é criado quando a aplicação o configura.
A geração de IDs usa BCrypt no Windows e a fonte de aleatoriedade do sistema
nas plataformas POSIX suportadas. O adaptador de workers stdio pertence a `mcp::stdio`. O core inclui
a interface e a implementação do store em uma unidade de tradução separada.
Essa escolha mantém a configuração atual de Conan, pkg-config e CMake. A ABI
experimental mudou com as opções stdio e o contexto de requisição. Recompile
os consumidores e os módulos junto com esta revisão.

## Metadados do servidor e ABI

`mcp::Client` ganhou membros privados para `server_info()`,
`instructions()` e `ClientMetadata`; `mcp::ClientInfo` ganhou o campo
opcional `icons` e `mcp::ServerMetadata` ganhou `meta` e
`server_info_publication`. Os layouts mudaram:
recompile o core, os transportes, os módulos e os consumidores juntos.
`Icon` e `IconTheme` passaram de `<mcp/tool.hpp>` para `<mcp/protocol.hpp>`,
que `tool.hpp` continua incluindo; o nome qualificado não mudou.
`ServerMetadata`, `ServerMetadataModifier`, `ServerInfoPublication`,
`server_args`, `ServerInfo` e `ServerInfoView` estão em `<mcp/server.hpp>` ou
`<mcp/protocol.hpp>`; `ClientMetadata`, `ClientMetadataModifier` e
`client_args` estão em `<mcp/client.hpp>`. Todos são exportados por
`import mcp;`. A implementação compartilhada das views fica em
`src/implementation_info.cpp`, parte de `mcp::core`; Conan, pkg-config e o
módulo não mudaram de dependências.

O cliente passou a rejeitar resultados de `initialize` cujo `serverInfo`
tenha `title`, `description`, `websiteUrl` ou `icons` com tipo inválido, e
resultados de `server/discover` com `instructions` inválido, `_meta` que não
seja objeto ou `serverInfo` malformado, e resultados de `initialize` com
`_meta` que não seja objeto. Antes esses campos eram ignorados.

## Migração de Session na alpha.3

O layout de `mcp::Session` mudou. Recompile o core, os transportes,
os módulos e todos os consumidores juntos. O número de versão base dos
pacotes continua `0.1.0`.

O campo mutável `session.legacy_client_capabilities` foi substituído por
`session.legacy_client`, que pode estar vazio antes do handshake. Para
acesso direto, verifique o ponteiro antes de consultar
`session.legacy_client->capabilities` ou `session.legacy_client->info`.
Ambos são somente leitura. Para mudar o anúncio, inicie uma nova sessão.
Nos handlers, prefira `ctx.capabilities()` e `ctx.client()`. Os ponteiros
`ctx.client_capabilities` e `ctx.client_info` continuam disponíveis.
`ClientInfo`, `ClientInfoView` e `ClientCapabilitiesView` estão em
`<mcp/protocol.hpp>` e em `import mcp;` e usam `mcp::core`.

## Compilar com CMake

O CMake procura nlohmann/json 3.12.0 e cpp-httplib 0.65.0 no ambiente.
Use `MCP_FETCH_DEPENDENCIES=OFF` para exigir dependências locais em um build
sem rede. Para compilar ambos os transportes:

```sh
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DMCP_ENABLE_HTTP=ON
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure
```

O gerador Ninja é opcional: omita `-G Ninja` para usar o gerador padrão do seu
ambiente. Também há presets `stdio`, `http` e `shared` para Ninja:

```sh
cmake --preset http
cmake --build --preset http
ctest --preset http
```

`MCP_BUILD_SHARED=ON` gera bibliotecas compartilhadas. O valor padrão acompanha
`BUILD_SHARED_LIBS` quando o projeto consumidor o definiu; o SDK não altera essa
variável global. Os símbolos exportados usam macros separadas para cada
componente. RPATH relativo é configurado nos sistemas Unix quando o consumidor
não forneceu `CMAKE_INSTALL_RPATH`.

## Ordem de descoberta das dependências

A resolução de cada dependência segue esta ordem:

1. Alvo canônico já criado pelo projeto pai:
   `nlohmann_json::nlohmann_json` ou `httplib::httplib`.
2. Diretório local explicitamente indicado por `MCP_JSON_SOURCE_DIR` ou
   `MCP_HTTPLIB_SOURCE_DIR`. Um projeto com CMake é incluído por
   `add_subdirectory`; um diretório de headers recebe um alvo importado.
3. `find_package` com a configuração instalada, respeitando
   `CMAKE_PREFIX_PATH` e os caminhos de descoberta do CMake.
4. `pkg-config` com os módulos `nlohmann_json` e `cpp-httplib`.
5. `FetchContent` com SHA-256 fixo para os headers e, quando a instalação
   está habilitada, suas licenças. O fallback é habilitado por padrão e
   controlado por `MCP_FETCH_DEPENDENCIES`.

Se todas as alternativas permitidas falharem, o configure termina com uma
mensagem explícita. O SDK usa os caminhos de descoberta do CMake e guarda
os downloads na árvore de build.
`PATH` localiza executáveis como CMake e pkg-config; a descoberta de bibliotecas
usa os alvos e caminhos acima.

As versões são fixadas em nlohmann/json **3.12.0** e cpp-httplib **0.65.0**.
JSON aparece na API pública e o servidor HTTP é alocado pelo consumidor. Por
isso, SDK e consumidor precisam usar versões compatíveis na fronteira binária;
os headers do protótipo verificam explicitamente essas versões. As macros de
configuração de cpp-httplib também precisam coincidir. Consumir os alvos CMake
exportados propaga os includes e as definições do backend selecionado.

### Submódulo ou subdiretório

```cmake
# No projeto consumidor:
add_subdirectory(external/json EXCLUDE_FROM_ALL)
add_subdirectory(external/cpp-httplib EXCLUDE_FROM_ALL)

set(MCP_ENABLE_HTTP ON CACHE BOOL "" FORCE)
set(MCP_FETCH_DEPENDENCIES OFF CACHE BOOL "" FORCE)
add_subdirectory(external/mcp-cpp-prototypes EXCLUDE_FROM_ALL)

target_link_libraries(meu_servidor PRIVATE mcp::http)
```

Alternativamente, forneça `MCP_JSON_SOURCE_DIR` e `MCP_HTTPLIB_SOURCE_DIR`.
Os alvos preexistentes têm prioridade, evitando adicionar a mesma dependência
duas vezes. Quando incluído por outro projeto, testes, exemplos e instalação do
SDK ficam desabilitados por padrão. Todas essas opções podem ser habilitadas
explicitamente pelo consumidor.

Os exports instalados usam pequenos alvos internos de dependência para preservar
essa separação mesmo quando os alvos do projeto pai são alvos locais, e não
importados. Esses alvos internos não fazem parte da API pública do SDK.

O consumidor externo em `examples/consumer` também pode usar uma cópia
local do SDK, inclusive um submodule. O projeto pai cria os alvos canônicos
de dependências antes de chamar `add_subdirectory`.

```sh
cmake -S examples/consumer -B build/embedded \
  -DCONSUMER_MCP_SOURCE=/caminho/para/submodule/libmcp-cxx \
  -DCONSUMER_WITH_HTTP=ON -DMCP_FETCH_DEPENDENCIES=OFF
cmake --build build/embedded
build/embedded/mcp_consumer
```

Use `CONSUMER_DEPENDENCY_HEADERS` para apontar para a raiz comum dos
headers quando o host já os fornece por alvos `INTERFACE`. Sem esse
parâmetro, o exemplo resolve os pacotes do host por CMake ou pkg-config.
`scripts/verify.py --subproject` exercita a mesma montagem. O CI inclui
esse teste na configuração Linux com HTTP.

## Instalar e consumir com CMake

```sh
cmake --install build --prefix "$PWD/_stage"

cmake -S examples/consumer -B build-consumer -G Ninja \
  -DCMAKE_PREFIX_PATH="$PWD/_stage" \
  -DCONSUMER_WITH_HTTP=ON
cmake --build build-consumer --parallel 2
./build-consumer/mcp_consumer
```

No projeto que usa a instalação:

```cmake
find_package(mcp_cpp 0.1 CONFIG REQUIRED COMPONENTS stdio)
target_link_libraries(meu_servidor PRIVATE mcp::stdio)
```

Use `COMPONENTS http` para importar o adaptador HTTP, ou `COMPONENTS stdio http`
para os dois. `core` é sempre importado como dependência dos transportes. Uma
chamada sem componentes importa apenas `mcp::core`. Os exports separados evitam
exigir cpp-httplib de um consumidor que pediu somente stdio. Solicitar `http`
de uma instalação construída sem esse componente produz erro de configuração.

O pacote de desenvolvimento instala os headers, bibliotecas, configurações
CMake e arquivos `.pc`. Exemplos são executáveis de demonstração construídos na
árvore de build. Quando a compilação usou os headers incluídos no arquivo de
fontes, esses headers são instalados sob `include/mcp_cpp/vendor`, com includes
propagados pelos alvos. Quando usou pacotes externos, a configuração instalada
localiza esses pacotes externos.

Os arquivos instalados foram preparados para permitir mover o prefixo. A versão
`0.1` tem API e ABI experimentais; a configuração aceita compatibilidade dentro
da mesma versão menor. Estabilidade binária de versões futuras ainda não é um
compromisso deste protótipo.

## pkg-config e cxx_execute

Há três módulos independentes: `mcp-core`, `mcp-stdio` e `mcp-http`.

```sh
export PKG_CONFIG_PATH="$PWD/_stage/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
pkg-config --cflags --libs --static mcp-stdio

c++ -std=c++23 examples/consumer/main.cpp -o consumer \
  $(pkg-config --cflags --libs --static mcp-stdio)
./consumer
```

`lib` pode variar conforme `CMAKE_INSTALL_LIBDIR`, por exemplo em instalações
multiarch. `Requires` preserva as dependências públicas; `Libs.private` inclui os
flags de sistema necessários ao link estático. As definições de importação das
bibliotecas compartilhadas também aparecem nos `Cflags`.

Para a integração existente do cxx_execute com pkg-config:

```sh
cxx_execute --static --package=mcp-stdio examples/consumer/main.cpp
```

O consumo por pkg-config foi compilado e executado com o compilador diretamente.
O comando acima usa os headers instalados. A integração via `import mcp;`
está documentada na seção de módulos.

## Conan 2

A receita contém componentes `core`, `stdio` e `http`, as opções `shared`,
`fPIC`, `with_http` e `with_http_mtls`, e um `test_package` que usa a
instalação resultante.
Conan usa os pacotes de dependências do seu próprio grafo; o build dessa receita
desabilita headers incluídos no arquivo de fontes e o fallback FetchContent.

```sh
conan profile detect  # apenas se ainda não houver um perfil apropriado
conan create . -s compiler.cppstd=23 -o '&:with_http=True' --build=missing
```

Para mTLS, habilite também `with_http_mtls`. O componente `mcp::http`
propaga o backend OpenSSL do cpp-httplib e as dependências de SSL e Crypto.

```sh
conan create . -s compiler.cppstd=23 -o '&:with_http=True' \
  -o '&:with_http_mtls=True' --build=missing
```

O suporte de HTTP é opcional:

```sh
conan create . -s compiler.cppstd=23 -o '&:with_http=False' --build=missing
```

Uma aplicação consumidora pode usar `CMakeDeps` e `CMakeToolchain` e continuar
usando `find_package(mcp_cpp CONFIG REQUIRED COMPONENTS stdio)` e `mcp::stdio`.
Os nomes de alvos correspondem aos da instalação CMake direta.

Em Linux com GCC 14.2, o `test_package` passou nas configurações stdio,
HTTP e HTTP com mTLS. Foram usados nlohmann_json 3.12.0, cpp-httplib 0.65.0
e, na configuração mTLS, OpenSSL 3.6.5 do ConanCenter. O consumidor mTLS
verifica as definições do target e instancia o listener TLS. O teste
de loopback também foi compilado contra o pacote Conan instalado.

O job Linux de mTLS verifica as bibliotecas estáticas e compartilhadas.
Para reproduzir a variante compartilhada com consumidores externos CMake e
pkg-config, incluindo os pacotes relocados dos arquivos TGZ e ZIP:

```sh
python scripts/verify.py --http --mtls --shared \
  --build-dir build/verify-mtls-shared --archives-dir build/verify-mtls-shared/packages
```

O consumidor exige as definições de OpenSSL exportadas pelo pacote e usa a
API pública mTLS e o transporte OAuth. Para verificar a variante estática,
use outro diretório de build e omita `--shared`.

## Consumidor Qt

O [exemplo Qt](../examples/qt_consumer) consome o SDK instalado e usa
`QThreadPool` como executor de um cliente HTTP. A conclusão tipada volta
à thread da aplicação por `QMetaObject::invokeMethod` com conexão em fila.
A fixture abre um listener temporário em loopback e encerra o cliente e o
pool ao terminar. Para compilar, use Qt 6.4 ou posterior e aponte
`CMAKE_PREFIX_PATH` para a instalação MCP e, se necessário, para o Qt.

```sh
cmake -S examples/qt_consumer -B build/qt-consumer -DCMAKE_PREFIX_PATH=/path/to/mcp
cmake --build build/qt-consumer
ctest --test-dir build/qt-consumer --output-on-failure
```

O job Linux de bibliotecas compartilhadas executa esse consumidor contra
o pacote instalado pelo CI. O job Windows Qt usa compilador, Qt e runtime
do mesmo ambiente MSYS2 UCRT64. A matriz WinLibs via LLVMUP continua como
validação separada do SDK. [MSYS2 no CI](https://www.msys2.org/docs/ci/) ·
[Pacote Qt para UCRT64](https://packages.msys2.org/packages/mingw-w64-ucrt-x86_64-qt6-base).

## MSVC

O job `windows-msvc` usa Visual Studio 2026 x64 para compilar o SDK
compartilhado com stdio e HTTP, executar os testes e verificar consumidores
das instalações relocadas e dos arquivos TGZ e ZIP. O verificador propaga
o gerador, a plataforma e o toolset do build para os consumidores.

```powershell
cmake -S . -B build/ci-msvc -G "Visual Studio 18 2026" -A x64 -DMCP_ENABLE_HTTP=ON -DMCP_BUILD_SHARED=ON
python scripts/verify.py --http --shared --build-dir build/ci-msvc --archives-dir build/ci-msvc/packages
```

[Gerador Visual Studio 18 no CMake](https://cmake.org/cmake/help/latest/generator/Visual%20Studio%2018%202026.html).

As DLLs exportam a interface C++ de cada componente. A compilação com
MSVC pode emitir C4251 para membros de classes exportadas, como
`std::shared_ptr` em `ToolResult` e JSON em `CallError`. Um consumidor
compartilhado precisa usar um toolchain e uma configuração de ABI
compatíveis, incluindo a STL, o runtime C++, o modo de debug dos
iteradores e a versão e configuração do nlohmann/json. O layout
das classes exportadas faz parte da ABI dessa build.
[Diagnóstico C4251 da Microsoft](https://learn.microsoft.com/en-us/cpp/error-messages/compiler-warnings/compiler-warning-level-1-c4251?view=msvc-160).

## CPack e verificação

O CI extrai os pacotes de fontes TGZ e ZIP, confere o manifesto e compila
o SDK com HTTP habilitado em cada árvore extraída. As dependências já
resolvidas pelo build do CI podem ser reaproveitadas sem novos downloads.

Para gerar arquivos binários a partir do build instalado:

```sh
cpack --config build/CPackConfig.cmake -G TGZ
cpack --config build/CPackConfig.cmake -G ZIP
```

Use `scripts/verify.py --archives-dir DIR` para gerar os dois formatos,
extrair cada pacote e compilar e executar consumidores externos por CMake e
pkg-config onde disponível. O CI usa esse caminho antes de coletar os
artefatos binários. Os pacotes validados ficam em `DIR`; os diretórios
extraídos e os builds de consumidores ficam em `--build-dir`.
O verificador reutiliza as opções de ABI e de runtime do cache CMake ao
compilar os consumidores, inclusive o consumidor direto por pkg-config.
Com `--http`, esse consumidor também usa `mcp-http`.
Se o cache em `--build-dir` tiver `MCP_ENABLE_MODULES` habilitado, o
verificador também compila e executa o consumidor de `import mcp;`
na instalação relocada, nos pacotes extraídos e, com `--subproject`,
na montagem em um projeto pai.

O CPack também recebe configuração de pacote de fontes. Builds, prefixos de
staging, arquivos compactados, presets locais gerados e caches Python são
excluídos dessa configuração.
No CI Linux, os arquivos de fontes TGZ e ZIP passam pela conferência do
manifesto após extração. Cada árvore extraída também passa por um build
Release com stdio, HTTP e os testes nativos, com o download de dependências
desabilitado. O arquivo de fontes inclui o servidor e o asset HTML do
[exemplo MCP Apps](../examples/mcp_apps/README.md).

A validação de empacotamento incluiu:

- Configuração e compilação das três bibliotecas estáticas.
- Instalação em um prefixo e movimentação física para outro diretório.
- Compilação e execução de um consumidor externo usando a instalação movida.
- Compilação e execução de consumidor por `pkg-config --static`.
- Reuso de alvos canônicos de um projeto pai, incluindo alvos locais, com
  geração de exports habilitada.
- Falha explícita de configure quando a dependência está ausente e todos os
  fallbacks estão desabilitados.
- Criação de pacote Conan e execução do `test_package` com dependências reais.

Os resultados adicionais de build e protocolo estão em `VALIDATION.md`.

## Publicação futura

Consulte as [notas da primeira distribuição experimental](RELEASE.md)
para os perfis de consumo, evidências e verificações antes da publicação.

O SDK experimental é distribuído sob a [licença MIT](../LICENSE). A
instalação CMake inclui a licença do SDK em `share/licenses/mcp_cpp`.
As dependências mantêm suas licenças e seus avisos próprios.

Receitas vcpkg, pacotes DEB/RPM, interfaces de módulos C++20, manifests para
cxx_execute e publicação automatizada em registries ficam fora deste arquivo.
A estrutura atual fornece os componentes e os pontos de instalação necessários
para experimentar essas próximas etapas sem acoplar o protocolo ao transporte.

## Interoperabilidade com o SDK Python

Python, o SDK oficial e o Hypothesis são dependências de desenvolvimento
para os testes de interoperabilidade. O build e o consumo das bibliotecas
C++ funcionam sem Python.

Com o SDK oficial e o Hypothesis já instalados no `.venv` nas versões de
`tests/requirements-sdk.txt`, execute a matriz de stdio e HTTP assim. O
arquivo fixa por SHA-256 os wheels das dependências diretas e transitivas
para Linux x86_64 e CPython 3.12.

```sh
.venv/bin/python -m pip install --require-hashes --only-binary=:all: -r tests/requirements-sdk.txt
.venv/bin/python -m pip check
```

O Dependabot propõe atualizações das GitHub Actions em PRs semanais.
Para o lock Python, use um PR dedicado. Selecione as versões diretas
que precisam mudar e revise as alterações transitivas no diff do lock.
Baixe os wheels para Linux x86_64 com CPython 3.12 e calcule os hashes
com `python -m pip hash`. Se a versão de `mcp` mudar, atualize também
`SDK_VERSION` em `tests/python_sdk.py`. Antes de mesclar, valide a
instalação com hashes e `pip check` em um ambiente limpo e rode a
matriz de stdio e HTTP usando esse ambiente.

```sh
cmake --preset http -DMCP_TEST_PYTHON_SDK=ON -DPython3_EXECUTABLE="$PWD/.venv/bin/python"
cmake --build --preset http
ctest --preset http -L python_sdk
```

O CI também roda a verificação de instalação relocada via CMake e
pkg-config, gera arquivos CPack e valida a receita Conan 2 com e sem HTTP.
O preset `stdio` exercita somente stdio. O CI roda uma configuração Clang
Debug com ASan e UBSan. O perfil Hypothesis pode ser escolhido no disparo
manual do workflow ou via `MCP_PYTHON_TEST_PROFILE` no ambiente do CTest.

| Perfil | Casos gerados por propriedade e transporte | Reprodução |
| --- | ---: | --- |
| `quick` | 100 | Determinístico, sem banco de exemplos |
| `normal` | 1.000 | Banco local do Hypothesis |
| `extended` | 10.000 | Banco local do Hypothesis |
| `release` | 10.000 | Banco local do Hypothesis |

Casos explícitos de fronteira são executados além da contagem da tabela.
Use `--seed` ao chamar `tests/python_sdk.py` diretamente para fixar a
sequência sem consultar o banco. A falha inclui o contraexemplo reduzido
e o blob de reprodução do Hypothesis. Os testes de matriz inicializam
uma sessão própria. Os casos gerados compartilham uma segunda sessão. Os testes negociam MCP 2025-11-25,
consultam os schemas publicados, validam presença e limites e usam Hypothesis
para gerar chamadas com valores fora do contrato e strings Unicode.

## Módulo C++ `mcp`

Configure a biblioteca com `-DMCP_ENABLE_MODULES=ON` para disponibilizar
`import mcp;`. A opção requer CMake 3.28 ou mais recente, um gerador com
suporte a módulos (por exemplo, Ninja) e um compilador C++23 com
escaneamento de dependências de módulos. A instalação inclui a interface
do módulo para o CMake compilar no ambiente do consumidor.

```cmake
cmake_minimum_required(VERSION 3.28)
project(example LANGUAGES CXX)

find_package(mcp_cpp CONFIG REQUIRED COMPONENTS module)
add_executable(example main.cpp)
target_link_libraries(example PRIVATE mcp::module)
```

```cpp
import mcp;

int main() {
    mcp::Server server{"example", "1.0.0"};
}
```

O módulo expõe servidor, cliente, codecs, reflexão, argumentos e stdio.
HTTP é um componente separado acessível por `<mcp/http.hpp>`.
`mcp::module` linka stdio e core. Em projetos que definem uma versão mínima
do CMake anterior a 3.28, habilite `CXX_SCAN_FOR_MODULES` nos targets que
contêm `import mcp;`. O prefixo instala a interface fonte para recompilação
com um toolchain e uma ABI compatíveis com as bibliotecas instaladas.

No Linux, o teste de importação passou com Clang 23.1.2 no build estático
e Clang 18 no compartilhado. O teste especializa `mcp::codec<T>` após
`import mcp;`, usa Reader/Writer, gera o schema e verifica o JSON na saída.
Com GCC 14, o build do teste de importação falhou durante a instanciação
de tipos do nlohmann/json. Para GCC 14, use os headers convencionais.

Quando o build inclui módulos, `mcp-stdio.pc` anuncia o módulo e o caminho
relocável da interface. O launcher recompila a interface a partir dessa
metadata e usa as bibliotecas stdio e core do pacote para o link. O objeto
da interface compilado pelo CMake fica no alvo `mcp::module`, separado
das bibliotecas anunciadas pelo pkg-config.

O fluxo recomendado instala os arquivos em `~/.local` ou em outro prefixo
do usuário e permite usar `import std;` e `import mcp;` no mesmo script.
Siga a [instalação user-local](../README.md#user-local-installation-linux-no-root-required)
para configurar Clang e libc++, registrar o prefixo nas buscas do ambiente
e verificar o pacote com o launcher e o SDK oficial Python.

O arquivo `mcp-stdio.pc` usa caminhos relativos ao próprio pacote e
declara `Requires: mcp-core`. Com bibliotecas estáticas,
`pkg-config --static --libs mcp-stdio` inclui as dependências privadas
necessárias no link. O launcher descobre a interface pelo mesmo arquivo
pkg-config, e o CMake exporta o componente `mcp::module` para consumidores
convencionais. Ambos recompilam a interface para o compilador e a ABI do
consumidor.

### Símbolos em bibliotecas compartilhadas

Os builds compartilhados usam visibilidade oculta por padrão quando o
toolchain oferece esse recurso. As declarações com `MCP_CORE_API`,
`MCP_STDIO_API` e `MCP_HTTP_API` são marcadas para exportação, incluindo os
tipos de exceção que podem atravessar a fronteira entre aplicação e SDK.
Algumas instanciações da biblioteca padrão continuam visíveis. Os
consumidores continuam sujeitos à compatibilidade de compilador,
biblioteca padrão e dependências exigida pela ABI C++ da biblioteca.

No Native Lab, `nm -D --defined-only` em GCC 13 Release contou 280 → 71
símbolos definidos no core, 70 → 12 no stdio e 845 → 170 no HTTP. O
comparador interno de schemas deixou de aparecer na tabela dinâmica.

### Toolchains do CI

O job de módulos no Linux instala o pacote oficial completo
`llvmorg-23.1.2` via LLVMUP e usa `clang-scan-deps` da mesma distribuição.
O job compila e testa a interface com libstdc++ e libc++ em builds
separados. Cada build testa a interface a partir de um pacote instalado.
O job de Windows usa o CMake do runner para resolver as dependências e o bundle
WinLibs x64 com GCC, MinGW-w64 e UCRT, seguindo a configuração do workflow
do etl2md-mcp. O job de macOS ARM64 usa GCC 14 com libstdc++.
Os jobs de Windows e macOS incluem testes C++ e
smoke tests de processo, além da validação de consumidores dos pacotes
compartilhados extraídos. A matriz do SDK oficial Python roda no Linux.
O verificador lê o gerador e o compilador do build do SDK para configurar
os consumidores, inclusive os que usam um pacote extraído.
Os pacotes MinGW usam a runtime do toolchain; a validação no Windows
mantém as DLLs do WinLibs no caminho do carregador.
Com MinGW e GCC, o CMake gera uma cópia de `httplib.h` com as tabelas
de métodos e de trailers proibidos em `static constexpr std::array`
de `std::string_view`. O CMake ordena os nomes do header original
para busca binária. A comparação distingue maiúsculas e minúsculas
nos métodos e ignora essa diferença nos trailers. As tabelas dispensam
alocações e destrutores por thread. O ajuste só se
aplica ao header avulso com o SHA-256 fixado para 0.65.0, obtido por
FetchContent ou fornecido por `MCP_HTTPLIB_SOURCE_DIR`. A instalação
inclui a mesma cópia usada na compilação. Use esse header também no host.
Targets externos, pacotes de sistema e dependências do Conan permanecem
sob controle do fornecedor e podem precisar do mesmo ajuste.

O componente HTTP usa o mínimo Windows 10 exigido pelo cpp-httplib 0.65.0.
O componente HTTP propaga `WIN32_LEAN_AND_MEAN`, `NOMINMAX`,
`_WIN32_WINNT` e `WINVER` via CMake, Conan e pkg-config. Isso permite
incluir `windows.h` antes do Winsock 2. Inclua explicitamente os headers
Windows adicionais de que o consumidor precisar. O padrão para as duas
macros de versão é `0x0A00`.
Para selecionar uma versão superior, configure o pacote com
`-DMCP_HTTP_WINDOWS_TARGET=0x0A01` no CMake ou
`-o 'mcp-cpp/*:http_windows_target=0x0A01'` no Conan. Os consumidores
CMake herdam o valor do pacote. Com pkg-config, use
`--define-variable=windows_target=0x0A01` para selecionar outro valor.
Use o mecanismo do pacote em vez de adicionar definições duplicadas
para as duas macros. O componente stdio continua independente.
[LLVMUP no GitHub Actions](https://github.com/Fabio3rs/llvmup#github-actions) ·
[Workflow Windows do etl2md-mcp](https://github.com/Fabio3rs/etl2md-mcp/blob/master/.github/workflows/windows-build.yml)
