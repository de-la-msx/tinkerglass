#define _GNU_SOURCE
#include <assert.h>
#include "../emmc_health.h"

static char run_dir[384];
static int run_path(int kind, const char *mod, char *out, int cap) {
    (void)mod;
    assert(kind == TG_PATH_KIND_RUN);
    return snprintf(out, (size_t)cap, "%s", run_dir);
}
static void format(const char *life, const char *eol, const char *want_value,
                   const char *want_detail, const char *want_tone, const char *want_tag) {
    char value[96], detail[96];
    const char *tone, *tag;
    lc_health_format(life, eol, value, detail, &tone, &tag);
    assert(!strcmp(value, want_value) && !strcmp(detail, want_detail));
    assert(!strcmp(tone, want_tone) && !strcmp(tag, want_tag));
}
static void fixture(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    assert(f && fputs(text, f) >= 0 && !fclose(f));
    assert(!chmod(path, 0444));
}
int main(int argc, char **argv) {
    assert(argc == 2);
    for (int v = 1; v <= 11; ++v) {
        char life[32], value[96];
        snprintf(life, sizeof life, "0x01 0x%02x", v);
        snprintf(value, sizeof value, "eMMC Health: %d%%", 100 - (v - 1) * 10);
        format(life, "0x01", value, "Estimated at start (10% steps)",
               v >= 10 ? "red" : v == 9 ? "amber" : "green", "Normal");
    }
    format("0x02\t0X09 ", "0x02", "eMMC Health: 20%",
           "Estimated at start (10% steps)", "amber", "Warning");
    format("0x0b 0x0A", "0x01", "eMMC Health: 0%",
           "Estimated at start (10% steps)", "red", "Normal");
    format("0x01 0x01", "0x03", "eMMC Health: 100%",
           "Estimated at start (10% steps)", "red", "Urgent");
    format("0x00 0xff", "0x00", "eMMC Health: unknown",
           "No lifetime estimate", "grey", "Status unknown");
    format("0x00 0x03", "0x01", "eMMC Health: 80%",
           "Partial estimate at start", "grey", "Normal");
    format("0x01 0x01 garbage", "0x01 junk", "eMMC Health: unknown",
           "No lifetime estimate", "grey", "Status unknown");
    format("0x01", "", "eMMC Health: unknown",
           "No lifetime estimate", "grey", "Status unknown");
    assert(snprintf(run_dir, sizeof run_dir, "%s", argv[1]) < (int)sizeof run_dir);
    char life[512], eol[512], status[512], text[384];
    snprintf(life, sizeof life, "%s/life", run_dir);
    snprintf(eol, sizeof eol, "%s/eol", run_dir);
    snprintf(status, sizeof status, "%s/%s", run_dir, TG_LC_EMMC_STATUS_FILE);
    fixture(life, "0x01 0x01\n");
    fixture(eol, "0x01\n");
    tg_host h = { .path = run_path };
    assert(lc_health_publish(&h, life, eol));
    assert(!tg_status_read(status, text, sizeof text));
    tg_status s;
    tg_status_parse(text, &s);
    assert(s.pid == getpid() && s.start && tg_status_writer_alive(&s));
    assert(!strcmp(s.value, "eMMC Health: 100%") && s.tone == TG_TONE_GREEN);
    assert(lc_health_read(life, text) && !strcmp(text, "0x01 0x01\n"));
    assert(lc_health_read(eol, text) && !strcmp(text, "0x01\n"));
    assert(!unlink(life) && !unlink(eol));
    assert(lc_health_publish(&h, life, eol));
    assert(!tg_status_read(status, text, sizeof text));
    tg_status_parse(text, &s);
    assert(!strcmp(s.value, "eMMC Health: unknown") && s.tone == TG_TONE_GREY);
    puts("PASS eMMC health: all 11 health steps, missing/malformed values, warnings, writer identity, read-only capture.");
    return 0;
}
