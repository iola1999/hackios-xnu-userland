/*
 * annibale_settingsd.c - Privilege-safe root LaunchDaemon & CLI for HackiOS
 * system settings (AnnibaleControl).
 *
 * Responsibilities:
 *   1. On boot (--daemon or apply-boot), load /private/var/annibale-settings/settings.plist,
 *      replay all persisted runtime sysctls, publish Touch ID FOD style to notifyd,
 *      sync MESCAL disable flag, and keep allowlisted NVRAM annibale-boot-args in sync.
 *   2. Serve local UNIX domain socket (/private/var/run/annibale-settingsd.sock) with
 *      LOCAL_PEERCRED UID verification (root UID 0 or mobile UID 501), strict compile-time
 *      allowlist & range validation, atomic plist persistence, and bounded line RPC.
 *   3. Provide CLI subcommands for rsh/ssh administration without recompiling the kernel.
 */
#include "annibale_settings_core.h"
#include "annibale_diag_export.h"
#include "annibale_builtin_app.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/ucred.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef ANN_SETTINGSD_NO_DARWIN_IO
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <notify.h>
#endif

struct ann_backend_ops {
	int (*sysctl_get_int)(void *opaque, const char *name, int32_t *out_val);
	int (*sysctl_get_str)(void *opaque, const char *name, char *buf, size_t cap);
	int (*sysctl_set_int)(void *opaque, const char *name, int32_t val);
	int (*sysctl_set_str)(void *opaque, const char *name, const char *val);
	int (*read_kmsgbuf)(void *opaque, char *buf, size_t cap, size_t *out_len);
	int (*notify_publish_u64)(void *opaque, const char *name, uint64_t val);
	int (*nvram_set_str)(void *opaque, const char *key, const char *val);
	int (*mescal_set_enabled)(void *opaque, const char *flag_path, bool enabled);
	void *opaque;
};

struct ann_apply_stats {
	uint32_t applied_ok;
	uint32_t applied_skipped;
	uint32_t applied_err;
};

struct ann_daemon_ctx {
	char plist_path[512];
	char mescal_flag_path[512];
	char sock_path[256];
	char diag_export_path[512];
	char panic_log_path[512];
	char crash_dir_mobile[512];
	char crash_dir_root[512];
	uid_t extra_allowed_uid; /* 0 on device (allows 0 & 501 only); test uid in host tests */
	bool enforce_peercred;
	struct ann_settings_state state;
	struct ann_backend_ops ops;
	struct ann_apply_stats last_boot;
	volatile sig_atomic_t *stop_flag;
};

/* --- Real iOS / Darwin System Backend --- */

#ifndef ANN_SETTINGSD_NO_DARWIN_IO

static int
darwin_sysctl_get_int(void *opaque, const char *name, int32_t *out_val)
{
	(void)opaque;
	if (name == NULL || out_val == NULL) {
		return EINVAL;
	}
	int v = 0;
	size_t len = sizeof(v);
	if (sysctlbyname(name, &v, &len, NULL, 0) != 0) {
		return errno;
	}
	*out_val = (int32_t)v;
	return 0;
}

static int
darwin_sysctl_get_str(void *opaque, const char *name, char *buf, size_t cap)
{
	(void)opaque;
	if (name == NULL || buf == NULL || cap < 2) {
		return EINVAL;
	}
	size_t len = cap - 1;
	memset(buf, 0, cap);
	if (sysctlbyname(name, buf, &len, NULL, 0) != 0) {
		return errno;
	}
	buf[cap - 1] = '\0';
	return 0;
}

static int
darwin_read_kmsgbuf(void *opaque, char *buf, size_t cap, size_t *out_len)
{
	(void)opaque;
	if (buf == NULL || cap == 0 || out_len == NULL) {
		return EINVAL;
	}
	typedef int (*ProcKmsgbufFn)(void *, uint32_t);
	static ProcKmsgbufFn fn;
	static bool looked_up;
	if (!looked_up) {
		*(void **)&fn = dlsym(RTLD_DEFAULT, "proc_kmsgbuf");
		looked_up = true;
	}
	if (fn == NULL) {
		return ENOTSUP;
	}
	int n = fn(buf, (uint32_t)cap);
	if (n <= 0) {
		return errno ? errno : EIO;
	}
	*out_len = ((size_t)n < cap) ? (size_t)n : cap;
	return 0;
}

static int
darwin_sysctl_set_int(void *opaque, const char *name, int32_t val)
{
	(void)opaque;
	if (name == NULL) {
		return EINVAL;
	}
	int v = (int)val;
	if (sysctlbyname(name, NULL, NULL, &v, sizeof(v)) != 0) {
		return errno;
	}
	return 0;
}

static int
darwin_sysctl_set_str(void *opaque, const char *name, const char *val)
{
	(void)opaque;
	if (name == NULL || val == NULL) {
		return EINVAL;
	}
	if (sysctlbyname(name, NULL, NULL, (void *)(uintptr_t)val, strlen(val) + 1) != 0) {
		return errno;
	}
	return 0;
}

