import { randomUUID } from "node:crypto";
import { existsSync, readFileSync, realpathSync, writeFileSync } from "node:fs";
import { join, resolve, sep } from "node:path";
import type { Plugin } from "vite";
import { buildPanelHtml } from "./panel-build.ts";

export interface LivePanel { id: string; dir: string; panel?: string }

export function livePanels(root: string, mods: LivePanel[], bundleDir?: string): Plugin {
  const panels = mods.map((mod) => ({ ...mod, dir: realpathSync(resolve(mod.dir)) }));
  const timers = new Map<string, ReturnType<typeof setTimeout>>();
  return {
    name: "tinkerglass-live-panels",
    apply: "serve",
    config: () => ({
      define: {
        "import.meta.env.VITE_TG_LIVE_PANELS": JSON.stringify(JSON.stringify(panels.filter((mod) => mod.panel).map((mod) => mod.id))),
        "import.meta.env.VITE_TG_LIVE_BUNDLE": JSON.stringify(!!bundleDir),
      },
    }),
    configureServer(server) {
      for (const panel of panels) server.watcher.add(panel.dir);
      server.watcher.on("all", (event, file) => {
        if (!["add", "change", "unlink", "addDir", "unlinkDir"].includes(event)) return;
        const path = resolve(file);
        for (const panel of panels) {
          if (path !== panel.dir && !path.startsWith(panel.dir + sep)) continue;
          const rel = path.slice(panel.dir.length + 1);
          if (rel.split(sep).some((part) => [".git", "node_modules", ".svelte-kit"].includes(part))) continue;
          if (bundleDir) writeFileSync(join(bundleDir, "changed"), randomUUID());
          const web = join(panel.dir, "web");
          if (!panel.panel || (path !== web && !path.startsWith(web + sep))) continue;
          clearTimeout(timers.get(panel.id));
          timers.set(panel.id, setTimeout(() => {
            timers.delete(panel.id);
            server.ws.send({ type: "custom", event: "tg:panel-changed", data: { id: panel.id } });
          }, 200));
        }
      });
      server.httpServer?.once("close", () => { for (const timer of timers.values()) clearTimeout(timer); });
      server.middlewares.use((req, res, next) => {
        const url = new URL(req.url ?? "/", "http://localhost");
        const base = server.config.base;
        if (!url.pathname.startsWith(base)) return next();
        const path = url.pathname.slice(base.length);
        if (path === "__tg_live/bundle" && bundleDir) {
          try {
            const changed = readFileSync(join(bundleDir, "changed"), "utf8");
            const ready = readFileSync(join(bundleDir, "ready"), "utf8");
            if (changed !== ready) {
              const failurePath = join(bundleDir, "failure");
              const failure = existsSync(failurePath)
                ? JSON.parse(readFileSync(failurePath, "utf8")) as { revision: string; message: string }
                : null;
              res.writeHead(409, { "content-type": "text/plain", "cache-control": "no-store" });
              res.end(failure?.revision === changed
                ? `local mod build failed: ${failure.message}`
                : "local mod bundle is rebuilding; retry the preview after the build completes");
              return;
            }
            const zip = req.method === "HEAD" ? null : readFileSync(join(bundleDir, "bundle.zip"));
            res.writeHead(200, { "content-type": "application/zip", "cache-control": "no-store", "x-tg-revision": ready });
            res.end(zip);
          } catch (error) {
            res.writeHead(500, { "content-type": "text/plain", "cache-control": "no-store" });
            res.end(`local mod bundle unavailable: ${error instanceof Error ? error.message : String(error)}`);
          }
          return;
        }
        const prefix = "__tg_live/panel/";
        if (!path.startsWith(prefix)) return next();
        const panel = panels.find((item) => item.panel && item.id === path.slice(prefix.length));
        if (!panel) { res.writeHead(404).end("unknown local panel"); return; }
        void buildPanelHtml(root, panel.dir).then((html) => {
          res.writeHead(200, { "content-type": "text/html; charset=utf-8", "cache-control": "no-store",
            "content-security-policy": "sandbox allow-scripts" });
          res.end(html);
        }, (error) => {
          res.writeHead(500, { "content-type": "text/plain; charset=utf-8", "cache-control": "no-store" });
          res.end(`panel build failed: ${error instanceof Error ? error.message : String(error)}`);
        });
      });
    },
  };
}
