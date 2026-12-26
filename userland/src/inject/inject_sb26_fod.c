/*
 * inject_sb26_fod.c - Under-display ultrasonic FOD target indicator for 23G90 SpringBoard.
 *
 * Renders the user-selected Touch ID indicator style as pure CoreAnimation sublayers on
 * SBStatusBarWindow.layer (402x874 pt, masksToBounds=0, non-hit-tested) at the calibrated
 * QFS4008 physical center (577.25 / 1156, 1906.25 / 2510) -> (200.74, 663.77) pt.
 *
 * Driven by two Darwin notifyd channels:
 *   - com.annibale.fp.hud     (from biometrickitd): 0=hidden, 1=ready, 2=pressed
 *   - com.annibale.fod.style  (from annibale-settingsd): packed 64-bit style/scale/opacity/color
 *
 * Supports 4 visual styles matching annibale_fod_render.h:
 *   0: Classic Fingerprint Glyph (concentric ridges + ultrasonic wave ring)
 *   1: Minimal Ring / Liquid Glass (frosted glass ring + specular rim)
 *   2: Soft Halo Dot (luminous center core + feathered dual halo)
 *   3: Hidden / Off (visual layers hidden; kern.annibale.fp_lock_target remains active)
 */

#include "annibale_settings_core.h"

#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define FOD_HUD_NOTIFY          "com.annibale.fp.hud"
#define FOD_STYLE_NOTIFY        ANN_SETTINGS_FOD_STYLE_NOTIFY
#define FOD_PANEL_W             1156.0
#define FOD_PANEL_H             2510.0
#define FOD_PHYS_CX             577.25
#define FOD_PHYS_CY             1906.25
#define FOD_BOX_PT              88.0
#define FOD_LOCAL_C             44.0

struct fod_point { double x, y; };
struct fod_size  { double w, h; };
struct fod_rect  { struct fod_point o; struct fod_size s; };

struct fod_rgba { double r, g, b, a; };
struct fod_palette {
	struct fod_rgba accent;
	struct fod_rgba highlight;
	struct fod_rgba shadow;
};

static void *(*cg_color_srgb)(double, double, double, double);
static void *(*cg_path_ellipse)(struct fod_rect, const void *);
static void *(*cg_path_mutable)(void);
static void  (*cg_path_move)(void *, const void *, double, double);
static void  (*cg_path_line)(void *, const void *, double, double);
static void  (*cg_path_add_ellipse)(void *, const void *, struct fod_rect);

static id fod_root;
static id fod_wave;
static id fod_halo;
static id fod_detail;
static int fod_notify_tok = NOTIFY_TOKEN_INVALID;
static int fod_style_tok = NOTIFY_TOKEN_INVALID;
static uint32_t fod_cur_state;
static uint32_t fod_built_style = UINT32_MAX;
static struct ann_fod_config fod_cfg = {
	.style = ANN_FOD_STYLE_CLASSIC,
	.scale_pct = ANN_FOD_SCALE_DEF,
	.opacity_pct = ANN_FOD_OPACITY_DEF,
	.color_preset = ANN_FOD_COLOR_CYAN,
};
static dispatch_source_t fod_watchdog;
static bool fod_watchdog_running;

static void
fod_unpack_style_bits(uint64_t packed, struct ann_fod_config *out)
{
	if ((packed & 0xfULL) != ANN_FOD_NOTIFY_MAGIC) {
		out->style = ANN_FOD_STYLE_CLASSIC;
		out->scale_pct = ANN_FOD_SCALE_DEF;
		out->opacity_pct = ANN_FOD_OPACITY_DEF;
		out->color_preset = ANN_FOD_COLOR_CYAN;
		return;
	}
	uint32_t style = (uint32_t)((packed >> 4) & 0xfu);
	uint32_t scale = (uint32_t)((packed >> 8) & 0xffu);
	uint32_t opacity = (uint32_t)((packed >> 16) & 0xffu);
	uint32_t color = (uint32_t)((packed >> 24) & 0xfu);

	out->style = style < ANN_FOD_STYLE_COUNT ? style : ANN_FOD_STYLE_CLASSIC;
	out->scale_pct = (scale >= ANN_FOD_SCALE_MIN && scale <= ANN_FOD_SCALE_MAX) ? scale : ANN_FOD_SCALE_DEF;
	out->opacity_pct = (opacity >= ANN_FOD_OPACITY_MIN && opacity <= ANN_FOD_OPACITY_MAX) ? opacity : ANN_FOD_OPACITY_DEF;
	out->color_preset = color < ANN_FOD_COLOR_COUNT ? color : ANN_FOD_COLOR_CYAN;
}

