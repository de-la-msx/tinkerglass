/*
 * The tinkerglass USB mode.
 *
 * Adds tinkerglass' own interfaces next to DJI's unchanged ones:
 *   0 control 0  (usually the web app or tg)
 *   1 control 1  (usually the PC app)
 *   2 mass storage, 3-7 DJI bulk, 8 ADB  (as in DJI's own mode)
 *   9 video
 * The two control interfaces are identical: same protocol, same data. RNDIS is
 * left out to fit the controller's 11 IN / 11 OUT endpoints. boot.rc holds the
 * init side: dji.tinkerglass.usb=1 creates and mounts the functions and starts
 * tg-usbd (it holds their ep0); sys.usb.config=tinkerglass links and binds
 * them; its none action removes our links again, so DJI's own modes (the DUML
 * ADB enable) come back clean. ADB is part of the mode, so after a boot start
 * the goggles need no DUML enable.
 *
 * On by default; `tgd usb off` turns it off from the next boot (state file
 * usb_mode = "off"). A boot session enters it after every boot gate (kill
 * switch, firmware build, the BACK bypass, the attempt ladder), in a detached
 * child so the UI start never waits. A host session (no boot start) can enter
 * it on request: `tgd usb switch`, run in the session's domain, loads boot.rc
 * into init first when a boot has not (the functions and tg-usbd come from it),
 * has init start the switch as a service (`tgd usb enter`: stopping adbd kills
 * everything in its cgroup, so no child of an ADB shell can do it) and answers
 * before the switch, which drops the host's USB connection for a few seconds; the goggles come back as the same USB device, now in the mode,
 * and stay in it until the next power-cycle. Safety: the mode is only entered
 * once tg-usbd's endpoints exist, and if it does not bind, the previous mode
 * comes back.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <sys/file.h>
#include <errno.h>
#include <unistd.h>

#include "tgd.h"

#define GADGET_UDC "/sys/kernel/config/usb_gadget/g1/UDC"
#define PROP_MAX 92   /* PROP_VALUE_MAX */
#define FFS_DIR "/dev/usb-ffs/"
static const char *const EPS[] = {
    FFS_DIR TG_USB_FUNCTIONS_CONTROL0 "/ep2",
    FFS_DIR TG_USB_FUNCTIONS_CONTROL1 "/ep2",
    FFS_DIR TG_USB_FUNCTIONS_VIDEO "/ep2",
};

static void setting_path(char *p, size_t n) { tgc_join(p, n, TG_PATH_STATE, TG_FILE_USB_MODE); }

/* MSX LogControl 0.3.0: serialize the existing init-owned switch with the
 * boot worker. The request is ephemeral; an old request cannot survive boot.
 * No new init service, shell script, stock file or gadget link is installed. */
static void request_path(char *p, size_t n) { tgc_join(p, n, TG_PATH_RUN, "usb-switch.request"); }

static int switch_lock(void) {
    char p[TGC_PATH_MAX];
    tgc_join(p, sizeof p, TG_PATH_STATE, "usb-switch.lock");
    int fd = open(p, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) < 0) { close(fd); return -1; }
    return fd;
}

int usb_mode_enabled(void) {
    char p[TGC_PATH_MAX], v[16] = "";
    setting_path(p, sizeof p);
    if (tgc_read(p, v, sizeof v) < 0) return 1;
    return strncmp(v, "off", 3) != 0;
}

static int eps_ready(void) {
    for (size_t i = 0; i < sizeof EPS / sizeof EPS[0]; i++)
        if (!tgc_exists(EPS[i])) return 0;
    return 1;
}

int usb_mode_active(void) {
    char udc[64] = "", state[PROP_MAX] = "";
    plat_prop_get("sys.usb.state", state, sizeof state);
    if (strcmp(state, TG_USB_CONFIG_MODE)) return 0;
    char p[TGC_PATH_MAX];
    P(p, GADGET_UDC);
    return tgc_read(p, udc, sizeof udc) > 0 && udc[0] != '\n';
}

/* Has init parsed boot.rc? A boot start did (ctl.loadrc); a host session may not have. The rc
 * answers a ping; the FunctionFS directory shows an rc from before the ping existed. */
static int rc_loaded(void) {
    char v[PROP_MAX] = "";
    if (tgc_exists(FFS_DIR TG_USB_FUNCTIONS_CONTROL0)) return 1;
    plat_prop_set("dji.tinkerglass.pong", "0");
    plat_prop_set("dji.tinkerglass.ping", "0");
    plat_prop_set("dji.tinkerglass.ping", "1");
    for (int i = 0; i < 15; i++) {
        plat_prop_get("dji.tinkerglass.pong", v, sizeof v);
        if (v[0] == '1') return 1;
        tgc_sleep_ms(100);
    }
    return 0;
}

