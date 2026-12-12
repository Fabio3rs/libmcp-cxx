# Independent OAuth provider fixture

The SDK client uses the pinned `oidc-provider` authorization server over
verified HTTPS on loopback. Node drives authorization callbacks for one
synthetic account and hosts a minimal protected resource that checks the
provider's opaque token state. The fixture explicitly configures refresh
issuance and rotation for the registered public client. Its local consent
handler approves only the fixture's requests, and the provider uses a
temporary in-memory store. The C++ application keeps credentials in a
private temporary directory, with certificate and credential cleanup
after each run.

The test checks protected-resource and issuer discovery, S256 PKCE,
resource indicators and audience, a Bearer scope challenge and explicit
reauthorization, expiration, access and refresh token rotation,
rejection of the consumed refresh token, and loading and removing
credentials in an application-owned store.

Use Node 24, npm and OpenSSL 3. The C++ client requires the SDK's
OpenSSL-enabled HTTP build. Provider packages are fixture dependencies
and live in the build directory.

```sh
mkdir -p build/provider-npm
cp tests/oauth_provider/package.json tests/oauth_provider/package-lock.json build/provider-npm/
npm ci --prefix build/provider-npm --ignore-scripts
cmake --preset http -B build/provider-http -DMCP_ENABLE_HTTP_MTLS=ON
cmake --build build/provider-http --target mcp_oauth_provider_client --parallel 2
node tests/oauth_provider/run.mjs \
  "$PWD/build/provider-npm/node_modules/oidc-provider/lib/index.js" \
  build/provider-http/mcp_oauth_provider_client
```

The resource fixture serves only discovery. It uses the provider model to
check the token in the same test process. For SDK resource-server policy
and mTLS coverage, run the HTTP session and mTLS tests.