static struct fod_palette
fod_palette_for(uint32_t preset)
{
	switch (preset) {
	case ANN_FOD_COLOR_WHITE:
		return (struct fod_palette){
			.accent    = { 0.94, 0.96, 0.99, 1.0 },
			.highlight = { 1.00, 1.00, 1.00, 1.0 },
			.shadow    = { 0.72, 0.78, 0.88, 1.0 },
		};
	case ANN_FOD_COLOR_BLUE:
		return (struct fod_palette){
			.accent    = { 0.16, 0.56, 1.00, 1.0 },
			.highlight = { 0.48, 0.78, 1.00, 1.0 },
			.shadow    = { 0.05, 0.25, 0.65, 1.0 },
		};
	case ANN_FOD_COLOR_EMERALD:
		return (struct fod_palette){
			.accent    = { 0.18, 0.84, 0.54, 1.0 },
			.highlight = { 0.48, 0.96, 0.72, 1.0 },
			.shadow    = { 0.04, 0.42, 0.24, 1.0 },
		};
	case ANN_FOD_COLOR_AMBER:
		return (struct fod_palette){
			.accent    = { 0.98, 0.72, 0.20, 1.0 },
			.highlight = { 1.00, 0.86, 0.50, 1.0 },
			.shadow    = { 0.52, 0.30, 0.02, 1.0 },
		};
	case ANN_FOD_COLOR_CYAN:
	default:
		return (struct fod_palette){
			.accent    = { 0.05, 0.65, 0.91, 1.0 },
			.highlight = { 0.49, 0.83, 0.99, 1.0 },
			.shadow    = { 0.01, 0.35, 0.55, 1.0 },
		};
	}
}

static id
fod_nsstr(const char *s)
{
	Class cls = objc_getClass("NSString");
	return cls ? ((id (*)(id, SEL, const char *))objc_msgSend)((id)cls,
	    sel_registerName("stringWithUTF8String:"), s) : nil;
}

static id
fod_nsnum_d(double v)
{
	Class cls = objc_getClass("NSNumber");
	return cls ? ((id (*)(id, SEL, double))objc_msgSend)((id)cls,
	    sel_registerName("numberWithDouble:"), v) : nil;
}

static bool
fod_resolve_cg(void)
{
	if (cg_color_srgb != NULL) {
		return true;
	}
	void *cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_NOLOAD);
	if (cg == NULL) {
		return false;
	}
	*(void **)&cg_color_srgb       = dlsym(cg, "CGColorCreateSRGB");
	*(void **)&cg_path_ellipse     = dlsym(cg, "CGPathCreateWithEllipseInRect");
	*(void **)&cg_path_mutable     = dlsym(cg, "CGPathCreateMutable");
	*(void **)&cg_path_move        = dlsym(cg, "CGPathMoveToPoint");
	*(void **)&cg_path_line        = dlsym(cg, "CGPathAddLineToPoint");
	*(void **)&cg_path_add_ellipse = dlsym(cg, "CGPathAddEllipseInRect");
	return cg_color_srgb && cg_path_ellipse && cg_path_mutable &&
	    cg_path_move && cg_path_line && cg_path_add_ellipse;
}

static void
fod_add_arc(void *path, double cx, double cy, double rx, double ry, double a0, double a1)
{
	const int steps = 24;
	for (int i = 0; i <= steps; i++) {
		double t = a0 + (a1 - a0) * ((double)i / (double)steps);
		double px = cx + rx * cos(t);
		double py = cy + ry * sin(t);
		if (i == 0) {
			cg_path_move(path, NULL, px, py);
		} else {
			cg_path_line(path, NULL, px, py);
		}
	}
}

