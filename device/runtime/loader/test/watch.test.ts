// The loader's watcher thread (tg_mod_changed): stamps are taken before tg_mod_init so changes
// arriving during or right after init are delivered once the watcher starts.
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { mkdirSync, mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { linuxC } from "../../../../host/testing.ts";
import { tmpDir } from "../../../../host/leftovers.ts";

const { after, before, test } = linuxC;

const HERE = dirname(fileURLToPath(import.meta.url));
const TMP = tmpDir("loader-watch-");
const BIN = join(TMP, "watch");
const MOD = join(TMP, "demo.so");

before(() => {
  const modSrc = join(TMP, "demo.c");
  writeFileSync(modSrc, `
#include <stdio.h>
#include <stdlib.h>
#include "tg.h"
TG_MOD("demo");
int tg_mod_init(const tg_host *h) {
    if (getenv("TG_TEST_WRITE_IN_INIT")) {
        char p[512];
        if (h->path(TG_PATH_KIND_CONFIG, NULL, p, sizeof p) > 0) {
            FILE *fp = fopen(p, "w");
            if (fp) { fputs("k=1\\n", fp); fclose(fp); }
        }
    }
    return 0;
}
void tg_mod_changed(int what) {
    printf("changed %d\\n", what);
    fflush(stdout);
}
`);
  const cc = ["-DTG_HOST", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-format-truncation", "-std=gnu11",
    "-I", resolve(HERE, "../../../sdk"), "-I", resolve(HERE, "../../common")];
  execFileSync("cc", [...cc, "-shared", "-fPIC", "-o", MOD, modSrc]);
  execFileSync("cc", [...cc, "-o", BIN, resolve(HERE, "watch_driver.c"),
    resolve(HERE, "../../common/tgc.c"), "-ldl", "-lpthread"]);
});
after(() => rmSync(TMP, { recursive: true, force: true }));

function run(mode: string) {
  const root = mkdtempSync(join(TMP, "root-"));
  for (const d of ["config", "data/demo", "run", "log"]) mkdirSync(join(root, "data/tinkerglass", d), { recursive: true });
  const out = execFileSync(BIN, [MOD, mode], { env: { ...process.env, TG_ROOT: root } }).toString().trim();
  return out ? out.split("\n") : [];
}

test("no change between init and watcher start produces no callback", () => {
  assert.deepEqual(run("none"), []);
});

test("config written between init and watcher start is delivered once", () => {
  assert.deepEqual(run("conf-between"), ["changed 1"]);
});

test("data file written between init and watcher start is delivered once", () => {
  assert.deepEqual(run("data-between"), ["changed 2"]);
});

test("config written inside tg_mod_init triggers one callback after start", () => {
  assert.deepEqual(run("conf-in-init"), ["changed 1"]);
});
