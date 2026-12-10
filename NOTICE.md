# Notas da entrega

Este arquivo contém protótipos de API, implementação e distribuição preparados
para Fabio RS avaliar um projeto autônomo de MCP server em C++.

Nome, versão 0.1.0 e namespace são provisórios. A licença pública do projeto
definitivo não foi escolhida nesta entrega. Os projetos de terceiros mantêm
seus avisos e licenças originais:

- JSON for Modern C++, Niels Lohmann (`LICENSE.MIT`).
- cpp-httplib, Yuji Hirose (`LICENSE`).

Quando o CMake baixa os headers para uma instalação do SDK, também baixa e
verifica as licenças correspondentes. A receita Conan usa os pacotes
das dependências fornecidos pelo Conan.

As técnicas discutidas a partir de GambiarraORM, etl2md-mcp, cpprequests,
cxx_execute e initcpp estão descritas em `docs/DESIGN.md` e `docs/SOURCES.md`.
Os fontes desta entrega não exigem esses repositórios no runtime.

Para publicar um projeto definitivo, substitua este status provisório pela
política de licença escolhida e preserve os avisos das dependências utilizadas.
