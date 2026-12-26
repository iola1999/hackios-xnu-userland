#!/usr/bin/env python3
"""Host ASan+UBSan regression & real iPhoneOS arm64e compilation suite for
AnnibaleControl / annibale-settingsd (annibale_settings_core.{h,c},
annibale_settingsd.c, annibale_fod_render.h, control_app_*.m).

Verifies:
  1. Catalog integrity (40 unique keys, valid defaults/ranges, zero forbidden boot-arg keys).
  2. Strict validation & bounds enforcement (negative/overflow/unknown keys, zero-or-range).
  3. Dynamic Island geometry invariants (K90 factory default 415,44,376,107,54, cross-field
     clamping inside 1206x500 top zone and < 2 MiB FBD_IOVA_ISLAND, rect format/parse).
  4. Touch ID FOD 64-bit notifyd pack/unpack across all 4 styles, 5 colors, scale/opacity,
     and uninitialized 0 -> factory default fallback.
  5. Pure-C Apple XML 1.0 plist serialization & atomic save/load, cross-checked with Python
     stdlib plistlib.loads(), plus corruption/truncation self-heal.
  6. Allowlisted NVRAM annibale-boot-args composer & sanitizer (hard denylist rejects rd,
     rootdev, ufs_native, usb_handoff, boot_defaults, cpus, shell chars, duplicates, OOR).
  7. Live AF_UNIX SOCK_STREAM RPC server end-to-end (PING, GET_ALL, SET, SET_ISLAND,
     SET_FOD, RESET_GROUP, RESET_ALL, STATUS, boot-apply ENOENT/ENOTSUP tolerance,
     runtime-only battery_only non-persistence, malformed/oversized request rejection).
  8. Real iPhoneOS arm64e SDK compilation (-Wall -Wextra -Werror) of annibale-settingsd
     and AnnibaleControl.app binaries + plist XML lint.
"""
from pathlib import Path
import plistlib
import socket
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[2]
APPS = ROOT / "userland/src/apps"
USERLAND = ROOT / "userland"

CORE_H = APPS / "annibale_settings_core.h"
CORE_C = APPS / "annibale_settings_core.c"
DIAG_C = APPS / "annibale_diag_export.c"
BUILTIN_C = APPS / "annibale_builtin_app.c"
DAEMON_C = APPS / "annibale_settingsd.c"
FOD_H = APPS / "annibale_fod_render.h"
CLIENT_M = APPS / "control_app_client.m"
FOD_VC_M = APPS / "control_app_fod_vc.m"
ISLAND_VC_M = APPS / "control_app_island_vc.m"
DIAG_VC_M = APPS / "control_app_diag_vc.m"
MAIN_M = APPS / "control_app_main.m"

