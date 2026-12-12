# AGENTS.md — libmcp-cxx

Instruções permanentes de engenharia para agentes que trabalham neste repositório.
Aplicam-se a toda a árvore, salvo instruções mais específicas em um `AGENTS.md`
de subdiretório. O GOAL ou pedido atual define o escopo da tarefa; este arquivo
estabelece as regras de implementação, manutenção e validação.

## 1. Identidade e objetivos do projeto

O libmcp-cxx é um SDK experimental, independente e open source (MIT), para
clientes e servidores Model Context Protocol em C++23.

Preservar seus objetivos fundamentais:

- API static-first: contratos tipados, inferência de tipos, Concepts, reflexão
  por descritores e geração de JSON Schema a partir da mesma fonte de verdade.
- Registro dinâmico opt-in para aplicações com catálogos e schemas externos.
- Suporte às revisões MCP 2025-11-25 e 2026-07-28, respeitando suas diferenças.
- Stdio simples e HTTP opcional; extensões e integrações conforme configuração
  e negociação de capabilities.
- RAII, ownership explícito, previsibilidade de recursos e baixo overhead.
- API composável por modificadores variadic, inspirada no cpprequests.
- Consumo por headers, módulos C++ (`import mcp;`), CMake, pkg-config, Conan,
  CPack, subprojetos e integração com cxx_execute/LLVMUP.
- Portabilidade entre Linux, Windows e macOS, sem dependência obrigatória de GUI.

O SDK deve servir tanto a um script C++ pequeno quanto a uma aplicação maior
que controla seu próprio runtime. Não impor a arquitetura dos exemplos ou dos
consumidores ao core da biblioteca.

## 2. Antes de modificar código

- Inspecionar `git status`, HEAD, diff local e instruções aplicáveis. Preservar
  alterações preexistentes do usuário e de outros agentes.
- Ler os arquivos afetados e os testes correspondentes. Não classificar uma
  funcionalidade como ausente apenas porque a documentação está desatualizada.
- Consultar `docs/DESIGN.md`, `docs/STATUS.md`, `docs/VALIDATION.md`,
  `docs/SOURCES.md`, `docs/PACKAGING.md` e `docs/PERFORMANCE.md` conforme a tarefa.
- Identificar os contratos públicos, invariantes, dependências e caminhos de
  execução atingidos pela alteração. Considerar cliente e servidor, as duas
  revisões MCP e os transportes relevantes.
- Para tarefas extensas, manter um plano verificável por etapas. Não transformar
  hipóteses, TODOs ou itens de um plano em funcionalidades supostamente prontas.

## 3. Referências normativas e interoperabilidade

Usar as especificações MCP como autoridade normativa, distinguindo MUST,
SHOULD e MAY. Fixar e registrar versões das referências consultadas:

- https://modelcontextprotocol.io/specification/2025-11-25
- https://modelcontextprotocol.io/specification/2026-07-28
- https://github.com/modelcontextprotocol/modelcontextprotocol
- https://github.com/modelcontextprotocol/conformance
- https://github.com/modelcontextprotocol/ext-tasks
- https://github.com/modelcontextprotocol/ext-apps

Usar os SDKs independentes e as normas JSON Schema, JSON-RPC, SSE, URI Templates,
HTTP e OAuth pertinentes para validar interoperabilidade. Observar as revisões
fixadas em `docs/SOURCES.md` e nos lockfiles. Não adotar uma revisão posterior
ou um draft sem análise de compatibilidade.

O comportamento de um SDK de referência ou do conformance runner é evidência,
mas não substitui a especificação. Quando houver divergência, registrar o
cenário, a versão, a regra normativa e uma verificação independente.

Preservar a separação entre os lifecycles legacy e moderno. Anunciar somente
capabilities e extensões efetivamente implementadas e habilitadas. Preservar
campos externos permitidos pelo protocolo, inclusive metadata e schemas.

## 4. Arquitetura e refatoração

- Manter separação entre reflexão/descritores, codecs, schemas, envelopes e
  validação protocolar, registry, runtime, transporte e autorização.
