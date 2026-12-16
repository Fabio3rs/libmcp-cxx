# Baseline de conformidade MCP

As fixtures C++ exercitam as APIs públicas do SDK nos dois papéis. O servidor
registra tools de conteúdo e erro, resources e prompts esperados pelo runner.
O cliente executa os fluxos que o SDK já suporta, usando a revisão e o
contexto fornecidos pelo runner oficial. Ambos usam Streamable HTTP em loopback.

## Contrato independente das mensagens

[`protocol_contract.py`](protocol_contract.py) valida, com `jsonschema`
Draft 2020-12, as mensagens que as APIs públicas de cliente e servidor
escrevem, contra os `schema.json` fixados em [`schemas/`](schemas). O
[fixture](protocol_fixture.cpp) conecta um `Client` a um `Server` em
processo, nas duas revisões, em cenários mínimo e completo (com `clientInfo`
e `serverInfo` completos, instruções e `_meta` da aplicação), além de um
cenário 2026-07-28 com `serverInfo` publicado só na descoberta.

O [manifesto](coverage_manifest.json) declara os contratos verificados:
inicialização e descoberta nos dois sentidos, `Implementation` e os campos
reservados de `_meta`, inclusive `io.modelcontextprotocol/serverInfo`. Cada
caminho declarado pelo schema deve aparecer nas amostras ou constar de
[`schema_gaps.json`](schema_gaps.json) com estado (`unexercised`,
`unsupported`, `passthrough`, `not_applicable` ou `deferred`), motivo e
referência normativa. Uma exceção cujo caminho passa a ser observado falha,
assim como um contrato sem amostras. Essa medida cobre as fixtures; um campo
pode estar implementado e não exercitado.

Na leitura, o script gera um resultado máximo a partir do schema, entrega-o
ao cliente C++ e confere que as APIs tipadas expõem cada campo modelado.
Depois troca o tipo de cada campo, um por vez, e exige a rejeição.

```sh
cmake --build build/stdio --target mcp_protocol_contract_fixture
python3 tests/conformance/protocol_contract.py build/stdio/mcp_protocol_contract_fixture
MCP_CONTRACT_REPORT=1 python3 tests/conformance/protocol_contract.py \
  build/stdio/mcp_protocol_contract_fixture   # relatório por caminho
```

O CTest `protocol_schema_contract` retorna 77 sem `jsonschema`. Com
`MCP_REQUIRE_JSONSCHEMA=1`, como nos workflows, a dependência ausente é erro.

## Execução

```sh
cmake -S . -B build/conformance -G Ninja \
  -DMCP_ENABLE_HTTP=ON -DMCP_BUILD_CONFORMANCE_FIXTURE=ON
cmake --build build/conformance --target mcp_conformance_fixture

mkdir -p build/conformance-npm
cp tests/conformance/package.json tests/conformance/package-lock.json build/conformance-npm/
npm ci --prefix build/conformance-npm

python3 tests/conformance/run.py \
  build/conformance-npm/node_modules/.bin/conformance \
  build/conformance/mcp_conformance_fixture build/conformance-results
```

O mesmo lockfile fixa o SDK TypeScript oficial em `1.32.2`. O CI também
executa o [teste de interoperabilidade HTTP](../typescript_sdk.mjs) nos
dois papéis. O cliente TypeScript chama o servidor C++ em paralelo e o
cliente C++ percorre um catálogo paginado, valida o contrato da tool
encontrada na segunda página e faz chamadas assíncronas ao servidor TypeScript.

```sh
cmake --build build/conformance --target mcp_http_server mcp_http_client_demo
timeout 45s node tests/typescript_sdk.mjs build/conformance-npm/package.json \
  build/conformance/mcp_http_server build/conformance/mcp_http_client_demo
```

O lockfile fixa o runner em `0.2.0-alpha.12`. Cada execução guarda os
relatórios em um diretório próprio. O runner usa os conjuntos oficiais
`--requirements 2025-11-25` e `--requirements 2026-07-28`, em quatro
execuções independentes.

A fixture de servidor de 2026 habilita subscriptions e registra as tools que
o runner chama para disparar notificações de alteração de tools e prompts.
O cenário oficial verifica a confirmação, a correlação por ID, a filtragem
e a entrega dos dois tipos de notificação.

O gate também verifica nove cenários da extensão Tasks com a fixture
C++ moderna. Eles cobrem lifecycle, negociação, formatos de resposta,
ausência de `requestState` no envelope da Task, input parcial, cabeçalhos,
dispatch e erro de capability. O runner lista notificações de status
como opcionais. A composição verifica que a primeira rodada MRTR pede
input sem alocar uma Task, a segunda devolve uma Task sem expor
`requestState`, e o resultado final usa o valor dado pelo cliente.

