import assert from "node:assert/strict";
import { test } from "node:test";
import { makeForge } from "../src/forge.ts";

function snappyLiteral(value: string): Uint8Array {
  const bytes = new TextEncoder().encode(value);
  if (bytes.length > 255) throw new Error("test fixture too large");
  return Uint8Array.from([bytes.length, 60 << 2, bytes.length - 1, ...bytes]);
}

const digest = "a".repeat(64);
const make = (fetch: typeof globalThis.fetch) => makeForge({
  fetch, signal: new AbortController().signal, timeoutMs: 1000, env: { GITHUB_TOKEN: "not-forwarded" },
});

test("GitHub URL-only attestations decode bounded Snappy without forwarding credentials", async () => {
  const calls: { url: string; auth: string | null }[] = [];
  const bundle = { mediaType: "test bundle" };
  const fetch: typeof globalThis.fetch = async (input, init) => {
    const url = String(input);
    calls.push({ url, auth: new Headers(init?.headers).get("authorization") });
    if (url.includes("/attestations/"))
      return Response.json({ attestations: [{ bundle_url: "https://tmaproduction.blob.core.windows.net/container/77798539.json.sn?sig=signed" }] });
    return new Response(snappyLiteral(JSON.stringify(bundle)), { headers: { "content-type": "application/x-snappy" } });
  };
  assert.deepEqual(await make(fetch).attestations("owner/repo", digest), [{ bundle, githubId: 77798539 }]);
  assert.equal(calls.length, 2);
  assert.equal(calls[0].auth, "Bearer not-forwarded");
  assert.equal(calls[1].auth, null);
});

test("GitHub URL-only attestations reject untrusted blob hosts and redirects", async () => {
  let blobRequests = 0;
  const wrongHost = make(async (input) => {
    if (String(input).includes("/attestations/"))
      return Response.json({ attestations: [{ bundle_url: "https://evil.example/bundle.json.sn?sig=secret" }] });
    blobRequests++;
    return Response.json({});
  });

  await assert.rejects(wrongHost.attestations("owner/repo", digest), /invalid attestation bundle URL/);
  assert.equal(blobRequests, 0);

  const redirect = make(async (input) => String(input).includes("/attestations/")
    ? Response.json({ attestations: [{ bundle_url: "https://tmaproduction.blob.core.windows.net/bundle.json.sn?sig=secret" }] })
    : new Response(null, { status: 302, headers: { location: "https://evil.example/bundle" } }));
  await assert.rejects(redirect.attestations("owner/repo", digest), /redirect host is not allowed/);
});

test("GitHub URL-only attestations enforce decompressed size limit", async () => {
  const forge = make(async (input) => String(input).includes("/attestations/")
    ? Response.json({ attestations: [{ bundle_url: "https://tmaproduction.blob.core.windows.net/bundle.json.sn?sig=signed" }] })
    : new Response(Uint8Array.from([0x81, 0x80, 0x40]), { headers: { "content-type": "application/x-snappy" } }));
  await assert.rejects(forge.attestations("owner/repo", digest), { status: 413 });
});

test("GitHub attestations can span more than ten pages", async () => {
  let pages = 0;
  const forge = make(async () => {
    pages++;
    return Response.json({ attestations: [{ bundle: { page: pages } }] }, {
      headers: pages < 11 ? { link: `<https://api.github.com/next?page=${pages + 1}>; rel="next"` } : {},
    });
  });
  assert.equal((await forge.attestations("owner/repo", digest)).length, 11);
});

test("user attestations use the users endpoint and the same bundle handling", async () => {
  const urls: string[] = [];
  const bundle = { mediaType: "test bundle" };
  const fetch: typeof globalThis.fetch = async (input) => {
    urls.push(String(input));
    return Response.json({ attestations: [{ bundle }] });
  };
  assert.deepEqual(await make(fetch).userAttestations("Zuim", digest), [{ bundle }]);
  assert.deepEqual(urls, [`https://api.github.com/users/Zuim/attestations/sha256:${digest}?per_page=100`]);
  assert.deepEqual(await make(async () => new Response("{}", { status: 404 })).userAttestations("nobody", digest), []);
});