- Preservar os targets existentes `mcp::core`, `mcp::stdio`, `mcp::http` e
  `mcp::module`, conforme os componentes habilitados. O caminho stdio/core
  não deve exigir HTTP, OpenSSL, Qt ou serviços externos.
- Compartilhar a lógica comum entre caminhos tipados e dinâmicos, revisões e
  transportes quando a semântica permitir. Evitar implementações paralelas da
  mesma regra de protocolo ou configuração.
- Refatorar oportunisticamente código legado ou duplicado na área trabalhada,
  desde que haja benefício concreto e testes suficientes. Preferir extrações
  pequenas e coesas; separar alterações mecânicas de mudanças semânticas.
- Não fragmentar artificialmente estado compartilhado, registries ou ownership
  apenas para reduzir a quantidade de linhas de um arquivo.
- Manter o registry imutável como caminho padrão eficiente. Alterações de
  registry em runtime exigem semântica explícita de publicação, geração de
  catálogo, cursores, notificações e lifetime de operações em voo.
- Preferir implementação não-template para runtime e protocolo quando o tipo
  concreto não for necessário. Usar templates onde trazem garantias estáticas
  ou eliminam duplicação real.
- Não reescrever subsistemas inteiros, introduzir frameworks ou adicionar targets
  de produção sem justificar o benefício e o custo.

## 5. API C++ e convenções de implementação

Usar C++23 e seguir a configuração de estilo existente (`.clang-format`,
`.clang-tidy`). Identificadores e comentários técnicos de código devem seguir
as convenções já utilizadas. Não reformatar arquivos alheios à tarefa.

- Preferir value types, RAII, `std::span`, `std::string_view`, `std::optional`,
  `std::variant`, Concepts e `std::expected` quando adequados ao contrato.
- Tornar lifetimes de views, referências e callbacks explícitos. Dados que
  atravessam operações assíncronas devem possuir ownership adequado.
- Não presumir que memória ou ABI de STL, JSON e bibliotecas compartilhadas
  sejam intercambiáveis entre compiladores, runtimes e configurações diferentes.
- Evitar macros, type erasure, alocações e dependências desnecessárias. Utilizar
  fallbacks portáveis quando a biblioteca padrão não oferecer uma feature.
- Manter verificações estáticas dos contratos. Não trocar `if constexpr` por
  `if` nem relaxar Concepts apenas para satisfazer um compilador; preferir uma
  reformulação equivalente e uma regressão de portabilidade.
- Preservar a distinção entre campo ausente, `null`, default e valor explícito,
  bem como as direções Input/Output da reflexão e dos codecs.
- Não publicar campos internos de modelos por acidente. Manter aliases,
  constraints, validação de valores e schemas em concordância.
- Não confundir comparação de compatibilidade de schemas com validação completa
  de JSON Schema. Preservar schemas externos e extensões desconhecidas válidas.
- Manter compatibilidade das APIs públicas sempre que possível; documentar
  mudanças incompatíveis, migração e versão apropriada.

### Modificadores composáveis

Reutilizar `ConfigurationModifier` e a infraestrutura de
`include/mcp/configuration.hpp`. O padrão desejado é:

```cpp
(std::forward<Modifiers>(modifiers)(configuration), ...);
```

Os modificadores operam sobre a configuração canônica ou sobre builders
apropriados; o runtime recebe a configuração resultante. Permitir argumentos
customizados do consumidor, sem exigir herança ou registry global.

Preservar a API baseada em structs e os builders fluentes existentes.
Especificar ordem, precedência, repetição, conflito e ownership de cada
modificador; validar a configuração final antes de realizar I/O. Evitar
sobrecargas ambíguas, inclusive chamadas sem argumentos. Usar perfect forwarding
quando necessário e testar objetos move-only onde o contrato os admitir.

Ao alterar uma API pública, verificar seus includes, exports de módulos,
visibilidade de símbolos, documentação e consumidores instalados.

## 6. Runtime, concorrência e limites

- Preservar o caminho síncrono mínimo e inicializar recursos opcionais de forma
  lazy quando possível. Evitar threads por operação quando uma infraestrutura
  compartilhada oferecer melhor custo e lifecycle.
