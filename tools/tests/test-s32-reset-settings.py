#!/usr/bin/env python3
"""Verify S32 (GH #16) post-reset boot preference survival in init_mount.inc and inject_sb26.c.

Extracts production mount_writable() from userland/src/boot/init_mount.inc and production
sb26_ensure_watchdog_preferences() from userland/src/inject/inject_sb26.c, compiles both
under ASan+UBSan, and checks:
1. Platform-invariant boot plists (coreanimation, frontboard, migration, purplebuddy) are
   always refreshed from the boot image even if recreated/stale on disk, while user-mutable
   plists (springboard, keyboard, assistant, VideoProcessing) are preserved when present and
   restored when deleted by Mode 3 DDRTaskRemoveAllPreferences.
2. SpringBoard's constructor restores missing BKNoWatchdogs and FBLaunchWatchdogScale keys
   in com.apple.springboard without overwriting existing values or touching user settings,
   with balanced CoreFoundation object ownership and zero writes on normal boots.
3. Mutations that drop any of the four platform-invariant plists, overwrite user-mutable
   plists, or skip watchdog key restoration/synchronization are rejected.
"""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
INIT_MOUNT = ROOT / "userland/src/boot/init_mount.inc"
SB26 = ROOT / "userland/src/inject/inject_sb26.c"

MOUNT_HARNESS_HEAD = r'''
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int checks, failures;
static int files_exist_on_disk;
static int copy_count;
static char copied_from[16][256];
static char copied_to[16][256];
static int copied_mode[16], copied_uid[16], copied_gid[16];

static int var_is_apfs(void) { return 1; }
static int fake_mount(const char *type, const char *path, int flags, void *data) {
    assert(!strcmp(type, "apfs") && !strcmp(path, "/private/var") && !flags);
    assert(data && !strcmp((const char *)data, "/dev/disk1s2"));
    return 0;
}
static int fake_lstat(const char *path, struct stat *st) {
    memset(st, 0, sizeof(*st));
    if (strncmp(path, "/private/var/mobile/Library/Preferences/", 40) == 0) {
        if (!files_exist_on_disk) { errno = ENOENT; return -1; }
        st->st_mode = S_IFREG | 0644;
        return 0;
    }
    st->st_mode = S_IFDIR | 0755;
    return 0;
}
static int fake_stat(const char *path, struct stat *st) { (void)path; (void)st; return -1; }
static int fake_mkdir(const char *path, mode_t mode) { (void)path; (void)mode; return 0; }
static int fake_chmod(const char *path, mode_t mode) { (void)path; (void)mode; return 0; }
static int fake_chown(const char *path, uid_t uid, gid_t gid) { (void)path; (void)uid; (void)gid; return 0; }
static int fake_symlink(const char *a, const char *b) { (void)a; (void)b; return 0; }
static int fake_unlink(const char *path) { (void)path; return 0; }
static int fake_open(const char *path, int flags, ...) { (void)path; (void)flags; return -1; }
static int fake_close(int fd) { (void)fd; return 0; }
static int fake_copy_file(const char *from, const char *to, int mode, int uid, int gid) {
    assert(copy_count < 16);
    snprintf(copied_from[copy_count], sizeof(copied_from[0]), "%s", from);
    snprintf(copied_to[copy_count], sizeof(copied_to[0]), "%s", to);
    copied_mode[copy_count] = mode;
    copied_uid[copy_count] = uid;
    copied_gid[copy_count] = gid;
    copy_count++;
    return 1;
}
static void check(int ok, const char *what) { (void)what; checks++; failures += !ok; }
static void launchservices_rebuild_once(void) {}
static const char *in_image(const char *path) { return path; }
static unsigned long parse_number(const char *s, int base) { return strtoul(s, NULL, base); }
static int split_tabs(char *line, char **fields, int max_fields) {
    int n = 0;
    while (n < max_fields) {
        fields[n++] = line;
        char *tab = strchr(line, '\t');
        if (!tab) break;
        *tab = 0;
        line = tab + 1;
    }
    return n;
}

static const char *const TEST_SKEL_FILES[] = {
    "com.apple.coreanimation.plist",
    "com.apple.frontboard.plist",
    "com.apple.migration.plist",
    "com.apple.purplebuddy.plist",
    "com.apple.springboard.plist",
    "com.apple.keyboard.preferences.plist",
    "com.apple.assistant.support.plist",
    "com.apple.VideoProcessing.plist",
};

static ssize_t read_whole(const char *path, char *buf, size_t size) {
    assert(!strcmp(path, "/etc/var.skel"));
    size_t pos = 0;
    for (int i = 0; i < 51; i++) {
        pos += (size_t)snprintf(buf + pos, size - pos, "d\t755\t0\t0\t/private/var/dir%d\n", i);
    }
    for (unsigned i = 0; i < sizeof(TEST_SKEL_FILES) / sizeof(TEST_SKEL_FILES[0]); i++) {
        pos += (size_t)snprintf(buf + pos, size - pos,
            "f\t644\t501\t501\t/private/var/mobile/Library/Preferences/%s\t/var/mobile/Library/Preferences/%s\n",
            TEST_SKEL_FILES[i], TEST_SKEL_FILES[i]);
    }
    assert(pos < size);
    return (ssize_t)pos;
}

#define mount fake_mount
#define lstat fake_lstat
#define stat(p, s) fake_stat(p, s)
#define mkdir fake_mkdir
#define chmod fake_chmod
#define chown fake_chown
#define symlink fake_symlink
#define unlink fake_unlink
#define open fake_open
#define close fake_close
#define copy_file fake_copy_file
#define graft_tree(...) 0
#define own_tree(...) 0
'''

