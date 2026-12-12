# Temperature converter with MCP Apps

This example publishes a self-contained HTML resource and a temperature tool
with textual, structured and PNG results. The HTML uses the MCP Apps 2026-01-26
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

## Verify MCP 2026-07-28

The pinned basic-host uses the older MCP client. For the 2026-07-28 test,
apply `basic-host-modern.patch` after `basic-host.patch`. The second patch
uses the published TypeScript client pinned to 2.5.0 and forwards AppBridge
requests through its public APIs. The renderer and iframe sandbox come
from the same upstream host. [TypeScript SDK negotiation](https://github.com/modelcontextprotocol/typescript-sdk/blob/main/docs/protocol-versions.md)

From the root of the patched upstream checkout after `npm ci`:

```sh
npm install --ignore-scripts --save-exact @modelcontextprotocol/client@2.5.0
cd examples/basic-host
INPUT=index.html VITE_MCP_SANDBOX_PORT=18891 ../../node_modules/.bin/vite build
INPUT=sandbox.html ../../node_modules/.bin/vite build
HOST_PORT=18890 SANDBOX_PORT=18891 \
  SERVERS='["http://127.0.0.1:18890/mcp"]' \
  MCP_CPP_ENDPOINT=http://127.0.0.1:PORT/mcp \
  ../../node_modules/.bin/tsx serve.ts
```

With the SDK demo and both host listeners running, execute the browser
check from the SDK checkout. Supply the Chromium executable and replace
`PORT` with the endpoint port printed by the demo.

```sh
node examples/mcp_apps/verify-modern.mjs /path/to/ext-apps /path/to/chromium \
  http://127.0.0.1:18890 http://127.0.0.1:PORT/mcp
```

The check verifies the initial `server/discover` request and modern
metadata, resource association, MIME type and CSP, PNG decoding in the
iframe and the follow-up conversion triggered by the form. A separate
modern client omits the Apps capability and checks the plain tool result.