- Documentar quais objetos podem ser usados concorrentemente, quais exigem um
  coordenador, em que thread callbacks executam e se admitem reentrância.
- Manter admission control, backpressure, correlação de IDs, deadline absoluto,
  cancelamento cooperativo e shutdown com responsabilidades explícitas.
- Uma operação cancelada ou expirada antes de começar não deve iniciar I/O ou
  executar efeitos de domínio. Operações em voo devem respeitar suas garantias
  documentadas; não prometer interromper callbacks não cooperativos.
- Garantir completion única. Tratar corridas entre timeout, cancelamento,
  resposta, falha de transporte, expiração e fechamento.
- Não executar callbacks externos sob locks globais de infraestrutura, salvo
  contrato deliberado e documentado. Evitar joins sob locks incompatíveis.
- Para execução assíncrona, assegurar que dados e estado sobrevivam até a última
  utilização. Não deixar trabalho destacado depender de objetos destruídos.
- Preservar limites de mensagens, profundidade JSON, admissão, filas, catálogos,
  cursores, Tasks, continuações, streams e payloads multimodais. Considerar
  limites individuais e acumulados.
- Distinguir orçamento de bytes serializados de memória real retida, cópias
  temporárias e RSS. Não truncar silenciosamente resultados ou eventos.
- Em erro de transporte que invalide a correlação ou o framing, encerrar ou
  invalidar a conexão conforme o contrato, em vez de reutilizá-la indevidamente.

### Tasks, MRTR e subscriptions

Manter lifecycle e transições terminais coerentes; não confundir TTL do handle
MCP com lifetime da operação de domínio. Permitir conclusão externa sem manter
um worker bloqueado. Preservar a negociação e os fallbacks compatíveis.

As continuações MRTR devem preservar a associação ao estado emitido pelo
servidor e às condições de retomada. Não reexecutar efeitos de domínio de forma
acidental. Preservar correlação, autorização, expiração e proteção contra
reutilização indevida de estado.

Subscriptions devem ter filas limitadas, cancelamento, expiração, tratamento de
perda de eventos e integração com a autorização do host. Manter as diferenças
entre a entrega legacy e moderna e a capacidade reservada para operações curtas.

## 7. Autorização, transporte e dados

- Preservar os defaults de implantação HTTP e o opt-in explícito para acesso
  remoto. Exemplos sem autenticação devem usar desenvolvimento local explícito.
- Manter autenticação e autorização separadas do registro, das annotations e
  da tipagem. Metadata do cliente não constitui identidade autenticada.
- Preservar isolamento de identidades, scopes, sessões, Tasks, cursores,
  continuações, subscriptions e caches. Revalidar acesso quando exigido pelo
  lifecycle e pelas políticas do host.
- Usar bibliotecas estabelecidas para criptografia e verificação de tokens.
  Não adicionar um authorization server, armazenamento obrigatório de segredos
  ou dependência obrigatória de TLS ao core.
- Distinguir garantias oferecidas pelo SDK das obrigações do host, proxy,
  provider OAuth e backend de transporte. Manter TLS e validação de certificados
  nas integrações que os exigem.
- Não registrar credenciais, tokens, dados sensíveis ou conteúdo privado em
  logs, fixtures, dumps publicados ou relatórios. Usar dados sintéticos nos testes.
- Manter logs stdio fora de stdout, reservado às mensagens MCP.
- MCP Apps publica contratos e assets; renderização e sandbox pertencem ao
  host. Visibilidade e CSP não substituem autorização.
- Conteúdo multimodal recebe bytes produzidos pela aplicação; não impor codecs
  de imagem, áudio, CAD ou frameworks gráficos ao SDK.

## 8. Builds, toolchains e dependências

Usar os presets e scripts existentes. CMake mínimo do core: 3.24; módulos:
3.28 ou superior, com compilador e scanner compatíveis. Conferir os requisitos
atuais no CMake antes de alterá-los.

