# Fontes e rastreabilidade

## Revisões do protocolo

As duas referências são as tags finais do repositório oficial. Os hashes abaixo
cobrem os bytes de `schema/<revisão>/schema.ts` (definição normativa) e
`schema/<revisão>/schema.json` (projeção gerada), obtidos pelos commits indicados.

| Tag | Commit | SHA-256 de schema.ts | SHA-256 de schema.json |
| --- | --- | --- | --- |
| [2025-11-25](https://github.com/modelcontextprotocol/modelcontextprotocol/tree/38c84e9f93ad191d9eb26d92b945d17bd0efcaf3/schema/2025-11-25) | `38c84e9f93ad191d9eb26d92b945d17bd0efcaf3` | `0845473b20273dae35df6651b831540be3d5866a42d0ad324e4a06caaa398a07` | `1ffe4c5577974012f5fa02af14ea88df4b7146679df1abaaad497c8d9230ca8a` |
| [2026-07-28](https://github.com/modelcontextprotocol/modelcontextprotocol/tree/5f5440bb26a62e2cf3440b92da5a667efa03b267/schema/2026-07-28) | `5f5440bb26a62e2cf3440b92da5a667efa03b267` | `742750af0bb8c716e7030c4977c992b55d1adc4407e9e66997db5846baedc2cd` | `ef70b61f99b6d2e5e3b46863822eab08dff6a45bedc7a08914e0e5b133f40203` |

O verificador independente de contratos
([`protocol_contract.py`](../tests/conformance/protocol_contract.py)) usa
cópias desses dois `schema.json` em `tests/conformance/schemas/<revisão>/`.
O [manifesto de cobertura](../tests/conformance/coverage_manifest.json)
registra os mesmos commits e SHA-256 da tabela, e o script recusa um arquivo
com hash diferente. Atualizar uma revisão exige trocar o arquivo, o pin e a
análise de compatibilidade correspondente.

Nas duas revisões, `Implementation` (`clientInfo` e `serverInfo`) tem `name`
e `version` obrigatórios e `title`, `description`, `websiteUrl` e `icons`
opcionais. `instructions` é um campo opcional de `InitializeResult`
(2025-11-25) e de `DiscoverResult` (2026-07-28); o cliente decide se o usa.
Em 2026-07-28, `ResultMetaObject` reserva
`io.modelcontextprotocol/serverInfo`, que o servidor SHOULD incluir em toda
resposta salvo configuração em contrário, e `RequestMetaObject` reserva
`io.modelcontextprotocol/clientInfo`. Ambos são autodeclarados e não devem
orientar decisões de segurança.

O RC de julho corresponde a `9d700ed62dcf86cb77475c9b81930611a9182f46`.
As regras de negociação, metadados e transporte usadas aqui pertencem à
[especificação final](https://modelcontextprotocol.io/specification/2026-07-28)
e ao seu [changelog](https://modelcontextprotocol.io/specification/2026-07-28/changelog).

A extensão Tasks v0.2.3 está fixada em
`cc9aaac1047a9440b07486e38f37060bbebeef4c`. O arquivo datado tem SHA-256
`5fc22b9b5ff248703927c69855f751a061c2d6170f4dc3923204452f859f91a5`.
[Especificação da extensão](https://github.com/modelcontextprotocol/ext-tasks/blob/cc9aaac1047a9440b07486e38f37060bbebeef4c/specification/2026-07-28/tasks.md).

Para interoperabilidade, o SDK Python 2.3.0 testa descoberta antes de inicializar
e trata erros de conexão separadamente de rejeições JSON-RPC. No C++, a
classificação da resposta deve seguir o transporte. Em stdio, um erro de versão
com a lista de revisões identifica um servidor moderno. Em HTTP, o cliente
também deve inspecionar o corpo do 400 para reconhecer erros de cabeçalho ou
capability. Uma falha de conexão após enviar uma chamada pode deixar seu
resultado desconhecido. [SDK Python v2.3.0](https://github.com/modelcontextprotocol/python-sdk/blob/2118f14f8a19bc158d8a1cf90af58d85d187f849/src/mcp/client/_probe.py),
[versionamento](https://modelcontextprotocol.io/specification/2026-07-28/basic/versioning),
[cenários oficiais de conformance v0.1.16](https://github.com/modelcontextprotocol/conformance/tree/21a9a2febd7100d7c17ac1021ee7f2ed9f66a1e0).

O SDK oficial C# v2.3.0, no commit `9a32782`, é uma referência de
interoperabilidade para a descoberta moderna. A release documenta que
`server/discover` pode omitir a identidade do servidor em MCP 2026-07-28.
O cliente C++ aceita a descoberta sem esse metadado e desconsidera
identificações protocoladas ao tomar decisões de autorização.
[SDK C# v2.3.0](https://github.com/modelcontextprotocol/csharp-sdk/releases/tag/v2.3.0).

## MCP Apps

O G11 usa a revisão estável `2026-01-26` da extensão
`io.modelcontextprotocol/ui`, publicada no commit
`298e884ec3f02daba085acdb02042d73bd00b355` de `ext-apps`.
[Especificação fixada](https://github.com/modelcontextprotocol/ext-apps/blob/298e884ec3f02daba085acdb02042d73bd00b355/specification/2026-01-26/apps.mdx).

| Revisão MCP | Anúncio do cliente | Descoberta do servidor |
| --- | --- | --- |
| 2025-11-25 | `capabilities.extensions` na requisição `initialize` | `capabilities.extensions` no resultado de `initialize` |
| 2026-07-28 | `extensions` em `params._meta["io.modelcontextprotocol/clientCapabilities"]` por requisição | `capabilities.extensions` em `server/discover` |

Os descritores da extensão e os assets permanecem os da revisão estável.
Na revisão MCP moderna, o SDK aplica a negociação de extensões por
requisição. [Extensões no SDK TypeScript](https://ts.sdk.modelcontextprotocol.io/v2/advanced/extensions.html).

O teste de integração deve abrir o exemplo HTML/JavaScript num host
independente, como o `basic-host` de `ext-apps`. O servidor C++ publica
assets fornecidos pela aplicação como resources `ui://` com MIME
`text/html;profile=mcp-app`. O SDK encaminha os descritores e usa as
políticas MCP para autorizar o acesso. O host aplica sandbox, CSP e
permissões do renderer. O fallback textual e estruturado deve ser
exercitado com um cliente sem a capability de Apps.
[Host de referência](https://github.com/modelcontextprotocol/ext-apps/tree/main/examples/basic-host).

## Prompts no SDK Python 2.3.0

A comparação usou os fontes distribuídos com o pacote Python 2.3.0 do
lock de testes. `Prompt.from_function` deriva os argumentos da assinatura e
das anotações via Pydantic. O cliente envia um mapa de strings. Durante a
renderização, o Python verifica os obrigatórios, injeta o contexto quando
solicitado e pode converter as strings para os tipos anotados. No C++,
`Server::prompt` associa os nomes à assinatura e aceita `std::string` e
`std::optional<std::string>`. O registro dinâmico recebe o contexto e os
argumentos já validados. [Construção e renderização](https://github.com/modelcontextprotocol/python-sdk/blob/2118f14f8a19bc158d8a1cf90af58d85d187f849/src/mcp/server/mcpserver/prompts/base.py),
[cliente](https://github.com/modelcontextprotocol/python-sdk/blob/2118f14f8a19bc158d8a1cf90af58d85d187f849/src/mcp/client/session.py).

O `PromptManager` Python mantém a primeira definição de um nome duplicado,
pode registrar um aviso e oferece remoção. O C++ rejeita o duplicado durante
o registro e congela o catálogo antes de servir. No Python, uma string retornada
vira mensagem de usuário e uma sequência preserva a ordem. O C++ torna o
papel explícito com `user_message` ou `PromptMessage` e permite várias mensagens
em `PromptResult`. O Python também pode retornar `InputRequiredResult` no
fluxo moderno. [Registro Python](https://github.com/modelcontextprotocol/python-sdk/blob/2118f14f8a19bc158d8a1cf90af58d85d187f849/src/mcp/server/mcpserver/prompts/manager.py).

Nos dois schemas normativos, `PromptMessage.content` usa `ContentBlock`,
que já inclui `ResourceLink` na revisão de novembro de 2025. A listagem
moderna também exige `resultType`, `ttlMs` e `cacheScope`.
[Schema 2025-11-25](https://github.com/modelcontextprotocol/modelcontextprotocol/blob/38c84e9f93ad191d9eb26d92b945d17bd0efcaf3/schema/2025-11-25/schema.ts),
[contrato de Prompts 2026-07-28](https://modelcontextprotocol.io/specification/2026-07-28/server/prompts).

## Projetos que motivaram a API

- [GambiarraORM](https://github.com/Fabio3rs/GambiarraORM), revisão analisada anteriormente `dd031251844d6a003161c4ba5274212a1426262a`: padrões em TypeList.hpp, ModelTraits.hpp, ModelSerialization.hpp, BindDriver.hpp, ResultDriver.hpp e modelgen. Pode exigir acesso ao repositório privado do usuário.
- [etl2md-mcp](https://github.com/Fabio3rs/etl2md-mcp): separação desejada de src/mcp/protocol, session, transport_stdio e tools de análise de capturas.
- [cpprequests](https://github.com/Fabio3rs/cpprequests): referência do ecossistema do usuário para alvos CMake, pkg-config e distribuição de interfaces de módulos.
- [cxx_execute](https://github.com/Fabio3rs/cxx_execute): consumidor via --package e build de um arquivo C++ independente.
- [init_my_cpp_proj](https://github.com/Fabio3rs/init_my_cpp_proj): integração futura via catálogo e dependências como submódulo/FetchContent.

Nenhum desses repositórios foi modificado ou publicado nesta tarefa. O código
novo é um protótipo separado para revisão das APIs e contratos.

## Dependências fixadas

- [nlohmann/json v3.12.0](https://github.com/nlohmann/json/tree/v3.12.0): header amalgamado e LICENSE.MIT.
- [cpp-httplib v0.65.0](https://github.com/yhirose/cpp-httplib/tree/v0.65.0) fornece httplib.h e LICENSE. A versão consta no [ConanCenter](https://github.com/conan-io/conan-center-index/blob/master/recipes/cpp-httplib/config.yml). O pin inclui correções posteriores a 0.20.1, como a de descompressão descrita no [USN-9545-1](https://ubuntu.com/security/notices/USN-9545-1).
- [CMake — Importing and Exporting Guide](https://cmake.org/cmake/help/latest/guide/importing-exporting/index.html): referência do formato de consumo/exportação de pacotes.
- [Conan 2 — CMake integration](https://docs.conan.io/2/reference/tools/cmake.html): CMakeDeps, CMakeToolchain e CMake.

Os hashes SHA-256 dos headers e das licenças baixadas estão em
`cmake/McpDependencies.cmake`.
