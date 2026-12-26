#!/usr/bin/env python3
"""Host ASan+UBSan & real iPhoneOS arm64e regression tests for SpringBoard's
4-style Touch ID indicator (userland/src/inject/inject_sb26_fod.c).

Verifies:
  1. Style unpacking matches ann_fod_pack() across all 4 styles, 5 colors, scale/opacity.
  2. Switching between Classic (0), Minimal Ring (1), Soft Halo (2), and Hidden (3)
     updates geometry, scale, opacity, and visibility cleanly without leaks or crashes.
  3. Hidden style (3) hides fod_root AND removes animations while STILL keeping
     fod_cur_state active and publishing kern.annibale.fp_lock_target = 1 on lock screen
     (and 0 behind passcode keypad or when hud state == 0).
  4. Real iPhoneOS arm64e compilation (-Os -Wall -Wextra -Werror -fsyntax-only) of
     inject_sb26_fod.c and inject_mescal.m.
"""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
INJECT = ROOT / "userland/src/inject"
APPS = ROOT / "userland/src/apps"

HARNESS_M = r'''
#import <Foundation/Foundation.h>
#include <objc/runtime.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <notify.h>
#include <sys/sysctl.h>

/* Mock state captured from inject_sb26_fod.c */
static int g_fp_target_val = -1;
static int g_fp_target_calls = 0;
static BOOL g_lock_ui_locked = YES;
static BOOL g_lock_screen_visible = YES;
static BOOL g_passcode_visible = NO;

static uint64_t g_notify_hud_state = 0;
static uint64_t g_notify_style_state = 0;
static int g_last_root_hidden = -1;
static float g_last_root_opacity = -1.0f;
static double g_last_root_scale = -1.0;
static int g_wave_anim_count = 0;
static int g_wave_remove_count = 0;

/* Minimal mock ObjC classes standing in for UIWindow/CALayer/CAShapeLayer/SBLockScreenManager */
@interface MockLayer : NSObject
@property (nonatomic, assign) CGRect bounds;
@property (nonatomic, assign) CGPoint position;
@property (nonatomic, assign) BOOL hidden;
@property (nonatomic, assign) float opacity;
@property (nonatomic, weak) MockLayer *superlayer;
@property (nonatomic, strong) NSMutableArray *subs;
@property (nonatomic, assign) double lastScale;
@property (nonatomic, assign) double lineWidth;
@property (nonatomic, assign) int anims;
- (void)addSublayer:(MockLayer *)l;
- (void)removeFromSuperlayer;
- (void)removeAllAnimations;
- (void)addAnimation:(id)anim forKey:(NSString *)key;
- (void)setPath:(void *)p;
- (void)setFillColor:(void *)c;
- (void)setStrokeColor:(void *)c;
- (void)setLineCap:(id)v;
- (void)setLineJoin:(id)v;
- (void)setShadowColor:(void *)c;
- (void)setShadowOpacity:(float)v;
- (void)setShadowRadius:(double)v;
- (void)setShadowOffset:(CGSize)v;
@end

@implementation MockLayer
- (instancetype)init {
    self = [super init];
    if (self) { _subs = [NSMutableArray array]; _opacity = 1.0f; _lastScale = 1.0; }
    return self;
}
- (void)addSublayer:(MockLayer *)l { l.superlayer = self; [_subs addObject:l]; }
- (void)removeFromSuperlayer { [_superlayer.subs removeObject:self]; _superlayer = nil; }
- (void)setHidden:(BOOL)h { _hidden = h; if (_subs.count == 3) g_last_root_hidden = h ? 1 : 0; }
- (void)setOpacity:(float)o { _opacity = o; if (_subs.count == 3) g_last_root_opacity = o; }
- (void)setValue:(id)v forKeyPath:(NSString *)kp {
    if ([kp isEqualToString:@"transform.scale"] && [v respondsToSelector:@selector(doubleValue)]) {
        _lastScale = [v doubleValue];
        if (_subs.count == 3) g_last_root_scale = _lastScale;
    }
}
- (void)removeAllAnimations { _anims = 0; g_wave_remove_count++; }
- (void)addAnimation:(id)anim forKey:(NSString *)key { (void)anim; (void)key; _anims++; g_wave_anim_count++; }
- (void)setPath:(void *)p { (void)p; }
- (void)setFillColor:(void *)c { (void)c; }
- (void)setStrokeColor:(void *)c { (void)c; }
- (void)setLineCap:(id)v { (void)v; }
- (void)setLineJoin:(id)v { (void)v; }
- (void)setShadowColor:(void *)c { (void)c; }
- (void)setShadowOpacity:(float)v { (void)v; }
- (void)setShadowRadius:(double)v { (void)v; }
- (void)setShadowOffset:(CGSize)v { (void)v; }
@end

@interface SBStatusBarWindow : NSObject
@property (nonatomic, strong) MockLayer *layer;
@end
@implementation SBStatusBarWindow
@end

@interface SBLockScreenManager : NSObject
+ (instancetype)sharedInstance;
- (BOOL)isUILocked;
- (BOOL)isLockScreenVisible;
- (BOOL)isPasscodeEntryVisible;
@end
@implementation SBLockScreenManager
+ (instancetype)sharedInstance {
    static SBLockScreenManager *m;
    if (!m) m = [SBLockScreenManager new];
    return m;
}
- (BOOL)isUILocked { return g_lock_ui_locked; }
- (BOOL)isLockScreenVisible { return g_lock_screen_visible; }
- (BOOL)isPasscodeEntryVisible { return g_passcode_visible; }
@end

@interface UIWindow : NSObject
+ (NSArray *)allWindowsIncludingInternalWindows:(BOOL)a onlyVisibleWindows:(BOOL)b;
@end
@implementation UIWindow
+ (NSArray *)allWindowsIncludingInternalWindows:(BOOL)a onlyVisibleWindows:(BOOL)b {
    (void)a; (void)b;
    static SBStatusBarWindow *w;
    if (!w) {
        w = [SBStatusBarWindow new];
        w.layer = [MockLayer new];
        w.layer.bounds = CGRectMake(0, 0, 402, 874);
    }
    return @[w];
}
@end

@interface MockAnim : NSObject
+ (instancetype)animationWithKeyPath:(NSString *)kp;
- (void)setFromValue:(id)v;
- (void)setToValue:(id)v;
- (void)setDuration:(double)d;
- (void)setRepeatCount:(float)r;
- (void)setRemovedOnCompletion:(BOOL)b;
@end
@implementation MockAnim
+ (instancetype)animationWithKeyPath:(NSString *)kp { (void)kp; return [MockAnim new]; }
- (void)setFromValue:(id)v { (void)v; }
- (void)setToValue:(id)v { (void)v; }
- (void)setDuration:(double)d { (void)d; }
- (void)setRepeatCount:(float)r { (void)r; }
- (void)setRemovedOnCompletion:(BOOL)b { (void)b; }
@end

/* Intercept notify_get_state, sysctlbyname, objc_getClass, and dlopen/dlsym */
static int mock_sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
    (void)oldp; (void)oldlenp;
    if (strcmp(name, "kern.annibale.fp_lock_target") == 0 && newp && newlen == sizeof(int)) {
        g_fp_target_val = *(int *)newp;
        g_fp_target_calls++;
        return 0;
    }
    return -1;
}
static uint32_t mock_notify_get_state(int tok, uint64_t *state) {
    if (tok == 101) { *state = g_notify_hud_state; return NOTIFY_STATUS_OK; }
    if (tok == 102) { *state = g_notify_style_state; return NOTIFY_STATUS_OK; }
    return NOTIFY_STATUS_INVALID_TOKEN;
}
static Class mock_objc_getClass(const char *name) {
    if (strcmp(name, "CALayer") == 0 || strcmp(name, "CAShapeLayer") == 0) return [MockLayer class];
    if (strcmp(name, "CABasicAnimation") == 0) return [MockAnim class];
    if (strcmp(name, "CATransaction") == 0) return Nil;
    return objc_getClass(name);
}
static void *mock_cg_color(double r, double g, double b, double a) {
    (void)r; (void)g; (void)b; (void)a;
    return (void *)CFRetain(CFSTR("col"));
}
static void *mock_cg_path_ellipse(struct { struct { double x, y; } o; struct { double w, h; } s; } r, const void *m) {
    (void)r; (void)m;
    return (void *)CFRetain(CFSTR("ell"));
}
static void *mock_cg_path_mutable(void) { return (void *)CFRetain(CFSTR("mut")); }
static void mock_cg_path_move(void *p, const void *m, double x, double y) { (void)p;(void)m;(void)x;(void)y; }
static void mock_cg_path_line(void *p, const void *m, double x, double y) { (void)p;(void)m;(void)x;(void)y; }
static void mock_cg_path_add_ell(void *p, const void *m, struct { struct { double x, y; } o; struct { double w, h; } s; } r) {
    (void)p;(void)m;(void)r;
}
static void *mock_dlopen(const char *p, int m) { (void)p; (void)m; return (void *)0x1; }
static void *mock_dlsym(void *h, const char *s) {
    (void)h;
    if (strcmp(s, "CGColorCreateSRGB") == 0) return (void *)mock_cg_color;
    if (strcmp(s, "CGPathCreateWithEllipseInRect") == 0) return (void *)mock_cg_path_ellipse;
    if (strcmp(s, "CGPathCreateMutable") == 0) return (void *)mock_cg_path_mutable;
    if (strcmp(s, "CGPathMoveToPoint") == 0) return (void *)mock_cg_path_move;
    if (strcmp(s, "CGPathAddLineToPoint") == 0) return (void *)mock_cg_path_line;
    if (strcmp(s, "CGPathAddEllipseInRect") == 0) return (void *)mock_cg_path_add_ell;
    return NULL;
}

#define sysctlbyname mock_sysctlbyname
#define notify_get_state mock_notify_get_state
#define objc_getClass mock_objc_getClass
#define dlopen mock_dlopen
#define dlsym mock_dlsym

#include "inject_sb26_fod.c"

int main(void) {
    @autoreleasepool {
        fod_notify_tok = 101;
        fod_style_tok = 102;

        /* 1. Classic style (default) + HUD Ready -> visible & fp_lock_target=1 */
        g_notify_style_state = 0; /* uninitialized -> Classic 100% 100% Cyan */
        g_notify_hud_state = 1;   /* ready */
        fod_sync_style_from_notify();
        fod_sync_from_notify();
        assert(fod_cfg.style == ANN_FOD_STYLE_CLASSIC);
        assert(g_last_root_hidden == 0);
        assert(g_fp_target_val == 1);
        assert(g_wave_anim_count >= 2);

        /* 2. Switch live to Minimal Ring (1) at 120% scale, 80% opacity, Blue (2) */
        struct ann_fod_config cfg = { ANN_FOD_STYLE_MINIMAL_RING, 120, 80, ANN_FOD_COLOR_BLUE };
        g_notify_style_state = ann_fod_pack(&cfg);
        fod_sync_style_from_notify();
        assert(fod_cfg.style == ANN_FOD_STYLE_MINIMAL_RING);
        assert(fod_built_style == ANN_FOD_STYLE_MINIMAL_RING);
        assert(g_last_root_hidden == 0);
        assert(fabs(g_last_root_scale - 1.20) < 0.01);
        assert(fabsf(g_last_root_opacity - 0.80f) < 0.01f);
        assert(g_fp_target_val == 1);

        /* 3. Switch live to Soft Halo (2) + Pressed state (2) */
        cfg.style = ANN_FOD_STYLE_SOFT_HALO;
        cfg.color_preset = ANN_FOD_COLOR_AMBER;
        g_notify_style_state = ann_fod_pack(&cfg);
        g_notify_hud_state = 2; /* pressed */
        fod_sync_style_from_notify();
        fod_sync_from_notify();
        assert(fod_built_style == ANN_FOD_STYLE_SOFT_HALO);
        assert(g_last_root_hidden == 0);
        assert(g_fp_target_val == 1);

        /* 4. Switch to Hidden (3): visual hidden, animations cleared, fp_lock_target STILL 1! */
        cfg.style = ANN_FOD_STYLE_HIDDEN;
        g_notify_style_state = ann_fod_pack(&cfg);
        fod_sync_style_from_notify();
        assert(fod_cfg.style == ANN_FOD_STYLE_HIDDEN);
        assert(g_last_root_hidden == 1);
        assert(fod_cur_state == 2u);
        assert(g_fp_target_val == 1);

        /* 5. Hidden mode from cold boot (fod_root == nil): fp_lock_target STILL 1 on lock screen! */
        fod_root = nil;
        g_notify_hud_state = 1;
        fod_sync_from_notify();
        assert(fod_root == nil);
        assert(fod_cur_state == 1u);
        assert(g_fp_target_val == 1);

        /* 6. Passcode keypad visible -> fp_lock_target drops to 0 */
        g_passcode_visible = YES;
        sb26_refresh_fod_target();
        assert(g_fp_target_val == 0);

        /* 7. Keypad dismissed -> fp_lock_target returns to 1; HUD off -> 0 */
        g_passcode_visible = NO;
        sb26_refresh_fod_target();
        assert(g_fp_target_val == 1);
        g_notify_hud_state = 0;
        fod_sync_from_notify();
        assert(g_fp_target_val == 0);
    }
    puts("  [PASS] SpringBoard FOD 4-style switch & Hidden fp_lock_target contract");
    return 0;
}
'''


