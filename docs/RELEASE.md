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

O baseline hospedado aprovou os 14 jobs, incluindo MSVC e Qt/MinGW.
A revisão publicada `966d58c` aprovou os 14 jobs da matriz, incluindo
WinLibs, MSVC, Qt/MinGW e macOS.
[CI principal](https://github.com/Fabio3rs/libmcp-cxx/actions/runs/49020114681).
O workflow de conformidade passou os baselines fixados e a
interoperabilidade com o SDK TypeScript.
[Conformidade](https://github.com/Fabio3rs/libmcp-cxx/actions/runs/49020114657).
Há evidência local posterior para o prefixo MSVC relocado, os pacotes
binários extraídos, a compilação WinLibs e a conformidade nas duas
revisões. O suporte Qt validado no Windows usa MSYS2 UCRT64. A build
WinLibs via LLVMUP foi exercitada separadamente.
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

A evidência atual sustenta a preparação da distribuição experimental.
A tag deve apontar para a revisão que passar a matriz hospedada e a
conformidade após a incorporação das alterações. Antes de publicar, conferir
o manifesto dos arquivos de fontes e executar o consumidor externo com o
prefixo relocado e os pacotes binários TGZ e ZIP.

O worktree de consolidação tem validação local em Linux e na VM Windows.
As medições e os testes locais cobrem os snapshots de código indicados
nos relatórios. A divisão posterior dos testes de protocolo e tipagem
foi validada localmente e ainda precisa passar pela matriz hospedada
se fizer parte da revisão marcada para distribuição.