MOUNT_HARNESS_TAIL = r'''
static int was_copied(const char *name) {
    char full[256];
    snprintf(full, sizeof(full), "/private/var/mobile/Library/Preferences/%s", name);
    for (int i = 0; i < copy_count; i++) {
        if (strcmp(copied_to[i], full) == 0) {
            assert(copied_mode[i] == 0644 && copied_uid[i] == 501 && copied_gid[i] == 501);
            return 1;
        }
    }
    return 0;
}

int main(void) {
    /* Case 1: all preference plists already exist on disk (e.g. recreated before reboot or stale build). */
    files_exist_on_disk = 1;
    checks = failures = copy_count = 0;
    assert(mount_writable() == 1 && failures == 0);
    assert(copy_count == 4);
    assert(was_copied("com.apple.coreanimation.plist"));
    assert(was_copied("com.apple.frontboard.plist"));
    assert(was_copied("com.apple.migration.plist"));
    assert(was_copied("com.apple.purplebuddy.plist"));
    /* User-mutable plists must NOT be overwritten when already present. */
    assert(!was_copied("com.apple.springboard.plist"));
    assert(!was_copied("com.apple.keyboard.preferences.plist"));
    assert(!was_copied("com.apple.assistant.support.plist"));
    assert(!was_copied("com.apple.VideoProcessing.plist"));

    /* Case 2: preference plists removed by Mode 3 DDRTaskRemoveAllPreferences -> all 8 restored. */
    files_exist_on_disk = 0;
    checks = failures = copy_count = 0;
    assert(mount_writable() == 1 && failures == 0);
    assert(copy_count == 8);
    for (unsigned i = 0; i < sizeof(TEST_SKEL_FILES) / sizeof(TEST_SKEL_FILES[0]); i++) {
        assert(was_copied(TEST_SKEL_FILES[i]));
    }
    return 0;
}
'''

