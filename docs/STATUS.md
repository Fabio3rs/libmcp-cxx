# Suporte por revisão

| Revisão e transporte | Servidor | Cliente |
| --- | --- | --- |
| 2025-11-25 stdio | Handshake, catálogos, progresso, logging e pedidos reversos quando habilitados. Workers e cancelamento por ID opcionais. | Handshake, catálogos, chamadas tipadas e dinâmicas, progresso, logging e callbacks de pedidos reversos. |
| 2025-11-25 HTTP | Sessões por identidade com expiração e DELETE, JSON, SSE incremental por POST e subscriptions por URI via GET. Pedidos reversos opcionais. | Sessões, catálogos, ferramentas, SSE incremental, retomada limitada, subscriptions por URI e respostas a pedidos reversos. |
| 2026-07-28 stdio | Descoberta, capabilities por requisição, catálogos, progresso, MRTR e Tasks opcionais. | Descoberta, catálogos, chamadas tipadas e dinâmicas, progresso, MRTR e operações de Tasks. |
| 2026-07-28 HTTP | POST sem sessão, validação de cabeçalhos e parâmetros anotados, JSON, SSE incremental, MRTR, Tasks e subscriptions filtradas. | Descoberta, cabeçalhos padrão e parâmetros anotados, catálogos, chamadas paralelas em conexões independentes, SSE, MRTR, Tasks e subscriptions filtradas. |

| Contrato | 2025-11-25 | 2026-07-28 |
| --- | --- | --- |
| Seleção de versão | `initialize` estabelece uma sessão. | `server/discover` informa as versões disponíveis. |
| Identificação e capabilities | Cliente e servidor trocam esses dados no handshake. | A requisição traz a revisão, as capabilities e a identidade opcional do cliente. O resultado traz a identidade do servidor. |
| Saída de ferramenta | `structuredContent` é um objeto. O envelope `value` representa resultados escalares, arrays e null. | `structuredContent` pode conter qualquer valor JSON conforme o schema. A ausência do campo e o valor null têm representações distintas. |
| Trabalhos | O host pode executar callbacks em workers e observar o token de cancelamento. | O host também pode habilitar Tasks. O cliente negocia a extensão por requisição e pode consultar, atualizar e cancelar o trabalho. |

Em ambos os transportes, tools, prompts e resources leem os dados do
cliente por `RequestContext::client()` e `capabilities()`. A sessão de
2025-11-25 preserva o anúncio original. Em 2026-07-28, inclusive no início
de uma Task, cada chamada usa seu próprio anúncio. O snapshot tipado e a
cópia JSON permitem reter dados após o retorno do handler.
O SDK aceita elicitation por formulário nas duas revisões. A consulta de
suporte a URL acompanha o fluxo de entrada de 2026-07-28.

O servidor publica título, descrição, site, ícones e instruções configurados
por `ServerMetadata`, nos dois transportes e nas duas revisões: `serverInfo`
e `instructions` no `initialize` legado, `instructions` em `server/discover` e
`serverInfo` em `_meta` de toda resposta moderna. O cliente expõe
`server_info()` e `instructions()` após a conexão. O cliente anuncia título,
descrição, site e ícones em `clientInfo` por `ClientMetadata` e
`client_args`. O servidor aceita `_meta` da aplicação em `initialize` e
`server/discover` e pode publicar `serverInfo` só na descoberta. O contrato
de schemas não tem mais lacunas adiadas; restam quatro caminhos
`not_applicable` em
[`schema_gaps.json`](../tests/conformance/schema_gaps.json).

O observer `Server::on_initialized` recebe a sessão legada pronta em stdio e
HTTP. A revisão moderna mantém o contexto por requisição. Tools dinâmicas
com ou sem Tasks aceitam `output_schema()` quando o contrato de saída ainda
está ausente. O [exemplo de aprovação](../examples/external_approval/README.md)
demonstra a fila e a decisão externa sob controle da aplicação.