static void *
fod_build_classic_ridges_path(void)
{
	void *p = cg_path_mutable();
	if (p == NULL) {
		return NULL;
	}
	const double cx = FOD_LOCAL_C;
	const double cy = FOD_LOCAL_C + 2.5;
	fod_add_arc(p, cx, cy + 1.0,  3.2,  4.8, -1.08 * M_PI,  0.08 * M_PI);
	fod_add_arc(p, cx, cy + 0.5,  6.8,  8.6, -1.10 * M_PI,  0.10 * M_PI);
	fod_add_arc(p, cx, cy,       10.5, 12.4, -1.08 * M_PI, -0.18 * M_PI);
	fod_add_arc(p, cx, cy,       10.5, 12.4, -0.04 * M_PI,  0.16 * M_PI);
	fod_add_arc(p, cx, cy - 0.5, 14.2, 16.0, -0.92 * M_PI, -0.08 * M_PI);
	fod_add_arc(p, cx, cy - 6.5, 11.5, 11.0,  0.22 * M_PI,  0.78 * M_PI);
	fod_add_arc(p, cx, cy - 1.0, 17.8, 19.4, -0.78 * M_PI, -0.22 * M_PI);
	return p;
}

static void *
fod_build_glass_inner_path(void)
{
	void *p = cg_path_mutable();
	if (p == NULL) {
		return NULL;
	}
	struct fod_rect inner = { { FOD_LOCAL_C - 21.0, FOD_LOCAL_C - 21.0 }, { 42.0, 42.0 } };
	cg_path_add_ellipse(p, NULL, inner);
	fod_add_arc(p, FOD_LOCAL_C, FOD_LOCAL_C, 25.5, 25.5, -0.82 * M_PI, -0.18 * M_PI);
	return p;
}

static void *
fod_build_disc_path(double radius)
{
	struct fod_rect r = { { FOD_LOCAL_C - radius, FOD_LOCAL_C - radius }, { radius * 2.0, radius * 2.0 } };
	return cg_path_ellipse(r, NULL);
}

static id
fod_find_host_layer(struct fod_size *out_sz)
{
	Class wcls = objc_getClass("UIWindow");
	SEL all_sel = sel_registerName("allWindowsIncludingInternalWindows:onlyVisibleWindows:");
	if (!wcls || !class_respondsToSelector(object_getClass((id)wcls), all_sel)) {
		return nil;
	}
	id wins = ((id (*)(id, SEL, BOOL, BOOL))objc_msgSend)((id)wcls, all_sel, YES, NO);
	unsigned long cnt = wins ? ((unsigned long (*)(id, SEL))objc_msgSend)(wins, sel_registerName("count")) : 0;
	id fallback = nil;
	for (unsigned long i = 0; i < cnt; i++) {
		id w = ((id (*)(id, SEL, unsigned long))objc_msgSend)(wins, sel_registerName("objectAtIndex:"), i);
		const char *cn = w ? class_getName(object_getClass(w)) : "";
		if (strcmp(cn, "SBStatusBarWindow") == 0) {
			id layer = ((id (*)(id, SEL))objc_msgSend)(w, sel_registerName("layer"));
			if (layer && out_sz) {
				struct fod_rect b = ((struct fod_rect (*)(id, SEL))objc_msgSend)(layer, sel_registerName("bounds"));
				*out_sz = b.s;
			}
			return layer;
		}
		if (strcmp(cn, "SBCoverSheetWindow") == 0) {
			fallback = ((id (*)(id, SEL))objc_msgSend)(w, sel_registerName("layer"));
		}
	}
	if (fallback && out_sz) {
		struct fod_rect b = ((struct fod_rect (*)(id, SEL))objc_msgSend)(fallback, sel_registerName("bounds"));
		*out_sz = b.s;
	}
	return fallback;
}