static int
darwin_notify_publish_u64(void *opaque, const char *name, uint64_t val)
{
	(void)opaque;
	if (name == NULL) {
		return EINVAL;
	}
	static int fod_tok = NOTIFY_TOKEN_INVALID;
	int tok = NOTIFY_TOKEN_INVALID;
	bool cached = (strcmp(name, ANN_SETTINGS_FOD_STYLE_NOTIFY) == 0);

	if (cached) {
		if (fod_tok == NOTIFY_TOKEN_INVALID) {
			if (notify_register_check(name, &fod_tok) != NOTIFY_STATUS_OK) {
				fod_tok = NOTIFY_TOKEN_INVALID;
				return EIO;
			}
		}
		tok = fod_tok;
	} else {
		if (notify_register_check(name, &tok) != NOTIFY_STATUS_OK) {
			return EIO;
		}
	}

	uint32_t st = notify_set_state(tok, val);
	uint32_t pt = (st == NOTIFY_STATUS_OK) ? notify_post(name) : st;
	if (!cached) {
		notify_cancel(tok);
	}
	return (st == NOTIFY_STATUS_OK && pt == NOTIFY_STATUS_OK) ? 0 : EIO;
}

static int
darwin_nvram_set_str(void *opaque, const char *key, const char *val)
{
	(void)opaque;
	if (key == NULL || val == NULL) {
		return EINVAL;
	}
	typedef kern_return_t (*SetCFPropFn)(io_registry_entry_t, CFStringRef, CFTypeRef);
	static SetCFPropFn set_cf_prop;
	if (set_cf_prop == NULL) {
		*(void **)&set_cf_prop = dlsym(RTLD_DEFAULT, "IORegistryEntrySetCFProperty");
		if (set_cf_prop == NULL) {
			return ENOTSUP;
		}
	}
	io_registry_entry_t options = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/options");
	if (options == IO_OBJECT_NULL) {
		return ENOENT;
	}
	CFStringRef cfKey = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
	if (cfKey == NULL) {
		IOObjectRelease(options);
		return ENOMEM;
	}
	kern_return_t kr;
	if (val[0] == '\0') {
		kr = set_cf_prop(options, CFSTR("IONVRAM-DELETE-PROPERTY"), cfKey);
		if (kr == kIOReturnNotFound) {
			CFRelease(cfKey);
			IOObjectRelease(options);
			return 0;
		}
		if (kr != KERN_SUCCESS) {
			/* Fallback: write empty string if delete key is rejected for another reason. */
			kr = set_cf_prop(options, cfKey, CFSTR(""));
		}
	} else {
		CFStringRef cfVal = CFStringCreateWithCString(kCFAllocatorDefault, val, kCFStringEncodingUTF8);
		if (cfVal == NULL) {
			CFRelease(cfKey);
			IOObjectRelease(options);
			return ENOMEM;
		}
		kr = set_cf_prop(options, cfKey, cfVal);
		CFRelease(cfVal);
	}
	if (kr == KERN_SUCCESS) {
		(void)set_cf_prop(options, CFSTR("IONVRAM-SYNCNOW-PROPERTY"), cfKey);
	}
	CFRelease(cfKey);
	IOObjectRelease(options);
	return kr == KERN_SUCCESS ? 0 : EIO;
}

#endif /* !ANN_SETTINGSD_NO_DARWIN_IO */

static int
default_mescal_set_enabled(void *opaque, const char *flag_path, bool enabled)
{
	(void)opaque;
	if (flag_path == NULL || flag_path[0] == '\0') {
		return EINVAL;
	}
	if (enabled) {
		if (unlink(flag_path) != 0 && errno != ENOENT) {
			return errno;
		}
		return 0;
	}
	struct stat existing;
	if (stat(flag_path, &existing) == 0 && S_ISREG(existing.st_mode)) {
		return 0; /* already disabled; avoid redundant flash write */
	}
	char dir[512];
	const char *slash = strrchr(flag_path, '/');
	if (slash != NULL && slash > flag_path) {
		size_t dlen = (size_t)(slash - flag_path);
		if (dlen < sizeof(dir)) {
			memcpy(dir, flag_path, dlen);
			dir[dlen] = '\0';
			(void)mkdir(dir, 0755);
		}
	}
	int fd = open(flag_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		return errno;
	}
	const char body[] = "disabled\n";
	ssize_t w = write(fd, body, sizeof(body) - 1);
	int err = (w == (ssize_t)(sizeof(body) - 1)) ? 0 : (errno ? errno : EIO);
	if (err == 0 && fsync(fd) != 0) {
		err = errno;
	}
	close(fd);
	(void)chmod(flag_path, 0644);
	return err;
}

static void
ann_daemon_ctx_init(struct ann_daemon_ctx *ctx)
{
	memset(ctx, 0, sizeof(*ctx));
	snprintf(ctx->plist_path, sizeof(ctx->plist_path), "%s", ANN_SETTINGS_PLIST_DEFAULT);
	snprintf(ctx->mescal_flag_path, sizeof(ctx->mescal_flag_path), "%s", ANN_SETTINGS_MESCAL_OFF_DEFAULT);
	snprintf(ctx->sock_path, sizeof(ctx->sock_path), "%s", ANN_SETTINGS_SOCK_DEFAULT);
	snprintf(ctx->diag_export_path, sizeof(ctx->diag_export_path), "%s", ANN_DIAG_EXPORT_PATH_DEFAULT);
	snprintf(ctx->panic_log_path, sizeof(ctx->panic_log_path), "%s", ANN_DIAG_PANIC_LOG_DEFAULT);
	snprintf(ctx->crash_dir_mobile, sizeof(ctx->crash_dir_mobile), "%s", ANN_DIAG_CRASH_DIR_MOBILE);
	snprintf(ctx->crash_dir_root, sizeof(ctx->crash_dir_root), "%s", ANN_DIAG_CRASH_DIR_ROOT);
	ctx->enforce_peercred = true;
	ann_settings_init_defaults(&ctx->state);
#ifndef ANN_SETTINGSD_NO_DARWIN_IO
	ctx->ops.sysctl_get_int = darwin_sysctl_get_int;
	ctx->ops.sysctl_get_str = darwin_sysctl_get_str;
	ctx->ops.sysctl_set_int = darwin_sysctl_set_int;
	ctx->ops.sysctl_set_str = darwin_sysctl_set_str;
	ctx->ops.read_kmsgbuf = darwin_read_kmsgbuf;
	ctx->ops.notify_publish_u64 = darwin_notify_publish_u64;
	ctx->ops.nvram_set_str = darwin_nvram_set_str;
#endif
	ctx->ops.mescal_set_enabled = default_mescal_set_enabled;
}