SB26_HARNESS_HEAD = r'''
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef const char *CFStringRef;
typedef struct fake_cf {
    int kind;   /* 1=bool, 2=double */
    int refs;
    int owned;  /* 1=heap allocated, 0=static singleton */
    bool bval;
    double dval;
} FakeCF;
typedef const void *CFTypeRef;
typedef const FakeCF *CFNumberRef;

#define CFSTR(s) (s)
#define kCFAllocatorDefault NULL
#define kCFNumberDoubleType 13
#define kCFPreferencesCurrentUser "kCFPreferencesCurrentUser"
#define kCFPreferencesAnyHost "kCFPreferencesAnyHost"

static FakeCF g_bool_true = { 1, 1, 0, true, 0.0 };
static FakeCF g_bool_false = { 1, 1, 0, false, 0.0 };
#define kCFBooleanTrue ((CFTypeRef)&g_bool_true)
#define kCFBooleanFalse ((CFTypeRef)&g_bool_false)

static int live_cf_allocs;
static int pref_set_calls;
static int pref_sync_calls;

static bool has_no_wd, val_no_wd;
static bool has_scale;
static double val_scale;
static bool has_user_key;
static int val_user_key;

static CFNumberRef CFNumberCreate(const void *alloc, int type, const void *valuePtr) {
    assert(alloc == kCFAllocatorDefault && type == kCFNumberDoubleType && valuePtr != NULL);
    FakeCF *obj = calloc(1, sizeof(*obj));
    assert(obj != NULL);
    obj->kind = 2;
    obj->refs = 1;
    obj->owned = 1;
    obj->dval = *(const double *)valuePtr;
    live_cf_allocs++;
    return obj;
}

static void CFRelease(CFTypeRef cf) {
    assert(cf != NULL);
    FakeCF *obj = (FakeCF *)cf;
    if (!obj->owned) return;
    assert(obj->refs > 0);
    obj->refs--;
    if (obj->refs == 0) {
        live_cf_allocs--;
        free(obj);
    }
}

static CFTypeRef CFPreferencesCopyValue(CFStringRef key, CFStringRef domain, CFStringRef user, CFStringRef host) {
    assert(!strcmp(domain, "com.apple.springboard"));
    assert(!strcmp(user, kCFPreferencesCurrentUser) && !strcmp(host, kCFPreferencesAnyHost));
    if (!strcmp(key, "BKNoWatchdogs")) {
        if (!has_no_wd) return NULL;
        return val_no_wd ? kCFBooleanTrue : kCFBooleanFalse;
    }
    if (!strcmp(key, "FBLaunchWatchdogScale")) {
        if (!has_scale) return NULL;
        return CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &val_scale);
    }
    assert(!"unexpected preference key read");
    return NULL;
}

static void CFPreferencesSetValue(CFStringRef key, CFTypeRef value, CFStringRef domain, CFStringRef user, CFStringRef host) {
    assert(!strcmp(domain, "com.apple.springboard"));
    assert(!strcmp(user, kCFPreferencesCurrentUser) && !strcmp(host, kCFPreferencesAnyHost));
    assert(value != NULL);
    pref_set_calls++;
    const FakeCF *obj = (const FakeCF *)value;
    if (!strcmp(key, "BKNoWatchdogs")) {
        assert(obj->kind == 1);
        has_no_wd = true;
        val_no_wd = obj->bval;
        return;
    }
    if (!strcmp(key, "FBLaunchWatchdogScale")) {
        assert(obj->kind == 2);
        has_scale = true;
        val_scale = obj->dval;
        return;
    }
    assert(!"unexpected preference key written");
}

static bool CFPreferencesSynchronize(CFStringRef domain, CFStringRef user, CFStringRef host) {
    assert(!strcmp(domain, "com.apple.springboard"));
    assert(!strcmp(user, kCFPreferencesCurrentUser) && !strcmp(host, kCFPreferencesAnyHost));
    pref_sync_calls++;
    return true;
}
'''

SB26_HARNESS_TAIL = r'''
static void reset_store(void) {
    pref_set_calls = pref_sync_calls = live_cf_allocs = 0;
    has_no_wd = has_scale = false;
    val_no_wd = false;
    val_scale = 0.0;
    has_user_key = true;
    val_user_key = 42;
}

int main(void) {
    /* 1. Post-reset com.apple.springboard.plist recreated without watchdog keys -> restore both. */
    reset_store();
    sb26_ensure_watchdog_preferences();
    assert(has_no_wd && val_no_wd == true);
    assert(has_scale && fabs(val_scale - 20.0) < 1e-9);
    assert(pref_set_calls == 2 && pref_sync_calls == 1);
    assert(has_user_key && val_user_key == 42);
    assert(live_cf_allocs == 0);

    /* 2. Normal boot with both keys already set (even custom values) -> zero writes, preserve values. */
    reset_store();
    has_no_wd = true; val_no_wd = false;
    has_scale = true; val_scale = 12.5;
    sb26_ensure_watchdog_preferences();
    assert(has_no_wd && val_no_wd == false);
    assert(has_scale && fabs(val_scale - 12.5) < 1e-9);
    assert(pref_set_calls == 0 && pref_sync_calls == 0);
    assert(live_cf_allocs == 0);

    /* 3. Only BKNoWatchdogs present -> restore only FBLaunchWatchdogScale and sync once. */
    reset_store();
    has_no_wd = true; val_no_wd = true;
    sb26_ensure_watchdog_preferences();
    assert(has_no_wd && val_no_wd == true);
    assert(has_scale && fabs(val_scale - 20.0) < 1e-9);
    assert(pref_set_calls == 1 && pref_sync_calls == 1);
    assert(live_cf_allocs == 0);

    /* 4. Only FBLaunchWatchdogScale present -> restore only BKNoWatchdogs and sync once. */
    reset_store();
    has_scale = true; val_scale = 20.0;
    sb26_ensure_watchdog_preferences();
    assert(has_no_wd && val_no_wd == true);
    assert(has_scale && fabs(val_scale - 20.0) < 1e-9);
    assert(pref_set_calls == 1 && pref_sync_calls == 1);
    assert(live_cf_allocs == 0);
    return 0;
}
'''