```sh
cmake --preset stdio
cmake --build --preset stdio --parallel 2
ctest --preset stdio --no-tests=error

cmake --preset http
cmake --build --preset http --parallel 2
ctest --preset http --no-tests=error
```

Usar diretórios de build separados para toolchains, STLs, sanitizers, módulos e
configurações de linkage. Não reaproveitar caches incompatíveis nem substituir
o ambiente do usuário. Preferir dependências e toolchains já disponíveis.
Limitar paralelismo à memória e CPU do ambiente.

Preservar a ordem de descoberta documentada em `cmake/McpDependencies.cmake` e
`docs/PACKAGING.md`: targets do consumidor, dependências locais e fallback de
obtenção conforme configuração. Usar `MCP_FETCH_DEPENDENCIES=OFF` quando se
pretender validar uma build offline com dependências já disponíveis.

Não atualizar dependências, versões de protocolo, lockfiles ou actions de CI
sem motivo e verificação de compatibilidade. Preservar pins e licenças.

Validar os toolchains relevantes (GCC, Clang, WinLibs/MinGW, MSVC e macOS).
Respeitar as combinações de compilador, runtime e STL registradas nos workflows.
Usar LLVMUP e cxx_execute nos caminhos já previstos; não impor essas ferramentas
a todos os consumidores.

## 9. Testes e critérios de validação

Toda correção de comportamento deve ter uma regressão adequada quando viável.
Testes devem ser independentes, determinísticos e limitados por tempo; usar
sincronização explícita em vez de sleeps arbitrários sempre que possível.

Selecionar os gates conforme o impacto:

| Mudança | Validação esperada |
| --- | --- |
| Reflexão, Concepts, codecs, schemas | `typing`, contratos de schema, testes positivos e negativos, módulos |
| Protocolo, registry, cliente ou servidor | `protocol`, stdio, HTTP quando aplicável e conformidade |
| Runtime, memória ou concorrência | Regressões dirigidas, cancelamento/shutdown, sanitizers e repetição |
| HTTP, SSE, OAuth ou mTLS | Cenários HTTP individuais, testes de integração e configurações afetadas |
| API pública | Exemplos, headers, `import mcp;`, consumidor externo |
| CMake, dependências ou empacotamento | Instalação, relocação, archives, pkg-config, Conan e subprojeto |
| Otimização ou refatoração ampla | Gates anteriores, mais comparação de performance quando pertinente |

Executar testes direcionados durante o desenvolvimento e a matriz pertinente
antes de concluir. Usar `.github/workflows/ci.yml` como referência das
configurações hospedadas. Para regressões de concorrência, considerar ASan,
UBSan e TSan onde suportados; utilizar o fuzzing existente quando alterar
parsers e validação de mensagens.

Não desabilitar testes, reduzir assertions, suprimir diagnósticos ou mascarar
falhas para obter um CI verde. Justificar skips e limitações reais. Não declarar
que um gate passou se ele foi ignorado, não executado ou ainda está em andamento.

### Conformance e interoperabilidade

Consultar `tests/conformance/README.md` e `.github/workflows/conformance.yml`.
Executar os dois papéis nas duas revisões, os gates adicionais e os testes
independentes com os SDKs Python/TypeScript conforme o impacto.

Manter o runner e seus lockfiles fixados. O baseline é um contrato explícito:
registrar somente exceções justificadas, por cenário, check e gravidade.
Investigar regressões e entradas obsoletas. Não enfraquecer validações do SDK
para contornar inconsistências de fixtures ou do runner. Preservar os testes
complementares de MRTR enquanto forem necessários.

### Empacotamento

Utilizar `scripts/verify.py` para as verificações de instalação e consumidores:

```sh
python3 scripts/verify.py --http --build-dir build/verify-http
python3 scripts/verify.py --http --shared --subproject \
    --build-dir build/verify-shared --archives-dir build/packages
```

Usar `--mtls` junto de `--http`, `--python-sdk` com o ambiente de dependências
apropriado e `--offline` para verificação sem obtenção de dependências.
Preservar os testes do prefixo relocado, dos TGZ/ZIP extraídos e dos consumidores
reais. Não instalar no sistema ou sobrescrever a instalação pessoal sem pedido.

