# Validação executada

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

### Tipagem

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

## Limites da evidência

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