/* 1 when init has boot.rc: asks it to parse the file when a boot start has not. */
static int ensure_rc(void) {
    if (rc_loaded()) return 1;
    tgc_log('I', "usb", "boot.rc is not loaded (no boot start): asking init to parse it");
    if (plat_prop_set("ctl.loadrc", TG_PATH_BOOT_RC) < 0) {
        tgc_log('W', "usb", "cannot ask init to load boot.rc");
        return 0;
    }
    tgc_sleep_ms(500);
    if (!rc_loaded()) { tgc_log('W', "usb", "init did not load boot.rc"); return 0; }
    return 1;
}

static void enter(void) {
    char was[PROP_MAX] = "";
    plat_prop_get("sys.usb.config", was, sizeof was);
    if (!strcmp(was, TG_USB_CONFIG_MODE)) return;
    if (!ensure_rc()) { tgc_log('W', "usb", "USB stays %s", was); return; }
    if (plat_prop_set("dji.tinkerglass.usb", "1") < 0) {
        tgc_log('W', "usb", "cannot request the functions; USB stays %s", was);
        return;
    }
    int64_t t0 = tgc_mono_ms();
    while (!eps_ready() && tgc_mono_ms() - t0 < 5000) tgc_sleep_ms(100);
    if (!eps_ready()) {
        tgc_log('W', "usb", "tg-usbd not ready after 5 s; USB stays %s", was);
        return;
    }
    tgc_log('I', "usb", "functions ready after %ld ms; switching USB %s -> %s", (long)(tgc_mono_ms() - t0), was, TG_USB_CONFIG_MODE);
    plat_prop_set("sys.usb.config", "none");
    tgc_sleep_ms(1000);
    plat_prop_set("sys.usb.config", TG_USB_CONFIG_MODE);
    t0 = tgc_mono_ms();
    while (!usb_mode_active() && tgc_mono_ms() - t0 < 8000) tgc_sleep_ms(200);
    if (usb_mode_active()) {
        tgc_log('I', "usb", "USB mode bound after %ld ms", (long)(tgc_mono_ms() - t0));
        return;
    }
    tgc_log('W', "usb", "USB mode did not bind; back to %s", was);
    plat_prop_set("sys.usb.config", "none");
    tgc_sleep_ms(1000);
    plat_prop_set("sys.usb.config", was[0] ? was : TG_USB_CONFIG_STOCK);
}

/* Enter the mode in a detached child (about 15 s at most), so the caller never waits. */
static void enter_detached(void) {
    pid_t c = fork();
    if (c < 0) { tgc_log('W', "usb", "fork: cannot switch USB"); return; }
    if (c > 0) { waitpid(c, NULL, 0); return; }
    /* child: detach once more so the supervisor never has to reap it */
    if (fork() != 0) _exit(0);
    /* it may run for ~15 s: hold none of the session's files, above all not its lock (flock
     * locks are shared across fork), or the next start in that time finds a session running */
    for (int fd = 3; fd < 1024; fd++) close(fd);
    int null = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (null >= 0) { dup2(null, 0); dup2(null, 1); dup2(null, 2); if (null > 2) close(null); }
    int lock = switch_lock();
    if (lock >= 0) { enter(); close(lock); }
    else tgc_log('W', "usb", "boot switch skipped: another switch holds the lock");
    _exit(0);
}

void usb_mode_start(void) {
    if (!usb_mode_enabled()) {
        tgc_log('I', "usb", "USB mode off (tgd usb on); USB stays as DJI set it");
        return;
    }
    enter_detached();
}

#define SWITCH_SERVICE "tinkerglass_usbswitch"

/* Read back both mode properties and the UDC binding. A successful property
 * write alone is not proof that the gadget was configured. */
static int mode_bound(const char *mode) {
    char cfg[PROP_MAX] = "", state[PROP_MAX] = "", udc[64] = "";
    char p[TGC_PATH_MAX];
    plat_prop_get("sys.usb.config", cfg, sizeof cfg);
    plat_prop_get("sys.usb.state", state, sizeof state);
    if (strcmp(cfg, mode) || strcmp(state, mode)) return 0;
    P(p, GADGET_UDC);
    return tgc_read(p, udc, sizeof udc) > 0 && udc[0] != '\n' && udc[0] != '\0';
}

static int wait_bound(const char *mode) {
    int64_t end = tgc_mono_ms() + 8000;
    do {
        if (mode_bound(mode)) return 1;
        tgc_sleep_ms(200);
    } while (tgc_mono_ms() < end);
    return mode_bound(mode);
}