## 10. Distribuição e compatibilidade

Mudanças na interface de distribuição devem considerar, conjuntamente:

- CMake build/install interfaces e componentes do `mcp_cppConfig.cmake`.
- Conan e `test_package/`.
- Arquivos pkg-config e resolução por cxx_execute.
- CPack, relocação, dependências vendorizadas e licenças.
- Headers e interface de módulo em `modules/mcp.cppm`.
- Exports de DLL, runtime e consistência de feature macros do cpp-httplib.
- Subprojetos que já fornecem seus próprios targets de dependências.

Para Windows, manter consistentes as definições públicas do componente HTTP
(`WIN32_LEAN_AND_MEAN`, `NOMINMAX`, `_WIN32_WINNT`, `WINVER`) em CMake, Conan e
pkg-config. Preservar o teste de consumidor que inclui `windows.h` antes do
Winsock 2. Documentar requisitos de ABI e macros compartilhadas pelo host.

Atualizar `SHA256SUMS` conforme a política de cobertura existente quando os
arquivos abrangidos mudarem ou novos arquivos de distribuição forem adicionados.
Não incluir o manifesto no próprio hash. Verificar com `sha256sum --check
--quiet SHA256SUMS` onde disponível. Não incluir builds, caches ou artefatos
locais nos pacotes de fontes.

## 11. Performance e refatorações mensuráveis

Consultar `benchmarks/` e `docs/PERFORMANCE.md`. Antes de otimizar, definir uma
hipótese e medir o baseline; depois, repetir as mesmas condições. Registrar
commit, hardware, compilador/STL, flags, configuração e workload.

Medir conforme o problema: latência, throughput, alocações, bytes, RSS/pico,
threads, startup, tamanho de binários, compile time e build incremental.
Distinguir custos do transporte, JSON, codecs, callback e serialização.

Preservar o baixo custo do caminho mínimo. Comparar também catálogos grandes,
concorrência, Tasks, subscriptions e conteúdo multimodal quando relevantes.
Não adotar um backend, pool, cache ou caminho de serialização mais complexo
apenas com base em intuição. Registrar regressões e trade-offs.

## 12. Documentação, escopo e entrega

- Atualizar README e exemplos quando o uso público mudar; DESIGN para contratos
  arquiteturais; STATUS para cobertura real; VALIDATION para evidências;
  PERFORMANCE para medições; PACKAGING para distribuição; SOURCES para referências.
- Manter instruções e exemplos executáveis. Seguir o idioma da seção existente;
  não fazer traduções ou reestruturações documentais alheias à tarefa.
- Não misturar objetivos temporários, resultados de uma rodada específica ou
  listas extensas de backlog neste AGENTS.md. Usar o GOAL e os documentos de
  projeto apropriados.
- Não modificar repositórios consumidores, alterar instalações do usuário,
  publicar pacotes/releases, realizar push ou abrir PRs sem autorização para
  essas ações. Manter exemplos representativos dentro deste repositório.
- Não versionar arquivos temporários, logs de sessões de agentes, dumps,
  caches, builds, credenciais, arquivos de configuração pessoais ou planos
  locais de execução.
- Quando commits fizerem parte do pedido, produzi-los pequenos, coerentes e
  revisáveis, preservando alterações não relacionadas. Não reescrever histórico.

### Definition of done

Antes de encerrar uma tarefa, verificar:

1. O objetivo e os contratos afetados foram atendidos sem alterações alheias.
2. Há regressões ou testes apropriados; os gates executados possuem evidência.
3. APIs, módulos, distribuição e documentação permanecem consistentes.
4. Não há falhas novas ignoradas nem arquivos temporários incluídos no diff.
5. O relatório final identifica alterações, testes e comandos executados,
   resultados, decisões, limitações e pendências reais.

Quando a validação completa depender de um ambiente indisponível, entregar o
máximo verificável, indicar precisamente os gates não executados e não afirmar
que foram aprovados. Distinguir problemas reproduzidos, observações de revisão
estática e hipóteses ainda não confirmadas.

