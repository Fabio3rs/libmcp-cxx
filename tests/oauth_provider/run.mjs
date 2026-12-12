import { spawn, execFileSync } from 'node:child_process';
import { mkdtemp, readFile, rm } from 'node:fs/promises';
import https from 'node:https';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { createInterface } from 'node:readline';

const [providerModule, clientExecutable] = process.argv.slice(2);
if (!providerModule || !clientExecutable) {
    throw new Error('Pass a pinned oidc-provider entry module and the C++ fixture');
}
const { Provider } = await import(providerModule);
const work = await mkdtemp(join(tmpdir(), 'mcp-oidc-'));
const keyFile = join(work, 'key.pem');
const certFile = join(work, 'cert.pem');
const redirect = 'http://127.0.0.1:49152/callback';
let server;
let child;

try {
    execFileSync('openssl', [
        'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1',
        '-subj', '/CN=127.0.0.1', '-addext', 'subjectAltName=IP:127.0.0.1',
        '-keyout', keyFile, '-out', certFile,
    ], { stdio: 'ignore' });
    const cert = await readFile(certFile);
    let oidc;
    let providerHandler;
    let issuer;
    let resource;
    const observed = { reads: 0, rejected: 0, callbacks: 0 };

    async function handle(req, res) {
        if (req.url === '/.well-known/oauth-protected-resource/mcp') {
            res.writeHead(200, { 'Content-Type': 'application/json' });
            res.end(JSON.stringify({
                resource, authorization_servers: [issuer], scopes_supported: ['read'],
            }));
            return;
        }
        if (req.url === '/mcp') {
            const token = req.headers.authorization?.match(/^Bearer (\S+)$/u)?.[1];
            const issued = token && await oidc.AccessToken.find(token);
            if (!issued || issued.isExpired || issued.aud !== resource) {
                res.writeHead(401, { 'WWW-Authenticate': 'Bearer error="invalid_token"' }).end();
                return;
            }
            if (!issued.scope?.split(' ').includes('write')) {
                ++observed.rejected;
                res.writeHead(403, { 'WWW-Authenticate': 'Bearer error="insufficient_scope", scope="write"' }).end();
                return;
            }
            const chunks = [];
            for await (const chunk of req) chunks.push(chunk);
            const rpc = JSON.parse(Buffer.concat(chunks));
            if (rpc.method !== 'server/discover') {
                res.writeHead(400).end();
                return;
            }
            ++observed.reads;
            res.writeHead(200, { 'Content-Type': 'application/json' });
            res.end(JSON.stringify({
                jsonrpc: '2.0', id: rpc.id,
                result: {
                    resultType: 'complete', supportedVersions: ['2026-07-28'],
                    capabilities: { tools: {} },
                    _meta: { 'io.modelcontextprotocol/serverInfo': { name: 'provider-fixture', version: '1' } },
                },
            }));
            return;
        }
        if (req.url.startsWith('/interaction/')) {
            const { prompt, grantId, session, params } = await oidc.interactionDetails(req, res);
            if (prompt.name === 'login') {
                await oidc.interactionFinished(req, res, { login: { accountId: 'fixture-account' } },
                    { mergeWithLastSubmission: false });
                return;
            }
            if (prompt.name !== 'consent') throw new Error('Unexpected test interaction');
            const grant = grantId ? await oidc.Grant.find(grantId)
                : new oidc.Grant({ accountId: session.accountId, clientId: params.client_id });
            grant.addOIDCScope((prompt.details.missingOIDCScope ?? []).join(' '));
            for (const [indicator, scopes] of Object.entries(prompt.details.missingResourceScopes ?? {})) {
                if (indicator !== resource) throw new Error('Unexpected consent destination');
                grant.addResourceScope(indicator, scopes.join(' '));
            }
            await oidc.interactionFinished(req, res, { consent: { grantId: await grant.save() } });
            return;
        }
        providerHandler(req, res);
    }

    server = https.createServer({ key: await readFile(keyFile), cert }, (req, res) => {
        handle(req, res).catch(() => {
            if (!res.headersSent) res.writeHead(500);
            res.end();
        });
    });
    await new Promise((resolve, reject) => {
        server.once('error', reject);
        server.listen(0, '127.0.0.1', resolve);
    });
    const { port } = server.address();
    issuer = `https://127.0.0.1:${port}`;
    resource = `${issuer}/mcp`;
    oidc = new Provider(issuer, {
        clients: [{
            client_id: 'fixture-public',
            token_endpoint_auth_method: 'none',
            redirect_uris: [redirect], application_type: 'native',
            response_types: ['code'], grant_types: ['authorization_code', 'refresh_token'],
        }],
        cookies: { keys: ['isolated-test-cookie-key-never-used-outside-the-fixture'] },
        pkce: { required: () => true },
        issueRefreshToken: (_ctx, client) => client.grantTypeAllowed('refresh_token'),
        rotateRefreshToken: true,
        interactions: { url: (_ctx, interaction) => `/interaction/${interaction.uid}` },
        features: {
            devInteractions: { enabled: false },
            resourceIndicators: {
                enabled: true,
                getResourceServerInfo: (_ctx, uri) => {
                    if (uri !== resource) throw new Error('Unexpected resource');
                    return { audience: resource, scope: 'read write', accessTokenTTL: 3 };
                },
            },
        },
    });
    providerHandler = oidc.callback();

    const agent = new https.Agent({ ca: cert });
    const cookies = new Map();
    async function authorize(initial) {
        let url = new URL(initial);
        if (url.origin !== issuer || url.searchParams.get('resource') !== resource ||
            url.searchParams.get('code_challenge_method') !== 'S256' ||
            !url.searchParams.get('scope')?.split(' ').includes('offline_access')) {
            throw new Error('Unexpected authorization request');
        }
        for (let i = 0; i < 12; ++i) {
            if (url.origin !== issuer) {
                if (url.origin + url.pathname !== redirect || !url.searchParams.has('code')) {
                    throw new Error('Provider did not return a code to the registered callback');
                }
                ++observed.callbacks;
                return url.search.slice(1);
            }
            const headers = { Cookie: Array.from(cookies.values()).join('; ') };
            const location = await new Promise((resolve, reject) => {
                const req = https.get(url, { agent, headers }, response => {
                    for (const cookie of response.headers['set-cookie'] ?? []) {
                        const pair = cookie.split(';', 1)[0];
                        cookies.set(pair.split('=', 1)[0], pair);
                    }
                    response.resume();
                    if (response.statusCode >= 300 && response.statusCode < 400 && response.headers.location) {
                        resolve(response.headers.location);
                    } else {
                        reject(new Error(`Unexpected provider status ${response.statusCode}`));
                    }
                });
                req.on('error', reject);
                req.setTimeout(3000, () => req.destroy(new Error('Authorization request timed out')));
            });
            url = new URL(location, url);
        }
        throw new Error('Too many authorization redirects');
    }

    child = spawn(clientExecutable, [String(port), certFile, join(work, 'credentials.json')],
                  { stdio: ['pipe', 'pipe', 'inherit'] });
    const closed = new Promise((resolve, reject) => {
        child.once('error', reject);
        child.once('close', resolve);
    });
    const deadline = setTimeout(() => child.kill(), 20000);
    let passed = false;
    try {
        for await (const line of createInterface({ input: child.stdout })) {
            const message = JSON.parse(line);
            if (message.authorize) {
                child.stdin.write((await authorize(message.authorize)) + '\n');
            } else {
                passed = message.passed === true;
                child.stdin.end();
            }
        }
        if (await closed !== 0 || !passed || observed.callbacks !== 2 ||
            observed.rejected !== 1 || observed.reads !== 2) {
            throw new Error('Incomplete OAuth provider integration');
        }
        console.log('Independent provider verified discovery, PKCE, Resource Indicators, scope step-up, expiry, rotation and credential reload');
    } finally {
        clearTimeout(deadline);
        agent.destroy();
    }
} finally {
    child?.kill();
    server?.closeAllConnections();
    server?.close();
    await rm(work, { recursive: true, force: true });
}
