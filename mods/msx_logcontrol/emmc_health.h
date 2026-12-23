/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef LC_EMMC_HEALTH_H
#define LC_EMMC_HEALTH_H

#include "tg.h"
#include "tg_status.h"
#include "tg_msx_logcontrol_contract.h"
#include <ctype.h>

/* JEDEC EXT_CSD health estimates are intervals, not exact wear percentages.
 * Only the kernel's read-only sysfs attributes are used. */
static int lc_health_read(const char *path, char text[64]) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return 0;
    size_t used = 0;
    while (used < 63) {
        ssize_t n = read(fd, text + used, 63 - used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { close(fd); return 0; }
        if (!n) break;
        used += (size_t)n;
    }
    close(fd);
    if (!used || used == 63 || memchr(text, 0, used)) return 0;
    text[used] = 0;
    return 1;
}

static int lc_health_byte(const char **cursor) {
    const char *p = *cursor;
    while (isspace((unsigned char)*p)) ++p;
    if (p[0] != '0' || (p[1] != 'x' && p[1] != 'X') ||
        !isxdigit((unsigned char)p[2]) || !isxdigit((unsigned char)p[3]) ||
        (p[4] && !isspace((unsigned char)p[4]))) return -1;
    char digits[3] = {p[2], p[3], 0};
    *cursor = p + 4;
    return (int)strtol(digits, NULL, 16);
}

static int lc_health_end(const char *p) {
    while (isspace((unsigned char)*p)) ++p;
    return !*p;
}

static void lc_health_format(const char *life, const char *eol,
                             char value[96], char detail[96], const char **tone, const char **tag) {
    int a = lc_health_byte(&life);
    int b = a < 0 ? -1 : lc_health_byte(&life);
    if (a < 0 || b < 0 || !lc_health_end(life)) a = b = 0;
    if (a < 1 || a > 11) a = 0;
    if (b < 1 || b > 11) b = 0;
    int pre = lc_health_byte(&eol);
    if (pre < 1 || pre > 3 || !lc_health_end(eol)) pre = 0;
    int worst = a > b ? a : b;
    /* Show the upper remaining-health estimate of the worst wear bin.
     * E.g. 0x01 means 0–10% wear, displayed as 100% health. */
    if (worst) snprintf(value, 96, "eMMC Health: %d%%", 100 - (worst - 1) * 10);
    else snprintf(value, 96, "eMMC Health: unknown");
    snprintf(detail, 96, "%s", !worst ? "No lifetime estimate" :
             a && b ? "Estimated at start (10% steps)" : "Partial estimate at start");
    *tag = pre == 3 ? "Urgent" : pre == 2 ? "Warning" :
           pre == 1 ? "Normal" : "Status unknown";
    *tone = pre == 3 || worst >= 10 ? "red" :
            pre == 2 || worst == 9 ? "amber" :
            a && b && pre == 1 ? "green" : "grey";
}

/* One snapshot per UI start via the existing status protocol. No timer or
 * repeated flash writes; the boot-local writer identity prevents stale cards. */
static int lc_health_publish(const tg_host *h, const char *life_path, const char *eol_path) {
    char dir[384], path[512], life[64] = "", eol[64] = "";
    int n = h->path(TG_PATH_KIND_RUN, NULL, dir, sizeof dir);
    if (n <= 0 || n >= (int)sizeof dir) return 0;
    n = snprintf(path, sizeof path, "%s/%s", dir, TG_LC_EMMC_STATUS_FILE);
    if (n < 0 || n >= (int)sizeof path) return 0;
    if (!lc_health_read(life_path, life)) life[0] = 0;
    if (!lc_health_read(eol_path, eol)) eol[0] = 0;
    char value[96], detail[96], text[384];
    const char *tone, *tag;
    lc_health_format(life, eol, value, detail, &tone, &tag);
    n = tg_status_self(text, sizeof text);
    if (n <= 0 || n >= (int)sizeof text || !strstr(text, "\nstart=")) return 0;
    int tail = snprintf(text + n, sizeof text - (size_t)n,
                        "tone=%s\nvalue=%s\ndetail=%s\ntag=%s\n", tone, value, detail, tag);
    return tail > 0 && (size_t)tail < sizeof text - (size_t)n &&
           tg_status_store(path, text) == 0;
}

#endif