static int set_mode(const char *mode) {
    if (mode_bound(mode)) return 1;
    if (plat_prop_set("sys.usb.config", "none") < 0) return 0;
    int64_t end = tgc_mono_ms() + 4000;
    char state[PROP_MAX] = "", udc[64] = "", p[TGC_PATH_MAX];
    P(p, GADGET_UDC);
    do {
        plat_prop_get("sys.usb.state", state, sizeof state);
        udc[0] = 0;
        long n = tgc_read(p, udc, sizeof udc);
        if (!strcmp(state, "none") && n >= 0 && (!udc[0] || udc[0] == '\n')) {
            if (plat_prop_set("sys.usb.config", mode) < 0) return 0;
            return wait_bound(mode);
        }
        tgc_sleep_ms(200);
    } while (tgc_mono_ms() < end);
    tgc_log('W', "usb", "no confirmed USB unbind for %s", mode);
    return 0;
}

/* Explicit live requests do not alter the boot preference. Only the known
 * firmware's three supported modes may be used, including for rollback. */
static int live_switch(const char *target) {
    char was[PROP_MAX] = "", dev[PROP_MAX] = "";
    plat_prop_get("ro.product.device", dev, sizeof dev);
    if (strcmp(dev, "e3t_zv902")) {
        tgc_log('W', "usb", "live switch skipped on device %s", dev);
        return 0;
    }
    plat_prop_get("sys.usb.config", was, sizeof was);
    if ((strcmp(was, TG_USB_CONFIG_MODE) && strcmp(was, TG_USB_CONFIG_STOCK) &&
         strcmp(was, TG_USB_CONFIG_ADB)) || !mode_bound(was)) {
        tgc_log('W', "usb", "refusing live switch: unknown or unbound mode %s", was);
        return 0;
    }
    if (!strcmp(was, target)) return 1;
    if (!strcmp(target, TG_USB_CONFIG_MODE)) {
        if (!ensure_rc()) return 0;
        if (!eps_ready()) {
            if (plat_prop_set("dji.tinkerglass.usb", "1") < 0) return 0;
            int64_t end = tgc_mono_ms() + 5000;
            while (!eps_ready() && tgc_mono_ms() < end) tgc_sleep_ms(100);
            if (!eps_ready()) {
                tgc_log('W', "usb", "endpoints not ready; keeping %s", was);
                return 0;
            }
        }
    }
    tgc_log('I', "usb", "live switch %s -> %s", was, target);
    if (set_mode(target)) {
        tgc_log('I', "usb", "verified live mode %s", target);
        return 1;
    }
    tgc_log('W', "usb", "live switch failed; attempting previous mode %s", was);
    int restored = set_mode(was);
    if (!restored) {
        /* Last-resort rollback uses the upstream fixed-delay sequence even if
         * a DJI none-state acknowledgement was never observed. */
        if (plat_prop_set("sys.usb.config", "none") == 0) {
            tgc_sleep_ms(1000);
            if (plat_prop_set("sys.usb.config", was) == 0) restored = wait_bound(was);
        }
    }
    tgc_log(restored ? 'I' : 'E', "usb", restored ?
            "previous USB mode restored: %s" : "rollback not verified: %s; power-cycle", was);
    return 0;
}

/* A unified selection sets the next boot preference even when the live
 * transition cannot bind. The latter is independently verified/rolled back. */
static int save_boot_preference(int enabled) {
    char p[TGC_PATH_MAX];
    setting_path(p, sizeof p);
    if (enabled == usb_mode_enabled()) return 1;
    if (enabled) {
        if (unlink(p) < 0 && tgc_exists(p)) return 0;
    } else if (tgc_write_atomic(p, "off\n", 4, 0644) < 0) return 0;
    return usb_mode_enabled() == enabled;
}

static int unified_switch(const char *req) {
    char dev[PROP_MAX] = "";
    plat_prop_get("ro.product.device", dev, sizeof dev);
    if (strcmp(dev, "e3t_zv902")) return 0;
    int stock = !strcmp(req, "mode-live-stock") || !strcmp(req, "mode-always-stock");
    int next_tg = strcmp(req, "mode-always-stock") != 0;
    if (!save_boot_preference(next_tg)) {
        tgc_log('E', "usb", "cannot save requested boot mode; live change skipped");
        return 0;
    }
    tgc_log('I', "usb", "next boot preference: %s", next_tg ? "TinkerGlass" : "DJI");
    return live_switch(stock ? TG_USB_CONFIG_STOCK : TG_USB_CONFIG_MODE);
}

/* All live transitions run in the existing init service: an ADB child cannot
 * survive the unbind. The command that queues a request never touches the gadget. */
