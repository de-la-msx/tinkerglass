import { createHash, randomBytes } from "node:crypto";
import { createServer, type Server } from "node:http";
import type { AddressInfo } from "node:net";

export interface OidcOptions {
  issuer: string;
  clientId: string;
  /** a federated identity provider behind the issuer (Sigstore's Dex: "github") */
  connector?: string;
  /** shows the user the sign-in page (opens the browser) */
  open(url: string): void | Promise<void>;
  fetch?: typeof fetch;
  timeoutMs?: number;
}

const base64url = (bytes: Buffer) => bytes.toString("base64url");

async function discover(fetcher: typeof fetch, issuer: string): Promise<{ authorize: string; token: string }> {
  const response = await fetcher(`${issuer.replace(/\/$/, "")}/.well-known/openid-configuration`,
    { redirect: "error", signal: AbortSignal.timeout(30_000) });
  if (!response.ok) throw new Error(`the identity provider answered HTTP ${response.status}`);
  const config = await response.json() as Record<string, unknown>;
  if (typeof config.authorization_endpoint !== "string" || typeof config.token_endpoint !== "string")
    throw new Error("the identity provider's configuration is incomplete");
  return { authorize: config.authorization_endpoint, token: config.token_endpoint };
}

/** Wait for the browser to come back to a loopback URL with the authorization code. */
function listen(state: string, timeoutMs: number): Promise<{ server: Server; redirect: string; code: Promise<string> }> {
  return new Promise((resolveServer, rejectServer) => {
    let finish!: (code: string) => void, fail!: (error: Error) => void;
    const code = new Promise<string>((resolve, reject) => { finish = resolve; fail = reject; });
    const server = createServer((request, response) => {
      const url = new URL(request.url ?? "/", "http://127.0.0.1");
      if (url.pathname !== "/auth/callback") { response.writeHead(404).end(); return; }
      const problem = url.searchParams.get("error_description") ?? url.searchParams.get("error");
      const received = url.searchParams.get("code");
      const ok = !problem && !!received && url.searchParams.get("state") === state;
      response.writeHead(ok ? 200 : 400, { "content-type": "text/plain; charset=utf-8" })
        .end(ok ? "Signed in. You can close this tab and return to the terminal.\n" : "Sign-in failed. Return to the terminal.\n");
      if (ok) finish(received!);
      else fail(new Error(problem ? `sign-in failed: ${problem}` : "the sign-in response did not match this request"));
    });
    server.once("error", rejectServer);
    server.listen(0, "127.0.0.1", () => {
      const { port } = server.address() as AddressInfo;
      const timer = setTimeout(() => fail(new Error("timed out waiting for the sign-in")), timeoutMs);
      void code.then(() => clearTimeout(timer), () => clearTimeout(timer));
      resolveServer({ server, redirect: `http://localhost:${port}/auth/callback`, code });
    });
  });
}

/**
 * The OpenID Connect authorization code flow with PKCE for a public client, with the redirect to a
 * loopback port (RFC 8252): what `cosign` does to sign in with a browser. Returns the ID token.
 */
export async function interactiveIdToken(options: OidcOptions): Promise<string> {
  const fetcher = options.fetch ?? fetch;
  const endpoints = await discover(fetcher, options.issuer);
  const verifier = base64url(randomBytes(32));
  const state = base64url(randomBytes(16)), nonce = base64url(randomBytes(16));
  const { server, redirect, code } = await listen(state, options.timeoutMs ?? 5 * 60_000);
  try {
    const url = new URL(endpoints.authorize);
    for (const [key, value] of Object.entries({
      client_id: options.clientId, response_type: "code", scope: "openid email", redirect_uri: redirect,
      state, nonce, code_challenge: base64url(createHash("sha256").update(verifier).digest()), code_challenge_method: "S256",
      ...(options.connector ? { connector_id: options.connector } : {}),
    })) url.searchParams.set(key, value);
    await options.open(url.href);
    const grant = await code;
    const response = await fetcher(endpoints.token, {
      method: "POST", redirect: "error", signal: AbortSignal.timeout(30_000),
      headers: { "content-type": "application/x-www-form-urlencoded", accept: "application/json" },
      body: new URLSearchParams({
        grant_type: "authorization_code", code: grant, redirect_uri: redirect,
        client_id: options.clientId, code_verifier: verifier,
      }),
    });
    const body = await response.json().catch(() => ({})) as Record<string, unknown>;
    if (!response.ok || typeof body.id_token !== "string")
      throw new Error(`the identity provider refused the sign-in${typeof body.error_description === "string" ? `: ${body.error_description}` : ""}`);
    const claims = JSON.parse(Buffer.from(body.id_token.split(".")[1] ?? "", "base64url").toString("utf8")) as Record<string, unknown>;
    if (claims.nonce !== nonce) throw new Error("the identity token answers a different sign-in request");
    return body.id_token;
  } finally {
    server.close();
    server.closeAllConnections();
  }
}