static bool
fod_ensure_layers(void)
{
	if (!fod_resolve_cg()) {
		return false;
	}
	struct fod_size host_sz = { 402.0, 874.0 };
	id host = fod_find_host_layer(&host_sz);
	if (!host) {
		return false;
	}
	if (host_sz.w < 100.0 || host_sz.h < 100.0) {
		host_sz.w = 402.0;
		host_sz.h = 874.0;
	}

	if (!fod_root) {
		Class lcls = objc_getClass("CALayer");
		Class scls = objc_getClass("CAShapeLayer");
		if (!lcls || !scls) {
			return false;
		}
		struct fod_rect box = { { 0.0, 0.0 }, { FOD_BOX_PT, FOD_BOX_PT } };
		struct fod_point mid = { FOD_LOCAL_C, FOD_LOCAL_C };

		fod_root = ((id (*)(id, SEL))objc_msgSend)((id)lcls, sel_registerName("new"));
		((void (*)(id, SEL, struct fod_rect))objc_msgSend)(fod_root, sel_registerName("setBounds:"), box);
		((void (*)(id, SEL, BOOL))objc_msgSend)(fod_root, sel_registerName("setHidden:"), YES);

		fod_wave = ((id (*)(id, SEL))objc_msgSend)((id)scls, sel_registerName("new"));
		((void (*)(id, SEL, struct fod_rect))objc_msgSend)(fod_wave, sel_registerName("setBounds:"), box);
		((void (*)(id, SEL, struct fod_point))objc_msgSend)(fod_wave, sel_registerName("setPosition:"), mid);
		((void (*)(id, SEL, void *))objc_msgSend)(fod_wave, sel_registerName("setFillColor:"), NULL);

		fod_halo = ((id (*)(id, SEL))objc_msgSend)((id)scls, sel_registerName("new"));
		((void (*)(id, SEL, struct fod_rect))objc_msgSend)(fod_halo, sel_registerName("setBounds:"), box);
		((void (*)(id, SEL, struct fod_point))objc_msgSend)(fod_halo, sel_registerName("setPosition:"), mid);

		fod_detail = ((id (*)(id, SEL))objc_msgSend)((id)scls, sel_registerName("new"));
		((void (*)(id, SEL, struct fod_rect))objc_msgSend)(fod_detail, sel_registerName("setBounds:"), box);
		((void (*)(id, SEL, struct fod_point))objc_msgSend)(fod_detail, sel_registerName("setPosition:"), mid);
		((void (*)(id, SEL, id))objc_msgSend)(fod_detail, sel_registerName("setLineCap:"), fod_nsstr("round"));
		((void (*)(id, SEL, id))objc_msgSend)(fod_detail, sel_registerName("setLineJoin:"), fod_nsstr("round"));
		((void (*)(id, SEL, struct fod_size))objc_msgSend)(fod_detail, sel_registerName("setShadowOffset:"),
		    (struct fod_size){ 0.0, 0.0 });

		((void (*)(id, SEL, id))objc_msgSend)(fod_root, sel_registerName("addSublayer:"), fod_wave);
		((void (*)(id, SEL, id))objc_msgSend)(fod_root, sel_registerName("addSublayer:"), fod_halo);
		((void (*)(id, SEL, id))objc_msgSend)(fod_root, sel_registerName("addSublayer:"), fod_detail);
		fod_built_style = UINT32_MAX;
	}

	struct fod_point pos = {
		(FOD_PHYS_CX / FOD_PANEL_W) * host_sz.w,
		(FOD_PHYS_CY / FOD_PANEL_H) * host_sz.h,
	};
	((void (*)(id, SEL, struct fod_point))objc_msgSend)(fod_root, sel_registerName("setPosition:"), pos);
	id super_layer = ((id (*)(id, SEL))objc_msgSend)(fod_root, sel_registerName("superlayer"));
	if (super_layer != host) {
		((void (*)(id, SEL))objc_msgSend)(fod_root, sel_registerName("removeFromSuperlayer"));
		((void (*)(id, SEL, id))objc_msgSend)(host, sel_registerName("addSublayer:"), fod_root);
	}
	return true;
}

static void
fod_configure_geometry_for_style(uint32_t style)
{
	if (fod_built_style == style) {
		return;
	}
	void *wave_path = NULL;
	void *halo_path = NULL;
	void *detail_path = NULL;

	if (style == ANN_FOD_STYLE_CLASSIC) {
		wave_path = fod_build_disc_path(28.0);
		halo_path = fod_build_disc_path(28.0);
		detail_path = fod_build_classic_ridges_path();
	} else if (style == ANN_FOD_STYLE_MINIMAL_RING) {
		wave_path = fod_build_disc_path(28.0);
		halo_path = fod_build_disc_path(28.0);
		detail_path = fod_build_glass_inner_path();
	} else if (style == ANN_FOD_STYLE_SOFT_HALO) {
		wave_path = fod_build_disc_path(26.0);
		halo_path = fod_build_disc_path(18.0);
		detail_path = fod_build_disc_path(7.5);
	}

	((void (*)(id, SEL, void *))objc_msgSend)(fod_wave, sel_registerName("setPath:"), wave_path);
	((void (*)(id, SEL, void *))objc_msgSend)(fod_halo, sel_registerName("setPath:"), halo_path);
	((void (*)(id, SEL, void *))objc_msgSend)(fod_detail, sel_registerName("setPath:"), detail_path);
	if (wave_path) CFRelease(wave_path);
	if (halo_path) CFRelease(halo_path);
	if (detail_path) CFRelease(detail_path);
	fod_built_style = style;
}