static int cmd_usb_enter(void) {
    tgc_sleep_ms(3000); /* preserve the host acknowledgement window */
    int lock = switch_lock();
    if (lock < 0) return tgd_fail("another USB switch is in progress");
    char p[TGC_PATH_MAX], req[32] = "";
    request_path(p, sizeof p);
    long n = tgc_read(p, req, sizeof req);
    if (n <= 0 || unlink(p) < 0) {
        close(lock);
        return tgd_fail("missing USB switch request");
    }
    int ok = 0;
    if (!strcmp(req, "legacy")) {
        enter();
        ok = usb_mode_active();
    } else if (!strcmp(req, "live-stock")) {
        ok = live_switch(TG_USB_CONFIG_STOCK);
    } else if (!strcmp(req, "live-tg")) {
        ok = live_switch(TG_USB_CONFIG_MODE);
    } else if (!strcmp(req, "mode-live-stock") || !strcmp(req, "mode-live-tg") ||
               !strcmp(req, "mode-always-stock") || !strcmp(req, "mode-always-tg")) {
        ok = unified_switch(req);
    }
    close(lock);
    printf("{\"ok\":%s,\"active\":%s}\n", ok ? "true" : "false", usb_mode_active() ? "true" : "false");
    return ok ? 0 : 1;
}

/* Serialize request creation and init admission. Release the lock before the
 * delayed worker reads it; do not overwrite a request from a running service. */
static int queue_switch(const char *req) {
    if (!ensure_rc()) return tgd_fail("init cannot load boot.rc (see tgd log, usb)");
    int lock = switch_lock();
    if (lock < 0) return tgd_fail("USB switch busy");
    char st[32] = "", p[TGC_PATH_MAX];
    plat_service_state(SWITCH_SERVICE, st, sizeof st);
    if (st[0] && strcmp(st, "stopped")) {
        close(lock);
        return tgd_fail("USB switch service busy");
    }
    request_path(p, sizeof p);
    if (tgc_write_atomic(p, req, strlen(req), 0600) < 0) {
        close(lock);
        return tgd_fail("cannot write USB switch request");
    }
    if (plat_service(SWITCH_SERVICE, 1) < 0) {
        unlink(p);
        close(lock);
        return tgd_fail("cannot start USB switch service");
    }
    int started = 0;
    for (int i = 0; i < 20; i++) {
        plat_service_state(SWITCH_SERVICE, st, sizeof st);
        if (!strcmp(st, "running")) { started = 1; break; }
        tgc_sleep_ms(100);
    }
    if (!started) {
        unlink(p);
        close(lock);
        return tgd_fail("USB switch service did not start; no switch requested");
    }
    close(lock);
    printf("{\"ok\":true,\"switching\":true,\"active\":%s}\n", usb_mode_active() ? "true" : "false");
    return 0;
}

static int cmd_usb_switch(void) {
    if (!usb_mode_enabled()) return tgd_fail("the USB mode is off (tgd usb on)");
    if (usb_mode_active()) {
        printf("{\"ok\":true,\"switching\":false,\"active\":true}\n");
        return 0;
    }
    return queue_switch("legacy");
}

/* tgd usb [on|off|switch]: the setting takes effect at the next boot start */
int cmd_usb(const char *arg) {
    char p[TGC_PATH_MAX];
    if (arg && !strcmp(arg, "switch")) return cmd_usb_switch();
    if (arg && !strcmp(arg, "enter")) return cmd_usb_enter();
    if (arg && !strcmp(arg, "live-stock")) return queue_switch("live-stock");
    if (arg && !strcmp(arg, "live-tg")) return queue_switch("live-tg");
    if (arg && (!strcmp(arg, "mode-live-stock") || !strcmp(arg, "mode-live-tg") ||
                !strcmp(arg, "mode-always-stock") || !strcmp(arg, "mode-always-tg"))) return queue_switch(arg);
    setting_path(p, sizeof p);
    if (arg && !strcmp(arg, "off")) {
        if (!save_boot_preference(0)) return tgd_fail("cannot write %s", p);
        tgc_log('I', "usb", "USB mode off from the next boot");
    } else if (arg && !strcmp(arg, "on")) {
        if (!save_boot_preference(1)) return tgd_fail("cannot remove %s", p);
        tgc_log('I', "usb", "USB mode on from the next boot");
    } else if (arg) {
        return tgd_fail("usage: tgd usb [on|off|switch|live-stock|live-tg|mode-live-stock|mode-live-tg|mode-always-stock|mode-always-tg]");
    }
    char cfg[PROP_MAX] = "";
    plat_prop_get("sys.usb.config", cfg, sizeof cfg);
    printf("{\"ok\":true,\"enabled\":%s,\"active\":%s,\"config\":\"%s\"}\n",
           usb_mode_enabled() ? "true" : "false", usb_mode_active() ? "true" : "false", cfg);
    return 0;
}
