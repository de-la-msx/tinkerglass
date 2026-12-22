import assert from "node:assert/strict";
import { mkdirSync, mkdtempSync, readFileSync, realpathSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { test } from "node:test";
import { fileURLToPath } from "node:url";
import { createServer } from "vite";
import { sha256Hex, type FileEntry } from "../../core/src/bundle.ts";
import { device } from "../../core/src/contract.ts";
import { validateManifest } from "../../core/src/mod/manifest.ts";
import { readModRelease, writeModRelease } from "../../core/src/mod/release.ts";
import { trackedBuildModDirs } from "../src/build.ts";
import { livePanels } from "../src/panel-dev.ts";
import { buildPanelHtml } from "../src/panel-build.ts";

const root = fileURLToPath(new URL("../../..", import.meta.url));

test("in-tree mod panels build as standalone releases", async () => {
  for (const dir of trackedBuildModDirs(root)) {
    const manifest = JSON.parse(readFileSync(join(dir, "mod.json"), "utf8"));
    if (!manifest.web?.panel) continue;
    const html = await buildPanelHtml(root, dir);
    assert.match(html, /<script type="module">/);
    assert.doesNotMatch(html, /<script[^>]+src=/);
  }
});

test("legacy first-party mods package without standalone panels", async () => {
  for (const id of ["network", "screencast"]) {
    const dir = join(root, "mods", id);
    const manifest = validateManifest(JSON.parse(readFileSync(join(dir, "mod.json"), "utf8")), dir);
    const bytes = new Uint8Array([1]);
    const paths = Object.keys(manifest.build?.bins ?? {}).map((bin) => `mods/${id}/bin/${bin}`);
    const files: FileEntry[] = await Promise.all(paths.map(async (path) => ({
      path, sha256: await sha256Hex(bytes), size: bytes.length, mode: "0755", label: "exec",
    })));
    const release = await readModRelease(writeModRelease(
      { schema: 1, sdk: device.sdk, manifest, files },
      new Map(paths.map((path) => [path, bytes])),
    ));
    assert.equal(release.meta.panel, undefined);
    assert.equal(release.meta.manifest.web?.panel, undefined);
  }
});

test("live panels rebuild as standalone HTML and invalidate stale install bundles", async () => {
  const tmp = realpathSync(mkdtempSync(join(tmpdir(), "tg-panel-dev-test-")));
  const dir = join(tmp, "mod");
  mkdirSync(dir);
  mkdirSync(join(dir, "web"));
  const bundleDir = join(tmp, "bundle");
  mkdirSync(bundleDir);
  writeFileSync(join(bundleDir, "changed"), "initial");
  writeFileSync(join(bundleDir, "ready"), "initial");
  writeFileSync(join(bundleDir, "bundle.zip"), "bundle");
  writeFileSync(join(dir, "mod.json"), JSON.stringify({
    schema: 3, id: "alpha", name: "Alpha", version: "1.0.0", summary: "test",
    platforms: { zv902: "1.0.1600" },
    sdk: "^1.0.0", build: { preload: { src: ["main.c"] } }, web: { panel: "web/Panel.svelte" },
  }));
  writeFileSync(join(dir, "web/index.html"), '<div id="app"></div><script type="module" src="/main.ts"></script>');
  writeFileSync(join(dir, "web/main.ts"), `
    import { mount } from "svelte";
    import { connectPanel } from "#tg/panel";
    import Panel from "./Panel.svelte";
    connectPanel().then((client) => mount(Panel, { target: document.getElementById("app")!, props: { client } }));
  `);
  const panel = join(dir, "web/Panel.svelte");
  writeFileSync(join(dir, "web/helper.ts"), 'export const label = "first panel";');
  writeFileSync(panel, `<script lang="ts">
  import type { PanelClient } from "#tg/panel";
  import "#tg/panel.css";
  import { label } from "./helper.ts";
  let { client }: { client: PanelClient } = $props();
</script>
<p>{label}</p>`);
  const server = await createServer({
    configFile: false, root: join(root, "host/web"), base: "/preview/", logLevel: "silent",
    plugins: [livePanels(root, [{ id: "alpha", dir, panel: "web/Panel.svelte" }], bundleDir)],
    server: { host: "127.0.0.1", port: 0, fs: { allow: [root] } },
  });
  try {
    await server.listen();
    const address = server.httpServer!.address();
    assert.ok(address && typeof address !== "string");
    const base = `http://127.0.0.1:${address.port}/preview`;
    const response = await fetch(`${base}/__tg_live/panel/alpha`);
    assert.equal(response.status, 200);
    assert.equal(response.headers.get("content-security-policy"), "sandbox allow-scripts");
    const code = await response.text();
    assert.match(code, /first panel/);
    assert.doesNotMatch(code, /<script[^>]+src=/);
    assert.equal((await fetch(`${base}/__tg_live/panel/unknown`)).status, 404);
    assert.equal(await (await fetch(`${base}/__tg_live/bundle`)).text(), "bundle");
    const socket = new WebSocket(`ws://127.0.0.1:${address.port}/preview/?token=${server.config.webSocketToken}`, "vite-hmr");
    await new Promise<void>((resolve, reject) => {
      socket.addEventListener("open", () => resolve(), { once: true });
      socket.addEventListener("error", () => reject(new Error("Vite websocket failed")), { once: true });
    });
    const changed = new Promise<void>((resolve, reject) => {
      const timeout = setTimeout(() => reject(new Error("panel reload event timed out")), 3000);
      socket.addEventListener("message", (event) => {
        const message = JSON.parse(String(event.data)) as { event?: string; data?: { id?: string } };
        if (message.event === "tg:panel-changed" && message.data?.id === "alpha") {
          clearTimeout(timeout);
          resolve();
        }
      });
    });
    await new Promise((resolve) => setTimeout(resolve, 300));
    writeFileSync(join(dir, "web/helper.ts"), 'export const label = "second panel";');
    await changed;
    socket.close();
    assert.equal((await fetch(`${base}/__tg_live/bundle`)).status, 409);
    assert.match(await (await fetch(`${base}/__tg_live/panel/alpha`)).text(), /second panel/);
    const revision = readFileSync(join(bundleDir, "changed"), "utf8");
    writeFileSync(join(bundleDir, "failure"), JSON.stringify({ revision, message: "build failed" }));
    assert.match(await (await fetch(`${base}/__tg_live/bundle`)).text(), /build failed/);
    writeFileSync(join(bundleDir, "ready"), revision);
    assert.equal(await (await fetch(`${base}/__tg_live/bundle`)).text(), "bundle");
    assert.deepEqual(JSON.parse(JSON.parse(server.config.define!["import.meta.env.VITE_TG_LIVE_PANELS"] as string)),
      ["alpha"]);
  } finally { await server.close(); rmSync(tmp, { recursive: true, force: true }); }
});