static void
fod_start_wave_anim(uint32_t style, bool pressed)
{
	Class bcls = objc_getClass("CABasicAnimation");
	if (!bcls || !fod_wave) {
		return;
	}
	((void (*)(id, SEL))objc_msgSend)(fod_wave, sel_registerName("removeAllAnimations"));
	if (style == ANN_FOD_STYLE_HIDDEN) {
		return;
	}
	double dur = pressed ? 0.65 : (style == ANN_FOD_STYLE_MINIMAL_RING ? 2.2 : 1.85);
	double from_scale = (style == ANN_FOD_STYLE_SOFT_HALO) ? 0.86 : 0.96;
	double to_scale = pressed ? 1.50 : (style == ANN_FOD_STYLE_MINIMAL_RING ? 1.12 : 1.18);
	double from_alpha = pressed ? 0.90 : (style == ANN_FOD_STYLE_SOFT_HALO ? 0.45 : 0.55);

	id scale = ((id (*)(id, SEL, id))objc_msgSend)((id)bcls,
	    sel_registerName("animationWithKeyPath:"), fod_nsstr("transform.scale"));
	((void (*)(id, SEL, id))objc_msgSend)(scale, sel_registerName("setFromValue:"), fod_nsnum_d(from_scale));
	((void (*)(id, SEL, id))objc_msgSend)(scale, sel_registerName("setToValue:"), fod_nsnum_d(to_scale));
	((void (*)(id, SEL, double))objc_msgSend)(scale, sel_registerName("setDuration:"), dur);
	((void (*)(id, SEL, float))objc_msgSend)(scale, sel_registerName("setRepeatCount:"), 1.0e9f);
	((void (*)(id, SEL, BOOL))objc_msgSend)(scale, sel_registerName("setRemovedOnCompletion:"), NO);

	id alpha = ((id (*)(id, SEL, id))objc_msgSend)((id)bcls,
	    sel_registerName("animationWithKeyPath:"), fod_nsstr("opacity"));
	((void (*)(id, SEL, id))objc_msgSend)(alpha, sel_registerName("setFromValue:"), fod_nsnum_d(from_alpha));
	((void (*)(id, SEL, id))objc_msgSend)(alpha, sel_registerName("setToValue:"), fod_nsnum_d(0.0));
	((void (*)(id, SEL, double))objc_msgSend)(alpha, sel_registerName("setDuration:"), dur);
	((void (*)(id, SEL, float))objc_msgSend)(alpha, sel_registerName("setRepeatCount:"), 1.0e9f);
	((void (*)(id, SEL, BOOL))objc_msgSend)(alpha, sel_registerName("setRemovedOnCompletion:"), NO);

	((void (*)(id, SEL, id, id))objc_msgSend)(fod_wave, sel_registerName("addAnimation:forKey:"),
	    scale, fod_nsstr("fodScale"));
	((void (*)(id, SEL, id, id))objc_msgSend)(fod_wave, sel_registerName("addAnimation:forKey:"),
	    alpha, fod_nsstr("fodAlpha"));
}

