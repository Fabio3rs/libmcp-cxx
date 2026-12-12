# Primeira distribuição experimental

## Notas para 0.1.0-alpha.1

Versão proposta para avaliação do SDK C++23 com MCP 2025-11-25 e
2026-07-28. A versão numérica do projeto permanece 0.1.0 nas ferramentas
de build. O sufixo da distribuição identifica a maturidade da entrega.
A API e a ABI podem mudar durante a fase experimental.

- Servidores static-first e clientes tipados por contratos compartilhados,
  com descoberta dinâmica e modificadores composáveis.
- Stdio multiplexado e Streamable HTTP com SSE, cancelamento cooperativo
  e deadlines absolutos para operações assíncronas enfileiradas.
- Tasks, continuações MRTR, subscriptions, conteúdo multimodal e publicação
  de interfaces MCP Apps. Cada host continua responsável por seus callbacks
  de domínio e pelo ciclo de vida das operações externas.
- Componentes CMake, Conan e pkg-config, pacote fonte e binário por CPack,
  e módulo C++ opcional. A implantação HTTP pode usar autenticação OAuth
  integrada ao provedor do host e mTLS opcional.

## Escolha um ponto de partida

| Perfil | Exemplo e instruções |
| --- | --- |
| Servidor stdio mínimo | [Quick start](../README.md#quick-start) e [duas tools](../examples/minimal_stdio.cpp). |
| Servidor tipado | [Servidor com reflexão e codec customizado](../examples/typed_stdio.cpp) e [descritores](../README.md#reflected-structs). |
| Cliente tipado | [Cliente stdio](../examples/stdio_client.cpp), [cliente HTTP](../examples/http_client.cpp) e [opções por chamada](../README.md#opções-por-chamada). |
| Servidor HTTP | [Servidor de loopback](../examples/http_server.cpp) e [configuração do transporte](../README.md#configuração-de-transportes). |
| Aplicação Qt | [Consumidor externo](../examples/qt_consumer) usando QThreadPool e entrega de completion pela fila do Qt. Consulte os [requisitos de build](PACKAGING.md#consumidor-qt). |
| Tasks | [Aprovação externa e execução diferida](../examples/representative/README.md) e [limites de armazenamento](DESIGN.md). |
| MRTR | [Elicitação e retomada](../README.md#elicitação-via-mrtr) e [gates complementares](../tests/conformance/README.md). |
| OAuth | [Configuração do servidor](../README.md#descoberta-oauth-no-servidor-http) e [integração HTTPS com provedor independente](../tests/oauth_provider/README.md). |
| MCP Apps | [Exemplo de painel HTML e validação em host](../examples/mcp_apps/README.md). |
| Módulo C++ | [Consumidor com import mcp](../examples/consumer/module.cpp) e [configuração do módulo](PACKAGING.md#módulo-c-mcp). |
| Script cxx_execute | [Script stdio](../examples/cxx_execute_server.cpp) e [descoberta pelo pkg-config](PACKAGING.md#pkg-config-e-cxx_execute). |

## Prontidão e pontos em aberto

A revisão `b8cc665` passou nos 14 jobs da matriz hospedada, incluindo
WinLibs, MSVC, Qt/MinGW e macOS. MSVC e WinLibs passaram 119 testes
cada e verificaram consumidores externos com o prefixo relocado e o
pacote ZIP extraído. Os arquivos-fonte TGZ e ZIP passaram 111 testes
cada no job Linux HTTP. Esse job também executou consumidores CMake e
pkg-config com o prefixo relocado e com os dois pacotes binários extraídos.
O artefato `mcp-cpp-linux-http` contém os quatro arquivos. Nos downloads,
TGZ e ZIP continham os mesmos arquivos de fontes e os mesmos arquivos
binários, respectivamente. Os dois pacotes de fontes conferiram com as
185 entradas do manifesto de `b8cc665`.
No Native Lab, GCC 14 também compilou e executou os consumidores CMake
e pkg-config a partir de cada pacote binário baixado do CI.
[CI principal e artefatos](https://github.com/Fabio3rs/libmcp-cxx/actions/runs/49024032768).

A conformidade aprovou os baselines fixados, os testes complementares
e a interoperabilidade com o SDK TypeScript.
[Conformidade](https://github.com/Fabio3rs/libmcp-cxx/actions/runs/49024032717).

O suporte Qt validado no Windows usa MSYS2 UCRT64. A build WinLibs
via LLVMUP foi exercitada separadamente.
[Evidências e configurações](VALIDATION.md).

- **Falha histórica sem causa determinada.** O crash de heap no Windows
  não reapareceu nas repetições isoladas e agregadas. Manter a coleta de
  dump, executável e símbolos para uma eventual recorrência.
- **Diferença conhecida de conformidade.** Dois cenários do runner MRTR
  retomam sem o estado emitido pelo servidor. Os testes complementares
  preservam a verificação de retomada válida e das garantias de correlação.
- **Limite medido.** Streams SSE de longa duração ocupam workers do
  listener. Dimensionar a capacidade com a carga concorrente esperada.
  [Resultados e condições do benchmark](PERFORMANCE.md#http-workers-and-long-lived-streams).
- **Compatibilidade de distribuição.** Usar o mesmo toolchain e runtime
  C++ ao consumir bibliotecas compartilhadas. Para módulos instalados,
  seguir os requisitos de compilador, scanner e STL do pacote.
  Recompilar consumidores que usam a versão anterior de `CallError`
  ou `ValidationError`, pois as classes agora guardam o caminho do codec.
  [Empacotamento e ABI](PACKAGING.md).

- **Extensões OAuth opcionais.** O relatório do runner ainda contém falhas
  em Client Credentials, DPoP, WIF e enterprise-managed authorization.
  Esses cenários ficam fora da pontuação obrigatória da revisão moderna.
  [Log de conformidade](https://github.com/Fabio3rs/libmcp-cxx/actions/runs/49024032717).
- **Extensibilidade avaliada.** Registry com substituição e remoção,
  providers de cache e de continuações e integração avançada com
  corrotinas dependem de contratos descritos no desenho do SDK.
  [Decisões de arquitetura](DESIGN.md).

A matriz hospedada e a conformidade qualificam `b8cc665` como
candidato a `0.1.0-alpha.1`. Na revisão escolhida para a tag, conferir
o manifesto de fontes e executar o consumidor externo com o prefixo
relocado e os pacotes binários TGZ e ZIP.
