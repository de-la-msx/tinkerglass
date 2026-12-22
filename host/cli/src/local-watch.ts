import { existsSync, lstatSync, readdirSync, realpathSync, statSync, watch, type FSWatcher } from "node:fs";
import { basename, isAbsolute, join, relative, resolve, sep } from "node:path";

const ignored = (path: string) => path.split(/[\\/]/)
  .some((part) => [".git", "node_modules", ".svelte-kit"].includes(part));

function missing(error: unknown): boolean {
  return error instanceof Error && "code" in error && (error.code === "ENOENT" || error.code === "ENOTDIR");
}

function fingerprint(path: string): string | undefined {
  try {
    const stat = lstatSync(path, { bigint: true });
    return `${stat.ino}:${stat.mode}:${stat.size}:${stat.mtimeNs}:${stat.ctimeNs}`;
  } catch (error) {
    if (missing(error)) return undefined;
    throw error;
  }
}

function snapshot(root: string, ignore: (path: string) => boolean): Map<string, string> {
  const result = new Map<string, string>();
  const visit = (path: string) => {
    try {
      const stat = lstatSync(join(root, path), { bigint: true });
      result.set(path, `${stat.ino}:${stat.mode}:${stat.size}:${stat.mtimeNs}:${stat.ctimeNs}`);
      if (path && !stat.isDirectory()) return;
      for (const entry of readdirSync(join(root, path), { withFileTypes: true })) {
        const child = join(path, entry.name);
        if (!ignore(child)) visit(child);
      }
    } catch (error) {
      if (!missing(error)) throw error;
    }
  };
  visit("");
  return result;
}

function updateSnapshot(files: Map<string, string>, next: Map<string, string>): boolean {
  const different = files.size !== next.size || [...next].some(([path, value]) => files.get(path) !== value);
  files.clear();
  for (const [path, value] of next) files.set(path, value);
  return different;
}

/** Rebuild after a burst of local source changes; never run two builds together. */
export function watchLocalMods(
  dirs: string[], rebuild: (webOnly: boolean) => Promise<void>, report: (error: unknown) => void,
  watchError: (error: unknown) => void,
  ignore: (path: string) => boolean = () => false,
): () => void {
  const skip = (path: string) => ignored(path) || ignore(path);
  let closed = false, running = false, dirty = false;
  let dirtyWebOnly = false;
  let timer: ReturnType<typeof setTimeout> | undefined, refreshTimer: ReturnType<typeof setTimeout> | undefined;
  type Mode = "group" | "candidate" | "mod";
  const watchers = new Map<string, { watcher: FSWatcher; target: string; mode: Mode }>();
  let mods = "";
  const run = async () => {
    if (closed || running || !dirty) return;
    const webOnly = dirtyWebOnly;
    dirty = false;
    running = true;
    try { updateWatches(); await rebuild(webOnly); } catch (error) { report(error); }
    finally {
      running = false;
      if (dirty && !closed) timer = setTimeout(() => void run(), 200);
    }
  };
  const changed = (webOnly = false) => {
    dirtyWebOnly = dirty ? dirtyWebOnly && webOnly : webOnly;
    dirty = true;
    clearTimeout(timer);
    timer = setTimeout(() => void run(), 200);
  };
  const refresh = () => {
    clearTimeout(refreshTimer);
    refreshTimer = setTimeout(() => {
      try { if (updateWatches()) changed(); } catch (error) { watchError(error); }
    }, 200);
  };
  const updateWatches = () => {
    const wanted = new Map<string, Mode>();
    const roots = new Set(dirs.map((dir) => resolve(dir)));
    const add = (path: string, mode: Mode) => {
      if (mode === "mod" || !wanted.has(path)) wanted.set(path, mode);
    };
    for (const dir of dirs) {
      const root = resolve(dir);
      if (existsSync(join(root, "mod.json"))) {
        add(root, "mod");
        continue;
      }
      add(root, "group");
      for (const entry of readdirSync(root, { withFileTypes: true })) {
        if (!entry.isDirectory() && !entry.isSymbolicLink()) continue;
        const child = join(root, entry.name);
        try {
          if (statSync(child).isDirectory()) add(child, existsSync(join(child, "mod.json")) ? "mod" : "candidate");
        } catch (error) {
          if (!missing(error)) throw error;
        }
      }
    }
    const selected: string[] = [];
    for (const [root, mode] of wanted) {
      const current = watchers.get(root);
      try {
        const target = realpathSync(root);
        if (current?.target === target && current.mode === mode) {
          if (mode === "mod") selected.push(`${root}\0${target}`);
          continue;
        }
        if (current) { current.watcher.close(); watchers.delete(root); }
        const files = mode === "mod" ? snapshot(root, skip) : new Map<string, string>();
        const watcher = watch(root, { recursive: mode === "mod" }, (_event, file) => {
          if (mode !== "mod") {
            if (mode === "group" || !file || file === "mod.json") refresh();
            return;
          }
          let webOnly = false;
          try {
            if (!file) {
              if (!updateSnapshot(files, snapshot(root, skip))) return;
              changed();
              return;
            }
            if (skip(file)) return;
            const rel = relative(root, resolve(root, file));
            if (isAbsolute(rel) || rel === ".." || rel.startsWith(`..${sep}`)) return;
            const path = rel === basename(root) && !files.has(rel) && !existsSync(join(root, rel)) ? "" : rel;
            webOnly = path === "web" || path.startsWith(`web${sep}`);
            const value = fingerprint(join(root, path));
            if (value === files.get(path)) return;
            if (value === undefined) files.delete(path);
            else files.set(path, value);
          } catch (error) { watchError(error); return; }
          changed(webOnly);
        });
        watcher.on("error", watchError);
        watchers.set(root, { watcher, target, mode });
        if (mode === "mod") {
          selected.push(`${root}\0${target}`);
          if (updateSnapshot(files, snapshot(root, skip))) changed();
        }
      } catch (error) {
        if (!missing(error) || roots.has(root)) throw error;
        if (current) { current.watcher.close(); watchers.delete(root); }
        wanted.delete(root);
      }
    }
    for (const [root, current] of watchers)
      if (!wanted.has(root)) { current.watcher.close(); watchers.delete(root); }
    const nextMods = JSON.stringify(selected.sort());
    const different = mods !== nextMods;
    mods = nextMods;
    return different;
  };
  try {
    updateWatches();
  } catch (error) {
    for (const { watcher } of watchers.values()) watcher.close();
    throw error;
  }
  return () => {
    closed = true;
    clearTimeout(timer);
    clearTimeout(refreshTimer);
    for (const { watcher } of watchers.values()) watcher.close();
  };
}