static void
fod_apply_state_internal(uint32_t state, bool force_style)
{
	Class tx = objc_getClass("CATransaction");
	if (tx) {
		((void (*)(id, SEL))objc_msgSend)((id)tx, sel_registerName("begin"));
		((void (*)(id, SEL, BOOL))objc_msgSend)((id)tx, sel_registerName("setDisableActions:"), YES);
	}

	if (state == 0u) {
		if (fod_root) {
			((void (*)(id, SEL))objc_msgSend)(fod_wave, sel_registerName("removeAllAnimations"));
			((void (*)(id, SEL, BOOL))objc_msgSend)(fod_root, sel_registerName("setHidden:"), YES);
		}
		if (fod_watchdog && fod_watchdog_running) {
			dispatch_suspend(fod_watchdog);
			fod_watchdog_running = false;
		}
		fod_cur_state = 0u;
		if (tx) ((void (*)(id, SEL))objc_msgSend)((id)tx, sel_registerName("commit"));
		return;
	}

	/*
	 * Hidden style suppresses visual layers while keeping fod_cur_state active and
	 * watchdog running so sb26_refresh_fod_target() still reports fp_lock_target=1.
	 */
	if (fod_cfg.style == ANN_FOD_STYLE_HIDDEN) {
		if (fod_root) {
			((void (*)(id, SEL))objc_msgSend)(fod_wave, sel_registerName("removeAllAnimations"));
			((void (*)(id, SEL, BOOL))objc_msgSend)(fod_root, sel_registerName("setHidden:"), YES);
		}
		fod_cur_state = state;
		if (fod_watchdog && !fod_watchdog_running) {
			dispatch_resume(fod_watchdog);
			fod_watchdog_running = true;
		}
		if (tx) ((void (*)(id, SEL))objc_msgSend)((id)tx, sel_registerName("commit"));
		return;
	}

	if (!fod_ensure_layers()) {
		fod_cur_state = state;
		if (tx) ((void (*)(id, SEL))objc_msgSend)((id)tx, sel_registerName("commit"));
		return;
	}

	bool pressed = (state == 2u);
	struct fod_palette pal = fod_palette_for(fod_cfg.color_preset);
	struct fod_rgba base = pressed ? pal.highlight : pal.accent;

	fod_configure_geometry_for_style(fod_cfg.style);
	((void (*)(id, SEL, id, id))objc_msgSend)(fod_root, sel_registerName("setValue:forKeyPath:"),
	    fod_nsnum_d((double)fod_cfg.scale_pct / 100.0), fod_nsstr("transform.scale"));
	((void (*)(id, SEL, float))objc_msgSend)(fod_root, sel_registerName("setOpacity:"),
	    (float)fod_cfg.opacity_pct / 100.0f);

	void *sh_col = cg_color_srgb(pal.shadow.r, pal.shadow.g, pal.shadow.b, 1.0);
	if (fod_cfg.style == ANN_FOD_STYLE_CLASSIC) {
		void *halo_fill   = cg_color_srgb(base.r, base.g, base.b, pressed ? 0.28 : 0.13);
		void *halo_stroke = cg_color_srgb(base.r, base.g, base.b, pressed ? 0.96 : 0.62);
		void *wave_stroke = cg_color_srgb(base.r, base.g, base.b, pressed ? 0.90 : 0.65);
		void *ridge_col   = cg_color_srgb(base.r, base.g, base.b, pressed ? 1.00 : 0.95);

		((void (*)(id, SEL, void *))objc_msgSend)(fod_halo, sel_registerName("setFillColor:"), halo_fill);
		((void (*)(id, SEL, void *))objc_msgSend)(fod_halo, sel_registerName("setStrokeColor:"), halo_stroke);
		((void (*)(id, SEL, double))objc_msgSend)(fod_halo, sel_registerName("setLineWidth:"), pressed ? 1.9 : 1.3);
		((void (*)(id, SEL, void *))objc_msgSend)(fod_wave, sel_registerName("setStrokeColor:"), wave_stroke);
		((void (*)(id, SEL, double))objc_msgSend)(fod_wave, sel_registerName("setLineWidth:"), 1.6);
		((void (*)(id, SEL, void *))objc_msgSend)(fod_detail, sel_registerName("setFillColor:"), NULL);
		((void (*)(id, SEL, void *))objc_msgSend)(fod_detail, sel_registerName("setStrokeColor:"), ridge_col);
		((void (*)(id, SEL, double))objc_msgSend)(fod_detail, sel_registerName("setLineWidth:"), 1.85);
		((void (*)(id, SEL, void *))objc_msgSend)(fod_detail, sel_registerName("setShadowColor:"), sh_col);
		((void (*)(id, SEL, float))objc_msgSend)(fod_detail, sel_registerName("setShadowOpacity:"), 0.35f);
		((void (*)(id, SEL, double))objc_msgSend)(fod_detail, sel_registerName("setShadowRadius:"), 2.5);

		if (halo_fill) CFRelease(halo_fill);
		if (halo_stroke) CFRelease(halo_stroke);
		if (wave_stroke) CFRelease(wave_stroke);
		if (ridge_col) CFRelease(ridge_col);
	} else if (fod_cfg.style == ANN_FOD_STYLE_MINIMAL_RING) {
		void *glass_fill   = cg_color_srgb(1.0, 1.0, 1.0, pressed ? 0.22 : 0.11);
		void *rim_stroke   = cg_color_srgb(base.r, base.g, base.b, pressed ? 0.98 : 0.85);
		void *wave_stroke  = cg_color_srgb(1.0, 1.0, 1.0, pressed ? 0.72 : 0.42);
		void *inner_stroke = cg_color_srgb(1.0, 1.0, 1.0, pressed ? 0.85 : 0.55);

		((void (*)(id, SEL, void *))objc_msgSend)(fod_halo, sel_registerName("setFillColor:"), glass_fill);
		((void (*)(id, SEL, void *))objc_msgSend)(fod_halo, sel_registerName("setStrokeColor:"), rim_stroke);
		((void (*)(id, SEL, double))objc_msgSend)(fod_halo, sel_registerName("setLineWidth:"), pressed ? 2.8 : 2.1);
		((void (*)(id, SEL, void *))objc_msgSend)(fod_wave, sel_registerName("setStrokeColor:"), wave_stroke);
		((void (*)(id, SEL, double))objc_msgSend)(fod_wave, sel_registerName("setLineWidth:"), 1.2);
		((void (*)(id, SEL, void *))objc_msgSend)(fod_detail, sel_registerName("setFillColor:"), NULL);
		((void (*)(id, SEL, void *))objc_msgSend)(fod_detail, sel_registerName("setStrokeColor:"), inner_stroke);
		((void (*)(id, SEL, double))objc_msgSend)(fod_detail, sel_registerName("setLineWidth:"), 1.0);
		((void (*)(id, SEL, void *))objc_msgSend)(fod_detail, sel_registerName("setShadowColor:"), sh_col);
		((void (*)(id, SEL, float))objc_msgSend)(fod_detail, sel_registerName("setShadowOpacity:"), 0.25f);
		((void (*)(id, SEL, double))objc_msgSend)(fod_detail, sel_registerName("setShadowRadius:"), 4.0);

		if (glass_fill) CFRelease(glass_fill);
		if (rim_stroke) CFRelease(rim_stroke);
		if (wave_stroke) CFRelease(wave_stroke);
		if (inner_stroke) CFRelease(inner_stroke);
	} else {
		/* ANN_FOD_STYLE_SOFT_HALO */
		void *mid_fill    = cg_color_srgb(base.r, base.g, base.b, pressed ? 0.34 : 0.20);
		void *mid_stroke  = cg_color_srgb(base.r, base.g, base.b, pressed ? 0.60 : 0.32);
		void *wave_stroke = cg_color_srgb(base.r, base.g, base.b, pressed ? 0.85 : 0.50);
		void *core_fill   = cg_color_srgb(base.r, base.g, base.b, pressed ? 1.00 : 0.92);

		((void (*)(id, SEL, void *))objc_msgSend)(fod_halo, sel_registerName("setFillColor:"), mid_fill);
		((void (*)(id, SEL, void *))objc_msgSend)(fod_halo, sel_registerName("setStrokeColor:"), mid_stroke);
		((void (*)(id, SEL, double))objc_msgSend)(fod_halo, sel_registerName("setLineWidth:"), 1.0);
		((void (*)(id, SEL, void *))objc_msgSend)(fod_wave, sel_registerName("setStrokeColor:"), wave_stroke);
		((void (*)(id, SEL, double))objc_msgSend)(fod_wave, sel_registerName("setLineWidth:"), 2.0);
		((void (*)(id, SEL, void *))objc_msgSend)(fod_detail, sel_registerName("setFillColor:"), core_fill);
		((void (*)(id, SEL, void *))objc_msgSend)(fod_detail, sel_registerName("setStrokeColor:"), NULL);
		((void (*)(id, SEL, double))objc_msgSend)(fod_detail, sel_registerName("setLineWidth:"), 0.0);
		((void (*)(id, SEL, void *))objc_msgSend)(fod_detail, sel_registerName("setShadowColor:"), core_fill);
		((void (*)(id, SEL, float))objc_msgSend)(fod_detail, sel_registerName("setShadowOpacity:"), 0.75f);
		((void (*)(id, SEL, double))objc_msgSend)(fod_detail, sel_registerName("setShadowRadius:"), pressed ? 10.0 : 6.0);

		if (mid_fill) CFRelease(mid_fill);
		if (mid_stroke) CFRelease(mid_stroke);
		if (wave_stroke) CFRelease(wave_stroke);
		if (core_fill) CFRelease(core_fill);
	}
	if (sh_col) CFRelease(sh_col);

	((void (*)(id, SEL, BOOL))objc_msgSend)(fod_root, sel_registerName("setHidden:"), NO);

	if (fod_cur_state != state || force_style) {
		fod_start_wave_anim(fod_cfg.style, pressed);
	}
	fod_cur_state = state;
	if (fod_watchdog && !fod_watchdog_running) {
		dispatch_resume(fod_watchdog);
		fod_watchdog_running = true;
	}
	if (tx) ((void (*)(id, SEL))objc_msgSend)((id)tx, sel_registerName("commit"));
}

