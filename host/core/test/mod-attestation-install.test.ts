import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { test } from "node:test";
import { sha256Hex } from "../src/bundle.ts";
import { validateManifest } from "../src/mod/manifest.ts";
import { downloadProxiedMod } from "../src/mod/proxy.ts";
import { writeModRelease, type ModReleaseMeta } from "../src/mod/release.ts";
import { modSource } from "../src/mod/source.ts";

const fixture = JSON.parse(readFileSync(new URL("./fixtures/attestation-set.json", import.meta.url), "utf8"));

async function release() {
  const file = new TextEncoder().encode("library");
  const path = "mods/alpha/alpha.so";
  const meta: ModReleaseMeta = {
    schema: 1, sdk: "1.0.0",
    manifest: validateManifest({ schema: 3, id: "alpha", name: "Alpha", version: "1.0.0", summary: "test",
      platforms: { zv902: "1.0.1600" }, sdk: "^1.0.0", build: { preload: { src: ["main.c"] } } }),
    files: [{ path, size: file.length, sha256: await sha256Hex(file), mode: "0644", label: "lib" }],
  };
  const archive = writeModRelease(meta, new Map([[path, file]]));
  return { archive, digest: await sha256Hex(archive) };
}

test("a proxied archive without a valid attestation is refused unless explicitly allowed", async () => {
  const original = globalThis.fetch;
  const source = modSource("https://github.com/owner/tinkerglass-mod-alpha");
  const { archive, digest } = await release();
  let bundles: unknown[] = [];
  let attestationRequests = 0;
  globalThis.fetch = async (input) => {
    const url = String(input);
    if (url.endsWith("/mods")) return Response.json({ mods: { alpha: [{ sha256: digest }] } });
    if (new URL(url).pathname.endsWith("/attestations")) {
      attestationRequests++;
      return Response.json({ sha256: digest, bundles, githubIds: bundles.map(() => null), github: null });
    }
    return new Response(archive, { headers: {
      "x-mod-tag": "v1.0.0", "x-mod-sha256": digest, "x-mod-release-id": "1", "x-mod-asset-id": "2",
    } });
  };
  try {
    await assert.rejects(downloadProxiedMod("https://proxy.example", source, "v1.0.0"), /is not trusted \(no attestation stored\)/);
    bundles = fixture.bundles;
    await assert.rejects(downloadProxiedMod("https://proxy.example", source, "v1.0.0"), /does not match the archive/,
      "a genuine attestation for another archive does not vouch for this one");
    const before = attestationRequests;
    const allowed = await downloadProxiedMod("https://proxy.example", source, "v1.0.0", { allowUntrusted: true });
    assert.equal(allowed.digest, digest);
    assert.equal(attestationRequests, before);
  } finally { globalThis.fetch = original; }
});