/* --- Apply Helpers --- */

static bool
err_is_unsupported(int rc)
{
	return rc == ENOENT || rc == ENOTSUP || rc == EOPNOTSUPP;
}

static int
apply_island(struct ann_daemon_ctx *ctx)
{
	struct ann_island_rect rect;
	char rect_str[64];
	ann_settings_get_island(&ctx->state, &rect);
	if (ann_island_format_rect(&rect, rect_str, sizeof(rect_str)) < 0) {
		return EINVAL;
	}
	int rc_rect = 0;
	int rc_en = 0;
	if (ctx->ops.sysctl_set_str != NULL) {
		rc_rect = ctx->ops.sysctl_set_str(ctx->ops.opaque, "kern.annibale.fb_island_rect", rect_str);
	}
	if (ctx->ops.sysctl_set_int != NULL) {
		rc_en = ctx->ops.sysctl_set_int(ctx->ops.opaque, "kern.annibale.fb_island", rect.enabled);
	}
	return rc_en != 0 ? rc_en : rc_rect;
}

static int
apply_fod(struct ann_daemon_ctx *ctx)
{
	struct ann_fod_config cfg;
	ann_settings_get_fod(&ctx->state, &cfg);
	uint64_t packed = ann_fod_pack(&cfg);
	if (ctx->ops.notify_publish_u64 == NULL) {
		return 0;
	}
	return ctx->ops.notify_publish_u64(ctx->ops.opaque, ANN_SETTINGS_FOD_STYLE_NOTIFY, packed);
}

static int
apply_bootargs(struct ann_daemon_ctx *ctx)
{
	char bootargs[ANN_BOOTARGS_MAX_LEN + 1];
	if (ann_settings_build_bootargs(&ctx->state, bootargs, sizeof(bootargs)) < 0) {
		return EINVAL;
	}
	if (ctx->ops.nvram_set_str == NULL) {
		return 0;
	}
	return ctx->ops.nvram_set_str(ctx->ops.opaque, ANN_SETTINGS_NVRAM_KEY, bootargs);
}

static int
apply_single_setting(struct ann_daemon_ctx *ctx, const struct ann_setting_desc *desc)
{
	if (ctx == NULL || desc == NULL) {
		return EINVAL;
	}
	int32_t val = ctx->state.values[desc->id];
	switch (desc->delivery) {
	case ANN_DELIV_SYSCTL_INT:
		if (ctx->ops.sysctl_set_int == NULL) {
			return 0;
		}
		return ctx->ops.sysctl_set_int(ctx->ops.opaque, desc->target_name, val);
	case ANN_DELIV_ISLAND_EN:
	case ANN_DELIV_ISLAND_RECT:
		return apply_island(ctx);
	case ANN_DELIV_FOD_NOTIFY:
		return apply_fod(ctx);
	case ANN_DELIV_MESCAL_FLAG:
		if (ctx->ops.mescal_set_enabled == NULL) {
			return 0;
		}
		return ctx->ops.mescal_set_enabled(ctx->ops.opaque, ctx->mescal_flag_path, val != 0);
	case ANN_DELIV_BOOT_ARG:
		return apply_bootargs(ctx);
	}
	return EINVAL;
}

static void
record_apply_rc(struct ann_apply_stats *stats, int rc)
{
	if (stats == NULL) {
		return;
	}
	if (rc == 0) {
		stats->applied_ok++;
	} else if (err_is_unsupported(rc)) {
		stats->applied_skipped++;
	} else {
		stats->applied_err++;
	}
}

static bool
island_is_factory_default(const struct ann_settings_state *st)
{
	return st->values[ANN_SET_FB_ISLAND] == ANN_ISLAND_DEF_ENABLED &&
	    st->values[ANN_SET_FB_ISLAND_X] == ANN_ISLAND_DEF_X &&
	    st->values[ANN_SET_FB_ISLAND_Y] == ANN_ISLAND_DEF_Y &&
	    st->values[ANN_SET_FB_ISLAND_W] == ANN_ISLAND_DEF_W &&
	    st->values[ANN_SET_FB_ISLAND_H] == ANN_ISLAND_DEF_H &&
	    st->values[ANN_SET_FB_ISLAND_R] == ANN_ISLAND_DEF_R;
}

/*
 * Apply settings across delivery channels, optionally restricted to one group
 * (filter_group == ANN_GROUP_COUNT applies all groups).
 * When is_boot == true: zero redundant flash/NVRAM/sysctl writes on factory defaults —
 * replays only customized runtime sysctls and island geometry, publishes FOD style to
 * in-memory notifyd, and reconciles MESCAL flag without touching NVRAM.
 * When is_boot == false (RESET_ALL / RESET_GROUP): explicitly writes target channels
 * belonging to filter_group back to defaults (touching NVRAM only if sync_nvram is true).
 */
static void
ann_settingsd_apply_all(struct ann_daemon_ctx *ctx, bool is_boot, bool sync_nvram,
    enum ann_setting_group filter_group, struct ann_apply_stats *out_stats)
{
	struct ann_apply_stats st = { 0, 0, 0 };
	bool did_island = false;
	bool did_fod = false;
	bool did_bootargs = false;