A API de registro dinâmico é opt-in. Os contratos tipados usam o mesmo callback
nas duas revisões. Os testes com o SDK Python exercitam tools em ambos os
transportes. Os testes C++ cobrem o ciclo de Tasks com entrada externa no
dispatcher e criação e polling em loopback HTTP.

O servidor pagina tools, resources, Resource Templates e Prompts por
quantidade de itens e bytes nas duas revisões. O cliente C++ lista e consulta
Prompts, lista Resource Templates e solicita Completion para argumentos de
Prompts e Resource Templates. O registro fecha ao começar a servir, salvo
quando a aplicação habilita novas inserções em runtime. Na revisão moderna,
as variantes interativas de tools, Prompts e resources podem emitir
`input_required` e retomar com o estado e as respostas correspondentes.

**Limites atuais.** O cliente stdio pode habilitar chamadas simultâneas em
uma única conexão por descritores POSIX nonblocking ou named pipes Windows
com I/O overlapped. Respostas e progresso são correlacionados por ID.
Mensagens sem correlação exigem uma única requisição em voo.
O adaptador por streams C++ continua síncrono. Em HTTP, há chamadas paralelas por conexões independentes e
cancelamento cooperativo no servidor. O cliente pode usar um executor do host
para essas chamadas. O store de Tasks usa memória local,
TTL e isolamento por identidade e scopes quando há autenticação. O registro
tipado de Tasks usa `ToolContract` para entrada, conclusão e fallback. O cliente
pode usar o mesmo contrato para negociar Tasks e decodificar o resultado. O
registro dinâmico aceita um `ToolDefinition` completo e usa seu handler como
fallback imediato. HTTP publica Protected Resource Metadata e desafios Bearer
quando configurado. O SDK
confere claims normalizados por um verificador externo de tokens ou aceita
a identidade validada pelo host. O cache opcional de validações positivas
é limitado por transporte, TTL e expiração do token. O host pode configurar desafios de step-up
para operações POST. O cliente HTTP analisa desafios Bearer e oferece
descoberta explícita de metadados OAuth e OpenID Connect com rede delegada
ao host. O cliente público com ID conhecido pode obter tokens por
Authorization Code com PKCE S256 e renovar credenciais vinculadas.
O armazenamento de credenciais é fornecido pelo host. O transporte OAuth
carrega o token desse store por requisição nas builds HTTP com OpenSSL.
Clientes públicos
podem usar pré-registro, Client ID Metadata Documents e DCR explícito.
O servidor emite progresso por requisição nas duas revisões, em stdio e
via SSE incremental no POST HTTP. O cliente C++ oferece callbacks de
progresso por chamada nos dois transportes. MCP 2026-07-28 tem MRTR para
elicitação por formulário e URL em tools, prompts e resources, nos dois papéis.
Cliente e servidor HTTP suportam subscriptions modernas com filtros e eventos
tipados. Em loopback no Native Lab, o cliente C++ recebeu a confirmação de
inscrição e uma notificação `notifications/tools/list_changed` de um servidor
do SDK oficial Python 2.3.0 e encerrou a escuta por cancelamento local.
Os fluxos MRTR de `roots/list` e `sampling/createMessage` estão disponíveis
em MCP 2026-07-28. O servidor HTTP legado suporta assinatura e
cancelamento por URI, com entrega pelo SSE GET da sessão autenticada.
O cliente C++ expõe a escuta moderna e o GET SSE legado com inscrição por URI.
No Native Lab, o cliente C++ assinou um recurso, recebeu a notificação e
removeu a assinatura em uma sessão do SDK TypeScript oficial 1.32.2.
Tasks podem usar o `TaskStore` em memória ou um provedor
`TaskStorage` do host. O provedor implementa o lifecycle e as verificações
de acesso por ID. O dispatcher preserva a validação dos envelopes MCP.
Os servidores HTTP e stdio limitam o tamanho de cada resposta. HTTP também
limita operações POST concorrentes e permite configurar a profundidade do
JSON de entrada. No cliente, a busca paginada de `bind` compartilha o prazo e
o orçamento de bytes entre páginas. [Opções e limites dos transportes](../README.md).

