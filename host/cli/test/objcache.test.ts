import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { chmodSync, existsSync, mkdirSync, readdirSync, readFileSync, rmSync, symlinkSync, utimesSync, writeFileSync } from "node:fs";
import { basename, join } from "node:path";
import { test } from "node:test";
import { allSettledOrThrow, exec, limiter, ObjCache, parseDepfile, toolchainId } from "../src/objcache.ts";
import { tmpDir } from "../../leftovers.ts";

function hostCc(): string | null {
  for (const cc of ["cc", "gcc", "clang"]) {
    try {
      execFileSync(cc, ["--version"], { stdio: "ignore" });
      return cc;
    } catch { /* next */ }
  }
  return null;
}
const cc = process.platform === "win32" ? null : hostCc();

test("depfile parsing joins continuations and decodes escaped spaces, # and $", () => {
  assert.deepEqual(parseDepfile("out/a.o: a.c \\\n  inc/a\\ b.h /x/y.h\n"), ["a.c", "inc/a b.h", "/x/y.h"]);
  assert.deepEqual(parseDepfile("C:/o.o: C:/s.c\n"), ["C:/s.c"]);
  assert.deepEqual(parseDepfile("o.o: /a\\#b/c$$d.c /e.h\n"), ["/a#b/c$d.c", "/e.h"]);
});

test("allSettledOrThrow waits for every promise before rejecting with the first failure", async () => {
  let done = false;
  const slow = new Promise<number>((r) => setTimeout(() => { done = true; r(2); }, 20));
  await assert.rejects(allSettledOrThrow([Promise.reject(new Error("first")), slow, Promise.reject(new Error("second"))]), /first/);
  assert.ok(done, "the slow one finished first");
  assert.deepEqual(await allSettledOrThrow([Promise.resolve(1), Promise.resolve(2)]), [1, 2]);
});

test("the limiter never runs more than n at once", async () => {
  const run = limiter(2);
  let active = 0, peak = 0;
  await Promise.all(Array.from({ length: 6 }, () => run(async () => {
    peak = Math.max(peak, ++active);
    await new Promise((r) => setImmediate(r));
    active--;
  })));
  assert.equal(peak, 2);
});