	for (size_t i = 0; i < ANN_SET_COUNT; i++) {
		const struct ann_setting_desc *d = ann_settings_desc((enum ann_setting_id)i);
		if (d == NULL) {
			continue;
		}
		if (filter_group != ANN_GROUP_COUNT && d->group != filter_group) {
			continue;
		}
		if (is_boot && (d->flags & ANN_FLAG_PERSIST) == 0) {
			ctx->state.values[i] = d->default_val;
			continue;
		}
		switch (d->delivery) {
		case ANN_DELIV_ISLAND_EN:
		case ANN_DELIV_ISLAND_RECT:
			if (!did_island) {
				did_island = true;
				if (!is_boot || !island_is_factory_default(&ctx->state)) {
					record_apply_rc(&st, apply_island(ctx));
				}
			}
			break;
		case ANN_DELIV_FOD_NOTIFY:
			if (!did_fod) {
				did_fod = true;
				record_apply_rc(&st, apply_fod(ctx));
			}
			break;
		case ANN_DELIV_BOOT_ARG:
			if (!did_bootargs) {
				did_bootargs = true;
				if (sync_nvram) {
					record_apply_rc(&st, apply_bootargs(ctx));
				}
			}
			break;
		case ANN_DELIV_SYSCTL_INT:
			if (is_boot && ctx->state.values[i] == d->default_val) {
				break;
			}
			record_apply_rc(&st, apply_single_setting(ctx, d));
			break;
		case ANN_DELIV_MESCAL_FLAG:
			record_apply_rc(&st, apply_single_setting(ctx, d));
			break;
		}
	}
	if (out_stats != NULL) {
		*out_stats = st;
	}
}

static int
ann_settingsd_load_and_apply_boot(struct ann_daemon_ctx *ctx)
{
	int load_rc = ann_settings_load_plist(ctx->plist_path, &ctx->state);
	if (load_rc != 0 && load_rc != ENOENT) {
		fprintf(stderr, "annibale-settingsd: plist %s invalid (rc=%d), using defaults\n",
		    ctx->plist_path, load_rc);
	}
	ann_settingsd_apply_all(ctx, true, false, ANN_GROUP_COUNT, &ctx->last_boot);
	return load_rc;
}

/* Refresh live runtime-only sysctls into state before answering GET_ALL. */
static void
refresh_live_runtime_only(struct ann_daemon_ctx *ctx)
{
	if (ctx->ops.sysctl_get_int == NULL) {
		return;
	}
	for (size_t i = 0; i < ANN_SET_COUNT; i++) {
		const struct ann_setting_desc *d = ann_settings_desc((enum ann_setting_id)i);
		if (d == NULL || d->delivery != ANN_DELIV_SYSCTL_INT) {
			continue;
		}
		if ((d->flags & ANN_FLAG_PERSIST) == 0) {
			int32_t live = 0;
			if (ctx->ops.sysctl_get_int(ctx->ops.opaque, d->target_name, &live) == 0 &&
			    ann_setting_value_valid(d, live)) {
				ctx->state.values[i] = live;
			}
		}
	}
}

/* --- Bounded Line RPC Processor --- */

static int
split_tokens(char *line, char **argv, int max_args)
{
	int argc = 0;
	char *p = line;
	while (*p != '\0') {
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		if (argc >= max_args) {
			return -1;
		}
		argv[argc++] = p;
		while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
			p++;
		}
		if (*p != '\0') {
			*p++ = '\0';
		}
	}
	return argc;
}