## Evidências da rodada atual

| Revisão | Servidor | Cliente |
| --- | --- | --- |
| 2025-11-25 | 30 cenários obrigatórios, sem exceções no baseline | 18 cenários obrigatórios, sem exceções no baseline |
| 2026-07-28 | 37 cenários obrigatórios, com dois avisos conhecidos de MRTR | 32 cenários obrigatórios, com dois checks de handshake legado ignorados pelo runner |

O runner oficial executa as quatro combinações em loopback. Os testes
C++ e o gate HTTP complementar exercitam as retomadas MRTR com o estado
emitido pelo servidor. O gate confirma a solicitação da resposta ausente,
o descarte de chaves extras e a rejeição de replay. As exceções do runner
oficial são registradas por papel e gravidade.
[Baselines e procedimento](../tests/conformance/README.md) ·
[Testes de protocolo](../tests/protocol_tests.cpp) ·
[Testes HTTP](../tests/http_session_tests.cpp).

A distribuição estática e compartilhada de mTLS foi validada localmente
no Linux com consumidores externos. O baseline
[`e12623f`](https://github.com/Fabio3rs/libmcp-cxx/actions/runs/48995189797)
passou nos 14 jobs hospedados, incluindo MSVC, Qt/MinGW e WinLibs.
O merge [`d04a7a6`](https://github.com/Fabio3rs/libmcp-cxx/actions/runs/48996536223)
também passou nos 14 jobs com as atualizações de checkout, setup-python e
upload-artifact. A [conformidade oficial](https://github.com/Fabio3rs/libmcp-cxx/actions/runs/48996536186)
passou nessa revisão.
MCP Apps já tem publicação e
leitura de resources `ui://`, associação de tools e descoberta pelo cliente
C++. O exemplo foi exercitado no host de referência em loopback.
A multiplexação stdio por descritores é opt-in. [Empacotamento](PACKAGING.md).

Os [exemplos de consumidores sintéticos](../examples/representative/README.md)
exercitam fluxos sintéticos de edição de montagem, consulta de registros
com evidências, painel de cena e aquisição de sinais pelas APIs públicas.
O painel de cena usa loopback HTTP para a subscription legacy. O consumidor
Qt instalado cobre a entrega assíncrona no event loop.
[Exemplo Qt](../examples/qt_consumer).

## Critérios da rodada de maturidade

| Critério | Evidência na árvore atual | Limite de validação |
| --- | --- | --- |
| G0.1–G0.2. Baseline, matriz por revisão e gates | [Workflow de conformidade](../.github/workflows/conformance.yml), [baseline por papel e revisão](../tests/conformance/README.md), [gates de sanitizers e Conan](../.github/workflows/ci.yml) e [execuções locais](VALIDATION.md). | Os relatórios oficiais mantêm dois avisos conhecidos e dois checks ignorados em 2026-07-28. |
| G0.3–G0.4. Lifecycle e documentação | [Testes de Tasks](../tests/protocol_task_tests.cpp), [pool stdio e falha de escrita](../tests/protocol_tests.cpp), matriz acima e [contratos de integração](DESIGN.md). | O cancelamento de handlers em execução é cooperativo. |
| G1.1–G1.7. Modificadores e argumentos | [Composição](../include/mcp/configuration.hpp), [API cliente](../include/mcp/client.hpp), [parâmetros dinâmicos](../include/mcp/arguments.hpp), [testes de módulo](../tests/module_tests.cpp) e [precedência e exemplos](../README.md). | A API de cache expõe hints ao consumidor, que controla retenção e reuso de resultados. |
| Metadados do servidor e contrato de schemas | [Configuração](../include/mcp/server.hpp), [views](../include/mcp/protocol.hpp), [codecs](../src/protocol_messages.hpp), [testes](../tests/protocol_metadata_tests.cpp), [teste de módulo](../tests/module_tests.cpp) e [contrato independente](../tests/conformance/README.md#contrato-independente-das-mensagens). | O contrato cobre inicialização, descoberta, `Implementation` e `_meta` reservado; o restante do protocolo será incluído depois. |
| G2.1–G2.4. Implantação, identidade e mTLS | [Políticas e testes HTTP](../tests/http_session_tests.cpp), [testes TLS](../tests/http_mtls_tests.cpp), [admissão por identidade em stdio e no dispatcher](../tests/protocol_tests.cpp) e [exports e Conan](PACKAGING.md). | O host autentica a origem nos transportes próprios e configura o listener ou proxy. |
| G3.1–G3.4. OAuth cliente e resource server | [Opções e providers](../include/mcp/http_oauth.hpp), [testes de discovery, PKCE, registro e cache](../tests/http_session_tests.cpp) e [cenários de conformidade](../tests/conformance/README.md). | O host fornece o verificador JWT/JWKS ou de introspecção e o armazenamento das credenciais. |
| G4.1–G4.2. Execução, deadlines e shutdown | [Testes de admissão, executor, cancelamento e fechamento](../tests/protocol_tests.cpp) e [multiplexação validada no Native Lab](VALIDATION.md). | Conexões HTTP independentes executam em paralelo. A multiplexação no mesmo par de pipes usa stdio por descritores. |
| MCP Apps, Tasks e interoperabilidade | [Exemplo com host independente](../examples/mcp_apps/README.md), [testes de Tasks](../tests/protocol_task_tests.cpp), [SDK Python](../tests/python_sdk.py) e [SDK TypeScript](../tests/typescript_sdk.mjs). | O exemplo de navegador foi validado com MCP 2025-11-25 e 2026-07-28. A revisão moderna usa uma adaptação da conexão do host para o SDK TypeScript 2.5.0. |

Os jobs Windows do baseline também validaram consumidores externos.
O job MSVC exercitou a instalação relocada, e o job Qt/MinGW compilou
e executou o consumidor Qt. As evidências históricas MinGW sob Wine
usam executáveis de protocolo e consumidores sem Qt.

## Auditoria anterior do objetivo static-first

A última revisão hospedada verificada nesta auditoria é [`f25898a`](https://github.com/Fabio3rs/libmcp-cxx/actions/runs/48682587641), com nove jobs aprovados. O resultado inclui Windows, macOS, módulos com libstdc++ e libc++ no Linux e compilação das árvores extraídas dos pacotes de fontes.

| Etapa | Evidência consultada | Lacuna ou limite verificado |
| --- | --- | --- |
| E0.1 | [Validação](VALIDATION.md) e [CI com nove jobs aprovados](https://github.com/Fabio3rs/libmcp-cxx/actions/runs/48667993346). Cobrem testes nativos, smoke tests, schema independente, SDK Python, instalação, relocação, Conan e módulos. | A execução de `7661957` passou nos nove jobs. |
| E0.2 | [Resolvedor](../cmake/McpDependencies.cmake), [empacotamento](../cmake/McpInstall.cmake), [manifesto](../SHA256SUMS) e verificação de TGZ e ZIP de fontes no CI. | CPack 3.30 gerou arquivos vazios em paths com colchetes. A etapa de CI verifica o manifesto e roda os testes nativos a partir de cada arquivo extraído antes do upload. O mesmo procedimento passou localmente em TGZ e ZIP, sem download. |
| E0.3 | [Lock](../tests/requirements-sdk.txt), [CI](../.github/workflows/ci.yml), [Dependabot](../.github/dependabot.yml) e [política de atualização](PACKAGING.md). Um venv limpo reinstalou offline as 30 dependências com hashes e passou em pip check e nos testes stdio e HTTP. | Lock verificado em Linux x86-64 com CPython 3.12. |
| E1.1–E1.3 | [Matriz Python](../tests/python_sdk.py), [fixture de codecs](../tests/sdk_codec_server.cpp), [cliente C++ contra SDK oficial](../tests/cpp_client_sdk.py) e [resultados](VALIDATION.md). Há perfis, seeds, sessões descartáveis e reutilizadas e concorrência da tool com estado. Stdio e HTTP passaram com 10.000 casos na matriz original e 1.000 no fixture novo. | Cobertura de propriedades ampliada para float, enum, tupla, vetor, mapa, array fixo, optional e variante com tag. A revisão local acrescentou pares, unordered_map, variantes sem tag e UINT64_MAX. O fixture atualizado passou com 1.000 casos por transporte sob ASan/UBSan. |
| E1.4 | [Targets Clang/libFuzzer](../cmake/McpFuzzing.cmake), [corpora](../tests/fuzz) e [fuzzing diferencial do parser](../tests/fuzz/jsonrpc.cpp). | As execuções cobrem o corpus inicial e mutações com orçamento finito. |
| E2.1 | [Traits de reflexão](../include/mcp/reflection.hpp), [callables](../include/mcp/callable.hpp), [variantes](../include/mcp/alternatives.hpp), [expected](../include/mcp/expected_traits.hpp), [containers](../include/mcp/container_traits.hpp) e [testes compile-time](../tests/typing_tests.cpp). | A introspecção estrutural de containers está disponível por headers e módulos. A disponibilidade dos codecs é verificada separadamente pelos Concepts. |
| E2.2–E2.4 | [Metadados comuns](../include/mcp/descriptor.hpp), [argumentos](../include/mcp/arguments.hpp), [presença](../include/mcp/presence.hpp) e [provider por índice](../tests/indexed_provider.hpp), exercitado por headers e módulos. | O provider por índice exercita acesso const, mutável, aninhado e visitação de rvalues. Na revisão local, passaram 12 testes sob ASan/UBSan e seis na configuração de módulos. A integração futura de Boost.PFR depende do adaptador. |
| E3.1–E3.5 | [Registro](../include/mcp/server.hpp), [builders e contratos](../include/mcp/tool.hpp), [testes de protocolo](../tests/protocol_tests.cpp) e [exemplos de uso](../README.md). | Os Concepts de registro verificam os membros por direção, incluindo tipos recursivos e containers. Os exemplos fluent usam `make_tool` seguido de registro, com ownership explícito. Cancelamento é cooperativo quando o host entrega um token. |
| E4.1–E4.3 | [Reader/Writer](../include/mcp/value_io.hpp), [codecs](../include/mcp/codec.hpp), [adaptador JSON](../include/mcp/detail/json_value_io.hpp), [testes C++](../tests/typing_tests.cpp) e [teste do módulo](../tests/module_tests.cpp). | O backend do transporte utiliza o DOM JSON para a leitura de mensagens. |
| E5.1–E5.3 | [Schema tipado](../include/mcp/schema.hpp), [contexto e projeção por direção](../include/mcp/codec.hpp), [validador independente](../tests/schema_contract.py) e [comparador de schemas](../src/schema_compatibility.cpp). | O comparador trabalha no subconjunto documentado. Schemas externos arbitrários permanecem opacos nas extensões. |
| E6 | [Modelos internos](../src/protocol_messages.hpp), [cliente](../src/client.cpp), [servidor](../src/server.cpp) e [testes](../tests/protocol_tests.cpp), com negociação 2025-11-25. | O cliente distingue sucesso de tool, erro da tool e mensagem malformada em um tipo interno. A escrita de envelopes de sucesso é compartilhada pelo cliente e pelo servidor. O cliente compara IDs numéricos diretamente e valida o resultado dinâmico preservando extensões e payloads arbitrários. |
| E7.1–E7.5 | [Benchmarks](../benchmarks), [relatório](PERFORMANCE.md), [testes concorrentes](../tests/protocol_tests.cpp), perf, Callgrind e DHAT. A leitura tipada sem DOM foi demonstrada no benchmark SAX, incluindo comparação de latência e alocações com o decoder de referência. | O leitor experimental não foi integrado ao transporte. A versão compacta melhora o p50 de payloads grandes, com maior quantidade acumulada de bytes alocados. |
| E8.1–E8.3 | [Cliente](../include/mcp/client.hpp) e [testes contra servidores C++ e Python](../tests/cpp_client_sdk.py). Os casos de paginação, bindings de tuplas e mapas, erros e validação de resultados estão nos [testes de protocolo](../tests/protocol_tests.cpp). | A verificação de inclusão retorna `unknown` para recursos fora do subconjunto. |
| E9.1–E9.4 | [Módulo](../modules/mcp.cppm), [teste de unidades mistas](../tests/module_tests.cpp), [consumidor](../examples/consumer/module.cpp), [launcher](../tests/cxx_execute_sdk.py) e [job hospedado de módulos](https://github.com/Fabio3rs/libmcp-cxx/actions/runs/48663270074/job/149569548909). | GCC 14 por headers passou. GCC 14.2 compilou a interface. O consumidor falhou com JSON e com registro tipado. Um [reprodutor isolado](VALIDATION.md) também falhou no GCC ao comparar vetores importados e passou no Clang 23.1.2. MSVC ficou fora dos toolchains exercitados. |
| E10 | [Gerador opcional](../tools/mcp_metadata_gen.cpp), [fixtures](../tests/metadata) e [documentação](DESIGN.md). A mesma reflexão consome metadata manual e gerada. | O frontend Clang permanece como extensão futura, conforme o escopo da etapa. |
| E11 | [README](../README.md), [MIT](../LICENSE), [NOTICE](../NOTICE.md), [validação](VALIDATION.md), [empacotamento](PACKAGING.md), [Windows hospedado](https://github.com/Fabio3rs/libmcp-cxx/actions/runs/48667993346/job/149586201825) e [macOS hospedado](https://github.com/Fabio3rs/libmcp-cxx/actions/runs/48667993346/job/149586201863). | Verificações dirigidas cobrem clang-tidy e includes. O repositório inclui configurações de clang-format e clang-tidy desde `e0d599a`. O resultado do CI cobre build, testes e empacotamento. O dry run com clang-format 23.1.2 apontou diferenças em 65 dos 66 arquivos C++ rastreados. O clang-tidy com a configuração do projeto foi executado nas seis unidades da biblioteca. Ainda há diagnósticos de estilo e a configuração completa não foi aplicada a toda a árvore. |

No Linux com GCC 14 e bibliotecas compartilhadas, o [exemplo de HTTP integrado](../examples/http_server.cpp) passou pela matriz do SDK Python em `/integrations/mcp`. O [smoke test](../tests/http_smoke.py) também verificou que a rota `/health` do host permanece acessível. A configuração passou nos 13 testes.

O [servidor stdio mínimo](../examples/minimal_stdio.cpp) demonstra uma função livre com erro tipado. O smoke test confirmou o schema numérico, o resultado de sucesso e o erro público no GCC 14.2 e no Clang 23.1.2 com ASan/UBSan. O fallback por exceção passou no Clang 18 com ASan/UBSan.

A [instalação user-local](../README.md#user-local-installation-linux-no-root-required)
foi exercitada fora do checkout com Clang 23.1.2 e libc++. O launcher
descobriu o módulo instalado por pkg-config, reutilizou o cache e serviu
duas sessões do SDK Python. O consumidor convencional por `find_package`
também passou. O [job de módulos](../.github/workflows/ci.yml) recompila
o pacote e seus consumidores em builds separados com libstdc++ e libc++.

As execuções desta auditoria foram locais. A referência hospedada das nove verificações do baseline está em [VALIDATION](VALIDATION.md).
