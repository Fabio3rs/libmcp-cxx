# Validação executada

## Metadados de cliente e servidor, instruções e contrato de schemas

Executado localmente em Linux x86-64 (Ryzen 9 5900X), sobre `b927ae5`, com
dependências locais e `MCP_FETCH_DEPENDENCIES=OFF`. A baseline `b927ae5`
passou 111/111 no preset `stdio` antes da alteração.

| Configuração | Resultado |
| --- | --- |
| Preset `stdio`, GCC 14 Debug | 118/118, incluindo `protocol_schema_contract` e o smoke do exemplo mínimo |
| Preset `http`, GCC 13.3 | 140/140 |
| Clang 23.1.2 Release, módulos e bibliotecas compartilhadas | 119/119, incluindo `module_import` |
| Clang 23.1.2, ASan e UBSan, HTTP | 140/140 |
| Clang 23.1.2, TSan, HTTP | 140/140 |
| `scripts/verify.py --offline --http --shared --python-sdk`, Clang 23.1.2 | 147/147, sete testes do SDK Python 2.3.0, `schema_contract.py`, instalação relocada, consumidores CMake e pkg-config. O SDK Python leu `instructions` e `serverInfo.title` dos exemplos tipados em `initialize` e `server/discover`, por stdio e HTTP |
| Runner oficial 0.2.0-alpha.12, fixture GCC 14 Release | Quatro baselines, gates adicionais e nove cenários de Tasks confirmados; permanecem os dois avisos e os dois checks ignorados do baseline de 2026-07-28 e as extensões OAuth não pontuadas |
| `tests/typescript_sdk.mjs` com o SDK TypeScript 1.32.2 | Interoperabilidade aprovada nos dois papéis |

Os seis casos novos de [`protocol_metadata_tests.cpp`](../tests/protocol_metadata_tests.cpp)
cobrem as duas revisões: instruções em Markdown literal, campos ausentes,
string vazia, array vazio de ícones, ordem e repetição de modificadores,
modificadores move-only e da aplicação, exceção em modificador, configuração
inválida, imutabilidade após `seal()` e após o primeiro dispatch (inclusive
com `while_serving`), ausência de instruções em chamadas e catálogos, cliente
com e sem `serverInfo`, rejeição de tipos inválidos, nova tentativa de
descoberta e fallback para `initialize`. Também cobrem o `clientInfo`
completo anunciado pelo cliente e lido pelos handlers do servidor, inclusive
no fallback e nos requests modernos seguintes, o `_meta` da aplicação em
`initialize` e `server/discover`, a rejeição de chaves reservadas, o modo
`discovery_only` e a rejeição de `_meta` que não seja objeto no `initialize`.
Com a cópia do título removida de `client_implementation`, o caso
`client_info_configuration` falhou. Sob ASan/UBSan e TSan, esses casos,
os casos existentes de `clientInfo`, descoberta e fallback, o contrato e os
smoke tests passaram dez repetições consecutivas.