HOST_HARNESS_C = r'''
#define ANN_SETTINGSD_NO_DARWIN_IO 1
#define ANN_SETTINGSD_NO_MAIN 1

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "annibale_settings_core.h"
#include "annibale_settingsd.c"

struct mock_state {
    int sysctl_int_calls;
    int sysctl_str_calls;
    int notify_calls;
    int nvram_calls;
    int mescal_calls;
    char last_sysctl_name[128];
    int32_t last_sysctl_int;
    char last_sysctl_str[128];
    uint64_t last_fod_packed;
    char last_nvram_key[64];
    char last_nvram_val[512];
    int simulate_missing_island;
    int fail_nvram_rc;
    int fail_sysctl_rc;
    char fail_sysctl_name[128];
    int32_t live_battery_only;
};

static int mock_sysctl_get_int(void *opaque, const char *name, int32_t *out_val) {
    struct mock_state *m = (struct mock_state *)opaque;
    if (strcmp(name, "kern.annibale.battery_only") == 0) {
        *out_val = m->live_battery_only;
        return 0;
    }
    return ENOENT;
}

static int mock_sysctl_set_int(void *opaque, const char *name, int32_t val) {
    struct mock_state *m = (struct mock_state *)opaque;
    m->sysctl_int_calls++;
    snprintf(m->last_sysctl_name, sizeof(m->last_sysctl_name), "%s", name);
    m->last_sysctl_int = val;
    if (m->fail_sysctl_rc != 0 &&
        (m->fail_sysctl_name[0] == '\0' || strcmp(m->fail_sysctl_name, name) == 0)) {
        return m->fail_sysctl_rc;
    }
    if (strcmp(name, "kern.annibale.battery_only") == 0) {
        m->live_battery_only = val;
    }
    if (m->simulate_missing_island && strcmp(name, "kern.annibale.fb_island") == 0) {
        return ENOENT;
    }
    return 0;
}

static int mock_sysctl_set_str(void *opaque, const char *name, const char *val) {
    struct mock_state *m = (struct mock_state *)opaque;
    m->sysctl_str_calls++;
    snprintf(m->last_sysctl_name, sizeof(m->last_sysctl_name), "%s", name);
    snprintf(m->last_sysctl_str, sizeof(m->last_sysctl_str), "%s", val);
    if (m->simulate_missing_island && strcmp(name, "kern.annibale.fb_island_rect") == 0) {
        return ENOENT;
    }
    return 0;
}

static int mock_notify_publish(void *opaque, const char *name, uint64_t val) {
    struct mock_state *m = (struct mock_state *)opaque;
    assert(strcmp(name, ANN_SETTINGS_FOD_STYLE_NOTIFY) == 0);
    m->notify_calls++;
    m->last_fod_packed = val;
    return 0;
}

static int mock_nvram_set(void *opaque, const char *key, const char *val) {
    struct mock_state *m = (struct mock_state *)opaque;
    m->nvram_calls++;
    if (m->fail_nvram_rc != 0) {
        return m->fail_nvram_rc;
    }
    snprintf(m->last_nvram_key, sizeof(m->last_nvram_key), "%s", key);
    snprintf(m->last_nvram_val, sizeof(m->last_nvram_val), "%s", val);
    return 0;
}

static void test_catalog_and_validation(void) {
    size_t n = ann_settings_count();
    assert(n == ANN_SET_COUNT && n == 40);

    for (size_t i = 0; i < n; i++) {
        const struct ann_setting_desc *d = ann_settings_desc((enum ann_setting_id)i);
        assert(d != NULL && d->id == (enum ann_setting_id)i);
        assert(d->key != NULL && d->key[0] != '\0');
        assert(d->title != NULL && d->title[0] != '\0');
        assert(ann_settings_find(d->key) == d);
        assert(ann_setting_value_valid(d, d->default_val));
        for (size_t j = 0; j < i; j++) {
            assert(strcmp(d->key, ann_settings_desc((enum ann_setting_id)j)->key) != 0);
        }
        if (d->delivery == ANN_DELIV_BOOT_ARG) {
            assert(!ann_bootarg_key_forbidden(d->target_name));
        }
    }

    /* Zero-or-range validation */
    const struct ann_setting_desc *boost = ann_settings_find("cpufreq_boost");
    assert(boost != NULL);
    assert(ann_setting_value_valid(boost, 0));
    assert(!ann_setting_value_valid(boost, 599));
    assert(ann_setting_value_valid(boost, 600));
    assert(ann_setting_value_valid(boost, 3000));
    assert(!ann_setting_value_valid(boost, 3001));

    const struct ann_setting_desc *cap = ann_settings_find("cpufreq_mhz");
    assert(cap != NULL);
    assert(ann_setting_value_valid(cap, 0));
    assert(!ann_setting_value_valid(cap, 500));
    assert(!ann_setting_value_valid(cap, 1199));
    assert(ann_setting_value_valid(cap, 1200));
    assert(ann_setting_value_valid(cap, 4320));
    assert(!ann_setting_value_valid(cap, 4321));

    /* Strict int32 parsing */
    int32_t out = 0;
    assert(ann_parse_int32("0", &out) && out == 0);
    assert(ann_parse_int32("415", &out) && out == 415);
    assert(ann_parse_int32("-1", &out) && out == -1);
    assert(!ann_parse_int32("", &out));
    assert(!ann_parse_int32(" 1", &out));
    assert(!ann_parse_int32("1 ", &out));
    assert(!ann_parse_int32("1;rm -rf /", &out));
    assert(!ann_parse_int32("999999999999999", &out));
    puts("  [PASS] catalog integrity & strict validation");
}

static void test_island_geometry(void) {
    struct ann_settings_state st;
    struct ann_island_rect r;
    char text[64];

    ann_settings_init_defaults(&st);
    ann_settings_get_island(&st, &r);
    assert(r.enabled == 1 && r.x == 415 && r.y == 44 && r.w == 376 && r.h == 107 && r.r == 54);
    assert(ann_island_rect_valid(&r));
    assert(ann_island_format_rect(&r, text, sizeof(text)) > 0);
    assert(strcmp(text, "415,44,376,107,54") == 0);

    /* Reject out-of-bounds, screen-covering, and oversized-IOVA rects */
    struct ann_island_rect bad = r;
    bad.x = 1000; assert(!ann_island_rect_valid(&bad)); /* 1000+376 > 1206 */
    bad = r; bad.y = 400; assert(!ann_island_rect_valid(&bad)); /* > 360 and 400+107 > 500 */
    bad = r; bad.y = 300; bad.h = 220; assert(!ann_island_rect_valid(&bad)); /* 300+220 > 500 */
    bad = r; bad.w = 721; assert(!ann_island_rect_valid(&bad));
    bad = r; bad.h = 241; assert(!ann_island_rect_valid(&bad));
    bad = r; bad.r = 55; assert(!ann_island_rect_valid(&bad)); /* > (107+1)/2 */
    bad = r; bad.enabled = 2; assert(!ann_island_rect_valid(&bad));

    /* Normalization clamps safely */
    struct ann_island_rect norm = { 1, 9999, 9999, 900, 300, 999 };
    ann_island_rect_normalize(&norm);
    assert(ann_island_rect_valid(&norm));
    assert(norm.w == 720 && norm.h == 240 && norm.x == 1206 - 720 && norm.y == 500 - 240 && norm.r == 120);

    /* Parse default & custom & reject garbage */
    struct ann_island_rect parsed = { .enabled = 1 };
    assert(ann_island_parse_rect("default", &parsed));
    assert(parsed.x == 415 && parsed.y == 44 && parsed.w == 376 && parsed.h == 107 && parsed.r == 54);
    assert(ann_island_parse_rect("300,50,400,100,25", &parsed));
    assert(parsed.x == 300 && parsed.y == 50 && parsed.w == 400 && parsed.h == 100 && parsed.r == 25);
    assert(!ann_island_parse_rect("300,50,400,100", &parsed));
    assert(!ann_island_parse_rect("300,50,400,100,25,1", &parsed));
    assert(!ann_island_parse_rect("300,50,400,100,99", &parsed));
    puts("  [PASS] Dynamic Island geometry invariants & clamping");
}

static void test_fod_packing(void) {
    struct ann_fod_config out;

    /* Uninitialized 0 or bad magic falls back to factory defaults */
    ann_fod_unpack(0, &out);
    assert(out.style == ANN_FOD_STYLE_CLASSIC && out.scale_pct == 100 &&
           out.opacity_pct == 100 && out.color_preset == ANN_FOD_COLOR_CYAN);
    ann_fod_unpack(0xdeadbeef0ULL, &out);
    assert(out.style == ANN_FOD_STYLE_CLASSIC && out.scale_pct == 100);

    /* Round-trip every style x color x boundary scale/opacity */
    for (uint32_t st = 0; st < ANN_FOD_STYLE_COUNT; st++) {
        for (uint32_t col = 0; col < ANN_FOD_COLOR_COUNT; col++) {
            uint32_t scales[3] = { ANN_FOD_SCALE_MIN, 100, ANN_FOD_SCALE_MAX };
            uint32_t opacs[3] = { ANN_FOD_OPACITY_MIN, 65, ANN_FOD_OPACITY_MAX };
            for (int k = 0; k < 3; k++) {
                struct ann_fod_config in = { st, scales[k], opacs[k], col };
                uint64_t packed = ann_fod_pack(&in);
                assert((packed & 0xfULL) == ANN_FOD_NOTIFY_MAGIC);
                ann_fod_unpack(packed, &out);
                assert(out.style == in.style && out.scale_pct == in.scale_pct &&
                       out.opacity_pct == in.opacity_pct && out.color_preset == in.color_preset);
            }
        }
    }
    puts("  [PASS] Touch ID FOD 64-bit style ABI");
}

static void test_bootargs_allowlist_and_denylist(void) {
    struct ann_settings_state st;
    char ba[ANN_BOOTARGS_MAX_LEN + 1];

    /* Factory defaults emit empty annibale-boot-args (zero boot-line delta) */
    ann_settings_init_defaults(&st);
    assert(ann_settings_build_bootargs(&st, ba, sizeof(ba)) == 0);
    assert(ba[0] == '\0');

    /* Non-default allowlisted keys emit deterministically (nfc defaults to 0 per annibale_nfc.c:331) */
    assert(st.values[ANN_SET_NFC_ENABLED] == 0);
    assert(ann_settings_set_value(&st, ANN_SET_SYSSLEEP, 1));
    assert(ann_settings_set_value(&st, ANN_SET_FB_RELBUF, 1));
    assert(ann_settings_set_value(&st, ANN_SET_TORCH_MAX_S, 300));
    assert(ann_settings_set_value(&st, ANN_SET_NFC_ENABLED, 1));
    int n = ann_settings_build_bootargs(&st, ba, sizeof(ba));
    assert(n > 0 && n <= (int)ANN_BOOTARGS_MAX_LEN);
    assert(strstr(ba, "torch_max_s=300") != NULL);
    assert(strstr(ba, "nfc=1") != NULL);
    assert(strstr(ba, "syssleep=1") != NULL);
    assert(strstr(ba, "fb_relbuf=1") != NULL);

    /* Hard denylist refuses every boot-critical key */
    const char *forbidden[] = {
        "rd", "rootdev", "root_apfs", "ufs", "ufs_native", "boot_defaults",
        "usb_handoff", "cpus", "bootcpu", "physbase", "memsize", "lowdma",
        "debug", "serial", "autounlock", "annibale_nvram_args"
    };
    for (size_t i = 0; i < sizeof(forbidden) / sizeof(forbidden[0]); i++) {
        assert(ann_bootarg_key_forbidden(forbidden[i]));
        assert(!ann_bootarg_token_allowed(forbidden[i], 1));
        assert(!ann_bootarg_token_allowed(forbidden[i], 0));
    }

    /* Sanitizer strips forbidden, malformed, duplicate, OOR, and shell injection tokens */
    char clean[ANN_BOOTARGS_MAX_LEN + 1];
    const char *dirty =
        "rd=md0 usb_handoff=stop-test boot_defaults=0 syssleep=1 syssleep=1 "
        "torch_max_s=99999 torch_max_s=600 cpufreq_mhz=200 cpufreq_mhz=2400 "
        "evil=$(reboot) fb_dim_dcs=1 pmic_adc5=5 pmic_adc5=1";
    int cn = ann_bootargs_sanitize(dirty, clean, sizeof(clean));
    assert(cn > 0);
    assert(strcmp(clean, "syssleep=1 torch_max_s=600 cpufreq_mhz=2400 fb_dim_dcs=1 pmic_adc5=1") == 0);
    puts("  [PASS] NVRAM annibale-boot-args allowlist & denylist guardrails");
}

static void test_plist_persistence(const char *tmpdir) {
    char ppath[512];
    snprintf(ppath, sizeof(ppath), "%s/sub/settings.plist", tmpdir);

    struct ann_settings_state st, loaded;
    ann_settings_init_defaults(&st);
    assert(ann_settings_set_value(&st, ANN_SET_FB_OVERLAY, 2));
    assert(ann_settings_set_value(&st, ANN_SET_FOD_STYLE, ANN_FOD_STYLE_MINIMAL_RING));
    assert(ann_settings_set_value(&st, ANN_SET_FOD_SCALE_PCT, 120));
    assert(ann_settings_set_value(&st, ANN_SET_FOD_OPACITY_PCT, 80));
    assert(ann_settings_set_value(&st, ANN_SET_FB_ISLAND_W, 420));
    assert(ann_settings_set_value(&st, ANN_SET_BATTERY_ONLY, 1)); /* runtime-only, must NOT persist */
    assert(ann_settings_set_value(&st, ANN_SET_DDR_SLEEP_MODE, 1)); /* runtime-only, must NOT persist */
    assert(ann_settings_set_value(&st, ANN_SET_MESCAL_ENABLED, 0));
    assert(ann_settings_set_value(&st, ANN_SET_SYSSLEEP, 1));

    assert(ann_settings_save_plist(ppath, &st) == 0);
    assert(ann_settings_load_plist(ppath, &loaded) == 0);
    assert(loaded.values[ANN_SET_FB_OVERLAY] == 2);
    assert(loaded.values[ANN_SET_FOD_STYLE] == ANN_FOD_STYLE_MINIMAL_RING);
    assert(loaded.values[ANN_SET_FOD_SCALE_PCT] == 120);
    assert(loaded.values[ANN_SET_FOD_OPACITY_PCT] == 80);
    assert(loaded.values[ANN_SET_FB_ISLAND_W] == 420);
    assert(loaded.values[ANN_SET_BATTERY_ONLY] == 0); /* never persisted! */
    assert(loaded.values[ANN_SET_DDR_SLEEP_MODE] == 0); /* never persisted! */
    assert(loaded.values[ANN_SET_MESCAL_ENABLED] == 0);
    assert(loaded.values[ANN_SET_SYSSLEEP] == 1);
    /* Verify exact kernel-aligned defaults survived round-trip */
    assert(loaded.values[ANN_SET_FB_STILL] == 2);
    assert(loaded.values[ANN_SET_FB_FRAMEINFO_HOLD] == 1);
    assert(loaded.values[ANN_SET_ADRENO8_GOVERNOR] == 0);
    assert(loaded.values[ANN_SET_GPU_TARGET] == 600);
    assert(loaded.values[ANN_SET_CPU_IDLE_DEPTH] == 3);
    assert(loaded.values[ANN_SET_UFS_NATIVE_SPIN] == 250);

    /* Corrupt/truncated plist heals back to factory defaults */
    char badpath[512];
    snprintf(badpath, sizeof(badpath), "%s/corrupt.plist", tmpdir);
    FILE *fp = fopen(badpath, "w");
    assert(fp != NULL);
    fputs("<plist><dict><key>fb_overlay</key><integer>broken", fp);
    fclose(fp);
    assert(ann_settings_load_plist(badpath, &loaded) == EFTYPE);
    assert(loaded.values[ANN_SET_FB_OVERLAY] == 0);
    assert(loaded.values[ANN_SET_FB_ISLAND_W] == ANN_ISLAND_DEF_W);
    puts("  [PASS] atomic Apple XML plist persistence & corruption self-heal");
}

struct server_thread_arg {
    struct ann_daemon_ctx *ctx;
    int sfd;
};

static void *server_thread(void *arg) {
    struct server_thread_arg *sa = (struct server_thread_arg *)arg;
    (void)ann_settingsd_serve_fd(sa->ctx, sa->sfd);
    return NULL;
}

static void rpc_call(const char *sock_path, const char *req, char *resp, size_t resp_cap) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
#ifdef __APPLE__
    addr.sun_len = (unsigned char)sizeof(addr);
#endif
    assert(connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    size_t len = strlen(req);
    assert(write(fd, req, len) == (ssize_t)len);
    size_t off = 0;
    while (off + 1 < resp_cap) {
        ssize_t r = read(fd, resp + off, resp_cap - 1 - off);
        if (r <= 0) break;
        off += (size_t)r;
    }
    resp[off] = '\0';
    close(fd);
}

static void test_daemon_socket_rpc(const char *tmpdir, const char *sockdir) {
    struct ann_daemon_ctx ctx;
    struct mock_state mock;
    volatile sig_atomic_t stop = 0;

    memset(&mock, 0, sizeof(mock));
    mock.simulate_missing_island = 1; /* simulate Wave 2 kernel without fb_island yet */

    ann_daemon_ctx_init(&ctx);
    snprintf(ctx.plist_path, sizeof(ctx.plist_path), "%s/daemon_settings.plist", tmpdir);
    snprintf(ctx.mescal_flag_path, sizeof(ctx.mescal_flag_path), "%s/mescal.disabled", tmpdir);
    snprintf(ctx.sock_path, sizeof(ctx.sock_path), "%s/s.sock", sockdir);
    ctx.extra_allowed_uid = geteuid();
    ctx.enforce_peercred = true;
    ctx.stop_flag = &stop;
    ctx.ops.opaque = &mock;
    ctx.ops.sysctl_get_int = mock_sysctl_get_int;
    ctx.ops.sysctl_set_int = mock_sysctl_set_int;
    ctx.ops.sysctl_set_str = mock_sysctl_set_str;
    ctx.ops.notify_publish_u64 = mock_notify_publish;
    ctx.ops.nvram_set_str = mock_nvram_set;

    /* Fresh boot makes ZERO sysctl writes and ZERO NVRAM writes (only in-memory notifyd + MESCAL check) */
    (void)ann_settingsd_load_and_apply_boot(&ctx);
    assert(ctx.last_boot.applied_ok == 2); /* notifyd FOD + MESCAL reconcile */
    assert(ctx.last_boot.applied_skipped == 0);
    assert(ctx.last_boot.applied_err == 0);
    assert(mock.sysctl_int_calls == 0);
    assert(mock.sysctl_str_calls == 0);
    assert(mock.nvram_calls == 0);

    /* Non-NVRAM RESET_GROUP (touchid_ui) does not trigger an unnecessary NVRAM write */
    int nvram_before = mock.nvram_calls;
    char pre_resp[512];
    ann_settingsd_handle_request(&ctx, "RESET_GROUP touchid_ui", pre_resp, sizeof(pre_resp));
    assert(strncmp(pre_resp, "OK ", 3) == 0);
    assert(mock.nvram_calls == nvram_before);

    /* Boot apply with customized island tolerates missing fb_island ENOENT cleanly */
    assert(ann_settings_set_value(&ctx.state, ANN_SET_FB_ISLAND_W, 400));
    assert(ann_settings_save_plist(ctx.plist_path, &ctx.state) == 0);
    (void)ann_settingsd_load_and_apply_boot(&ctx);
    assert(ctx.last_boot.applied_skipped == 1);
    assert(ctx.last_boot.applied_err == 0);
    assert(mock.nvram_calls == 0);
    /* Restore factory state for socket tests */
    ann_settings_init_defaults(&ctx.state);
    assert(ann_settings_save_plist(ctx.plist_path, &ctx.state) == 0);

    int sfd = ann_settingsd_bind_socket(ctx.sock_path);
    assert(sfd >= 0);

    pthread_t th;
    struct server_thread_arg arg = { &ctx, sfd };
    assert(pthread_create(&th, NULL, server_thread, &arg) == 0);

    char resp[8192];
    rpc_call(ctx.sock_path, "PING\n", resp, sizeof(resp));
    assert(strcmp(resp, "OK PONG\n") == 0);

    /* SET valid runtime key */
    rpc_call(ctx.sock_path, "SET fb_overlay 2\n", resp, sizeof(resp));
    assert(strstr(resp, "OK fb_overlay=2 applied=1 reboot=0 rc=0") != NULL);

    /* SET runtime-only battery_only */
    rpc_call(ctx.sock_path, "SET battery_only 1\n", resp, sizeof(resp));
    assert(strstr(resp, "OK battery_only=1 applied=1 reboot=0 rc=0") != NULL);
    assert(mock.live_battery_only == 1);

    /* SET_ISLAND persists cleanly even when old kernel returns ENOENT */
    rpc_call(ctx.sock_path, "SET_ISLAND 1 350 48 400 100 45\n", resp, sizeof(resp));
    assert(strstr(resp, "OK island=1,350,48,400,100,45 applied=0 rc=2") != NULL);

    /* SET_ISLAND rejects out-of-bounds rect */
    rpc_call(ctx.sock_path, "SET_ISLAND 1 1100 48 400 100 45\n", resp, sizeof(resp));
    assert(strncmp(resp, "ERR 22", 6) == 0);

    /* SET_FOD publishes packed state word immediately */
    rpc_call(ctx.sock_path, "SET_FOD 1 115 85 2\n", resp, sizeof(resp));
    assert(strstr(resp, "OK fod=1,115,85,2 ") != NULL);
    struct ann_fod_config unpacked;
    ann_fod_unpack(mock.last_fod_packed, &unpacked);
    assert(unpacked.style == 1 && unpacked.scale_pct == 115 &&
           unpacked.opacity_pct == 85 && unpacked.color_preset == 2);

    /* SET MESCAL=0 creates flag file; MESCAL=1 removes it */
    struct stat stbuf;
    rpc_call(ctx.sock_path, "SET mescal_enabled 0\n", resp, sizeof(resp));
    assert(strstr(resp, "OK mescal_enabled=0 applied=1") != NULL);
    assert(stat(ctx.mescal_flag_path, &stbuf) == 0);
    rpc_call(ctx.sock_path, "SET mescal_enabled 1\n", resp, sizeof(resp));
    assert(stat(ctx.mescal_flag_path, &stbuf) != 0 && errno == ENOENT);

    /* SET allowlisted boot-arg updates NVRAM annibale-boot-args */
    rpc_call(ctx.sock_path, "SET syssleep 1\n", resp, sizeof(resp));
    assert(strstr(resp, "OK syssleep=1 applied=1 reboot=1 rc=0") != NULL);
    assert(strcmp(mock.last_nvram_key, ANN_SETTINGS_NVRAM_KEY) == 0);
    assert(strcmp(mock.last_nvram_val, "syssleep=1") == 0);

    /* Reject forbidden / unknown / out-of-range / oversized requests */
    rpc_call(ctx.sock_path, "SET rd 0\n", resp, sizeof(resp));
    assert(strncmp(resp, "ERR 2", 5) == 0);
    rpc_call(ctx.sock_path, "SET usb_handoff 1\n", resp, sizeof(resp));
    assert(strncmp(resp, "ERR 2", 5) == 0);
    rpc_call(ctx.sock_path, "SET fb_overlay 9\n", resp, sizeof(resp));
    assert(strncmp(resp, "ERR 22", 6) == 0);
    rpc_call(ctx.sock_path, "EXEC rm -rf /\n", resp, sizeof(resp));
    assert(strncmp(resp, "ERR 22", 6) == 0);

    char giant[ANN_RPC_MAX_LINE + 32];
    memset(giant, 'A', sizeof(giant) - 2);
    giant[sizeof(giant) - 2] = '\n';
    giant[sizeof(giant) - 1] = '\0';
    rpc_call(ctx.sock_path, giant, resp, sizeof(resp));
    assert(strncmp(resp, "ERR 22", 6) == 0);

    /* GET_ALL reflects current values & staged bootargs */
    rpc_call(ctx.sock_path, "GET_ALL\n", resp, sizeof(resp));
    assert(strstr(resp, "SET fb_overlay=2\n") != NULL);
    assert(strstr(resp, "SET fb_island_x=350\n") != NULL);
    assert(strstr(resp, "SET fod_style=1\n") != NULL);
    assert(strstr(resp, "BOOTARGS syssleep=1\nEND\n") != NULL);

    /* RESET_GROUP touchid_ui MUST ONLY touch touchid_ui (never battery_only, overlay, island, or NVRAM) */
    int sc_int_before = mock.sysctl_int_calls;
    int sc_str_before = mock.sysctl_str_calls;
    int nv_before = mock.nvram_calls;
    int not_before = mock.notify_calls;
    rpc_call(ctx.sock_path, "RESET_GROUP touchid_ui\n", resp, sizeof(resp));
    assert(strncmp(resp, "OK group=touchid_ui ", 20) == 0);
    assert(mock.sysctl_int_calls == sc_int_before);
    assert(mock.sysctl_str_calls == sc_str_before);
    assert(mock.nvram_calls == nv_before);
    assert(mock.notify_calls == not_before + 1);
    assert(mock.live_battery_only == 1);
    rpc_call(ctx.sock_path, "GET_ALL\n", resp, sizeof(resp));
    assert(strstr(resp, "SET fod_style=0\n") != NULL);
    assert(strstr(resp, "SET fb_overlay=2\n") != NULL);
    assert(strstr(resp, "SET battery_only=1\n") != NULL);
    assert(strstr(resp, "BOOTARGS syssleep=1\nEND\n") != NULL);

    /* NVRAM write failure returns ERR and rolls back state + plist (never silent false-OK) */
    mock.fail_nvram_rc = EIO;
    rpc_call(ctx.sock_path, "SET gpu_log 1\n", resp, sizeof(resp));
    assert(strncmp(resp, "ERR 5 apply_failed", 18) == 0);
    mock.fail_nvram_rc = 0;
    struct ann_settings_state check_disk;
    assert(ann_settings_load_plist(ctx.plist_path, &check_disk) == 0);
    assert(check_disk.values[ANN_SET_GPU_LOG] == 0);
    rpc_call(ctx.sock_path, "GET_ALL\n", resp, sizeof(resp));
    assert(strstr(resp, "SET gpu_log=0\n") != NULL);

    /* Runtime-only sysctl failure returns ERR and rolls back live state */
    mock.fail_sysctl_rc = EPERM;
    snprintf(mock.fail_sysctl_name, sizeof(mock.fail_sysctl_name), "kern.annibale.battery_only");
    rpc_call(ctx.sock_path, "SET battery_only 0\n", resp, sizeof(resp));
    assert(strncmp(resp, "ERR 1 apply_failed", 18) == 0);
    assert(mock.live_battery_only == 1);

    /* Persisted sysctl real failure (EPERM) returns ERR and does not persist */
    snprintf(mock.fail_sysctl_name, sizeof(mock.fail_sysctl_name), "kern.annibale.fb_overlay");
    rpc_call(ctx.sock_path, "SET fb_overlay 1\n", resp, sizeof(resp));
    assert(strncmp(resp, "ERR 1 apply_failed", 18) == 0);
    mock.fail_sysctl_rc = 0;
    mock.fail_sysctl_name[0] = '\0';
    assert(ann_settings_load_plist(ctx.plist_path, &check_disk) == 0);
    assert(check_disk.values[ANN_SET_FB_OVERLAY] == 2);

    /* RESET_ALL clears everything + clears NVRAM annibale-boot-args to "" */
    rpc_call(ctx.sock_path, "RESET_ALL\n", resp, sizeof(resp));
    assert(strncmp(resp, "OK ", 3) == 0);
    assert(strcmp(mock.last_nvram_val, "") == 0);
    rpc_call(ctx.sock_path, "GET_ALL\n", resp, sizeof(resp));
    assert(strstr(resp, "SET fb_overlay=0\n") != NULL);
    assert(strstr(resp, "SET fb_island_x=415\n") != NULL);
    assert(strstr(resp, "SET fod_style=0\n") != NULL);
    assert(strstr(resp, "BOOTARGS \nEND\n") != NULL);

    /* Stop server cleanly without racing server exit against accept() */
    stop = 1;
    int wake_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (wake_fd >= 0) {
        struct sockaddr_un waddr;
        memset(&waddr, 0, sizeof(waddr));
        waddr.sun_family = AF_UNIX;
        snprintf(waddr.sun_path, sizeof(waddr.sun_path), "%s", ctx.sock_path);
#ifdef __APPLE__
        waddr.sun_len = (unsigned char)sizeof(waddr);
#endif
        (void)connect(wake_fd, (struct sockaddr *)&waddr, sizeof(waddr));
        close(wake_fd);
    }
    pthread_join(th, NULL);
    close(sfd);
    unlink(ctx.sock_path);
    puts("  [PASS] UNIX socket daemon RPC, LOCAL_PEERCRED, boot-apply & RESET_ALL");
}

int main(int argc, char **argv) {
    assert(argc == 3);
    signal(SIGPIPE, SIG_IGN);
    test_catalog_and_validation();
    test_island_geometry();
    test_fod_packing();
    test_bootargs_allowlist_and_denylist();
    test_plist_persistence(argv[1]);
    test_daemon_socket_rpc(argv[1], argv[2]);
    return 0;
}
'''