Nas duas revisões, o gate verifica os cenários oficiais de preservação
de JSON Schema 2020-12 nos dois papéis. A fixture de servidor anuncia
um schema externo com referências locais, composição e condicionais.
A fixture cliente transmite o schema recebido de volta ao runner,
que compara os campos originais. Em 2026-07-28, o gate também verifica
os cabeçalhos `Mcp-Param-*` com valor literal ou Base64 e rejeições por
ausência, divergência ou Base64 inválido.

Nos cenários OAuth do cliente, a fixture usa as APIs públicas para ler o
desafio Bearer e descobrir os metadados do recurso e do emissor. O runner
fixado publica seus endpoints via HTTP. Para exercitar as mesmas validações
de URL do SDK, a fixture representa esses endereços como HTTPS e faz os GETs
em loopback literal, sem redirects. Esse adaptador é exclusivo dos testes.
O cenário `auth/token-endpoint-auth-none` também cobre cadastro de cliente
público, autorização com PKCE S256, troca de código e uma listagem MCP
autenticada. `auth/pre-registration` exercita uma troca com HTTP Basic
usando as credenciais pré-registradas fornecidas pelo runner. A fixture usa
OpenSSL 3 Crypto para o hash de PKCE. As fixtures também exercitam cadastro
dinâmico com `client_secret_basic` e `client_secret_post`, e a validação do
emissor no callback de autorização.

Os cenários de scopes cobrem a seleção inicial e a reautorização após
`insufficient_scope`. A fixture reutiliza o registro do cliente e solicita
a união dos scopes anteriores e dos novos. Repete a tool de teste uma vez
após o 403 explícito. O cenário com recusas persistentes encerra na
primeira recusa autenticada.

O cenário CIMD usa o URL fixo que o runner reconhece como client ID.
O runner verifica o identificador enviado, e não faz o GET do documento.
Na migração de emissor, a fixture redescobre o recurso após o 401, registra
um novo cliente e repete apenas a listagem de tools. O runner verifica o
novo cadastro e a ausência do identificador anterior no novo emissor.

## Manutenção

Os arquivos JSON registram falhas, avisos e checks ignorados por cenário e
ID. As entradas de falhas e avisos incluem a gravidade. O gate falha quando
falta um relatório obrigatório, um check muda de gravidade, surge um
resultado inesperado ou uma entrada do baseline fica obsoleta. Cenários
opcionais continuam registrados nos relatórios, com a pontuação definida
pelo runner oficial. Use `--raw` para obter os resultados sem o gate local.
Depois de corrigir uma lacuna, confira o relatório e remova as entradas
correspondentes do baseline.

O baseline atual registra dois avisos de MRTR no servidor moderno. O
cliente ignora o cabeçalho legado de sessão das respostas das fixtures
modernas do runner. Na revisão moderna, os checks de cabeçalho para
`initialize` e `notifications/initialized` são ignorados pelo runner
porque a negociação usa `server/discover`.
No cenário `request-metadata`, o mock aceita `tools/call` sem anunciar
tools. O adaptador da fixture completa a descoberta e o catálogo recebidos
pelo cliente. O runner observa as requisições HTTP emitidas pelo SDK
com os modificadores de elicitação, roots e sampling.

Nos cenários MRTR, a fixture usa estado opaco de uso único. Os checks
de resposta ausente e parâmetros extras do runner fixado omitem
`requestState` no envio de `inputResponses`. O SDK rejeita essa retomada.
O teste de protocolo C++ e o gate HTTP complementar verificam a rejeição
sem estado e exercitam ambas as situações com um identificador válido.
O gate HTTP roda contra a mesma fixture antes do runner oficial. Ele também
verifica que uma retomada concluída consome o identificador e rejeita replay.
A opção `--raw` executa somente o runner, sem o gate complementar.
[Retomada MRTR no MCP 2026-07-28](https://modelcontextprotocol.io/specification/2026-07-28/basic/patterns/mrtr). O cenário moderno de roots exercita a solicitação e a retomada
com a lista de URIs fornecida pelo cliente. Os cenários modernos de sampling
cobrem o fluxo isolado e uma rodada combinada com elicitação e roots.

O cenário legado de defaults de elicitação do cliente usa um stream GET
independente para entregar a solicitação. A fixture habilita essa escuta
e confirma os defaults por meio do callback de elicitação.

No cenário de estado MRTR do cliente, o runner fixado aprova o check de
`resultType` ausente quando o cliente envia a chamada sem tentar retomá-la.
A fixture e o teste de protocolo verificam explicitamente que o cliente
rejeita o resultado sem discriminador, conforme a revisão final.
[Formato de respostas MCP 2026-07-28](https://modelcontextprotocol.io/specification/2026-07-28/basic#result-responses)

[Runner e conjuntos oficiais de requisitos](https://github.com/modelcontextprotocol/conformance#conformance-requirements)