static void
ann_settingsd_handle_request(struct ann_daemon_ctx *ctx, const char *req_in, char *resp, size_t resp_cap)
{
	if (ctx == NULL || req_in == NULL || resp == NULL || resp_cap < 64) {
		return;
	}
	size_t rlen = strlen(req_in);
	if (rlen == 0 || rlen > ANN_RPC_MAX_LINE) {
		snprintf(resp, resp_cap, "ERR %d bad_request_length\n", EINVAL);
		return;
	}
	char line[ANN_RPC_MAX_LINE + 1];
	memcpy(line, req_in, rlen + 1);

	char *argv[10];
	int argc = split_tokens(line, argv, 10);
	if (argc <= 0) {
		snprintf(resp, resp_cap, "ERR %d empty_command\n", EINVAL);
		return;
	}

	if (strcmp(argv[0], "PING") == 0 && argc == 1) {
		snprintf(resp, resp_cap, "OK PONG\n");
		return;
	}

	if (strcmp(argv[0], "GET_ALL") == 0 && argc == 1) {
		refresh_live_runtime_only(ctx);
		char bootargs[ANN_BOOTARGS_MAX_LEN + 1];
		if (ann_settings_build_bootargs(&ctx->state, bootargs, sizeof(bootargs)) < 0) {
			bootargs[0] = '\0';
		}
		size_t pos = 0;
		int n = snprintf(resp, resp_cap, "OK\n");
		if (n < 0 || (size_t)n >= resp_cap) {
			return;
		}
		pos = (size_t)n;
		for (size_t i = 0; i < ANN_SET_COUNT; i++) {
			const struct ann_setting_desc *d = ann_settings_desc((enum ann_setting_id)i);
			n = snprintf(resp + pos, resp_cap - pos, "SET %s=%d\n", d->key, ctx->state.values[i]);
			if (n < 0 || pos + (size_t)n >= resp_cap) {
				snprintf(resp, resp_cap, "ERR %d response_overflow\n", EOVERFLOW);
				return;
			}
			pos += (size_t)n;
		}
		n = snprintf(resp + pos, resp_cap - pos, "BOOTARGS %s\nEND\n", bootargs);
		if (n < 0 || pos + (size_t)n >= resp_cap) {
			snprintf(resp, resp_cap, "ERR %d response_overflow\n", EOVERFLOW);
		}
		return;
	}

	if (strcmp(argv[0], "STATUS") == 0 && argc == 1) {
		char bootargs[ANN_BOOTARGS_MAX_LEN + 1];
		char rect_str[64];
		struct ann_island_rect island;
		struct ann_fod_config fod;
		if (ann_settings_build_bootargs(&ctx->state, bootargs, sizeof(bootargs)) < 0) {
			bootargs[0] = '\0';
		}
		ann_settings_get_island(&ctx->state, &island);
		if (ann_island_format_rect(&island, rect_str, sizeof(rect_str)) < 0) {
			snprintf(rect_str, sizeof(rect_str), "invalid");
		}
		ann_settings_get_fod(&ctx->state, &fod);
		snprintf(resp, resp_cap,
		    "OK\n"
		    "pid=%ld\n"
		    "count=%zu\n"
		    "island=%d:%s\n"
		    "fod_packed=0x%llx\n"
		    "bootargs=%s\n"
		    "applied_ok=%u\n"
		    "applied_skipped=%u\n"
		    "applied_err=%u\n"
		    "END\n",
		    (long)getpid(), ann_settings_count(), island.enabled, rect_str,
		    (unsigned long long)ann_fod_pack(&fod), bootargs,
		    ctx->last_boot.applied_ok, ctx->last_boot.applied_skipped, ctx->last_boot.applied_err);
		return;
	}

	if (strcmp(argv[0], "SET") == 0 && argc == 3) {
		const struct ann_setting_desc *d = ann_settings_find(argv[1]);
		if (d == NULL) {
			snprintf(resp, resp_cap, "ERR %d unknown_key\n", ENOENT);
			return;
		}
		int32_t val = 0;
		if (!ann_parse_int32(argv[2], &val) || !ann_setting_value_valid(d, val)) {
			snprintf(resp, resp_cap, "ERR %d invalid_value\n", EINVAL);
			return;
		}
		struct ann_settings_state prev = ctx->state;
		if (!ann_settings_set_value(&ctx->state, d->id, val)) {
			ctx->state = prev;
			snprintf(resp, resp_cap, "ERR %d invalid_value\n", EINVAL);
			return;
		}
		bool persist = (d->flags & ANN_FLAG_PERSIST) != 0;
		int apply_rc = apply_single_setting(ctx, d);
		bool allow_unsupported = persist && d->delivery != ANN_DELIV_BOOT_ARG;
		if (apply_rc != 0 && (!allow_unsupported || !err_is_unsupported(apply_rc))) {
			ctx->state = prev;
			snprintf(resp, resp_cap, "ERR %d apply_failed\n", apply_rc);
			return;
		}
		if (persist) {
			int save_rc = ann_settings_save_plist(ctx->plist_path, &ctx->state);
			if (save_rc != 0) {
				ctx->state = prev;
				(void)apply_single_setting(ctx, d);
				snprintf(resp, resp_cap, "ERR %d save_failed\n", save_rc);
				return;
			}
		}
		int applied = (apply_rc == 0) ? 1 : 0;
		int reboot = ((d->flags & ANN_FLAG_REBOOT) != 0) ? 1 : 0;
		snprintf(resp, resp_cap, "OK %s=%d applied=%d reboot=%d rc=%d\n",
		    d->key, ctx->state.values[d->id], applied, reboot, apply_rc);
		return;
	}

	if (strcmp(argv[0], "SET_ISLAND") == 0 && argc == 7) {
		struct ann_island_rect rect;
		if (!ann_parse_int32(argv[1], &rect.enabled) ||
		    !ann_parse_int32(argv[2], &rect.x) ||
		    !ann_parse_int32(argv[3], &rect.y) ||
		    !ann_parse_int32(argv[4], &rect.w) ||
		    !ann_parse_int32(argv[5], &rect.h) ||
		    !ann_parse_int32(argv[6], &rect.r) ||
		    !ann_island_rect_valid(&rect)) {
			snprintf(resp, resp_cap, "ERR %d invalid_island_rect\n", EINVAL);
			return;
		}
		struct ann_settings_state prev = ctx->state;
		(void)ann_settings_set_island(&ctx->state, &rect);
		int apply_rc = apply_island(ctx);
		if (apply_rc != 0 && !err_is_unsupported(apply_rc)) {
			ctx->state = prev;
			snprintf(resp, resp_cap, "ERR %d apply_failed\n", apply_rc);
			return;
		}
		int save_rc = ann_settings_save_plist(ctx->plist_path, &ctx->state);
		if (save_rc != 0) {
			ctx->state = prev;
			(void)apply_island(ctx);
			snprintf(resp, resp_cap, "ERR %d save_failed\n", save_rc);
			return;
		}
		snprintf(resp, resp_cap, "OK island=%d,%d,%d,%d,%d,%d applied=%d rc=%d\n",
		    rect.enabled, rect.x, rect.y, rect.w, rect.h, rect.r,
		    apply_rc == 0 ? 1 : 0, apply_rc);
		return;
	}

	if (strcmp(argv[0], "SET_FOD") == 0 && argc == 5) {
		int32_t style = 0, scale = 0, opacity = 0, color = 0;
		if (!ann_parse_int32(argv[1], &style) ||
		    !ann_parse_int32(argv[2], &scale) ||
		    !ann_parse_int32(argv[3], &opacity) ||
		    !ann_parse_int32(argv[4], &color) ||
		    style < 0 || scale < 0 || opacity < 0 || color < 0) {
			snprintf(resp, resp_cap, "ERR %d invalid_fod\n", EINVAL);
			return;
		}
		struct ann_fod_config cfg = {
			.style = (uint32_t)style,
			.scale_pct = (uint32_t)scale,
			.opacity_pct = (uint32_t)opacity,
			.color_preset = (uint32_t)color,
		};
		struct ann_settings_state prev = ctx->state;
		if (!ann_settings_set_fod(&ctx->state, &cfg)) {
			snprintf(resp, resp_cap, "ERR %d invalid_fod\n", EINVAL);
			return;
		}
		int apply_rc = apply_fod(ctx);
		if (apply_rc != 0 && !err_is_unsupported(apply_rc)) {
			ctx->state = prev;
			snprintf(resp, resp_cap, "ERR %d apply_failed\n", apply_rc);
			return;
		}
		int save_rc = ann_settings_save_plist(ctx->plist_path, &ctx->state);
		if (save_rc != 0) {
			ctx->state = prev;
			(void)apply_fod(ctx);
			snprintf(resp, resp_cap, "ERR %d save_failed\n", save_rc);
			return;
		}
		snprintf(resp, resp_cap, "OK fod=%u,%u,%u,%u packed=0x%llx applied=%d rc=%d\n",
		    cfg.style, cfg.scale_pct, cfg.opacity_pct, cfg.color_preset,
		    (unsigned long long)ann_fod_pack(&cfg), apply_rc == 0 ? 1 : 0, apply_rc);
		return;
	}

	if (strcmp(argv[0], "RESET_GROUP") == 0 && argc == 2) {
		enum ann_setting_group grp;
		if (!ann_group_from_name(argv[1], &grp)) {
			snprintf(resp, resp_cap, "ERR %d unknown_group\n", ENOENT);
			return;
		}
		struct ann_settings_state prev = ctx->state;
		ann_settings_reset_group(&ctx->state, grp);
		bool group_has_bootargs = (grp == ANN_GROUP_GENERAL || grp == ANN_GROUP_DEVELOPER);
		if (group_has_bootargs) {
			int nv_rc = apply_bootargs(ctx);
			if (nv_rc != 0) {
				ctx->state = prev;
				snprintf(resp, resp_cap, "ERR %d apply_failed\n", nv_rc);
				return;
			}
		}
		int save_rc = ann_settings_save_plist(ctx->plist_path, &ctx->state);
		if (save_rc != 0) {
			ctx->state = prev;
			if (group_has_bootargs) {
				(void)apply_bootargs(ctx);
			}
			snprintf(resp, resp_cap, "ERR %d save_failed\n", save_rc);
			return;
		}
		struct ann_apply_stats st;
		ann_settingsd_apply_all(ctx, false, false, grp, &st);
		if (group_has_bootargs) {
			record_apply_rc(&st, 0);
		}
		snprintf(resp, resp_cap, "OK group=%s applied_ok=%u skipped=%u\n",
		    argv[1], st.applied_ok, st.applied_skipped);
		return;
	}

	if (strcmp(argv[0], "RESET_ALL") == 0 && argc == 1) {
		struct ann_settings_state prev = ctx->state;
		ann_settings_init_defaults(&ctx->state);
		int nv_rc = apply_bootargs(ctx);
		if (nv_rc != 0) {
			ctx->state = prev;
			snprintf(resp, resp_cap, "ERR %d apply_failed\n", nv_rc);
			return;
		}
		int save_rc = ann_settings_save_plist(ctx->plist_path, &ctx->state);
		if (save_rc != 0) {
			ctx->state = prev;
			(void)apply_bootargs(ctx);
			snprintf(resp, resp_cap, "ERR %d save_failed\n", save_rc);
			return;
		}
		struct ann_apply_stats st;
		ann_settingsd_apply_all(ctx, false, false, ANN_GROUP_COUNT, &st);
		record_apply_rc(&st, 0);
		snprintf(resp, resp_cap, "OK applied_ok=%u skipped=%u\n",
		    st.applied_ok, st.applied_skipped);
		return;
	}

	if (strcmp(argv[0], "EXPORT_DIAG") == 0 && argc == 1) {
		struct ann_diag_ops dops = {
			.sysctl_get_int = ctx->ops.sysctl_get_int,
			.sysctl_get_str = ctx->ops.sysctl_get_str,
			.read_kmsgbuf = ctx->ops.read_kmsgbuf,
			.now_epoch_sec = NULL,
			.panic_log_path = ctx->panic_log_path,
			.crash_dir_mobile = ctx->crash_dir_mobile,
			.crash_dir_root = ctx->crash_dir_root,
			.opaque = ctx->ops.opaque,
		};
		struct ann_diag_result res;
		memset(&res, 0, sizeof(res));
		int rc = ann_diag_export_to_file(ctx->diag_export_path, &ctx->state, &dops, &res);
		if (rc != 0) {
			snprintf(resp, resp_cap, "ERR %d export_failed\n", rc);
			return;
		}
		snprintf(resp, resp_cap,
		    "OK path=%s bytes=%zu redacted=%u mac=%u ip=%u secret=%u path_red=%u telecom=%u truncated=%d\n",
		    ctx->diag_export_path, res.bytes_written, res.stats.total,
		    res.stats.mac_count, res.stats.ip_count,
		    res.stats.kv_secret_count + res.stats.cred_url_count,
		    res.stats.path_count, res.stats.telecom_id_count,
		    res.truncated ? 1 : 0);
		return;
	}

	snprintf(resp, resp_cap, "ERR %d unknown_command\n", EINVAL);
}

