#!/usr/bin/env python3
"""Verify inject_sb26.c leaves native iOS shutdown/reboot methods unhooked (P20 / GH #40-8)."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SB26 = ROOT / "userland/src/inject/inject_sb26.c"


def main():
    src = SB26.read_text()
    lines = src.splitlines()
    assert len(lines) < 1200, f"inject_sb26.c has {len(lines)} lines (must be < 1200)"

    # Static contract: inject_sb26.c must not bypass launchd / vfs_unmountall() via kern.annibale.halt
    # or swizzle SpringBoard/FrontBoard shutdown methods.
    forbidden = (
        "kern.annibale.halt",
        "sb26_trigger_poweroff",
        "install_powerdown_hooks",
        "powerDownViewRequestPowerDown:",
        "powerDownViewControllerRequestsPowerDown:",
        "shutdownForReason:",
        "shutdownWithContext:",
        "shutdownWithOptions:origin:",
    )
    for token in forbidden:
        assert token not in src, f"inject_sb26.c must not contain legacy powerdown bypass token: {token}"

    # Compile and execute install_sb26() under ASan+UBSan to prove native shutdown/reboot IMPs
    # across SBPowerDownViewController, SBMainWorkspace, SBRestartManager, and FBSystemService
    # remain untouched.
    start = src.index("__attribute__((constructor)) static void\ninstall_sb26(void)")
    ctor = src[start:]
    harness = r'''
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

@interface SBPowerDownViewController : NSObject
- (void)powerDownViewRequestPowerDown:(id)arg;
@end
@implementation SBPowerDownViewController
- (void)powerDownViewRequestPowerDown:(id)arg { (void)arg; }
@end

@interface SBMainWorkspace : NSObject
- (void)powerDownViewControllerRequestsPowerDown:(id)arg;
@end
@implementation SBMainWorkspace
- (void)powerDownViewControllerRequestsPowerDown:(id)arg { (void)arg; }
@end

@interface SBRestartManager : NSObject
- (void)shutdownForReason:(id)arg;
- (void)shutdownWithContext:(id)arg;
@end
@implementation SBRestartManager
- (void)shutdownForReason:(id)arg { (void)arg; }
- (void)shutdownWithContext:(id)arg { (void)arg; }
@end

@interface FBSystemService : NSObject
- (void)shutdownWithOptions:(unsigned long)bits;
- (void)shutdownWithOptions:(id)opts origin:(id)origin;
@end
@implementation FBSystemService
- (void)shutdownWithOptions:(unsigned long)bits { (void)bits; }
- (void)shutdownWithOptions:(id)opts origin:(id)origin { (void)opts; (void)origin; }
@end

static const char *test_getprogname(void) { return "SpringBoard"; }
#define getprogname test_getprogname
static void sb26_log_self_uuid(const char *p) { (void)p; }
static void sb26_ensure_chinese_preferences(void) {}
static void sb26_ensure_watchdog_preferences(void) {}
static void sb26_clear_wifi_join_failures(void) {}
static void sb26_sync_initial_brightness(int v) { (void)v; }
static void sb26_install_localization_hooks(void) {}
static void install_airdrop_hooks(Class c) { (void)c; }
static void install_calendar_icon_hooks(Class c) { (void)c; }
static void discovery_image_callback(const struct mach_header *h, intptr_t s) { (void)h; (void)s; }
static int is_build_23g90(void) { return 1; }
static void _dyld_register_func_for_add_image(void (*cb)(const struct mach_header *, intptr_t)) { cb(NULL, 0); }
static const void *_dyld_get_shared_cache_range(size_t *sz) { *sz = 0x10000; return (void *)0x180000000UL; }
static Method checked_method(const char *c, const char *s, const char *e, uintptr_t a, const unsigned char b[16]) {
    (void)c; (void)s; (void)e; (void)a; (void)b; return NULL;
}
static void setup_activation_state(id s, SEL c) { (void)s; (void)c; }
static uintptr_t code_address(IMP p) { return (uintptr_t)p; }
static void install_unlock(void) {}
static void sb26_install_layer_dump(void) {}
static void sb26_install_rate(uintptr_t s) { (void)s; }
static void sb26_install_fod_hud(void) {}
static void sb26_observe_notification(const char *n, void (^b)(id)) { (void)n; (void)b; }
static void sb26_refresh_fod_target(void) {}
static void stub_CFPreferencesSetValue(CFStringRef k, CFPropertyListRef v, CFStringRef app, CFStringRef u, CFStringRef h) {
    (void)k; (void)v; (void)app; (void)u; (void)h;
}
static Boolean stub_CFPreferencesSynchronize(CFStringRef app, CFStringRef u, CFStringRef h) {
    (void)app; (void)u; (void)h; return true;
}
#define CFPreferencesSetValue stub_CFPreferencesSetValue
#define CFPreferencesSynchronize stub_CFPreferencesSynchronize
''' + ctor.replace("__attribute__((constructor)) ", "", 1) + r'''
int main(void) {
    @autoreleasepool {
        struct { Class cls; SEL sel; IMP orig; } checks[] = {
            { SBPowerDownViewController.class, @selector(powerDownViewRequestPowerDown:), NULL },
            { SBMainWorkspace.class, @selector(powerDownViewControllerRequestsPowerDown:), NULL },
            { SBRestartManager.class, @selector(shutdownForReason:), NULL },
            { SBRestartManager.class, @selector(shutdownWithContext:), NULL },
            { FBSystemService.class, @selector(shutdownWithOptions:), NULL },
            { FBSystemService.class, @selector(shutdownWithOptions:origin:), NULL },
        };
        for (size_t i = 0; i < sizeof(checks) / sizeof(checks[0]); i++) {
            Method m = class_getInstanceMethod(checks[i].cls, checks[i].sel);
            assert(m != NULL);
            checks[i].orig = method_getImplementation(m);
        }
        install_sb26();
        for (size_t i = 0; i < sizeof(checks) / sizeof(checks[0]); i++) {
            Method m = class_getInstanceMethod(checks[i].cls, checks[i].sel);
            assert(method_getImplementation(m) == checks[i].orig);
        }
    }
    return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix="sb26-shutdown-native-") as d:
        m_path = Path(d) / "test.m"
        bin_path = Path(d) / "test"
        m_path.write_text(harness)
        subprocess.run(
            ["xcrun", "--sdk", "macosx", "clang", "-fobjc-arc", "-O1", "-Wall", "-Wextra", "-Werror",
             "-Wno-unused-function", "-fsanitize=address,undefined", "-framework", "Foundation",
             str(m_path), "-o", str(bin_path)],
            check=True,
        )
        subprocess.run([str(bin_path)], check=True)
    print("sb26 native shutdown/reboot: 6 native methods unhooked + source clean (ASan+UBSan)")


if __name__ == "__main__":
    main()