def verify_plist_with_python(plist_path: Path) -> None:
    data = plistlib.loads(plist_path.read_bytes())
    assert data["schema_version"] == 1
    assert data["fb_overlay"] == 2
    assert data["fod_style"] == 1
    assert data["fod_scale_pct"] == 120
    assert data["fod_opacity_pct"] == 80
    assert data["fb_island_w"] == 420
    assert data["mescal_enabled"] is False
    assert data["syssleep"] is True
    assert "battery_only" not in data, "runtime-only battery_only must not be written to plist"
    assert "battery_unplugged" not in data, "runtime-only battery_unplugged must not be written to plist"
    assert "ddr_sleep_mode" not in data, "runtime-only ddr_sleep_mode must not be written to plist"
    print("  [PASS] Python plistlib.loads() verified Apple XML 1.0 schema")


def verify_manifest_plists() -> None:
    for p in (
        APPS / "control_app.plist",
        APPS / "control_app.entitlements",
        USERLAND / "com.annibale.settingsd.plist",
    ):
        obj = plistlib.loads(p.read_bytes())
        assert isinstance(obj, dict) and len(obj) > 0, f"invalid plist {p}"
    ent = plistlib.loads((APPS / "control_app.entitlements").read_bytes())
    assert ent["application-identifier"] == "com.annibale.control"
    assert ent["platform-application"] is True
    assert ent["com.apple.private.security.no-container"] is True
    info = plistlib.loads((APPS / "control_app.plist").read_bytes())
    icon_files = info["CFBundleIcons"]["CFBundlePrimaryIcon"]["CFBundleIconFiles"]
    assert "AppIcon60x60" in icon_files, f"missing AppIcon60x60 in CFBundleIcons: {icon_files}"
    assert info["CFBundleSignature"] == "????"
    assert info["CFBundleSupportedPlatforms"] == ["iPhoneOS"]
    print("  [PASS] App Info.plist (with CFBundleIcons), entitlements & LaunchDaemon plist verified")