/* --- UNIX Domain Socket Server --- */

static bool
peer_is_authorized(const struct ann_daemon_ctx *ctx, int fd)
{
	if (!ctx->enforce_peercred) {
		return true;
	}
	struct xucred cred;
	socklen_t len = sizeof(cred);
	memset(&cred, 0, sizeof(cred));
	if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &cred, &len) != 0) {
		return false;
	}
	if (cred.cr_version != XUCRED_VERSION) {
		return false;
	}
	if (cred.cr_uid == 0 || cred.cr_uid == 501) {
		return true;
	}
	if (ctx->extra_allowed_uid != 0 && cred.cr_uid == ctx->extra_allowed_uid) {
		return true;
	}
	return false;
}

static int
write_all(int fd, const char *buf, size_t len)
{
	size_t off = 0;
	while (off < len) {
		ssize_t w = write(fd, buf + off, len - off);
		if (w < 0) {
			if (errno == EINTR) {
				continue;
			}
			return errno;
		}
		off += (size_t)w;
	}
	return 0;
}

static void
serve_client(struct ann_daemon_ctx *ctx, int cfd)
{
	struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
	(void)setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	if (!peer_is_authorized(ctx, cfd)) {
		const char denied[] = "ERR 13 permission_denied\n";
		(void)write_all(cfd, denied, sizeof(denied) - 1);
		return;
	}

	char req[ANN_RPC_MAX_LINE + 2];
	size_t pos = 0;
	bool got_nl = false;
	while (pos < ANN_RPC_MAX_LINE) {
		char ch = 0;
		ssize_t r = read(cfd, &ch, 1);
		if (r < 0) {
			if (errno == EINTR) {
				continue;
			}
			return;
		}
		if (r == 0) {
			break;
		}
		if (ch == '\n') {
			got_nl = true;
			break;
		}
		if (ch == '\0') {
			const char bad[] = "ERR 22 nul_in_request\n";
			(void)write_all(cfd, bad, sizeof(bad) - 1);
			return;
		}
		req[pos++] = ch;
	}
	if (!got_nl && pos >= ANN_RPC_MAX_LINE) {
		const char too_long[] = "ERR 22 request_too_long\n";
		(void)write_all(cfd, too_long, sizeof(too_long) - 1);
		return;
	}
	req[pos] = '\0';

	char resp[8192];
	resp[0] = '\0';
	ann_settingsd_handle_request(ctx, req, resp, sizeof(resp));
	if (resp[0] != '\0') {
		(void)write_all(cfd, resp, strlen(resp));
	}
}

