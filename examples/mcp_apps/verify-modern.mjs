import assert from "node:assert/strict";
import { resolve } from "node:path";
import { pathToFileURL } from "node:url";

const [checkout, browserPath, hostUrl, mcpUrl] = process.argv.slice(2);
assert.ok(checkout && browserPath && hostUrl && mcpUrl,
  "Pass the basic-host checkout, Chromium executable, host URL and MCP endpoint");
for (const address of [hostUrl, mcpUrl]) {
  const url = new URL(address);
  assert.equal(url.hostname, "127.0.0.1", "This fixture uses loopback endpoints");
}
const fromHost = path => import(pathToFileURL(resolve(checkout, "node_modules", path)).href);
const { chromium } = await fromHost("playwright/index.mjs");
const { Client, StreamableHTTPClientTransport } =
  await fromHost("@modelcontextprotocol/client/dist/index.mjs");
const version = "2026-07-28";
const pin = { versionNegotiation: { mode: { pin: version } } };

const browser = await chromium.launch({ executablePath: browserPath, args: ["--no-sandbox"] });
try {
  const page = await browser.newPage();
  page.setDefaultTimeout(10000);
  const requests = [];
  page.on("request", request => {
    if (request.method() === "POST" && new URL(request.url()).pathname === "/mcp") {
      requests.push(request.postDataJSON());
    }
  });
  const uiResource = page.waitForResponse(response =>
    response.request().method() === "POST" &&
    new URL(response.url()).pathname === "/mcp" &&
    response.request().postDataJSON().method === "resources/read");
  await page.goto(hostUrl);
  await page.getByRole("combobox", { name: "Tool", exact: true }).selectOption("convert_temperature");
  await page.getByRole("textbox", { name: "Input", exact: true }).fill('{"celsius":20}');
  await page.getByRole("button", { name: "Call Tool" }).click();

  const content = (await (await uiResource).json()).result.contents[0];
  assert.equal(content.uri, "ui://example/temperature");
  assert.equal(content.mimeType, "text/html;profile=mcp-app");
  assert.deepEqual(content._meta.ui.csp, {
    connectDomains: [], resourceDomains: [], frameDomains: [], baseUriDomains: [],
  });
  assert.equal(content._meta.ui.prefersBorder, true);

  const panel = page.frameLocator("iframe").frameLocator("iframe");
  const display = panel.getByRole("status");
  await display.filter({ hasText: "68 °F" }).waitFor({ timeout: 5000 });
  const preview = panel.getByRole("img", { name: "PNG returned by the conversion tool" });
  await preview.evaluate(async image => { await image.decode(); });
  await panel.getByLabel("Celsius").fill("100");
  await panel.getByRole("button", { name: "Convert", exact: true }).click();
  await display.filter({ hasText: "212 °F" }).waitFor({ timeout: 5000 });
  await preview.evaluate(async image => { await image.decode(); });

  assert.equal(requests[0].method, "server/discover");
  assert.ok(requests.every(request =>
    request.params?._meta?.["io.modelcontextprotocol/protocolVersion"] === version));
  assert.ok(requests[0].params._meta["io.modelcontextprotocol/clientCapabilities"].extensions[
    "io.modelcontextprotocol/ui"]);
  assert.equal(requests.filter(request => request.method === "tools/call").length, 2);
} finally {
  await browser.close();
}

const client = new Client({ name: "without-apps", version: "1" }, pin);
try {
  await client.connect(new StreamableHTTPClientTransport(new URL(mcpUrl)));
  const { tools } = await client.listTools();
  const tool = tools.find(item => item.name === "convert_temperature");
  assert.ok(tool);
  assert.equal(tool._meta?.ui?.resourceUri, undefined);
  const reply = await client.callTool({ name: tool.name, arguments: { celsius: 20 } });
  assert.equal(reply.structuredContent?.value ?? reply.structuredContent, 68);
  assert.ok(reply.content.some(block => block.type === "text" && block.text.includes("68")));
  assert.ok(reply.content.some(block => block.type === "image" && block.mimeType === "image/png"));
} finally {
  await client.close();
}
console.log("MCP Apps modern host, updates, PNG and fallback verified");
