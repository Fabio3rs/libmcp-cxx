# Baseline de conformidade MCP

As fixtures C++ exercitam as APIs públicas do SDK nos dois papéis. O servidor
registra tools de conteúdo e erro, resources e prompts esperados pelo runner.
O cliente executa os fluxos que o SDK já suporta, usando a revisão e o
contexto fornecidos pelo runner oficial. Ambos usam Streamable HTTP em loopback.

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

O lockfile fixa o runner em `0.2.0-alpha.12`. Cada execução guarda os
relatórios em um diretório próprio. O runner usa os conjuntos oficiais
`--requirements 2025-11-25` e `--requirements 2026-07-28`, em quatro
execuções independentes.

## Manutenção

Os arquivos JSON registram falhas, avisos e checks ignorados conhecidos por cenário e ID de
check. O gate falha quando um relatório obrigatório falta, surge um check
com falha ou skip inesperado ou uma entrada do baseline fica obsoleta. Cenários
opcionais continuam registrados nos relatórios, com a pontuação definida
pelo runner oficial. Use `--raw` para obter os resultados sem o gate local.
Depois de corrigir uma lacuna, confira o relatório e remova as entradas
correspondentes do baseline.

O baseline atual inclui lacunas em OAuth, streaming, MRTR, Completion e
cache. Também registra diferenças de interoperabilidade entre o cliente e
fixtures modernas do runner, incluindo respostas de descoberta com ID de
sessão. Um baseline aprovado indica que os checks observados correspondem
às lacunas registradas. Cenários que o runner marca como ignorados continuam
visíveis no relatório.

[Runner e conjuntos oficiais de requisitos](https://github.com/modelcontextprotocol/conformance#conformance-requirements)