static int
ann_settingsd_bind_socket(const char *sock_path)
{
	if (sock_path == NULL || strlen(sock_path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
		errno = EINVAL;
		return -1;
	}
	const char *slash = strrchr(sock_path, '/');
	if (slash != NULL && slash > sock_path) {
		char dir[256];
		size_t dlen = (size_t)(slash - sock_path);
		if (dlen < sizeof(dir)) {
			memcpy(dir, sock_path, dlen);
			dir[dlen] = '\0';
			(void)mkdir(dir, 0755);
		}
	}
	(void)unlink(sock_path);

	int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (sfd < 0) {
		return -1;
	}
	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
#ifdef __APPLE__
	addr.sun_len = (unsigned char)sizeof(addr);
#endif
	if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		int err = errno;
		close(sfd);
		errno = err;
		return -1;
	}
	(void)chmod(sock_path, 0666);
	if (listen(sfd, 16) != 0) {
		int err = errno;
		close(sfd);
		(void)unlink(sock_path);
		errno = err;
		return -1;
	}
	return sfd;
}

static int
ann_settingsd_serve_fd(struct ann_daemon_ctx *ctx, int sfd)
{
	while (ctx->stop_flag == NULL || !(*ctx->stop_flag)) {
		int cfd = accept(sfd, NULL, NULL);
		if (cfd < 0) {
			if (errno == EINTR) {
				continue;
			}
			if (ctx->stop_flag != NULL && *ctx->stop_flag) {
				break;
			}
			usleep(50000);
			continue;
		}
		serve_client(ctx, cfd);
		close(cfd);
	}
	return 0;
}

#ifndef ANN_SETTINGSD_NO_MAIN

static volatile sig_atomic_t g_stop_requested;

static void
on_signal(int sig)
{
	(void)sig;
	g_stop_requested = 1;
}

static int
cli_print_usage(void)
{
	fprintf(stderr,
	    "usage: annibale-settingsd [--daemon | apply-boot | dump | status | bootargs | "
	    "export-diag [path] | sync-app [--force] | get <key> | set <key> <val> | "
	    "reset-group <group> | reset-all]\n");
	return 2;
}

static void *
builtin_app_sync_thread(void *arg)
{
	(void)arg;
	struct ann_builtin_app_cfg cfg;
	struct ann_builtin_app_result res;
	ann_builtin_app_cfg_init(&cfg);
	cfg.stop_flag = &g_stop_requested;
	enum ann_builtin_app_status st = ann_builtin_app_sync(&cfg, &res);
	fprintf(stderr, "annibale-settingsd: builtin-app status=%s attempts=%u rc=%d sha=%.12s\n",
	    ann_builtin_app_status_name(st), res.attempts, res.last_rc, res.ipa_sha256);
	return NULL;
}

