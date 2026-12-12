# Temperature converter with MCP Apps

This example publishes a self-contained HTML resource and a temperature tool
with textual and structured results. The HTML uses the MCP Apps 2026-01-26
iframe handshake and calls the tool through the host when you submit the form.

Build `mcp_apps_demo` with `MCP_ENABLE_HTTP=ON` and `MCP_BUILD_EXAMPLES=ON`.
Run it with the asset path. It prints the MCP endpoint on an automatically
selected loopback port using the SDK's local development mode.

```sh
cmake --build build --target mcp_apps_demo
./build/mcp_apps_demo examples/mcp_apps/panel.html
```

## Test with the reference host

Use the upstream [basic-host](https://github.com/modelcontextprotocol/ext-apps/tree/298e884ec3f02daba085acdb02042d73bd00b355/examples/basic-host)
at commit `298e884ec3f02daba085acdb02042d73bd00b355`. Apply
`basic-host.patch` to that checkout before building the host. The patch adds
the extension capability to its MCP client, runs both listeners on loopback,
and uses a same-origin relay to the example server. The host's AppBridge,
sandbox, and UI remain upstream. The patch also lets Vite build against the
extension sources so this test can run with Node.js and the lockfile alone.

From the root of the upstream checkout, using Node.js 24:

```sh
patch -p1 < /path/to/libmcp-cxx/examples/mcp_apps/basic-host.patch
npm ci --ignore-scripts
cd examples/basic-host
INPUT=index.html ../../node_modules/.bin/vite build
INPUT=sandbox.html ../../node_modules/.bin/vite build
SERVERS='["http://127.0.0.1:8080/mcp"]' \
  MCP_CPP_ENDPOINT=http://127.0.0.1:PORT/mcp \
  ../../node_modules/.bin/tsx serve.ts
```

Replace `PORT` with the port printed by the example. Open
`http://127.0.0.1:8080`, select `convert_temperature`, enter
`{"celsius":20}` and click **Call Tool**. The panel should display **68 °F**.
Enter **100** in the panel and click **Convert** to display **212 °F**.
A client without the extension can call the same tool and read the textual
and structured result directly.