/* A lock-screen match can continue behind the numeric keypad. The display
 * observer owns visibility only. Decoupled from fod_root so Hidden style keeps
 * lock-screen ultrasonic matching active. */
void
sb26_refresh_fod_target(void)
{
	int visible = 0;
	if (fod_cur_state != 0u) {
		Class cls = objc_getClass("SBLockScreenManager");
		SEL shared = sel_registerName("sharedInstance");
		SEL locked = sel_registerName("isUILocked");
		SEL showing = sel_registerName("isLockScreenVisible");
		SEL keypad = sel_registerName("isPasscodeEntryVisible");
		id manager = cls && class_getClassMethod(cls, shared) ?
		    ((id (*)(id, SEL))objc_msgSend)((id)cls, shared) : nil;
		BOOL (*query)(id, SEL) = (BOOL (*)(id, SEL))objc_msgSend;
		if (manager && class_getInstanceMethod(cls, locked) && class_getInstanceMethod(cls, showing) &&
		    class_getInstanceMethod(cls, keypad)) {
			visible = query(manager, locked) && query(manager, showing) && !query(manager, keypad);
		}
	}
	static int last = -1;
	if (!visible && last == 0) return;
	int rc = sysctlbyname("kern.annibale.fp_lock_target", NULL, NULL, &visible, sizeof(visible));
	if (rc != 0 || last != visible) {
		fprintf(stderr, "sb26: fingerprint target visible=%d errno=%d\n", visible, rc ? errno : 0);
	}
	last = rc == 0 ? visible : -1;
}