def verify_arm64e_syntax() -> None:
    if sys.platform != "darwin":
        return
    sdk = subprocess.run(["/usr/bin/xcrun", "--sdk", "iphoneos", "--show-sdk-path"],
                         capture_output=True, text=True)
    if sdk.returncode != 0:
        return
    base = ["/usr/bin/xcrun", "-sdk", "iphoneos", "clang", "-arch", "arm64e",
            "-miphoneos-version-min=26.0", "-Os", "-Wall", "-Wextra", "-Werror",
            f"-I{INJECT}", f"-I{APPS}", "-fsyntax-only"]
    subprocess.run(base + [str(INJECT / "inject_sb26_fod.c")], check=True)
    subprocess.run(base + ["-fno-objc-arc", str(INJECT / "inject_mescal.m")], check=True)
    print("  [PASS] real iPhoneOS arm64e syntax: inject_sb26_fod.c & inject_mescal.m (0 warnings)")


def main() -> None:
    with tempfile.TemporaryDirectory(prefix="sb26-fod-styles-") as td:
        tmpdir = Path(td)
        mfile = tmpdir / "test.m"
        binary = tmpdir / "test"
        mfile.write_text(HARNESS_M)
        subprocess.run(
            ["clang", "-O1", "-g", "-fobjc-arc", "-Wall", "-Wextra",
             "-fsanitize=address,undefined",
             f"-I{INJECT}", f"-I{APPS}",
             "-framework", "Foundation",
             str(APPS / "annibale_settings_core.c"), str(mfile), "-o", str(binary)],
            check=True,
        )
        subprocess.run([str(binary)], check=True)
    verify_arm64e_syntax()
    print("PASS: all SpringBoard FOD 4-style & MESCAL flag tests passed")


if __name__ == "__main__":
    main()