test("a cached object is reused until a header it included changes", { skip: !cc && "no host C compiler" }, async () => {
  const dir = tmpDir("tg-objcache-");
  try {
    writeFileSync(join(dir, "v.h"), "#define V 1\n");
    writeFileSync(join(dir, "m.c"), '#include "v.h"\nint main(void) { return V; }\n');
    const exe = join(dir, "m");
    const once = async () => {
      const c = new ObjCache(join(dir, "cache"), { cc: cc! });
      const o = await c.object(join(dir, "m.c"), ["-O1"]);
      await exec(cc!, ["-o", exe, o]);
      let code = 0;
      try { execFileSync(exe); } catch (e) { code = (e as { status: number }).status; }
      return { code, ...c.stats };
    };
    assert.deepEqual(await once(), { code: 1, hits: 0, misses: 1 });
    assert.deepEqual(await once(), { code: 1, hits: 1, misses: 0 });
    writeFileSync(join(dir, "v.h"), "#define V 2\n");
    assert.deepEqual(await once(), { code: 2, hits: 0, misses: 1 });
    const c = new ObjCache(join(dir, "cache"), { cc: cc! });
    await c.object(join(dir, "m.c"), ["-O2"]);
    assert.equal(c.stats.misses, 1, "other flags are another object");
    assert.match(readFileSync(join(dir, "m.c"), "utf8"), /V/);
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});

test("a header edited between two compiles of one build is recorded as the later compile read it", { skip: !cc && "no host C compiler" }, async () => {
  const dir = tmpDir("tg-objcache-");
  try {
    const header = (v: number) => writeFileSync(join(dir, "v.h"), `#define V ${v}\n`);
    for (const n of ["a", "b"]) writeFileSync(join(dir, `${n}.c`), '#include "v.h"\nint main(void) { return V; }\n');
    header(1);
    const c = new ObjCache(join(dir, "cache"), { cc: cc! });
    await c.object(join(dir, "a.c"), []);
    header(12);
    await c.object(join(dir, "b.c"), []);
    header(1);
    const d = new ObjCache(join(dir, "cache"), { cc: cc! });
    const exe = join(dir, "b");
    await exec(cc!, ["-o", exe, await d.object(join(dir, "b.c"), [])]);
    let code = 0;
    try { execFileSync(exe); } catch (e) { code = (e as { status: number }).status; }
    assert.deepEqual({ code, ...d.stats }, { code: 1, hits: 0, misses: 1 });
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});

test("headers under a symlinked fixed directory are not recorded", { skip: !cc && "no host C compiler" }, async () => {
  const dir = tmpDir("tg-objcache-");
  try {
    mkdirSync(join(dir, "ndk"));
    symlinkSync(join(dir, "ndk"), join(dir, "ndk-link"));
    writeFileSync(join(dir, "ndk/sys.h"), "#define V 1\n");
    writeFileSync(join(dir, "m.c"), '#include "sys.h"\nint main(void) { return V; }\n');
    // the real path, as clang reports its own headers
    const c = new ObjCache(join(dir, "cache"), { cc: cc!, fixed: join(dir, "ndk-link") });
    await c.object(join(dir, "m.c"), ["-I", join(dir, "ndk")]);
    const deps = readdirSync(join(dir, "cache")).filter((f) => f.endsWith(".deps"));
    assert.equal(deps.length, 1);
    const recorded = Object.keys(JSON.parse(readFileSync(join(dir, "cache", deps[0]), "utf8")));
    assert.ok(recorded.includes(join(dir, "m.c")));
    assert.ok(!recorded.some((p) => p.endsWith("sys.h")), recorded.join(" "));
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});

test("an object whose header changed while it compiled never replaces the shared one", { skip: !cc && "no host C compiler" }, async () => {
  // build A reads v.h 1, v.h becomes 2, build B compiles and records 2, then A finishes
  const dir = tmpDir("tg-objcache-");
  try {
    const wrap = join(dir, "cc");
    writeFileSync(wrap, `#!/bin/sh\n${cc} "$@" || exit\nif [ -f ${dir}/edit ]; then sleep 0.02; printf '#define V 2\\n' > ${dir}/v.h || exit; rm ${dir}/edit || exit\n` +
      `while [ ! -f ${dir}/go ]; do sleep 0.01; done; fi\n`);
    chmodSync(wrap, 0o755);
    writeFileSync(join(dir, "v.h"), "#define V 1\n");
    writeFileSync(join(dir, "m.c"), '#include "v.h"\nint main(void) { return V; }\n');
    const exit = async (o: string) => {
      await exec(cc!, ["-o", join(dir, "m"), o]);
      try { execFileSync(join(dir, "m")); return 0; } catch (e) { return (e as { status: number }).status; }
    };
    writeFileSync(join(dir, "edit"), "");
    const a = new ObjCache(join(dir, "cache"), { cc: wrap }).object(join(dir, "m.c"), []);
    while (existsSync(join(dir, "edit"))) await new Promise((r) => setTimeout(r, 10));
    await new ObjCache(join(dir, "cache"), { cc: wrap }).object(join(dir, "m.c"), []);
    writeFileSync(join(dir, "go"), "");
    assert.equal(await exit(await a), 1, "A uses what it compiled");
    const c = new ObjCache(join(dir, "cache"), { cc: wrap });
    assert.equal(await exit(await c.object(join(dir, "m.c"), [])), 2);
    assert.deepEqual(c.stats, { hits: 1, misses: 0 });
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});

test("prune removes old temp files even of entries this build used", { skip: !cc && "no host C compiler" }, async () => {
  const dir = tmpDir("tg-objcache-");
  try {
    writeFileSync(join(dir, "m.c"), "int main(void) { return 0; }\n");
    const c = new ObjCache(join(dir, "cache"), { cc: cc! });
    const key = basename(await c.object(join(dir, "m.c"), []), ".o");
    const old = join(dir, "cache", `${key}.1-1.tmp.o`);
    writeFileSync(old, "");
    utimesSync(old, new Date(0), new Date(0));
    c.prune();
    assert.deepEqual(readdirSync(join(dir, "cache")).sort(), [`${key}.deps`, `${key}.o`]);
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});

test("a compile error is reported and leaves nothing cached", { skip: !cc && "no host C compiler" }, async () => {
  const dir = tmpDir("tg-objcache-");
  try {
    writeFileSync(join(dir, "bad.c"), "int main(void) { return nope; }\n");
    const c = new ObjCache(join(dir, "cache"), { cc: cc! });
    await assert.rejects(c.object(join(dir, "bad.c"), []), /nope/);
    writeFileSync(join(dir, "bad.c"), "int main(void) { return 0; }\n");
    const d = new ObjCache(join(dir, "cache"), { cc: cc! });
    await d.object(join(dir, "bad.c"), []);
    assert.equal(d.stats.misses, 1);
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});

test("reuse: false compiles every object again and leaves the cache as it was", { skip: !cc && "no host C compiler" }, async () => {
  const dir = tmpDir("tg-objcache-");
  try {
    writeFileSync(join(dir, "m.c"), "int main(void) { return 0; }\n");
    await new ObjCache(join(dir, "cache"), { cc: cc! }).object(join(dir, "m.c"), []);
    const c = new ObjCache(join(dir, "cache"), { cc: cc!, reuse: false });
    await c.object(join(dir, "m.c"), []);
    assert.deepEqual(c.stats, { hits: 0, misses: 1 });
    const again = new ObjCache(join(dir, "cache"), { cc: cc! });
    await again.object(join(dir, "m.c"), []);
    assert.equal(again.stats.hits, 1, "the earlier entry is still there");
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});

test("the toolchain identity changes with the compiler's version, its file and the extra files", { skip: process.platform === "win32" }, () => {
  const dir = tmpDir("tg-toolchain-");
  try {
    const clang = join(dir, "clang"), props = join(dir, "source.properties");
    const write = (v: string, pad = "") => { writeFileSync(clang, `#!/bin/sh\necho 'clang version ${v}'\n${pad}`); chmodSync(clang, 0o755); };
    write("18.0.1");
    writeFileSync(props, "Pkg.Revision = 27.1.12297006\n");
    const a = toolchainId(clang, [props]);
    assert.equal(toolchainId(clang, [props]), a, "stable");
    writeFileSync(props, "Pkg.Revision = 28.0.13004108\n");
    const b = toolchainId(clang, [props]);
    assert.notEqual(b, a, "another NDK revision");
    write("19.0.0");
    const c = toolchainId(clang, [props]);
    assert.notEqual(c, b, "another compiler version");
    write("19.0.0", "# rebuilt\n");
    assert.notEqual(toolchainId(clang, [props]), c, "another compiler binary with the same version");
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});