static void
fod_sync_style_from_notify(void)
{
	if (fod_style_tok == NOTIFY_TOKEN_INVALID) {
		return;
	}
	uint64_t packed = 0;
	if (notify_get_state(fod_style_tok, &packed) != NOTIFY_STATUS_OK) {
		return;
	}
	struct ann_fod_config next;
	fod_unpack_style_bits(packed, &next);
	bool changed = memcmp(&next, &fod_cfg, sizeof(next)) != 0;
	fod_cfg = next;
	if (changed && fod_cur_state != 0u) {
		fod_apply_state_internal(fod_cur_state, true);
		sb26_refresh_fod_target();
	}
}

static void
fod_sync_from_notify(void)
{
	if (fod_notify_tok == NOTIFY_TOKEN_INVALID) {
		return;
	}
	uint64_t packed = 0;
	if (notify_get_state(fod_notify_tok, &packed) != NOTIFY_STATUS_OK) {
		fod_apply_state_internal(0u, false);
		sb26_refresh_fod_target();
		return;
	}
	uint32_t st = (uint32_t)(packed & 0xffu);
	pid_t owner = (pid_t)(uint32_t)(packed >> 32);
	if (st != 0u && owner > 1 && kill(owner, 0) != 0 && errno == ESRCH) {
		st = 0u;
	}
	if (st > 2u) {
		st = 1u;
	}
	fod_apply_state_internal(st, false);
	sb26_refresh_fod_target();
}

void
sb26_install_fod_hud(void)
{
	fod_watchdog = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	if (fod_watchdog) {
		dispatch_source_set_timer(fod_watchdog,
		    dispatch_time(DISPATCH_TIME_NOW, 2 * (int64_t)NSEC_PER_SEC),
		    2 * (int64_t)NSEC_PER_SEC, 250 * (int64_t)NSEC_PER_MSEC);
		dispatch_source_set_event_handler(fod_watchdog, ^{
			fod_sync_from_notify();
		});
	}
	if (notify_register_dispatch(FOD_STYLE_NOTIFY, &fod_style_tok, dispatch_get_main_queue(), ^(int tok) {
		(void)tok;
		fod_sync_style_from_notify();
	}) == NOTIFY_STATUS_OK) {
		fod_sync_style_from_notify();
	}
	if (notify_register_dispatch(FOD_HUD_NOTIFY, &fod_notify_tok, dispatch_get_main_queue(), ^(int tok) {
		(void)tok;
		fod_sync_from_notify();
	}) == NOTIFY_STATUS_OK) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * (int64_t)NSEC_PER_SEC),
		    dispatch_get_main_queue(), ^{
			fod_sync_from_notify();
		});
	}
}
