/* Host driver for the loader's watcher thread on a fake clock: verifies that
 * config/data changes committed between tg_mod_init and watch_thread startup
 * are not lost because stamps are recorded before init.
 * Usage: watch_driver <mod.so> <mode: none|conf-between|data-between|conf-in-init>
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void fake_sleep(int ms);
#define tgc_sleep_ms fake_sleep
#include "../loader.c"
#undef tgc_sleep_ms

static int g_polls;

void fake_sleep(int ms) {
    (void)ms;
    if (++g_polls > 2) exit(0);
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    const char *mod = argv[1], *mode = argv[2];
    if (!strcmp(mode, "conf-in-init")) setenv("TG_TEST_WRITE_IN_INIT", "1", 1);
    init_module(mod, 0);
    if (g_loaded != 1) { fprintf(stderr, "init_module failed\n"); return 1; }
    char p[TGC_PATH_MAX];
    if (!strcmp(mode, "conf-between")) {
        host_path_for(g_ids[0], TG_PATH_KIND_CONFIG, NULL, p, sizeof p);
        tgc_write_str(p, "theme=ember\n");
    } else if (!strcmp(mode, "data-between")) {
        host_path_for(g_ids[0], TG_PATH_KIND_DATA, NULL, p, sizeof p);
        char f[TGC_PATH_MAX];
        tgc_join(f, sizeof f, p, "note.txt");
        tgc_write_str(f, "hi\n");
    }
    watch_thread(NULL);
    return 0;
}
