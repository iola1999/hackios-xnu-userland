#!/usr/bin/env python3
"""Verify inject_sb26.c forwards FrontBoard reboot requests while halting on poweroff."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SB26 = ROOT / "userland/src/inject/inject_sb26.c"


def main():
    src = SB26.read_text()
    assert len(src.splitlines()) < 1200, f"inject_sb26.c has {len(src.splitlines())} lines (must be < 1200)"
    start = src.index("static IMP sb26_orig_fb_shutdown_opts_origin;")
    end = src.index("static void\ndiscovery_image_callback(", start)
    prod = src[start:end]

    harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef bool BOOL;
#define YES true
#define NO false
#define nil NULL

typedef const char *SEL;
typedef void (*IMP)(void);

struct fake_class {
    const char *name;
    bool has_is_reboot;
    bool has_reboot_type;
};
typedef struct fake_class *Class;

struct fake_obj {
    Class isa;
    bool is_reboot;
    long reboot_type;
};
typedef struct fake_obj *id;

struct fake_method {
    const char *cls;
    const char *sel;
    IMP imp;
};
typedef struct fake_method *Method;

static unsigned sync_calls, halt_calls, orig_origin_calls;
static int last_halt_value;
static id last_orig_opts, last_orig_origin;

static void orig_shutdown_bitmask(id self, SEL _cmd, unsigned long bits) {
    (void)self; (void)_cmd; (void)bits;
}
static void orig_shutdown_opts_origin(id self, SEL _cmd, id opts, id origin) {
    (void)self; (void)_cmd;
    orig_origin_calls++;
    last_orig_opts = opts;
    last_orig_origin = origin;
}
static void dummy_orig(void) {}

static struct fake_class cls_powerdown = { "SBPowerDownViewController", false, false };
static struct fake_class cls_workspace = { "SBMainWorkspace", false, false };
static struct fake_class cls_restart = { "SBRestartManager", false, false };
static struct fake_class cls_fbs = { "FBSystemService", false, false };

static struct fake_method methods[] = {
    { "SBPowerDownViewController", "powerDownViewRequestPowerDown:", dummy_orig },
    { "SBMainWorkspace", "powerDownViewControllerRequestsPowerDown:", dummy_orig },
    { "SBRestartManager", "shutdownForReason:", dummy_orig },
    { "SBRestartManager", "shutdownWithContext:", dummy_orig },
    { "FBSystemService", "shutdownWithOptions:", (IMP)orig_shutdown_bitmask },
    { "FBSystemService", "shutdownWithOptions:origin:", (IMP)orig_shutdown_opts_origin },
};

static Class objc_getClass(const char *name) {
    if (!strcmp(name, "SBPowerDownViewController")) return &cls_powerdown;
    if (!strcmp(name, "SBMainWorkspace")) return &cls_workspace;
    if (!strcmp(name, "SBRestartManager")) return &cls_restart;
    if (!strcmp(name, "FBSystemService")) return &cls_fbs;
    return NULL;
}
static Class object_getClass(id obj) { return obj ? obj->isa : NULL; }
static SEL sel_registerName(const char *name) { return name; }
static const char *sel_getName(SEL sel) { return sel; }
static bool class_respondsToSelector(Class cls, SEL sel) {
    if (!cls || !sel) return false;
    if (!strcmp(sel, "isReboot")) return cls->has_is_reboot;
    if (!strcmp(sel, "rebootType")) return cls->has_reboot_type;
    return false;
}
static Method class_getInstanceMethod(Class cls, SEL sel) {
    for (unsigned i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
        if (!strcmp(methods[i].cls, cls->name) && !strcmp(methods[i].sel, sel)) return &methods[i];
    }
    return NULL;
}
static IMP method_setImplementation(Method m, IMP imp) {
    IMP prev = m->imp;
    m->imp = imp;
    return prev;
}

static BOOL fake_msg_bool(id obj, SEL sel) {
    assert(!strcmp(sel, "isReboot"));
    return obj->is_reboot;
}
static long fake_msg_long(id obj, SEL sel) {
    assert(!strcmp(sel, "rebootType"));
    return obj->reboot_type;
}
static uintptr_t fake_objc_msgSend(id obj, SEL sel) {
    if (!strcmp(sel, "isReboot")) return (uintptr_t)fake_msg_bool(obj, sel);
    if (!strcmp(sel, "rebootType")) return (uintptr_t)fake_msg_long(obj, sel);
    assert(0);
    return 0;
}
#define objc_msgSend fake_objc_msgSend

static void sync(void) { sync_calls++; }
static int sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
    (void)oldp; (void)oldlenp;
    assert(!strcmp(name, "kern.annibale.halt") && newp && newlen == sizeof(int));
    halt_calls++;
    last_halt_value = *(const int *)newp;
    return 0;
}
''' + prod + r'''
int main(void) {
    install_powerdown_hooks();
    /* Bitmask overload shutdownWithOptions: MUST remain untouched (takes NSUInteger, not id). */
    assert(methods[4].imp == (IMP)orig_shutdown_bitmask);
    assert(sb26_orig_fb_shutdown_opts_origin == (IMP)orig_shutdown_opts_origin);

    struct fake_class cls_opts_both = { "FBSShutdownOptions", true, true };
    struct fake_class cls_opts_type_only = { "FBSShutdownOptionsTypeOnly", false, true };
    struct fake_obj svc = { &cls_fbs, false, 0 };
    struct fake_obj origin = { &cls_fbs, false, 0 };

    /* 1. devicedataresetd reboot (isReboot=YES, rebootType=1) -> forward to original IMP */
    struct fake_obj reboot_opts = { &cls_opts_both, true, 1 };
    ((void (*)(id, SEL, id, id))methods[5].imp)(&svc, "shutdownWithOptions:origin:", &reboot_opts, &origin);
    assert(orig_origin_calls == 1 && last_orig_opts == &reboot_opts && last_orig_origin == &origin);
    assert(halt_calls == 0 && sync_calls == 0);

    /* 2. fallback rebootType != 0 when isReboot absent -> forward to original IMP */
    struct fake_obj type_only_reboot = { &cls_opts_type_only, false, 2 };
    ((void (*)(id, SEL, id, id))methods[5].imp)(&svc, "shutdownWithOptions:origin:", &type_only_reboot, &origin);
    assert(orig_origin_calls == 2 && last_orig_opts == &type_only_reboot && halt_calls == 0);

    /* 3. FBSystemService poweroff (isReboot=NO, rebootType=0) -> kern.annibale.halt=1 */
    struct fake_obj poweroff_opts = { &cls_opts_both, false, 0 };
    ((void (*)(id, SEL, id, id))methods[5].imp)(&svc, "shutdownWithOptions:origin:", &poweroff_opts, &origin);
    assert(orig_origin_calls == 2 && sync_calls == 1 && halt_calls == 1 && last_halt_value == 1);

    /* 4. nil options -> poweroff */
    ((void (*)(id, SEL, id, id))methods[5].imp)(&svc, "shutdownWithOptions:origin:", nil, &origin);
    assert(orig_origin_calls == 2 && sync_calls == 2 && halt_calls == 2 && last_halt_value == 1);

    /* 5. SBPowerDownViewController -> poweroff */
    ((void (*)(id, SEL, id, id))methods[0].imp)(&svc, "powerDownViewRequestPowerDown:", &reboot_opts, nil);
    assert(sync_calls == 3 && halt_calls == 3 && last_halt_value == 1);
    return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix="sb26-reboot-") as d:
        c_path = Path(d) / "test.c"
        bin_path = Path(d) / "test"
        c_path.write_text(harness)
        subprocess.run(
            ["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-cast-function-type-mismatch",
             "-fsanitize=address,undefined", "-fno-sanitize=function", str(c_path), "-o", str(bin_path)],
            check=True,
        )
        subprocess.run([str(bin_path)], check=True)
    print("sb26 shutdown/reboot: 5 cases passed (ASan+UBSan)")


if __name__ == "__main__":
    main()