O [contrato independente](../tests/conformance/README.md#contrato-independente-das-mensagens)
validou 32 mensagens capturadas com `jsonschema` 4.26.0 (Draft 2020-12),
inclusive o cenário 2026-07-28 com `serverInfo` só na descoberta. Dos 95
caminhos declarados nos cinco contratos, 91 foram observados e quatro não se
aplicam (`_meta` e `progressToken` do `initialize`, `progressToken` e
`logLevel` da descoberta); não há lacunas adiadas. A leitura fez 32
verificações: as APIs tipadas expuseram cada campo modelado e o cliente
rejeitou cada campo com tipo trocado.

Para confirmar que o verificador detecta as lacunas, o mesmo fixture,
adaptado sem a API nova, foi compilado contra `b927ae5`. O resultado falhou
com 32 caminhos não classificados (`instructions` nas duas revisões e os
campos opcionais de `serverInfo` em `InitializeResult`, `DiscoverResult` e
`CallToolResult`) e 29 falhas de leitura, entre elas a aceitação de
`instructions` e de campos de `serverInfo` com tipo inválido.

```sh
cmake --preset stdio && cmake --build --preset stdio --parallel 2
ctest --preset stdio --no-tests=error
MCP_REQUIRE_JSONSCHEMA=1 python3 tests/conformance/protocol_contract.py \
  build/stdio/mcp_protocol_contract_fixture
```

As medições de custo estão em
[PERFORMANCE](PERFORMANCE.md#server-metadata). MSVC, WinLibs e macOS não
foram executados nesta rodada; a validação hospedada depende dos workflows.

## Aprovação externa, inicialização e schemas da alpha.4

O MCP Native Lab executou o CTest em Linux x86-64 com dependências
locais e `MCP_FETCH_DEPENDENCIES=OFF`. O GCC 14.2 Debug passou 111/111
testes em stdio e 140/140 com HTTP, incluindo sete de interoperabilidade
Python. O Clang 23.1.2 Release passou 112/112 com módulos e bibliotecas
compartilhadas. `scripts/verify.py --offline --shared` também verificou
schemas, instalação relocada, CMake, módulos e pkg-config. Um consumidor
externo compilado contra o core relocado registrou `on_initialized` e uma
tool com `output_schema()`, fez o handshake e consultou o resultado.

O [exemplo de aprovação externa](../examples/external_approval/README.md)
testou o fallback nas duas revisões, aprovação, recusa, fila cheia,
cancelamento, expiração, conclusão duplicada e encerramento.
`protocol.output_schema_builder` verificou as duas projeções e a proteção
de contratos já definidos. `protocol.dynamic_task_definition` usou o
builder e verificou a exigência de estrutura na conclusão da Task.

Os testes de inicialização cobriram a mudança para `ready`, rejeições de
identidade, notificação duplicada, isolamento entre sessões, exceções,
acesso ao registry e ausência de evento moderno. Em HTTP, uma segunda
requisição na mesma sessão terminou durante o callback. Em stdio e HTTP,
uma notificação com `_meta` inválido deixou a sessão aguardando uma válida.
As duas revisões rejeitaram dados de apresentação malformados. O teste
`protocol.url_elicitation` confirmou a recusa integral de uma rodada mista
no legado e o uso de ambos os modos no fluxo moderno.

`protocol.task_lifecycle` pausou a criação no provedor e cancelou
separadamente a requisição e a Task. Nos dois casos, o starter não executou
e o registro terminou cancelado. O teste também disputou cancelamento e
conclusão por uma cópia do handle e verificou o estado terminal. Esse
cenário, `protocol.stdio_client_context` e `http_initialized_observer`
passaram 30 vezes consecutivas com TSan.

O filtro abaixo passou três vezes nos 20 cenários com ASan e UBSan e em
uma build separada com TSan. As duas builds habilitaram exemplos e HTTP.

```sh
ctest --test-dir build/context-asan --repeat until-fail:3 --output-on-failure \
  -R 'protocol\.(tasks|task_lifecycle|task_store_budget|typed_task_input_stage|custom_task_storage|client_views|legacy_client_info|url_elicitation|stdio_legacy_server_input|legacy_input_callbacks|context_notifications)|client_context|initialized_observer|output_schema_builder|dynamic_task_definition|external_approval|http_server_response_budget|protocol.request_observer'
```

O CTest com `-L fuzz` passou nos três alvos de libFuzzer com ASan e UBSan,
com 2.000 execuções por alvo. O benchmark de alocação `--context 5` em
Release confirmou zero alocações nas cópias de sessão da fixture e nas
consultas de nome, versão e capabilities, inclusive com 64 KiB por objeto.

O runner 0.2.0-alpha.12 confirmou os quatro baselines, as verificações
adicionais de schema e roteamento e os nove cenários de Tasks. Permanecem
os dois avisos e os dois checks ignorados do baseline de 2026-07-28. A
interoperabilidade com TypeScript 1.32.2 passou nos dois papéis.

## RequestContext da alpha.3

No Linux x86-64, a regressão `protocol.legacy_client_info` falhou sobre
`a68b163` ao consultar o ponteiro público após o handshake. Com a correção,
o handler recebe `codex-mcp-client` e `0.172.0`. Os testes cobrem rejeição,
duplicação, dados extras, prompts, resources, a ausência de dados em chamadas
modernas consecutivas, o snapshot no início de uma Task e a validade das
cópias após destruir a sessão. `protocol.stdio_client_context` sobrepõe
duas chamadas com executor do host. `http_client_context` intercala dois
clientes legados e um moderno na mesma conexão de cliente HTTP.

O MCP Native Lab executou a matriz com headers locais fixados e
`MCP_FETCH_DEPENDENCIES=OFF`. Os resultados do CTest foram os seguintes.

| Configuração | Resultado |
| --- | --- |
| GCC 14.2 Debug, preset stdio | 107/107 |
| GCC 14.2 Debug, preset http com `MCP_TEST_PYTHON_SDK=ON` | 135/135, incluindo sete testes de interoperabilidade Python |
| Clang 23.1.2 Release, stdio compartilhado com módulos | 108/108 |
| Clang 23.1.2 Debug, HTTP com ASan e UBSan | 8/8 em três repetições |
| Clang 23.1.2 Debug, HTTP com TSan em build separada | 8/8 em três repetições |

O recorte dos sanitizers usou `-fno-omit-frame-pointer`,
`-fno-sanitize-recover=all` e `-fsanitize=address,undefined` ou
`-fsanitize=thread`. Para repetir nas respectivas árvores de build, use
o mesmo filtro do CTest.

```sh
ctest --test-dir build/context-asan --repeat until-fail:3 --output-on-failure \
  -R 'client_context|client_views|legacy_client_info|dynamic_task_definition|context_notifications|stdio_progress|http_incremental_progress'
```

Com `MCP_ENABLE_MODULES=ON`, `scripts/verify.py --offline --shared`
validou contratos de schema, instalação relocada, CMake, módulos e
pkg-config. Um consumidor adicional via pkg-config usou uma
`ToolDefinition::contextual` para ler o nome e reter o snapshot nas duas
revisões. O [runner fixado](../tests/conformance/README.md) 0.2.0-alpha.12
confirmou os quatro baselines, os gates de schema e roteamento e os nove
cenários de Tasks. O baseline moderno conserva dois avisos de MRTR no
servidor e dois checks de cabeçalhos ignorados no cliente. O SDK TypeScript
1.32.2 passou nos dois papéis. As [medições de cópia](PERFORMANCE.md#requestcontext-and-legacy-session-copies)
incluem tempo, throughput e alocações.

## Encerramento de threads HTTP no WinLibs

Na [tentativa 1 do run 49034269600](https://github.com/Fabio3rs/libmcp-cxx/actions/runs/49034269600/attempts/1),
`http_incremental_progress` terminou com `0xc0000374`. No dump x64,
`tls_callback` chamou `run_dtor_list` e o destrutor de
`std::set<std::string>` (RVA `0xe0ea0` no executável desse job).
A falha ocorreu ao liberar um nó (retorno em `0xe0ee6`). O conjunto
tinha dez elementos e ponteiros inconsistentes. A tabela de métodos de
`httplib::Server::builtin_methods()` corresponde ao tipo, tamanho e
armazenamento observados. O dump não identifica a escrita que alterou
a memória.

Na VM Windows, o CTest reproduziu `0xc0000374` no executável do job
após 286 sucessos. Com o heap de depuração do CDB x64, o mesmo binário
parou em cinco de cinco execuções no RVA `0xe0eaf`, ainda no destrutor.
A instrução leu por meio de `rbx`, carregado do campo raiz do conjunto
com o padrão de memória liberada `feeefeeefeeefeee`. Isso explica por
que a falha pode aparecer em pontos diferentes da destruição da árvore.

Três breakpoints no binário original e na DLL do WinLibs 16.2.0 r3
confirmaram a ordem para o mesmo endereço de objeto.

1. `httplib::Server::builtin_methods()` registrou o destrutor via
   `__cxa_thread_atexit` (EXE + `0x7ff75`, objeto em RDX).
2. `emutls_destroy` chamou `free` (`libgcc_s_seh-1.dll` + `0x1d54e`,
   objeto em RAX, base da alocação em RCX).
3. `run_dtor_list` invocou o destrutor (EXE + `0xe0ea0`, objeto em RCX).
   Os 48 bytes já continham o padrão de memória liberada.

Para repetir a investigação, execute na pasta da build com as DLLs do
WinLibs no PATH e o CDB do Windows SDK disponível.

```powershell
ctest -R '^http_incremental_progress$' --repeat until-fail:500 --output-on-failure
cdb -y . -c "sxe av; sxe 0xc0000374; g; .lastevent; r rbx; kn 12; q" .\mcp_http_session_tests.exe incremental_progress
```

Na primeira versão do ajuste, com contêineres `static const`, as cinco
execuções x64 no CDB terminaram com
código zero. O CTest passou 100 vezes em sequência tanto em x64 quanto
em i686 com WinLibs 16.2.0. Em x64 também passaram cinco grupos
paralelos de 100 repetições e uma rodada de `sse` no CDB. O MSVC 2022
x64 com `/fsanitize=address /bigobj` passou 30 repetições. O GCC do
WinLibs instalado na VM não forneceu as bibliotecas de ASan, UBSan ou
TSan. Em i686 foi necessário colocar as DLLs da
toolchain ao lado do executável para evitar o erro de carregamento
`0xc0000139` com DLLs de sistema. O consumidor HTTP x64 compilou e
executou após a relocação da instalação.

No Native Lab com Wine, o executável do job passou dez vezes sem
reproduzir a falha. A build compartilhada com WinLibs 16.2.0 UCRT x64
e os contêineres `static const` passou 100 execuções de `incremental_progress`
e duas rodadas de `sse`. A inspeção com `nm` confirmou que os símbolos
`__emutls_v` das duas tabelas desapareceram do executável e da DLL HTTP.
No Linux com GCC 14, passaram os 123 testes e dez repetições do caso.
Com Clang 18, ASan/UBSan e TSan passaram, em builds separadas, por
30 repetições cada e uma rodada de `sse` por build.

Na versão com arrays ordenados, as configurações MinGW com diretório
explícito e FetchContent local geraram headers idênticos. Um teste
dirigido com GCC 14 em C++17 sobre o header gerado verificou a recusa
dos dez métodos reservados em `CustomRoute` e a aceitação de `get`,
`Post` e `REPORT`. Para os 26 trailers proibidos, verificou três
variações de caixa por nome, com e sem prefixo `x-` (156 casos).
O mesmo teste passou com Clang 18 e ASan/UBSan. Na VM WinLibs x64,
passaram cinco grupos paralelos de 100 execuções de `incremental_progress`,
cinco execuções no CDB e uma rodada de `sse` no CDB. O consumidor
HTTP executou com a instalação relocada. No Linux, os 123 testes
passaram com o header original.

## Registro dinâmico de Tasks

No Native Lab, os 123 testes da configuração HTTP com GCC 14 passaram.
O caso `protocol.dynamic_task_definition` verifica o descritor, uma única
submissão por chamada, o fallback legacy mesmo com a extensão presente no
`initialize`, a autorização por scope e a conclusão após rejeição de um
resultado sem conteúdo estruturado. Esse caso, `protocol.custom_task_storage`
e o grupo `tasks` passaram com ASan e UBSan. O teste `module_import` passou
com Clang 23.1.2. A matriz de conformidade das duas revisões correspondeu
ao baseline fixado, incluindo o gate de Tasks.

## Execução independente dos testes de protocolo

O mesmo executável oferece 72 casos independentes em CTest, com nomes
`protocol.<caso>`. O teste agregado `protocol` executa os casos
disponíveis na ordem original. Os grupos existentes continuam
disponíveis. O caso de `std::expected` é marcado como pulado quando a
biblioteca padrão não fornece o recurso.

Exemplo de execução independente:

```sh
ctest --test-dir build/http -R '^protocol\.task_store_budget$' --output-on-failure
```

No Native Lab com GCC 14, passaram os 104 testes da configuração HTTP,
incluindo o agregado e os 71 casos independentes.
Com Clang 18, ASan e UBSan, passaram o agregado e os 70 casos
disponíveis. O caso de `std::expected` foi pulado explicitamente.
O mesmo conjunto passou com TSan. Os pacotes fonte TGZ e ZIP
registraram os 71 casos de protocolo e os 15 de tipagem após
extração e conferência do manifesto. A build HTTP do TGZ, com
exemplos desabilitados e sem baixar dependências, passou os 111
testes CTest.
Na VM Windows, passaram os 119 testes com MSVC 19.44 e exemplos
habilitados e os 111 testes com WinLibs GCC 16.2.0 UCRT e exemplos
desabilitados. Ambas as builds incluíram HTTP.

## Execução independente dos testes de tipagem

O CTest oferece 15 grupos `typing.<caso>` para configuração, reflexão,
codecs, projeções e schemas. O agregado `typing` mantém as 268
verificações. A saída de `--codec-schemas` permaneceu idêntica byte a
byte antes e depois da divisão. O agregado e os 15 grupos passaram com
Clang 23 e libc++, em configuração sem HTTP. Também passaram
com Clang 18, ASan e UBSan.

## Distribuição compartilhada e consumidores

O snapshot de código da consolidação foi verificado sem download de
dependências, com GCC 14 no Native Lab e MSVC 19.44 na VM Windows.
Cada build compartilhada passou os 33 testes CTest. O consumidor
externo executou com o prefixo instalado relocado e com os binários
TGZ e ZIP extraídos em ambos os sistemas. Ele exercitou composição
multimodal e recuperação do caminho de erro com a ABI instalada.
No Linux, passaram também pkg-config, projeto pai com
`add_subdirectory`, validação independente dos schemas e consumidor
Qt 6.4.2 contra o prefixo relocado. O launcher `cxx_execute` compilou
e executou o consumidor stdio por pkg-config. Um consumidor externo
compilou e executou `import mcp;` com o prefixo do módulo relocado,
Clang 23.1.2 e libc++.

Os pacotes de fontes TGZ e ZIP passaram a conferência de
`SHA256SUMS` e os 25 testes CTest por árvore extraída, com HTTP
habilitado e exemplos desabilitados. Conan 2.20.1 com GCC 13
recriou os pacotes stdio, HTTP e HTTP com mTLS em cache isolado
e executou cada `test_package`. A build compartilhada Linux
com OpenSSL 3.0.13 passou o caso focado `http_mtls`.

Na VM, a build WinLibs GCC 16.2.0 UCRT compartilhada passou os 25
testes da configuração sem exemplos. `http_sse_lifecycle` passou
mais cinco execuções consecutivas, com duas rodadas agregadas no
mesmo processo por execução. O crash histórico segue sem recorrência
e sem causa confirmada.

## Composição variadic multimodal

No Native Lab com GCC 14, os 33 testes passaram. A composição
variadic e o builder fluente produziram o mesmo conteúdo e valor
tipado nas duas revisões. Os testes também verificaram duas imagens
com buffers de entrada já destruídos, metadata move-only e
conclusão de uma Task tipada. A importação do módulo passou com
Clang 23 e libc++.

## Adaptador de conclusão para std::expected

No Native Lab com GCC 14 e libstdc++, os 33 testes passaram.
`client_deadlines` exercitou valor tipado, resultado move-only,
rejeição pelo executor e cancelamento via `std::expected`.
O mesmo caso passou com Clang 18, ASan e UBSan sem a feature
`std::expected` da STL. A importação do adaptador passou com
Clang 23 e libc++.

## Caminhos de erros estruturados

No Native Lab com GCC 14, os 33 testes passaram. A regressão de
protocolo confirmou a projeção do caminho do codec em erros da tool
nas duas revisões, em respostas tipadas inválidas e em erros de
domínio. O módulo passou com Clang 23 e libc++. O runner oficial
preservou os quatro baselines e os gates complementares.

## Diagnóstico de conclusão de Tasks

No Native Lab com GCC 14, o caso `tasks` passou 63 verificações e
a suíte HTTP passou os 33 testes. O teste de Tasks passou também com
Clang 18, ASan e UBSan. A regressão distingue os limites individual
e agregado, detecta resultado inválido e Task inativa e mantém
o contrato de provedores booleanos. O módulo passou com Clang 23
e libc++. O runner 0.2.0-alpha.12 preservou os quatro baselines
e aprovou os nove cenários do gate Tasks.

## Unidades de testes de Tasks e MRTR

As duas suítes passaram em unidades de compilação próprias no mesmo
executável de protocolo. No Native Lab com GCC 14, `tasks` passou 58
verificações e `input_continuations` passou 56, incluindo elicitação,
roots, sampling e retomada de prompts e recursos. O agregado ainda
executa os dois domínios. A suíte Linux HTTP passou os 33 testes.
O agregado e os dois casos independentes passaram com Clang 18,
ASan e UBSan.

## Observadores do runtime stdio

O Native Lab com GCC 14 passou os 32 testes CTest. O caso isolado
`runtime_observers` passou 22 verificações cobrindo o dispatcher e
o stdio concorrente. Exercitou descarte no shutdown, cancelamento,
rejeição pelo executor, saturação por bytes e conclusão, inclusive
isolamento de exceções do observador. O caso `stdio_write_failure`
validou que um flush com falha não confirma bytes de resposta.
Os dois casos passaram com Clang 18 e TSan.
A importação do módulo passou com Clang 23 e libc++. O runner oficial
preservou os quatro baselines e os gates complementares.

## Limites de continuações MRTR

O Native Lab com GCC 14 passou os 31 testes CTest. O caso isolado
`input_continuations` passou 28 verificações, incluindo estouro de
orçamento agregado na admissão e em respostas parciais, preservação
das respostas pendentes, limite de inputs e rodadas, consumo único
e recuperação da capacidade após expiração. O mesmo caso passou com
Clang 18, ASan e UBSan. O módulo passou com Clang 23 e libc++.
O runner oficial 0.2.0-alpha.12 manteve os quatro
baselines e os gates complementares, com os dois avisos MRTR conhecidos.

## Publicação, paginação e cache de catálogos

No Native Lab com GCC 14, os casos CTest independentes
`registry_publication`, `catalog_pagination` e `cache_hints` passaram
40, 94 e 8 verificações, respectivamente. O agregado permanece ativo
e a configuração Linux HTTP passou os 30 testes. Os casos independentes
usam o mesmo executável de protocolo e a mesma unidade de compilação.

## Composição pública de modificadores

As regressões das funções `compose_configuration` e `apply_modifiers`
validaram avaliação constante, ordem, retorno obrigatório `void` e
um modificador move-only que só aceita invocação sobre rvalue.
A suíte Linux passou nos 27 testes. A importação do módulo passou
com Clang 23 e libc++. O teste `typing` passou na VM com WinLibs
GCC 16.2.0 UCRT e MSVC 19.44.

O consumidor externo passou a exercitar as duas funções no caminho
stdio. O verificador MSVC compartilhado passou nos 27 testes e compilou
e executou esse consumidor no prefixo relocado e nos pacotes TGZ e ZIP.
O `dumpbin` confirmou `Client::connect`, `run_stdio` e
`HttpTransport::mount` nas três DLLs. O MSVC continuou emitindo C4251
para classes que expõem membros STL ou JSON. [Política de ABI](PACKAGING.md#msvc).

A build Linux compartilhada com GCC 13.3 passou nos 34 testes e
executou o consumidor CMake e pkg-config a partir do prefixo relocado
e dos pacotes TGZ e ZIP. A conformidade oficial preservou os quatro
baselines.

## Resource Templates

O CTest `resource_templates` passou 58 verificações nas duas revisões
no Native Lab. Cobre os operadores escalares de segmento e query,
percent-encoding e UTF-8, parâmetros ausentes ou fora de ordem,
precedência de URI exata, scopes e rejeição de matches ambíguos.
A suíte Linux passou nos 27 testes e o caso focado passou com
ASan/UBSan. No WinLibs GCC 16.2.0 UCRT, o protocolo agregado e o caso
focado passaram. O runner oficial manteve os quatro baselines e os
gates complementares.

## OAuth com provedor independente

O CTest também oferece três casos independentes com fixtures locais,
`http_oauth_metadata_discovery`, `http_oauth_code_flow` e
`http_oauth_client_registration`. Com GCC 14 no Native Lab, os três
passaram junto com `http_session_idle_timeout` e `http_sse_lifecycle`.

No Native Lab, o cliente C++ com OpenSSL 3 completou três execuções
HTTPS com `oidc-provider` 9.16.1 e Node 24.22.2. A fixture validou
discovery, Authorization Code com PKCE S256, Resource Indicators,
reautorização após o desafio de escopo e rejeição do access token
expirado. O provedor rotacionou os tokens e rejeitou o refresh token
consumido. O cliente carregou e removeu a credencial de um arquivo
privado controlado pela aplicação. O teste `http_mtls` também passou.

A emissão de refresh foi habilitada explicitamente na configuração do
provedor. O recurso de loopback serve discovery e usa o estado de
tokens do provedor de teste. A validação da política do resource server
C++ continua coberta pelos testes de sessão HTTP e mTLS.
[Procedimento e dependências fixadas](../tests/oauth_provider/README.md).

## Exemplos de consumidores sintéticos

Os quatro perfis passaram na configuração HTTP com GCC 14 no Native Lab
e com WinLibs GCC 16.2.0 na VM Windows. O perfil de painel de cena abriu um listener
em loopback e exercitou associação MCP Apps, resource HTML, captura de
imagem e notificação pela subscription legacy. Os outros três perfis
também passaram com Clang 18 e HTTP desabilitado. A suíte Linux HTTP
passou nos 26 testes CTest. Os pacotes de fontes TGZ e ZIP incluem os
exemplos e o catálogo externo e passaram na verificação SHA256.
[Perfis e comandos](../examples/representative/README.md).

## Scheduler de deadlines do cliente

A regressão usa um executor que armazena trabalho sem executá-lo.
Verifica a expiração de chamadas na mesma thread, o cancelamento de um
timer ainda distante, a expiração após a destruição do cliente e a
ausência de conexão tardia. O teste agregado passou três vezes com
Clang 18 e ASan/UBSan e três vezes com TSan no Native Lab. A build com
Clang 23 e libc++ passou o teste de `import mcp;`. A conformidade oficial
manteve os quatro baselines e os gates complementares.

Uma versão intermediária com thread de lifetime estático travou no teste
da DLL WinLibs. Com o scheduler possuído por clientes e operações
pendentes, o teste voltou a encerrar. Repetições do protocolo ainda
expuseram uma falha intermitente no teste de cancelamento de workers
após falha de escrita stdio. Esse caso antecede os testes de deadlines
no executável agregado. Na VM, tanto `client_deadlines` quanto
`stdio_write_failure` passaram dez vezes em execução isolada.
Ao instrumentar o agregado, uma falha confirmou status de saída 3 e
escrita interrompida, porém o callback auxiliar do teste não sinalizou.
O wait do worker podia retornar pelo pedido de stop e destruir o callback
antes que ele fosse chamado. O teste agora sinaliza quando o próprio
worker retorna do wait com o token cancelado, enquanto o leitor
continua esperando esse sinal.

Após o ajuste, o protocolo agregado passou 30 vezes na VM WinLibs
GCC 16.2.0 x64 UCRT. Essa rodada também verificou duas Tasks concorrendo
pelo orçamento de um único resultado, rejeição a um byte do limite
individual e liberação do orçamento após consumir uma resposta.
No Native Lab, os 22 testes CTest passaram. O protocolo passou três
vezes em cada configuração Clang 18, ASan/UBSan e TSan. O runner oficial
manteve os quatro baselines e os gates complementares.

## Repetição HTTP/SSE no Windows

O erro histórico `0xC0000374` ocorreu na execução
[`48964661807`](https://github.com/Fabio3rs/libmcp-cxx/actions/runs/48964661807).
O baseline [`e12623f`](https://github.com/Fabio3rs/libmcp-cxx/actions/runs/48995189797)
passou nos 14 jobs hospedados.

Na VM Windows, a build compartilhada com WinLibs GCC 16.2.0 x64
UCRT passou dez execuções de cada um dos 12 cenários isolados e
20 execuções agregadas com um processo novo a cada chamada. Com o
novo argumento de repetição, `mcp_http_session_tests sse 20` passou
mais 20 rodadas em um único processo. Cada rodada recriou os fixtures
e exercitou abertura, uso e encerramento de listeners e conexões.
No Linux, o Native Lab passou os 16 testes HTTP, incluindo o novo
`http_sse_lifecycle`, que roda duas rodadas agregadas.

O teste não reproduziu a corrupção e a causa original segue
indeterminada. O provedor SSE mantém o stream vivo por ownership
compartilhado. O worker é destruído e aguarda a conclusão antes
dos buffers e do mutex dos quais depende. O callback de desconexão
da versão fixada de cpp-httplib copia o socket por valor. Essas
observações orientam a análise de um futuro dump e não atribuem
uma causa ao crash. O workflow Windows conserva a coleta de dumps
e binários de diagnóstico.

A regressão de correlação stdio reproduziu uma resposta com ID textual
alheio consumindo a única chamada pendente. Após a correção, o teste
compartilhado exercitou as duas revisões em POSIX e Windows. No Native Lab,
passaram os 18 testes ASan/UBSan, 801 verificações de protocolo sob
`strace` e 829 no executável MinGW POSIX sob Wine. A detecção de leaks
foi desativada somente na execução sob `strace`.

A composição de modificadores de registro foi verificada nos catálogos
das duas revisões, incluindo os argumentos inferidos dos Prompts e os
metadados dos resources. No Native Lab, os 18 testes com ASan/UBSan e o
teste de importação com Clang/libc++ passaram. O runner oficial executado
em loopback sob `strace` manteve os quatro baselines.

Após a correção do shutdown stdio por falha de escrita, o Native Lab
executou novamente os 18 testes com ASan e UBSan. O executável Windows
compilado com MinGW POSIX passou 820 verificações sob Wine. A matriz de
conformidade em loopback sob `strace` manteve os quatro baselines e passou
os gates de Tasks, preservação de JSON Schema e cabeçalhos HTTP.

## Matriz local de encerramento

No Native Lab, a configuração HTTP com Clang 18 e ASan/UBSan passou os 18
testes CTest em 21,33 s, incluindo sete testes com o SDK Python e os três
alvos de fuzzing. Uma build compartilhada executou o teste `http_mtls`
com ASan/UBSan. O SDK TypeScript 1.32.2 passou na interoperabilidade HTTP
nos papéis de cliente e servidor em loopback sob `strace`.
[Documentação dos gates](../tests/conformance/README.md).

## Pacotes de fontes e binários

A separação das unidades de cliente e servidor de stdio e MCP Apps
passou nos 20 testes CTest com GCC 14 no Native Lab e com WinLibs
GCC 16.2.0 na VM Windows, respectivamente em builds estática e
compartilhada. No Native Lab, `scripts/verify.py --offline --http --shared`
também compilou e executou os consumidores CMake e pkg-config no prefixo
relocado e nos pacotes binários TGZ e ZIP. Os dois pacotes de fontes
extraídos passaram na conferência de `SHA256SUMS`.

No Native Lab, os pacotes de fontes TGZ e ZIP passaram na conferência de
`SHA256SUMS` depois da extração. Cada árvore compilou com GCC 14, HTTP e
exemplos sem buscar dependências na rede, incluindo `mcp_apps_demo`, e
passou seus oito testes CTest.

O verificador também passou com HTTP e mTLS compartilhados sob `strace` e
com stdio estático e módulos usando Clang 23.1.2 e libc++. Nas duas
configurações, compilou e executou consumidores CMake e pkg-config no
prefixo movido e nos pacotes binários TGZ e ZIP, além de montar a biblioteca
como subprojeto. O teste de importação exercitou o modificador de tool
e a leitura dos metadados de MCP Apps.
[Procedimento de empacotamento](PACKAGING.md#cpack-e-verificação).

A instalação stdio com módulos foi refeita em um prefixo separado no
Native Lab. Fora do diretório de fontes, o `cxx_execute` encontrou
`import mcp` pelo pkg-config, e o teste oficial Python abriu duas sessões e
executou a tool em ambas. O verificador de pacotes estáticos com mTLS também
passou os nove testes e executou consumidores CMake e pkg-config no prefixo
relocado e nos arquivos TGZ e ZIP, sob `strace`. Em um cache isolado
do Conan 2, `conan create` reconstruiu o SDK com GCC 13 nas configurações
stdio, HTTP e HTTP com mTLS. O `test_package` compilou e executou
o consumidor instalado nas três configurações, com dependências já em cache.

## MCP Apps

O Chromium no Native Lab também passou com MCP 2026-07-28 fixado e
TypeScript SDK 2.5.0. O teste adaptou a conexão do `basic-host` fixado
para o cliente moderno, mantendo o AppBridge e o sandbox upstream.
Validou `server/discover`, a capability por requisição, a associação
`ui://`, o MIME e os metadados CSP, a decodificação do PNG no iframe
e a atualização de 68 °F para 212 °F. Um segundo cliente moderno,
sem a capability, recebeu o resultado multimodal sem a associação
com o painel. [Teste reproduzível](../examples/mcp_apps/README.md#verify-mcp-2026-07-28).

No Native Lab, o Chromium abriu o exemplo de temperatura pelo host
`basic-host` de `ext-apps`, com a capability anunciada pelo cliente.
O painel renderizou 68 °F para 20 °C e uma chamada disparada pelo botão
do iframe exibiu 212 °F para 100 °C. O servidor C++ rodou em loopback
sob `strace`. Com o cliente TypeScript sem a capability de Apps, a mesma
tool retornou texto e `structuredContent.value` igual a 68.
[Teste reproduzível com a revisão fixada do host](../examples/mcp_apps/README.md).

## Multiplexação do cliente stdio

Em pipes POSIX nonblocking no Native Lab, o peer respondeu fora de ordem a
duas chamadas na mesma conexão em MCP 2025-11-25 e 2026-07-28. O teste moderno
também verificou a notificação de cancelamento, o descarte da resposta tardia
e a entrega de progresso e resultado à outra chamada. O teste de protocolo
passou cinco vezes com ASan e UBSan e uma vez sob `strace`, com detecção de
leaks desativada somente durante a execução rastreada. O teste de importação
passou com Clang e libc++. O ThreadSanitizer passou com a unidade de teste
compilada em `-O0` após uma falha interna do Clang 18 em `-O1`. A
conformidade HTTP em loopback manteve os quatro baselines. A suíte MinGW
POSIX compartilhada executou 795 verificações sob Wine, incluindo respostas
fora de ordem nas duas revisões usando named pipes Windows com I/O overlapped.
[Testes](../tests/protocol_tests.cpp).

## Prompts

O cliente oficial Python 2.3.0 fez `prompts/list` e `prompts/get` contra
o fixture C++ nas duas revisões por stdio e por HTTP em loopback. A matriz
verificou a capability, argumentos obrigatórios e opcionais, string vazia,
descrições, ordem das mensagens, papéis e um `resource_link`. A configuração
Clang 18 com ASan e UBSan passou nos 18 testes CTest no Native Lab.
O teste de `import mcp;` também passou com Clang 23 e libc++.
[Teste do cliente oficial](../tests/python_sdk.py),
[fixture](../tests/sdk_codec_server.cpp), [testes do dispatcher](../tests/protocol_tests.cpp).

## Baseline para as duas revisões

Em `a8f21ebabc8a4123b18f761726501566e47abb6f`, os nove jobs hospedados
passaram, incluindo as duas configurações Conan, módulos, sanitizers e
pacotes Windows e macOS. [Execução do CI](https://github.com/Fabio3rs/libmcp-cxx/actions/runs/48699919421).

Um build Release limpo com GCC 14.2, HTTP e o SDK Python habilitados passou
nos 15 testes CTest no Native Lab (13,02 s). Sete testes exercitaram o SDK
Python. Os headers locais de nlohmann/json e cpp-httplib conferiram com os
SHA-256 fixados em CMake.

## Testes da implementação de duas revisões

O build Release com GCC 14.2 passou nos 15 testes no Native Lab. As sessões
modernas do SDK Python 2.3.0 fizeram descoberta, listagem e chamada escalar
em stdio, HTTP e uma rota HTTP customizada. As sessões legacy também passaram.
O teste real de HTTP C++ leu uma URI com caracteres não ASCII, criou uma Task,
consultou seu resultado e interrompeu um callback fechando a conexão.

No teste de pipes entre processos, o cliente negociou com um servidor que
ignorou a descoberta e com servidores que responderam à sondagem antes ou
depois da resposta a initialize. O servidor verificou um único initialize e
uma única chamada de ferramenta. Também foram exercitados ping durante o
handshake, rejeição de versão moderna e erro do initialize após o timeout.

Em loopback, o cliente HTTP espelhou string com espaços e UTF-8, string com
sentinela Base64, booleano e inteiro. O servidor rejeitou cabeçalhos ausentes,
divergentes e malformados com HTTP 400/-32020 e o contador do callback
confirmou exatamente três execuções válidas. A listagem excluiu ferramentas
com nomes de cabeçalho duplicados ou anotações em composição de schema.
O teste HTTP também exigiu -32020 para uma versão de protocolo duplicada.
A execução final dos 15 testes passou no Native Lab em 24,39 segundos.

No dispatcher, os testes cobrem registros adicionados após a primeira chamada,
campos reservados de metadata, resultados tipados com arrays, mapas, variantes,
strings, booleanos, floating-point, inteiros e null, erro de versão,
fallback de descoberta e um trabalho que recebe input externo. A regressão
stdio verifica o limite de workers, a entrega do stop token e a supressão da
resposta da chamada cancelada. Essa suíte passou em dez repetições com TSan.
O build com ASan e UBSan passou nos 16 testes. No cross-build MinGW POSIX,
o executável de protocolo passou nas 318 verificações sob Wine e o teste
HTTP passou em loopback. O gerador de IDs de Tasks e de sessões usa
BCryptGenRandom no Windows.

A rodada de estabilização do pool stdio também executou a suíte atual
de protocolo com a build compartilhada MinGW POSIX no Wine. Foram 629
verificações aprovadas, incluindo cancelamento no pool e no executor do
host, resposta reversa legada e I/O overlapped com limite por chamada.

Um consumidor CMake em Debug testou as constantes `default_capacity` e
`default_ttl` de `TaskStore` pela instalação. O executável Linux passou
nativamente. O executável MinGW passou no Wine sob `strace` usando as DLLs
instaladas. A suíte de protocolo dessa build compartilhada passou 636
verificações no Wine.

O consumidor instalado também chama a factory de transporte OAuth.
A configuração Windows compartilhada passou no Wine compilada com
`-Werror=attributes`, e o consumidor Linux com OpenSSL construiu o
transporte. O teste mTLS verificou o transporte OAuth em loopback sob
`strace`.

A identidade stdio fornecida pelo host foi exercitada na execução direta
e no executor do host. Os testes cobriram scopes, expiração e propriedade
de Tasks entre streams. A suíte MinGW passou 649 verificações no Wine sob
`strace`. Protocolo e fuzzing stdio passaram com ASan e UBSan.

A configuração com Clang 23/libc++ passou nos três testes, incluindo
`module_import`. Consumidores de header e módulo em uma árvore temporária
fora do checkout compilaram e rodaram contra a instalação. A execução usou
a libc++ do mesmo toolchain. O teste `tests/cxx_execute_sdk.py` também rodou o
exemplo em duas sessões contra a instalação via pkg-config, com cache de
compilação novo. O verificador de distribuição passou com HTTP, build de
subprojeto, instalação relocada e consumidores CMake e pkg-config extraídos
de TGZ e ZIP.

O teste da API dinâmica registrou um schema numérico com referência local.
Verificou o schema recebido em cada revisão e a igualdade entre a projeção
textual e o valor estruturado. O validador independente aceitou 16 schemas
de codecs e conferiu cinco schemas de ferramentas em 28 casos de wire.

A formatação foi conferida com clang-format 23.1.2 em 73 fontes e headers C++.
No exemplo executável de `cxx_execute`, o teste preservou a primeira linha
do shebang e comparou o corpo com a saída do formatador. O clang-tidy 23.1.2
passou nas sete unidades de produção de `src/` com a configuração do
repositório e `--warnings-as-errors=*`. O escopo inclui os headers analisados
nessas unidades. As supressões locais documentam empréstimos do DOM,
encaminhamento para capturas de lambdas e assinaturas públicas já exportadas.
A lista de exceções de tamanho de enum preserva a representação dos enums da
API anterior.

## Ambiente da auditoria anterior

Data: **2026-12-09**. Ambiente: **Linux x86_64, GCC/libstdc++ 14.2.0**, C++23.
Ferramentas de build: CMake 4.5.1, Ninja 1.13.2, Conan 2.35.0 e Python 3.12.
Dependências: nlohmann/json **3.12.0**, cpp-httplib **0.20.1**.

Este relatório distingue os caminhos executados dos itens apenas preparados.
Os testes são testes dos protótipos, sem certificação externa de conformidade MCP.

## Resultados

| Verificação | Resultado observado |
| --- | --- |
| Build Release estático, core + stdio + HTTP | Passou |
| Build Release compartilhado, core + stdio + HTTP | Passou |
| CTest, build estático | 4/4 suítes passaram |
| CTest, build compartilhado | 4/4 suítes passaram |
| Tipagem | 70 verificações passaram, inclusive com NDEBUG |
| Protocolo e transporte stdio em memória | 31 verificações passaram |
| Processo stdio real | Handshake, cinco tools, erros, saída estruturada e EOF passaram |
| Servidor HTTP real em porta livre | Sessões, chamadas, headers, limites e encerramento passaram |
| Validador independente Draft 2020-12 | 5 definições e 22 casos de entrada/resposta passaram |
| Sanitizador numérico | Tipagem passou com UBSan e float-cast-overflow |
| Instalação estática e movimentação física do prefixo | Consumidor externo compilou e executou |
| Instalação compartilhada e movimentação física do prefixo | Consumidor externo compilou e executou, incluindo carregamento das bibliotecas |
| pkg-config | Consumidores executados com flags públicos e dependências de link estático |
| Reuso de dependências do projeto pai | Alvos canônicos importados e locais aceitos |
| Dependência ausente com fallbacks OFF | Configure falhou com diagnóstico explícito, como esperado |
| Conan create com HTTP habilitado | Pacote construído com dependências reais do ConanCenter |
| Conan test_package | Consumidor executou ping e montou HttpTransport num httplib::Server |
| CPack | ZIP binário e ZIP de fontes gerados; exclusões de fontes inspecionadas |

## Escopo dos testes

### Componentes CMake instalados

O consumidor externo solicitou somente o componente `module`. O pacote
carregou também os targets `mcp::stdio` e `mcp::core`, e o programa com
`import mcp;` compilou e executou com Clang 23.1.2.

Em uma instalação separada com HTTP e dependências externas, o consumidor
encontrou o cpp-httplib 0.20.1 via pkg-config, compilou e executou com GCC 14.
Com o cpp-httplib indisponível, `OPTIONAL_COMPONENTS http` manteve
`mcp::stdio` disponível e deixou `mcp::http` ausente. Uma solicitação
obrigatória de HTTP indicou a dependência ausente, e uma consulta seguinte
ao componente stdio na mesma configuração funcionou.

### Lifetime e análise estática

Em 2026-12-10, o build compartilhado com HTTP e Clang 23.1.2 passou nos
cinco testes CTest. O build com módulos passou nos seis testes, incluindo
`import mcp;` e as verificações de compilação do contrato de
`Client::bind()`. Um teste manual com `-Wdangling` confirmou o diagnóstico
para uma referência ao conteúdo de um `ToolResult` temporário.
O build HTTP com ASan e UBSan passou nos dez testes CTest, incluindo
quatro suítes de interoperabilidade com o SDK oficial Python.

Para reproduzir a análise estática, configure um build com HTTP e
`CMAKE_EXPORT_COMPILE_COMMANDS=ON`. Na raiz do projeto, execute com o mesmo
Clang utilizado no build:

```sh
clang-tidy -p build/analysis \
  --config='{Checks: "-*,clang-analyzer-*,bugprone-dangling-handle,bugprone-use-after-move", HeaderFilterRegex: ".*/include/mcp/.*"}' \
  src/*.cpp
```

Essa seleção terminou sem diagnósticos nas seis unidades de tradução da
biblioteca. Ela cobre os headers analisados a partir dessas unidades. Os
testes de compilação exercitam o contrato do template `Client::bind()`.

Com Clang 23.1.2 e cpp-httplib 0.65.0, as seis unidades também passaram
no check `bugprone-unchecked-optional-access` com diagnósticos tratados
como erros. A verificação abrange os acessos no schema recursivo e na
conversão de `ToolResult` para o formato de comunicação.

A visitação de rvalues encaminha o modelo a cada accessor para preservar
a categoria do campo visitado. O teste move um campo de um provider por
índice e verifica os campos seguintes. A exceção pontual do check
`bugprone-use-after-move` corresponde a esse contrato de visitação.

### Includes públicos

Os 20 headers em `include/mcp/` compilaram individualmente como único
`#include` da unidade de tradução, com Clang 23.1.2 e GCC 14 em C++23 e
`-Wall -Wextra -Wpedantic -Werror`. O teste usou os caminhos de inclusão
do SDK e das dependências selecionadas no build com HTTP.
Após declarar as dependências diretas em `src/*.cpp`, o check
`misc-include-cleaner` do Clang 23.1.2 passou nas seis unidades de
tradução, com os diagnósticos do check tratados como erros.

### Tipagem

As definições resolvidas de schemas recursivos armazenam um identificador
obrigatório. Somente os frames ativos mantêm um identificador opcional.
O check `bugprone-unchecked-optional-access` passou no header do codec.
A configuração Linux compartilhada passou nos 13 testes. Clang 23.1.2
com módulos, ASan e UBSan passou nos 14 testes. O validador independente
aceitou os 15 schemas de codecs e os cinco schemas e 28 casos de protocolo.


O build Release por headers com GCC 14 passou nos testes de tipagem e
protocolo após separar a atribuição de campos por índice em uma função
de runtime. Antes da mudança, o compilador emitia um erro interno em
`cxx_eval_indirect_ref` durante a compilação do teste de reflexão.
O build Release com HTTP, exemplos e avisos tratados como erros também
passou nos nove testes disponíveis com GCC 14, incluindo as quatro
suítes com o SDK oficial Python.

Inteiros signed/unsigned, bool separado de número, limites de 8/32/64 bits,
frações, `2.0` integral, infinidades, NaN e os limites arredondados próximos de
`2^63` e `2^64`. Também optional required, omissão explícita, defaults incluindo
optional nulo, unknown properties, structs aninhadas, vetores, vector<bool>,
tipo customizado, nome duplicado e detecção de schema recursivo.

Os 70 checks continuam ativos em Release porque usam verificações próprias que
lançam exceções, sem depender de assert do C++. A execução dirigida com
`-fsanitize=undefined,float-cast-overflow -fno-sanitize-recover=all` terminou sem
diagnósticos.

### MCP e stdio

Inicialização/negociação, notificação de prontidão, ping, tools/list, chamada
tipada, contenção de erros, tool desconhecida, método desconhecido, id inválido,
requisição batch rejeitada, tool sem id que não executa, registro congelado e
capturas move-only. Conteúdo textual e structuredContent são comparados.

O stdio também é testado como subprocesso: nenhuma saída extra aparece em stdout.
Mensagens malformadas recebem erro; o leitor se recupera depois de linha grande
ou JSON inválido. Chaves duplicadas e profundidade excessiva são rejeitadas.

### HTTP

O teste inicia um listener real em `127.0.0.1` com porta selecionada pelo sistema,
inicializa sessões e chama `sum`. Verifica isolamento de inicialização entre
sessões, DELETE204 seguido de sessão inexistente404, Origin403, Accept406,
Content-Type415, versão incompatível400, JSON inválido/duplicado400, corpo grande413
e profundidade excessiva400. Um argumento bool onde se espera inteiro produz
HTTP200 com resultado `isError:true`, sem execução bem-sucedida da tool.

### Schemas

`tests/schema_contract.py` usa o pacote Python jsonschema de forma independente do
codec C++. Verifica os schemas anunciados, entradas válidas/inválidas e os
structuredContent realmente devolvidos pelo processo. Foram executados 22 casos
das cinco tools. A cópia produzida por `mcp_schema_demo` está em
`docs/generated-tools.json`.

### Empacotamento

O script de verificação instala o SDK em um prefixo novo, renomeia esse diretório
e configura outro projeto usando o prefixo movido. Esse consumidor efetivamente
faz uma troca JSON-RPC e constrói o adaptador HTTP. O caminho pkg-config também
foi compilado/ligado/executado com o compilador diretamente.

Um teste com dependências do projeto pai revelou uma dependência indevida dos
exports em alvos locais do host. Os exports foram ajustados para resolver suas
dependências no config instalado; o cenário foi repetido e passou.

A primeira tentativa Conan usou cpp-httplib 0.20.0, indisponível no ConanCenter
consultado. Bundle, CMake e receita foram alinhados em 0.20.1; o conan create e o
test_package passaram usando a receita real. Isso valida criação/consumo local,
sem publicar pacote em registry.

## Como repetir

```sh
python3 scripts/verify.py --http
python3 scripts/verify.py --http --shared
```

O teste independente de schema é opcional e executado automaticamente quando
jsonschema já está instalado. Para rodá-lo diretamente:

```sh
python3 tests/schema_contract.py build/local/mcp_schema_demo build/local/mcp_typed_stdio
```

O fluxo Conan está em `PACKAGING.md`. O script de verificação não roda Conan
nem instala módulos Python por conta própria.

## Limites da validação inicial de 2026-12-09

- Não foram executados Windows, macOS, MSVC, Clang/libc++ ou cross-compilation.
- O próprio cxx_execute não foi executado; o consumo equivalente por pkg-config
  foi compilado e executado diretamente.
- Não foi executado um cliente MCP de terceiros, como Inspector ou aplicação
  desktop. Os testes de integração usam clientes pequenos em Python.
- Não houve avaliação de throughput, teste de carga, fuzzing ou auditoria de
  exposição remota. Os callbacks e os transportes permanecem protótipos.
- A matriz de opções externas de cpp-httplib (TLS, compressão e builds especiais)
  não foi coberta. As dependências Conan usaram seus recursos opcionais
  desabilitados nessa execução.
- Cancelamento, SSE, módulos C++20, resources/prompts e releases em registries
  permanecem fora da implementação entregue.

## Baseline da evolução static-first

Baseline executada a partir de `0be808a` em 2026-12-10. Os builds do Native
Lab reutilizaram uma cópia local dos quatro arquivos já verificados pelo CMake.

| Verificação | Resultado |
| --- | --- |
| GCC 13, Release, estático, stdio e HTTP | 6/6 testes CTest, incluindo SDK Python oficial 2.3.0 e Hypothesis 6.170.40 |
| GCC 13, Release, compartilhado, stdio e HTTP | 6/6 testes CTest com a mesma matriz Python |
| JSON Schema independente | Passou nos dois builds Release com jsonschema 4.26.0 |
| Instalação relocada | Consumidores CMake e pkg-config compilaram e executaram nos dois builds Release |
| Clang 18, Ninja, módulo C++23 | 4/4 testes CTest, incluindo instanciação de reflexão por `import mcp;` |
| Conan 2.20.1 com GCC 13 | `test_package` compilou e executou com e sem HTTP |

Na primeira tentativa, Conan 2.20.1 detectou Clang 23. A tabela do cache
isolado de Conan terminava em Clang 21 e rejeitou o perfil. Para a baseline,
o perfil foi regenerado com GCC 13. A tabela pessoal do Conan foi preservada.

Os downloads CMake por commit foram verificados em um build limpo. A
instalação do lock Python para Linux x86_64 e CPython 3.12 passou com
`--require-hashes --only-binary=:all:` e `pip check`. Este recorte não
abrange sanitizadores, corpus nativo, outros sistemas operacionais nem o CI
hospedado.

### Sequência de implementação

1. Fechar locking, procedência e verificação de distribuição.
2. Ampliar os testes de interoperabilidade e executar os sanitizadores antes
   da mudança de contratos.
3. Consolidar traits e descritores. Usar a mesma infraestrutura para
   inferência de chamadas, codecs e schemas de entrada e saída.
4. Tipar as mensagens internas mantendo os transportes e a revisão MCP
   existentes. Medir a baseline antes de alterar caminhos críticos.
5. Reusar o protocolo e os codecs no cliente. Verificar consumo por headers,
   módulos e pelo launcher conforme os exemplos forem migrados.
6. Preparar contratos para descritores gerados e revisar o empacotamento e a
   documentação após a validação dos consumidores.

### Matriz Python com sessões reutilizadas

Em 2026-12-10, o Native Lab executou o perfil quick com Clang 18 e
`import mcp;` (7/7 testes), o perfil normal com a semente 20251215
em stdio e HTTP, e Clang 18 Debug com ASan e UBSan (6/6 testes).
Foram verificados limites signed e unsigned, números JSON como 2.0,
membros ausentes e desconhecidos, Unicode e chamadas concorrentes à
tool com estado. A suíte mantém a sequência de inicialização e encerra
as sessões de matriz e de propriedades separadamente.

A geração dos operandos inteiros válidos da tool `sum` usa os limites
publicados no schema. Os casos de fronteira e inválidos vêm de um gerador
independente. Cada entrada é classificada pelo validador Draft 2020-12 e
pelo oráculo de inteiros de 32 bits antes da chamada ao servidor.

O gerador de buscas agora combina aliases, ausência de campos, nulos,
defaults e limites de `uint16_t`. Mutações controladas introduzem aliases
duplicados, tipos incorretos e propriedades desconhecidas. Um oráculo
Python calcula o resultado esperado, e o validador Draft 2020-12 confere
se o schema anunciado aceita as mesmas entradas. Com ASan e UBSan, os
transportes stdio e HTTP passaram no perfil normal com 1.000 exemplos
por transporte e semente 20261210.

O perfil extended também passou em stdio e HTTP, com 10.000 exemplos
por transporte, semente 20261213 e Clang 23.1.2 instrumentado com ASan e UBSan.

O teste C++ de protocolo, que inclui publicação concorrente do registry
e serialização de callbacks mutáveis, passou em dez repetições com Clang 18
e ThreadSanitizer no Native Lab. O TSan foi aplicado ao teste de protocolo
em processo.

A repetição com Clang 18 encontrou falsos positivos na detecção de codecs
de campos refletidos. A lista transitiva de campos passou a ser formada
por uma função auxiliar no namespace interno. As asserções de compilação
para tipos recursivos, direcionais e sem codec passaram, assim como dez
repetições consecutivas do teste de protocolo com TSan.
Os testes HTTP de expiração de sessão e SSE finito também passaram
com Clang 18 e TSan, usando cpp-httplib 0.65.0.

Um servidor de teste dedicado amplia a matriz Python em ambos os transportes.
Ele ecoa uma struct com `float`, enum, tupla, vetor, mapa ordenado,
mapa não ordenado, par, array fixo, optional e variantes com e sem tag.
O Hypothesis gera valores válidos e mutações
com tipo, aridade, tag ou faixa incorretos. Um validador Draft 2020-12
confere os schemas anunciados, e o teste compara a saída com a entrada.
Casos explícitos verificam arredondamento para `float`, overflow,
underflow e a fronteira de `uint64_t`. Com ASan e UBSan, o fixture
passou no perfil normal nos dois transportes com a semente 20261218.

### Módulo instalado e launcher

Em 2026-12-10, o Native Lab compilou e executou consumidores CMake de
`mcp::module` com Clang 18 e Ninja, em builds estático e compartilhado. A
instalação compartilhada foi movida antes da configuração externa. O teste
interno combinou uma TU que usa o header com outra que importa o módulo,
construiu o servidor na primeira TU e chamou stdio a partir da segunda.

O `cxx_execute` compilado do checkout local `ba0a39a` com Clang 23 conseguiu
descobrir a interface e os flags via `mcp-stdio.pc`. O script compilado com
Clang 18 executou pelo shebang e produziu apenas o JSON-RPC esperado em
stdout. O teste via SDK oficial Python inicializou, listou e invocou a tool
em duas execuções, com cache de binário na segunda. Avisos de depreciação de
`aligned_storage` do libstdc++ apareceram em stderr. O executável anterior
em `~/.local/bin` não reconheceu a descoberta por módulos do launcher atual
e foi preservado.

O teste do launcher também passou com o pacote compartilhado após
relocação, usando o diretório lib no caminho do carregador. O build com
GCC 14.2 configurou e compilou a interface, mas a TU consumidora falhou ao
instanciar comparações de arrays de nlohmann/json 3.12 pelo módulo.

O GCC 14.2 também falhou em um consumidor que inclui `<sstream>`, importa
`mcp` e registra uma tool com `Server::tool`, sem manipular JSON
diretamente. O primeiro diagnóstico apontou declarações conflitantes em
`<type_traits>` durante o carregamento de `mcp::Server`.

No Ubuntu 24.04 testado, o pacote `libstdc++-14-dev` não fornece a
interface do módulo padrão `std`. Um teste separado com `import std;`
falhou ao procurar `gcm.cache/std.gcm`. A interface `mcp` usa includes
convencionais da biblioteca padrão e sua reprodução independe desse arquivo.

O seguinte caso reduzido reproduz a falha de resolução de `operator==`
no GCC 14.2 usando apenas a biblioteca padrão. O mesmo módulo passou com
Clang 23.1.2. A versão em uma única TU, com `#include <vector>` e sem as
declarações de módulo e import, passou com GCC 14.2.

```cpp
// vector_probe.cppm
module;
#include <vector>
export module vector_probe;

export template<class T>
bool compare_vectors() {
    const std::vector<T> left{1};
    const std::vector<T> right{1};
    return left == right;
}
```

```cpp
// vector_consumer.cpp
import vector_probe;
int main() { return compare_vectors<int>() ? 0 : 1; }
```

```sh
g++-14 -std=c++23 -fmodules-ts -x c++ -c vector_probe.cppm -o vector_probe.o
g++-14 -std=c++23 -fmodules-ts vector_consumer.cpp vector_probe.o -o vector_consumer
```

Com Clang 23.1.2, o build estático com módulos passou nos seis testes,
incluindo geração de metadata, importação do SDK e protocolo.

### Instalação user-local com Clang e libc++

O Native Lab compilou o SDK estático com Clang 23.1.2, libc++, CMake
3.30.1, Ninja, módulos e HTTP, com downloads desabilitados e headers das
dependências já disponíveis. A libc++ instalada fornece o módulo `std`,
mas não fornece `std::move_only_function`. O SDK usa seu fallback de
ownership exclusivo para callbacks nesse caso. O build de referência
passou nos sete testes, incluindo o consumidor do módulo, stdio e HTTP.

A libc++ do LLVMUP vive fora do caminho padrão do loader. A primeira
execução do CTest encontrou uma libc++ do sistema incompatível. Definir
`CMAKE_BUILD_RPATH` para o diretório da libc++ selecionada corrigiu os
executáveis do build e do consumidor CMake. No fluxo por script,
cxx_execute obteve o caminho de runtime pela metadata do toolchain.
Os testes externos rodaram sem `LD_LIBRARY_PATH`.

A instalação e os consumidores ficaram em um diretório temporário fora
do checkout, com um `HOME` de teste e prefixo `$HOME/.local`. O
pkg-config encontrou `mcp-core`, `mcp-stdio` e `mcp-http` na versão
0.1.0. `cxx_execute modules capabilities` identificou
`standard_library_manifest: yes`, e `modules find mcp` encontrou
`include/mcp/modules/mcp.cppm` via `mcp-stdio.pc`. Nenhum arquivo instalado
de descoberta continha o caminho do checkout. O consumidor CMake
`find_package` foi compilado e executado com headers, HTTP e módulos.

O script com `import std;` e `import mcp;` executou pelo shebang e passou
em duas sessões do SDK oficial Python, incluindo listagem e chamada de
`sum(20, 22)`. Um teste com cache inicialmente vazio confirmou que a
segunda execução direta preservou o inode e o timestamp do binário
compilado. O diagnóstico posterior do launcher registrou
`Binary cache: HIT (external validation disabled)`. O JSON-RPC de ping
foi validado em stdout com os diagnósticos capturados em stderr.
O snippet de configuração Bash foi testado com duas cargas sucessivas,
mantendo entradas pré-existentes sem duplicá-las.

A repetição em `d9989ca`, com cpp-httplib 0.65.0 e o SDK Python
habilitado, passou nos 16 testes. A instalação em um prefixo novo passou
novamente nos consumidores CMake de headers e módulos, na descoberta
via pkg-config e em duas sessões do SDK Python pelo shebang. Com um cache
novo, o binário manteve inode e timestamp na segunda execução e stdout
conteve apenas a resposta ao ping. O build do consumidor emitiu um aviso
do Clang por `-c` não utilizado e concluiu o linking.

A configuração compartilhada com HTTP também passou com Clang 23.1.2 e
libc++ no Native Lab. O verificador recebeu o build configurado com
`CMAKE_CXX_FLAGS=-stdlib=libc++` e `CMAKE_BUILD_RPATH` no cache CMake.
Sem flags de compilação ou de linking no ambiente e com downloads
desabilitados, passaram os 13 testes CTest, a validação independente de
schemas e os consumidores CMake e pkg-config da instalação relocada e
dos arquivos binários TGZ e ZIP. O consumidor pkg-config linkou stdio e
HTTP nos três casos.

Na revisão `5f8f5cc`, a configuração compartilhada com Clang 23.1.2,
libc++, HTTP e módulos passou nos 16 testes, incluindo a especialização
de codec a partir de `import mcp;` e o SDK Python. O verificador passou
com o prefixo relocável e os pacotes TGZ e ZIP. Em diretórios separados
fora do checkout, o consumidor CMake também recompilou a interface
instalada e executou com cada um dos dois pacotes extraídos e com a
instalação relocada, sem `LD_LIBRARY_PATH`.

### Atualização do cpp-httplib para 0.65.0

A atualização alinhou os pins do CMake e Conan com a versão exigida pelo
header HTTP. O CMake verificou os hashes do header e da licença no
FetchContent. O build estático com GCC 14.2 passou nos 13 testes com o SDK
oficial Python habilitado. O Conan 2.20.1, com GCC 14.2 e cache isolado,
executou `test_package` com e sem HTTP. A versão 0.65.0 veio do ConanCenter.
O build compartilhado passou nos 13 testes, na validação independente
de schemas e nos consumidores CMake e pkg-config da instalação relocada
e dos arquivos binários CPack TGZ e ZIP. O consumidor como subprojeto
também passou. Os benchmarks e resultados anteriores que identificam
0.20.1 preservam a versão usada nessas medições.

Em `96da6b2`, o Native Lab repetiu a verificação de distribuição em
Release com GCC 14.2, HTTP e bibliotecas compartilhadas. Passaram os 15
testes com o SDK oficial Python, a validação independente de schemas,
o consumo como subprojeto e os consumidores CMake e pkg-config da
instalação relocada e dos pacotes binários TGZ e ZIP.

### Recuperação de falhas de serialização nas respostas

Uma tool que retorna um byte UTF-8 inválido provocava uma exceção no
`dump()` e interrompia o loop stdio. O teste de regressão verifica que o
servidor devolve o erro JSON-RPC -32603 com o ID original e responde ao
ping seguinte. O teste passou com GCC 14.2 e na configuração de Clang
23.1.2 com módulos, ASan e UBSan, que passou nos 14 testes.
O HTTP aplica a mesma proteção. A regressão por loopback verifica o
erro JSON-RPC e o próximo ping. Se a resposta de inicialização falhar
na serialização, o transporte retorna o erro antes de alocar uma sessão.

### Respostas SSE finitas do cliente HTTP

O teste por loopback cobre notificações antes e depois da resposta,
ping iniciado pelo servidor, evento final incompleto e um evento JSON
malformado após um resultado válido. No último caso, a fila fica vazia e
o transporte entrega o resultado do POST seguinte. A suíte passou com
GCC 14.2 em Release e com Clang 23.1.2, módulos, ASan e UBSan.

### Negociação da revisão MCP por HTTP

O smoke test de loopback envia `initialize` com uma revisão desconhecida
no corpo e sem cabeçalho de versão. O servidor negocia 2025-11-25 e
abre a sessão. A notificação de inicialização com o cabeçalho da revisão
desconhecida recebe HTTP 400. Com a revisão negociada, a mesma sessão
aceita a notificação e as chamadas de tools. Os dois endpoints testados,
padrão e customizado, passaram com GCC 14.2 em Release e com Clang 23.1.2,
módulos, ASan e UBSan.

### Underflow em variantes sem tag

O caso `untagged_variant<float, double>` com `1e-50` selecionava `double`
no C++ e era rejeitado pelo `oneOf` do Draft 2020-12. O schema agora
publica o mesmo limiar de underflow que o decoder usa para `float`.
Os testes cobrem zero, o empate de arredondamento, os valores de wire
imediatamente acima do limiar e as duas polaridades. O validador
independente aceitou o valor emitido pelo encoder. O perfil normal de
codecs passou com 1.000 casos por transporte sob ASan/UBSan.

### Fuzzing nativo com libFuzzer

`MCP_BUILD_FUZZERS=ON` adiciona três executáveis de teste. Eles usam uma
compilação separada da implementação com instrumentação de cobertura,
AddressSanitizer e UndefinedBehaviorSanitizer.

| Target | Exercício e oráculo |
| --- | --- |
| `mcp_fuzz_jsonrpc` | Parser limitado e despacho nas fases da sessão. JSON aceito deve sobreviver ao round trip, e respostas devem preservar o envelope JSON-RPC. |
| `mcp_fuzz_stdio` | Framing de entradas válidas, inválidas e acima do limite. Um ping anexado deve ser processado após a recuperação da leitura. |
| `mcp_fuzz_codec_schema` | Decoder de compostos, equivalência entre writers e leitura do resultado tipado. A comparação dos schemas também recebe documentos arbitrários, e um schema nunca deve ser considerado incompatível consigo mesmo. |

```sh
cmake --preset stdio -B build/fuzz -DCMAKE_CXX_COMPILER=clang++-18 \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DMCP_BUILD_FUZZERS=ON \
  -DMCP_BUILD_EXAMPLES=OFF -DMCP_INSTALL=OFF
cmake --build build/fuzz --target mcp_fuzz_jsonrpc mcp_fuzz_stdio mcp_fuzz_codec_schema
ctest --test-dir build/fuzz -L fuzz --output-on-failure
```

O CTest faz 2.000 execuções por target com semente fixa em CI. Os corpora
iniciais estão em `tests/fuzz/seeds`, e os casos de regressão em
`tests/fuzz/regression`. O primeiro diretório passado ao libFuzzer é gravável
e fica no build. Para uma sessão local mais longa, reutilize os dois
diretórios de entrada sem gravar mutações no checkout:

```sh
build/fuzz/mcp_fuzz_jsonrpc -max_total_time=60 -max_len=4096 \
  -artifact_prefix=build/fuzz/fuzz/jsonrpc/artifacts/ \
  build/fuzz/fuzz/jsonrpc/corpus tests/fuzz/seeds/jsonrpc tests/fuzz/regression/jsonrpc
```

No Native Lab, Clang 18 executou os três testes CTest e mais 50.000 entradas
por target com ASan/UBSan, semente 20251216 e limite de 4.096 bytes por entrada.
Foram cerca de 6 segundos no JSON-RPC, 53 segundos no stdio e 5 segundos nos
codecs e schemas. Nenhum target gerou artefato de falha nessa execução.

Com o corpus ampliado em 2026-12-10, os três targets voltaram a passar
no CTest. O fixture de codecs inclui agora uma variante com tag que
transporta uma tupla ou um mapa de arrays de tamanho fixo. As sementes
incluem limites inteiros, valores nulos e chaves Unicode e com aspas.
O target de codecs e schemas completou mais 50.000 execuções com Clang 18,
ASan/UBSan, semente 20261210 e limite de 4.096 bytes, sem artefatos de falha.

Na revisão `f6b1d0f`, passaram os três testes CTest e mais 50.000
execuções por target com Clang 18, ASan/UBSan, semente 20261210 e limite
de 4.096 bytes por entrada.

### Arquivos CPack extraídos

O Native Lab gerou TGZ e ZIP binários para GCC 13 Release estático com stdio
e para GCC 13 Release compartilhado com HTTP. Os consumidores CMake e
pkg-config compilaram, linkaram e executaram usando cada arquivo extraído.
A configuração compartilhada também passou pela matriz do SDK Python.
Um TGZ de fontes foi extraído e passou pelo manifesto SHA-256. A partir
dos fontes extraídos, o Clang 18 compilou offline os testes de protocolo
e metadata, que passaram. Os headers vieram de uma instalação local.

O teste foi repetido na revisão `8ba3248` com módulos. Consumidores externos
compilaram e executaram contra o TGZ estático com Clang 23.1.2 e o ZIP
compartilhado com Clang 18. O `cxx_execute` descobriu o módulo por pkg-config
nos dois prefixos extraídos. O SDK oficial Python executou o script duas
vezes para cada pacote. O log do launcher registrou compilação na primeira
execução e reaproveitamento do binário na segunda.

O TGZ de fontes dessa revisão passou pela verificação SHA-256 e pelos
testes de tipagem e protocolo compilados offline com GCC 14 e HTTP.
O arquivo fonte local também incluiu os arquivos de configuração Clang
presentes na raiz do workspace e fora do manifesto. O CPack lê a árvore
de trabalho ao gerar o arquivo fonte.

As regras de exclusão agora se aplicam após o caminho da raiz do checkout.
O Native Lab gerou TGZ e ZIP a partir de uma cópia em um diretório
`build`, com espaços, pontos, parênteses e `+` no caminho. Os dois
arquivos passaram pela verificação SHA-256 após a extração, preservaram
a licença MIT e excluíram os diretórios temporários do fixture.
No mesmo CPack, um caminho com colchetes ainda produziu arquivos vazios.
O job Linux verifica o manifesto dentro de cada arquivo de fontes antes
do upload.

Em `96da6b2`, o Native Lab gerou e extraiu novamente os pacotes de
fontes TGZ e ZIP. Cada árvore passou pelo manifesto SHA-256 e compilou
offline com GCC 14.2 em Release, usando o header JSON já disponível
localmente. Os testes de tipagem e protocolo passaram nos dois arquivos.

### Projeto pai e submodule

No Native Lab, `verify.py --subproject --http --shared` compilou e executou
o consumidor com GCC a partir de `add_subdirectory`. O projeto pai
forneceu os dois alvos de dependência e o configure executou com downloads
desabilitados. Em um segundo teste, um submodule Git local do SDK foi
compilado com Clang 18 em modo estático com HTTP e módulos. Os consumidores
por header e por `import mcp;` executaram. O configure reutilizou os alvos
do pai mesmo com os caminhos de busca explícitos do SDK apontando para
diretórios inexistentes.

### Toolchains do CI e cross-build Windows

O fluxo de módulos, metadata gerada e consumo do pacote instalado passou com
o Clang e o scanner 23.1.2 disponíveis no Native Lab. O workflow seleciona
a mesma versão oficial, `llvmorg-23.1.2`, via LLVMUP.

Um cross-build separado com GCC 13 MinGW POSIX gerou as bibliotecas
compartilhadas e o consumidor externo. Sob Wine, o consumidor instalado,
157 verificações de protocolo e o smoke HTTP passaram, incluindo
inicialização, isolamento e encerramento de sessões. Esse teste encontrou
e cobriu a propagação de Winsock para consumidores e a geração de IDs
pelo sistema no Windows.

Com cpp-httplib 0.65.0, o cross-build compartilhado com GCC 13 MinGW
POSIX passou. Sob Wine, passaram 254 verificações de protocolo, a
expiração de sessão HTTP, SSE finito e os consumidores dos binários
TGZ e ZIP extraídos. O consumidor instalado passou com o valor padrão
de `_WIN32_WINNT` e com `0x0A01` explícito. Um teste de compilação usando
os flags de pkg-config confirmou os dois valores.

Após a falha de `6c2d8db` nos exemplos HTTP do runner WinLibs, as duas
macros de versão passaram para as definições de compilação do componente
HTTP. O cross-build MinGW POSIX repetiu o teste de protocolo, os testes
de sessão e SSE e o consumo dos arquivos TGZ e ZIP sob Wine, agora com
headers Windows antes de `mcp/http.hpp` no consumidor. O pkg-config
repetiu a compilação com `0x0A00` e `0x0A01` em ambos os arquivos.
O teste de configuração confirmou a rejeição de `0x0602` e a ausência
das macros no build stdio. O Conan 2 validou as opções Windows no grafo
de dependências, sem empacotar para Windows nesse teste.

O bundle WinLibs GCC 16.2.0 POSIX UCRT x64 r3 usado pelo CI foi verificado
pelo mesmo SHA-256. Sob Wine, o compilador aceitou os exemplos HTTP e o
consumidor com headers Windows primeiro, com `0x0A00` e `0x0A01`.
Com o target padrão, o mesmo WinLibs compilou e linkou diretamente o
consumidor com as fontes do SDK, e o executável passou sob Wine.

No GitHub Actions, o Windows 2025 passou com WinLibs GCC 16.2.0 x64
e UCRT. Os cinco testes CTest passaram, e os três consumidores executaram
usando a instalação relocada e os pacotes compartilhados TGZ e ZIP extraídos.
O job publicou o artefato Windows.
[Windows no CI, revisão ea4c952](https://github.com/Fabio3rs/libmcp-cxx/actions/runs/48667993346/job/149586201825)

O macOS 15 ARM64 passou com GCC 14.4.0. Os cinco testes CTest e os
consumidores CMake e pkg-config da instalação relocada e dos arquivos
extraídos passaram, e o job publicou o artefato macOS.
[macOS no CI, revisão d6a6467](https://github.com/Fabio3rs/libmcp-cxx/actions/runs/48663270074/job/149569548934)
