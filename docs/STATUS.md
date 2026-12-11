# Suporte por revisão

| Revisão e transporte | Servidor | Cliente |
| --- | --- | --- |
| 2025-11-25 stdio | Handshake, ping, tools, resources e prompts. Workers e cancelamento por ID opcionais. | Handshake, ping, listagem, chamadas dinâmicas e tipadas, leitura de resources. |
| 2025-11-25 HTTP | Sessões com expiração e DELETE, tools, resources e prompts. | POST com sessão, JSON ou SSE finito, tools e resources. |
| 2026-07-28 stdio | Descoberta, capabilities por requisição, identificação, tools, resources, prompts e Tasks. | Descoberta explícita ou sondagem, resultados tipados, polling, atualização e cancelamento de Tasks. |
| 2026-07-28 HTTP | POST sem sessão, conferência de versão, método, nome e parâmetros anotados, tools, resources, prompts e Tasks. | Metadados, cabeçalhos padrão e parâmetros anotados por requisição, recursos por URI e operações de Tasks por ID. |

| Contrato | 2025-11-25 | 2026-07-28 |
| --- | --- | --- |
| Seleção de versão | `initialize` estabelece uma sessão. | `server/discover` informa as versões disponíveis. |
| Identificação e capabilities | Cliente e servidor trocam esses dados no handshake. | A requisição traz a revisão, as capabilities e a identidade opcional do cliente. O resultado traz a identidade do servidor. |
| Saída de ferramenta | `structuredContent` é um objeto. O envelope `value` representa resultados escalares, arrays e null. | `structuredContent` pode conter qualquer valor JSON conforme o schema. A ausência do campo e o valor null têm representações distintas. |
| Trabalhos | O host pode executar callbacks em workers e observar o token de cancelamento. | O host também pode habilitar Tasks. O cliente negocia a extensão por requisição e pode consultar, atualizar e cancelar o trabalho. |

A API de registro dinâmico é opt-in. Os contratos tipados usam o mesmo callback
nas duas revisões. Os testes com o SDK Python exercitam tools em ambos os
transportes. Os testes C++ cobrem o ciclo de Tasks com entrada externa no
dispatcher e criação e polling em loopback HTTP.

O servidor anuncia `prompts` quando há templates registrados. Nas duas
revisões, a listagem cabe em uma página e o registro fecha ao começar a
servir, inclusive com tools dinâmicas. O cliente C++ ainda não tem métodos
dedicados para Prompts. Autocomplete, alterações da lista e pedidos de
entrada adicional durante a renderização ficam para uma etapa posterior.
Na revisão moderna, `prompts/get` com `requestState` ou `inputResponses`
retorna `-32602` antes de executar o callback.

**Limites atuais.** Em stdio, o cliente aguarda três segundos pela descoberta
antes de iniciar o handshake legacy. O prazo é configurável. Depois do
handshake, a leitura síncrona depende do processo ou do encerramento do pipe.
O cliente mantém uma operação de aplicação em voo. Em HTTP moderno, fechar a
conexão dedicada interrompe uma chamada cooperativa. Templates de
resources e subscriptions continuam pendentes. O store de Tasks usa memória
local com TTL e precisa ser separado por domínio de autorização pelo host.
As verificações locais descritas em VALIDATION cobrem um subconjunto da
conformance oficial. O clang-format passou nos 73 arquivos C++ e o clang-tidy
passou nas sete unidades de tradução da biblioteca com os diagnósticos
configurados tratados como erros.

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
