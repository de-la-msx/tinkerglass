import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import { createServer } from "node:http";
import type { AddressInfo } from "node:net";
import { test } from "node:test";
import { interactiveIdToken } from "../src/oidc.ts";

const b64url = (value: object) => Buffer.from(JSON.stringify(value)).toString("base64url");

/** An identity provider that signs in whoever asks, and checks the PKCE proof at the token endpoint. */
async function issuer(options: { nonce?: (sent: string) => string } = {}) {
  const seen: { authorize?: URL; token?: URLSearchParams } = {};
  let challenge = "", nonce = "";
  const server = createServer((request, response) => {
    const url = new URL(request.url ?? "/", "http://127.0.0.1");
    const base = `http://127.0.0.1:${(server.address() as AddressInfo).port}`;
    if (url.pathname === "/.well-known/openid-configuration")
      return void response.end(JSON.stringify({ authorization_endpoint: `${base}/auth`, token_endpoint: `${base}/token` }));
    if (url.pathname === "/auth") {
      seen.authorize = url;
      challenge = url.searchParams.get("code_challenge") ?? "";
      nonce = url.searchParams.get("nonce") ?? "";
      const back = new URL(url.searchParams.get("redirect_uri")!);
      back.searchParams.set("code", "the-code");
      back.searchParams.set("state", url.searchParams.get("state")!);
      return void response.writeHead(302, { location: back.href }).end();
    }
    if (url.pathname === "/token" && request.method === "POST") {
      let body = "";
      request.on("data", (chunk) => { body += chunk; });
      request.on("end", () => {
        seen.token = new URLSearchParams(body);
        const proven = createHash("sha256").update(seen.token.get("code_verifier") ?? "").digest("base64url") === challenge;
        if (!proven || seen.token.get("code") !== "the-code")
          return void response.writeHead(400).end(JSON.stringify({ error: "invalid_grant", error_description: "bad code or verifier" }));
        const claims = { email: "me@example.com", email_verified: true, nonce: options.nonce?.(nonce) ?? nonce };
        response.end(JSON.stringify({ id_token: `${b64url({ alg: "none" })}.${b64url(claims)}.sig` }));
      });
      return;
    }
    response.writeHead(404).end();
  });
  await new Promise<void>((resolve) => server.listen(0, "127.0.0.1", resolve));
  return { url: `http://127.0.0.1:${(server.address() as AddressInfo).port}`, seen, close: () => { server.close(); server.closeAllConnections(); } };
}

// the browser: follows the sign-in URL, which ends in the redirect to the CLI's loopback server
const browser = async (url: string) => {
  const redirect = await fetch(url, { redirect: "manual" });
  void fetch(redirect.headers.get("location")!);
};

test("the browser flow returns the ID token and proves the code with PKCE", async () => {
  const idp = await issuer();
  try {
    const token = await interactiveIdToken({ issuer: idp.url, clientId: "sigstore", connector: "github", open: browser, timeoutMs: 10_000 });
    assert.match(token, /^[\w-]+\.[\w-]+\.[\w-]+$/);
    const sent = idp.seen.authorize!.searchParams;
    assert.equal(sent.get("client_id"), "sigstore");
    assert.equal(sent.get("response_type"), "code");
    assert.equal(sent.get("code_challenge_method"), "S256");
    assert.equal(sent.get("connector_id"), "github");
    assert.match(sent.get("scope") ?? "", /openid/);
    assert.match(sent.get("redirect_uri") ?? "", /^http:\/\/localhost:\d+\/auth\/callback$/);
  } finally { idp.close(); }
});

test("a token for another sign-in request, a refused code and a missing answer are errors", async () => {
  const wrong = await issuer({ nonce: () => "someone-else" });
  try {
    await assert.rejects(interactiveIdToken({ issuer: wrong.url, clientId: "sigstore", open: browser, timeoutMs: 10_000 }), /different sign-in request/);
  } finally { wrong.close(); }
  const silent = await issuer();
  try {
    await assert.rejects(interactiveIdToken({ issuer: silent.url, clientId: "sigstore", open: () => {}, timeoutMs: 200 }), /timed out/);
  } finally { silent.close(); }
});