int
main(int argc, char **argv)
{
	struct ann_daemon_ctx ctx;
	ann_daemon_ctx_init(&ctx);
	ctx.stop_flag = &g_stop_requested;

	const char *cmd = (argc >= 2) ? argv[1] : "--daemon";

	if (strcmp(cmd, "--daemon") == 0) {
		signal(SIGPIPE, SIG_IGN);
		signal(SIGTERM, on_signal);
		signal(SIGINT, on_signal);

		(void)ann_settingsd_load_and_apply_boot(&ctx);
		fprintf(stderr, "annibale-settingsd: boot-apply ok=%u skipped=%u err=%u\n",
		    ctx.last_boot.applied_ok, ctx.last_boot.applied_skipped, ctx.last_boot.applied_err);

		int sfd = ann_settingsd_bind_socket(ctx.sock_path);
		if (sfd < 0) {
			fprintf(stderr, "annibale-settingsd: bind(%s) failed errno=%d\n", ctx.sock_path, errno);
			return 1;
		}
		fprintf(stderr, "annibale-settingsd: listening on %s\n", ctx.sock_path);
		pthread_t sync_tid;
		bool sync_started = (pthread_create(&sync_tid, NULL, builtin_app_sync_thread, NULL) == 0);
		(void)ann_settingsd_serve_fd(&ctx, sfd);
		g_stop_requested = 1;
		if (sync_started) {
			(void)pthread_join(sync_tid, NULL);
		}
		close(sfd);
		(void)unlink(ctx.sock_path);
		return 0;
	}

	if (strcmp(cmd, "apply-boot") == 0) {
		(void)ann_settingsd_load_and_apply_boot(&ctx);
		printf("applied_ok=%u applied_skipped=%u applied_err=%u\n",
		    ctx.last_boot.applied_ok, ctx.last_boot.applied_skipped, ctx.last_boot.applied_err);
		return 0;
	}

	(void)ann_settings_load_plist(ctx.plist_path, &ctx.state);
	char resp[8192];

	if (strcmp(cmd, "dump") == 0) {
		ann_settingsd_handle_request(&ctx, "GET_ALL", resp, sizeof(resp));
		fputs(resp, stdout);
		return 0;
	}
	if (strcmp(cmd, "status") == 0) {
		ann_settingsd_handle_request(&ctx, "STATUS", resp, sizeof(resp));
		fputs(resp, stdout);
		return 0;
	}
	if (strcmp(cmd, "bootargs") == 0) {
		char bootargs[ANN_BOOTARGS_MAX_LEN + 1];
		if (ann_settings_build_bootargs(&ctx.state, bootargs, sizeof(bootargs)) < 0) {
			return 1;
		}
		printf("%s\n", bootargs);
		return 0;
	}
	if (strcmp(cmd, "get") == 0 && argc == 3) {
		const struct ann_setting_desc *d = ann_settings_find(argv[2]);
		if (d == NULL) {
			fprintf(stderr, "unknown key: %s\n", argv[2]);
			return 1;
		}
		printf("%s=%d\n", d->key, ctx.state.values[d->id]);
		return 0;
	}
	if (strcmp(cmd, "set") == 0 && argc == 4) {
		char req[256];
		snprintf(req, sizeof(req), "SET %s %s", argv[2], argv[3]);
		ann_settingsd_handle_request(&ctx, req, resp, sizeof(resp));
		fputs(resp, stdout);
		return strncmp(resp, "OK", 2) == 0 ? 0 : 1;
	}
	if (strcmp(cmd, "reset-group") == 0 && argc == 3) {
		char req[128];
		snprintf(req, sizeof(req), "RESET_GROUP %s", argv[2]);
		ann_settingsd_handle_request(&ctx, req, resp, sizeof(resp));
		fputs(resp, stdout);
		return strncmp(resp, "OK", 2) == 0 ? 0 : 1;
	}
	if (strcmp(cmd, "reset-all") == 0) {
		ann_settingsd_handle_request(&ctx, "RESET_ALL", resp, sizeof(resp));
		fputs(resp, stdout);
		return strncmp(resp, "OK", 2) == 0 ? 0 : 1;
	}
	if (strcmp(cmd, "export-diag") == 0 && (argc == 2 || argc == 3)) {
		if (argc == 3) {
			if (!ann_diag_export_path_allowed(argv[2])) {
				fprintf(stderr, "invalid export path: %s\n", argv[2]);
				return 1;
			}
			snprintf(ctx.diag_export_path, sizeof(ctx.diag_export_path), "%s", argv[2]);
		}
		ann_settingsd_handle_request(&ctx, "EXPORT_DIAG", resp, sizeof(resp));
		fputs(resp, stdout);
		return strncmp(resp, "OK", 2) == 0 ? 0 : 1;
	}
	if (strcmp(cmd, "sync-app") == 0 && (argc == 2 || (argc == 3 && strcmp(argv[2], "--force") == 0))) {
		struct ann_builtin_app_cfg cfg;
		struct ann_builtin_app_result res;
		ann_builtin_app_cfg_init(&cfg);
		cfg.initial_delay_ms = 0;
		cfg.max_attempts = 1;
		cfg.force = (argc == 3);
		enum ann_builtin_app_status st = ann_builtin_app_sync(&cfg, &res);
		printf("status=%s attempts=%u rc=%d sha=%s\n",
		    ann_builtin_app_status_name(st), res.attempts, res.last_rc, res.ipa_sha256);
		return (st == ANN_BUILTIN_INSTALLED || st == ANN_BUILTIN_UP_TO_DATE) ? 0 : 1;
	}
	return cli_print_usage();
}

#endif /* !ANN_SETTINGSD_NO_MAIN */
