# Fontes e rastreabilidade

Data da preparação: 2026-12-09. As referências dos projetos do usuário sustentam
o desenho discutido; a fonte normativa do protótipo é a revisão MCP explicitamente
selecionada abaixo. Não se assume que seja a revisão mais recente.

## MCP

- [Lifecycle — 2025-11-25](https://modelcontextprotocol.io/specification/2025-11-25/basic/lifecycle): initialize, negociação e notification initialized.
- [Transports — 2025-11-25](https://modelcontextprotocol.io/specification/2025-11-25/basic/transports): stdio, Streamable HTTP, POST JSON, GET405, cabeçalhos e sessões.
- [Tools — 2025-11-25](https://modelcontextprotocol.io/specification/2025-11-25/server/tools): schemas, structuredContent e distinção entre erro de protocolo/execução.

O código anuncia apenas tools. A revisão 2025-11-25 é a referência deliberada;
nenhuma afirmação anterior sobre supostas revisões futuras deve ser usada como
requisito desta entrega.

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
