// Test an installed official TypeScript SDK against the C++ HTTP examples.
import assert from "node:assert/strict";
import { execFile, spawn } from "node:child_process";
import { createServer } from "node:http";
import { createRequire } from "node:module";
import { resolve } from "node:path";
import { createInterface } from "node:readline";
import { promisify } from "node:util";
import { randomUUID } from "node:crypto";

const [manifest, cppServer, cppClient] = process.argv.slice(2);
const require = createRequire(resolve(manifest));
const { Client } = require("@modelcontextprotocol/sdk/client/index.js");
const { StreamableHTTPClientTransport } = require(
    "@modelcontextprotocol/sdk/client/streamableHttp.js");
const { Server } = require("@modelcontextprotocol/sdk/server/index.js");
const { StreamableHTTPServerTransport } = require(
    "@modelcontextprotocol/sdk/server/streamableHttp.js");
const { CallToolRequestSchema, ListToolsRequestSchema } = require(
    "@modelcontextprotocol/sdk/types.js");

const peer = spawn(cppServer, ["0"], { stdio: ["ignore", "ignore", "pipe"] });
try {
    const lines = createInterface({ input: peer.stderr });
    let port;
    for await (const line of lines) {
        const match = /^MCP_HTTP_PORT=(\d+)$/.exec(line);
        if (match) {
            port = match[1];
            break;
        }
    }
    assert.ok(port, "C++ server did not open a port");
    const transport = new StreamableHTTPClientTransport(
        new URL(`http://127.0.0.1:${port}/mcp`));
    const client = new Client({ name: "typescript-fixture", version: "1" });
    try {
        await client.connect(transport);
        const [first, second] = await Promise.all([
            client.callTool({ name: "sum", arguments: { a: 20, b: 22 } }),
            client.callTool({ name: "sum", arguments: { a: 7, b: 8 } }),
        ]);
        assert.equal(first.structuredContent.value, 42);
        assert.equal(second.structuredContent.value, 15);
    } finally {
        await client.close();
    }
} finally {
    peer.kill();
}

const server = new Server(
    { name: "typescript-fixture", version: "1" },
    { capabilities: { tools: {} } });
const catalogCursor = "later/opaque+catalog";
let firstPageRequests = 0;
let continuationRequests = 0;
server.setRequestHandler(ListToolsRequestSchema, async ({ params }) => {
    if (params?.cursor === undefined) {
        ++firstPageRequests;
        return { tools: [], nextCursor: catalogCursor };
    }
    assert.equal(params.cursor, catalogCursor);
    ++continuationRequests;
    return {
        tools: [{
            name: "sum",
            inputSchema: { type: "object", properties: {
                a: { type: "integer" }, b: { type: "integer" },
            }, required: ["a", "b"] },
        }],
    };
});
server.setRequestHandler(CallToolRequestSchema, async ({ params }) => {
    const value = params.arguments.a + params.arguments.b;
    return { content: [{ type: "text", text: String(value) }],
        structuredContent: { value } };
});
const transport = new StreamableHTTPServerTransport({
    sessionIdGenerator: randomUUID,
    enableJsonResponse: true,
});
await server.connect(transport);
const http = createServer((req, res) => {
    transport.handleRequest(req, res).catch((error) => {
        if (!res.headersSent) res.writeHead(500);
        res.end(String(error));
    });
});
try {
    await new Promise((ready, reject) => {
        http.once("error", reject);
        http.listen(0, "127.0.0.1", ready);
    });
    await promisify(execFile)(cppClient,
        [String(http.address().port), "--bind-async"], { timeout: 15000 });
    assert.equal(firstPageRequests, 1);
    assert.equal(continuationRequests, 1);
} finally {
    await server.close();
    http.closeAllConnections();
    http.close();
}
console.log("Official TypeScript SDK and C++ client/server interoperability passed");