def extract_function(text: str, signature: str) -> str:
    start = text.index(signature)
    end = text.index("\n}\n", start) + 3
    return text[start:end]


def compile_and_run(compiler, c_src: str, tmp: Path, tag: str) -> subprocess.CompletedProcess:
    cfile = tmp / f"{tag}.c"
    binary = tmp / tag
    cfile.write_text(c_src)
    subprocess.run(
        compiler + ["-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    str(cfile), "-o", str(binary)],
        check=True,
    )
    return subprocess.run([str(binary)], capture_output=True, text=True)


def main():
    mount_text = INIT_MOUNT.read_text()
    sb26_text = SB26.read_text()
    assert len(mount_text.splitlines()) < 1200, f"init_mount.inc exceeds 1200L ({len(mount_text.splitlines())})"
    assert len(sb26_text.splitlines()) < 1200, f"inject_sb26.c exceeds 1200L ({len(sb26_text.splitlines())})"

    mount_fn = "static int var_on_flash;\n" + extract_function(mount_text, "static int\nmount_writable(void)")
    sb26_fn = extract_function(sb26_text, "static void\nsb26_ensure_watchdog_preferences(void)")

    compiler = shlex.split(os.environ.get("CC", "clang"))
    mount_mutations = {
        "drop coreanimation refresh": ('"/private/var/mobile/Library/Preferences/com.apple.coreanimation.plist",', '"/nonexistent/a",'),
        "drop frontboard refresh": ('"/private/var/mobile/Library/Preferences/com.apple.frontboard.plist",', '"/nonexistent/b",'),
        "drop migration refresh": ('"/private/var/mobile/Library/Preferences/com.apple.migration.plist",', '"/nonexistent/c",'),
        "drop purplebuddy refresh": ('"/private/var/mobile/Library/Preferences/com.apple.purplebuddy.plist",', '"/nonexistent/d",'),
        "clobber user-mutable plists": ("if (lstat(f[4], &st) != 0 || refresh)", "if (1 || refresh)"),
    }
    sb26_mutations = {
        "drop BKNoWatchdogs restore": ('CFPreferencesSetValue(CFSTR("BKNoWatchdogs"), kCFBooleanTrue, domain,', '(void)domain; if (0) CFPreferencesSetValue(CFSTR("BKNoWatchdogs"), kCFBooleanTrue, domain,'),
        "drop FBLaunchWatchdogScale restore": ('CFPreferencesSetValue(CFSTR("FBLaunchWatchdogScale"), num, domain,', 'if (0) CFPreferencesSetValue(CFSTR("FBLaunchWatchdogScale"), num, domain,'),
        "drop synchronize": ("if (dirty) {", "if (0 && dirty) {"),
    }

    with tempfile.TemporaryDirectory(prefix="s32-reset-settings-") as d:
        tmp = Path(d)
        res = compile_and_run(compiler, MOUNT_HARNESS_HEAD + mount_fn + MOUNT_HARNESS_TAIL, tmp, "mount_prod")
        assert res.returncode == 0, res.stdout + res.stderr
        for idx, (name, (before, after)) in enumerate(mount_mutations.items()):
            assert mount_fn.count(before) == 1, name
            mut = mount_fn.replace(before, after)
            mres = compile_and_run(compiler, MOUNT_HARNESS_HEAD + mut + MOUNT_HARNESS_TAIL, tmp, f"mount_m{idx}")
            assert mres.returncode != 0, f"mutation not rejected: {name}"

        res2 = compile_and_run(compiler, SB26_HARNESS_HEAD + sb26_fn + SB26_HARNESS_TAIL, tmp, "sb26_prod")
        assert res2.returncode == 0, res2.stdout + res2.stderr
        for idx, (name, (before, after)) in enumerate(sb26_mutations.items()):
            assert sb26_fn.count(before) == 1, name
            mut = sb26_fn.replace(before, after)
            mres = compile_and_run(compiler, SB26_HARNESS_HEAD + mut + SB26_HARNESS_TAIL, tmp, f"sb26_m{idx}")
            assert mres.returncode != 0, f"mutation not rejected: {name}"

    print("PASS: S32 post-reset boot preference survival (init_mount + inject_sb26, ASan+UBSan, 8/8 mutations rejected)")


if __name__ == "__main__":
    main()