def verify_iphoneos_arm64e_compile(tmpdir: Path) -> None:
    if sys.platform != "darwin":
        print("  [SKIP] iPhoneOS arm64e compile check (non-Darwin host)")
        return
    sdk_check = subprocess.run(
        ["/usr/bin/xcrun", "--sdk", "iphoneos", "--show-sdk-path"],
        capture_output=True, text=True,
    )
    if sdk_check.returncode != 0:
        print("  [SKIP] iPhoneOS SDK unavailable")
        return

    clang = ["/usr/bin/xcrun", "-sdk", "iphoneos", "clang", "-arch", "arm64e",
             "-miphoneos-version-min=26.0", "-O1", "-Wall", "-Wextra", "-Werror",
             f"-I{APPS}"]

    # 1. Compile & link real arm64e root daemon annibale-settingsd
    daemon_bin = tmpdir / "annibale-settingsd"
    subprocess.run(
        clang + ["-framework", "CoreFoundation", "-framework", "IOKit",
                 str(CORE_C), str(DIAG_C), str(BUILTIN_C), str(DAEMON_C), "-o", str(daemon_bin)],
        check=True,
    )
    assert daemon_bin.stat().st_size > 16384

    # 2. Compile & link real arm64e AnnibaleControl UIKit app binary
    app_bin = tmpdir / "AnnibaleControl"
    subprocess.run(
        clang + ["-fobjc-arc", "-framework", "UIKit", "-framework", "CoreGraphics",
                 "-framework", "QuartzCore",
                 str(CORE_C), str(CLIENT_M), str(FOD_VC_M), str(ISLAND_VC_M),
                 str(DIAG_VC_M), str(MAIN_M),
                 "-o", str(app_bin)],
        check=True,
    )
    assert app_bin.stat().st_size > 32768
    print(f"  [PASS] real iPhoneOS arm64e link: annibale-settingsd ({daemon_bin.stat().st_size} B) "
          f"& AnnibaleControl ({app_bin.stat().st_size} B), 0 warnings")


def main() -> None:
    verify_manifest_plists()
    with tempfile.TemporaryDirectory(prefix="annibale-settings-test-") as td, \
         tempfile.TemporaryDirectory(dir="/tmp", prefix="as-") as sd:
        tmpdir = Path(td)
        harness = tmpdir / "harness.c"
        binary = tmpdir / "harness"
        harness.write_text(HOST_HARNESS_C)

        subprocess.run(
            ["clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
             "-fsanitize=address,undefined", "-pthread",
             f"-I{APPS}", str(CORE_C), str(DIAG_C), str(BUILTIN_C), str(harness), "-o", str(binary)],
            check=True,
        )
        subprocess.run([str(binary), str(tmpdir), sd], check=True)
        verify_plist_with_python(tmpdir / "sub/settings.plist")
        verify_iphoneos_arm64e_compile(tmpdir)

    print("PASS: all AnnibaleControl / annibale-settingsd host & arm64e tests passed")


if __name__ == "__main__":
    main()
