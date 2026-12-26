/*
 * annibale_diag_export.c - Sanitized diagnostic report collector and atomic
 * exporter for annibale-settingsd (UX-15).
 */
#include "annibale_diag_export.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "annibale_diag_sanitize.inc"

/* --- Export Path Safety --- */

bool
ann_diag_export_path_allowed(const char *path)
{
	if (path == NULL || path[0] != '/') {
		return false;
	}
	size_t len = strlen(path);
	if (len < 6 || len >= 480) {
		return false;
	}
	if (strstr(path, "/../") != NULL || strcmp(path + len - 3, "/..") == 0) {
		return false;
	}
	static const char *const prefixes[] = {
		"/private/var/annibale-settings/",
		"/private/var/tmp/",
		"/tmp/",
		"/var/folders/",
		"/private/var/folders/",
	};
	for (size_t k = 0; k < sizeof(prefixes) / sizeof(prefixes[0]); k++) {
		size_t plen = strlen(prefixes[k]);
		if (strncmp(path, prefixes[k], plen) == 0 && len > plen) {
			return true;
		}
	}
	return false;
}

/* --- Report Builder --- */

struct report_buf {
	char *data;
	size_t cap;
	size_t len;
	bool truncated;
};

static void
rb_append(struct report_buf *rb, const char *s, size_t n)
{
	if (rb->len + 1 >= rb->cap) {
		if (n > 0) {
			rb->truncated = true;
		}
		return;
	}
	size_t avail = rb->cap - 1 - rb->len;
	if (n > avail) {
		n = avail;
		rb->truncated = true;
	}
	if (n > 0) {
		memcpy(rb->data + rb->len, s, n);
		rb->len += n;
	}
	rb->data[rb->len] = '\0';
}

static void
rb_printf(struct report_buf *rb, const char *fmt, ...)
{
	if (rb->len + 1 >= rb->cap) {
		rb->truncated = true;
		return;
	}
	va_list ap;
	va_start(ap, fmt);
	size_t avail = rb->cap - rb->len;
	int n = vsnprintf(rb->data + rb->len, avail, fmt, ap);
	va_end(ap);
	if (n < 0) {
		return;
	}
	if ((size_t)n >= avail) {
		rb->len = rb->cap - 1;
		rb->truncated = true;
	} else {
		rb->len += (size_t)n;
	}
}

static void
rb_append_sanitized(struct report_buf *rb, const char *raw, size_t raw_len,
    struct ann_diag_redact_stats *stats)
{
	size_t tmp_cap = raw_len * 2u + 2048u;
	if (tmp_cap > ANN_DIAG_MAX_OUTPUT_BYTES) {
		tmp_cap = ANN_DIAG_MAX_OUTPUT_BYTES;
	}
	char *clean = (char *)malloc(tmp_cap);
	if (clean == NULL) {
		rb_printf(rb, "(out of memory)\n");
		return;
	}
	size_t n = ann_diag_sanitize_text(raw, raw_len, clean, tmp_cap, stats);
	if (n + 1 >= tmp_cap && raw_len > 0) {
		rb->truncated = true;
	}
	rb_append(rb, clean, n);
	free(clean);
}

static int
read_file_tail(const char *path, size_t max_bytes, char **out_buf, size_t *out_len, bool *was_trimmed)
{
	*out_buf = NULL;
	*out_len = 0;
	*was_trimmed = false;
	if (path == NULL || path[0] == '\0') {
		return ENOENT;
	}
	int fd = open(path, O_RDONLY | O_NOFOLLOW);
	if (fd < 0) {
		return errno;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		int e = errno ? errno : EINVAL;
		close(fd);
		return e;
	}
	off_t fsz = st.st_size;
	if (fsz <= 0) {
		close(fd);
		return 0;
	}
	size_t to_read = (size_t)fsz;
	if (to_read > max_bytes) {
		if (lseek(fd, fsz - (off_t)max_bytes, SEEK_SET) < 0) {
			int e = errno;
			close(fd);
			return e;
		}
		to_read = max_bytes;
		*was_trimmed = true;
	}
	char *buf = (char *)malloc(to_read + 1u);
	if (buf == NULL) {
		close(fd);
		return ENOMEM;
	}
	size_t got = 0;
	while (got < to_read) {
		ssize_t r = read(fd, buf + got, to_read - got);
		if (r < 0) {
			if (errno == EINTR) {
				continue;
			}
			int e = errno;
			free(buf);
			close(fd);
			return e;
		}
		if (r == 0) {
			break;
		}
		got += (size_t)r;
	}
	close(fd);
	buf[got] = '\0';
	*out_buf = buf;
	*out_len = got;
	return 0;
}

struct crash_entry {
	char name[128];
	int64_t mtime;
	int64_t size;
};

static int
cmp_crash_desc(const void *a, const void *b)
{
	const struct crash_entry *ca = (const struct crash_entry *)a;
	const struct crash_entry *cb = (const struct crash_entry *)b;
	if (ca->mtime != cb->mtime) {
		return (cb->mtime > ca->mtime) ? 1 : -1;
	}
	return strcmp(ca->name, cb->name);
}

static void
collect_crash_dir(const char *dir_path, struct crash_entry *items, size_t *count, size_t cap)
{
	if (dir_path == NULL || dir_path[0] == '\0' || cap == 0) {
		return;
	}
	DIR *d = opendir(dir_path);
	if (d == NULL) {
		return;
	}
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		if (ent->d_name[0] == '.') {
			continue;
		}
		char full[512];
		int n = snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
		if (n <= 0 || (size_t)n >= sizeof(full)) {
			continue;
		}
		struct stat st;
		if (lstat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
			continue;
		}
		int64_t mtime = (int64_t)st.st_mtime;
		size_t slot = *count;
		if (slot >= cap) {
			/* Keep the newest cap entries regardless of readdir() order. */
			size_t oldest = 0;
			for (size_t k = 1; k < cap; k++) {
				if (items[k].mtime < items[oldest].mtime) {
					oldest = k;
				}
			}
			if (mtime <= items[oldest].mtime) {
				continue;
			}
			slot = oldest;
		} else {
			(*count)++;
		}
		snprintf(items[slot].name, sizeof(items[slot].name), "%s", ent->d_name);
		items[slot].mtime = mtime;
		items[slot].size = (int64_t)st.st_size;
	}
	closedir(d);
}

static void
format_utc_time(int64_t epoch, char *buf, size_t cap)
{
	time_t t = (time_t)epoch;
	struct tm tm_utc;
	memset(&tm_utc, 0, sizeof(tm_utc));
	if (gmtime_r(&t, &tm_utc) != NULL) {
		strftime(buf, cap, "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
	} else {
		snprintf(buf, cap, "1970-01-01T00:00:00Z");
	}
}

static int
write_file_atomic_safe(const char *out_path, const char *data, size_t len)
{
	struct stat dst_st;
	if (lstat(out_path, &dst_st) == 0) {
		if (S_ISLNK(dst_st.st_mode)) {
			return ELOOP;
		}
		if (!S_ISREG(dst_st.st_mode)) {
			return EISDIR;
		}
	}

	const char *slash = strrchr(out_path, '/');
	if (slash != NULL && slash > out_path) {
		char dir[512];
		size_t dlen = (size_t)(slash - out_path);
		if (dlen < sizeof(dir)) {
			memcpy(dir, out_path, dlen);
			dir[dlen] = '\0';
			(void)mkdir(dir, 0755);
		}
	}

	char tmp_path[560];
	snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld", out_path, (long)getpid());
	(void)unlink(tmp_path);

	int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
	if (fd < 0) {
		return errno;
	}
	size_t off = 0;
	int err = 0;
	while (off < len) {
		ssize_t w = write(fd, data + off, len - off);
		if (w < 0) {
			if (errno == EINTR) {
				continue;
			}
			err = errno;
			break;
		}
		off += (size_t)w;
	}
	if (err == 0 && fsync(fd) != 0) {
		err = errno;
	}
	if (close(fd) != 0 && err == 0) {
		err = errno;
	}
	if (err == 0) {
		(void)chmod(tmp_path, 0644);
		if (rename(tmp_path, out_path) != 0) {
			err = errno;
		}
	}
	if (err != 0) {
		(void)unlink(tmp_path);
	}
	return err;
}

static const char *const k_diag_str_sysctls[] = {
	"kern.osversion",
	"kern.version",
	"hw.machine",
	"hw.model",
	"kern.bootargs",
	"kern.annibale.gpu_fault",
	"kern.annibale.charger_state",
	"kern.annibale.bl_nits_cap",
	"kern.annibale.tsens_diag",
	"kern.annibale.thermal_sources",
	"kern.annibale.soc_sleep",
	"kern.annibale.subsystem_sleep",
	"kern.annibale.sys_sleep",
	"kern.annibale.llcc",
	"kern.annibale.fb_island_rect",
	"kern.apfs_wstats",
};

static const char *const k_diag_int_sysctls[] = {
	"kern.annibale.battery_present",
	"kern.annibale.battery_soc",
	"kern.annibale.battery_voltage_mv",
	"kern.annibale.battery_current_ma",
	"kern.annibale.battery_temperature_c",
	"kern.annibale.battery_charger_present",
	"kern.annibale.battery_charging",
	"kern.annibale.battery_cycles",
	"kern.annibale.battery_only",
	"kern.annibale.fb_overlay",
	"kern.annibale.fb_island",
	"kern.annibale.fb_still",
	"kern.annibale.fb_frameinfo",
	"kern.annibale.ufs_native",
	"kern.annibale.bt_ready",
	"kern.annibale.wifi_powersave",
	"kern.annibale.wifi_card_sleep",
	"kern.annibale.cpufreq_park",
	"kern.annibale.adreno8_governor",
	"kern.annibale.ddr_sleep_mode",
};

int
ann_diag_export_to_file(const char *out_path,
    const struct ann_settings_state *state,
    const struct ann_diag_ops *ops,
    struct ann_diag_result *out_res)
{
	if (out_path == NULL || state == NULL || !ann_diag_export_path_allowed(out_path)) {
		return EINVAL;
	}

	char *buf = (char *)malloc(ANN_DIAG_MAX_OUTPUT_BYTES);
	if (buf == NULL) {
		return ENOMEM;
	}
	buf[0] = '\0';

	const size_t footer_reserve = 512u;
	struct report_buf rb = {
		.data = buf,
		.cap = ANN_DIAG_MAX_OUTPUT_BYTES - footer_reserve,
		.len = 0,
		.truncated = false,
	};
	struct ann_diag_redact_stats stats;
	memset(&stats, 0, sizeof(stats));

	int64_t now_sec = (ops != NULL && ops->now_epoch_sec != NULL)
	    ? ops->now_epoch_sec(ops->opaque) : (int64_t)time(NULL);
	char ts[32];
	format_utc_time(now_sec, ts, sizeof(ts));

	rb_printf(&rb,
	    "=== HackiOS Sanitized Diagnostic Report ===\n"
	    "format_version=1\n"
	    "generated_utc=%s\n"
	    "privacy_policy=redacted_serial_imei_mac_ip_ssid_tokens_paths\n\n",
	    ts);

	/* [settings] */
	rb_printf(&rb, "[settings]\n");
	struct ann_island_rect island;
	char rect_str[64];
	ann_settings_get_island(state, &island);
	(void)ann_island_format_rect(&island, rect_str, sizeof(rect_str));
	struct ann_fod_config fod;
	ann_settings_get_fod(state, &fod);
	char staged_ba[ANN_BOOTARGS_MAX_LEN + 1];
	if (ann_settings_build_bootargs(state, staged_ba, sizeof(staged_ba)) < 0) {
		staged_ba[0] = '\0';
	}
	rb_printf(&rb, "catalog_count=%zu\n", ann_settings_count());
	rb_printf(&rb, "island=%d %s\n", island.enabled, rect_str);
	rb_printf(&rb, "fod_packed=0x%llx style=%u scale=%u opacity=%u color=%u\n",
	    (unsigned long long)ann_fod_pack(&fod),
	    fod.style, fod.scale_pct, fod.opacity_pct, fod.color_preset);
	rb_printf(&rb, "staged_nvram_bootargs=%s\n", staged_ba[0] ? staged_ba : "(default)");
	uint32_t non_default = 0;
	for (size_t i = 0; i < ANN_SET_COUNT; i++) {
		const struct ann_setting_desc *d = ann_settings_desc((enum ann_setting_id)i);
		if (d != NULL && state->values[i] != d->default_val) {
			rb_printf(&rb, "override.%s=%d (default=%d)\n",
			    d->key, state->values[i], d->default_val);
			non_default++;
		}
	}
	rb_printf(&rb, "override_count=%u\n\n", non_default);

	/* [sysctls] */
	rb_printf(&rb, "[sysctls]\n");
	uint32_t skipped_sysctls = 0;
	char sval[4096];
	for (size_t k = 0; k < sizeof(k_diag_str_sysctls) / sizeof(k_diag_str_sysctls[0]); k++) {
		if (ops == NULL || ops->sysctl_get_str == NULL) {
			skipped_sysctls++;
			continue;
		}
		sval[0] = '\0';
		if (ops->sysctl_get_str(ops->opaque, k_diag_str_sysctls[k], sval, sizeof(sval)) == 0) {
			size_t slen = strlen(sval);
			while (slen > 0 && (sval[slen - 1] == '\n' || sval[slen - 1] == '\r')) {
				sval[--slen] = '\0';
			}
			rb_printf(&rb, "%s=", k_diag_str_sysctls[k]);
			rb_append_sanitized(&rb, sval, slen, &stats);
			rb_printf(&rb, "\n");
		} else {
			skipped_sysctls++;
		}
	}
	for (size_t k = 0; k < sizeof(k_diag_int_sysctls) / sizeof(k_diag_int_sysctls[0]); k++) {
		int32_t v = 0;
		if (ops != NULL && ops->sysctl_get_int != NULL &&
		    ops->sysctl_get_int(ops->opaque, k_diag_int_sysctls[k], &v) == 0) {
			rb_printf(&rb, "%s=%d\n", k_diag_int_sysctls[k], v);
		} else {
			skipped_sysctls++;
		}
	}
	rb_printf(&rb, "sysctls_unavailable=%u\n\n", skipped_sysctls);

	/* [panic_log] */
	rb_printf(&rb, "[panic_log]\n");
	const char *panic_path = (ops != NULL && ops->panic_log_path != NULL)
	    ? ops->panic_log_path : ANN_DIAG_PANIC_LOG_DEFAULT;
	char *panic_raw = NULL;
	size_t panic_len = 0;
	bool panic_trimmed = false;
	int prc = read_file_tail(panic_path, ANN_DIAG_PANIC_TAIL_MAX, &panic_raw, &panic_len, &panic_trimmed);
	if (prc == 0 && panic_raw != NULL && panic_len > 0) {
		if (panic_trimmed) {
			rb_printf(&rb, "...(truncated to last %u bytes)...\n", (unsigned)ANN_DIAG_PANIC_TAIL_MAX);
		}
		rb_append_sanitized(&rb, panic_raw, panic_len, &stats);
		if (rb.len > 0 && rb.data[rb.len - 1] != '\n') {
			rb_printf(&rb, "\n");
		}
	} else {
		rb_printf(&rb, "(none)\n");
	}
	free(panic_raw);
	rb_printf(&rb, "\n");

	/* [kernel_msgbuf] */
	rb_printf(&rb, "[kernel_msgbuf]\n");
	if (ops != NULL && ops->read_kmsgbuf != NULL) {
		size_t kcap = 64u * 1024u;
		char *kraw = (char *)malloc(kcap);
		if (kraw != NULL) {
			size_t klen = 0;
			if (ops->read_kmsgbuf(ops->opaque, kraw, kcap, &klen) == 0 && klen > 0) {
				const char *slice = kraw;
				size_t slen = klen;
				if (slen > ANN_DIAG_KMSGBUF_TAIL_MAX) {
					slice = kraw + (slen - ANN_DIAG_KMSGBUF_TAIL_MAX);
					slen = ANN_DIAG_KMSGBUF_TAIL_MAX;
					rb_printf(&rb, "...(truncated to last %u bytes)...\n",
					    (unsigned)ANN_DIAG_KMSGBUF_TAIL_MAX);
				}
				rb_append_sanitized(&rb, slice, slen, &stats);
				if (rb.len > 0 && rb.data[rb.len - 1] != '\n') {
					rb_printf(&rb, "\n");
				}
			} else {
				rb_printf(&rb, "(unavailable)\n");
			}
			free(kraw);
		}
	} else {
		rb_printf(&rb, "(unavailable)\n");
	}
	rb_printf(&rb, "\n");

	/* [crash_reports] (newest filenames, sizes & timestamps only — never raw .ips bodies) */
	rb_printf(&rb, "[crash_reports]\n");
	struct crash_entry crashes[ANN_DIAG_CRASH_LIST_MAX];
	size_t crash_count = 0;
	const char *mob_dir = (ops != NULL && ops->crash_dir_mobile != NULL)
	    ? ops->crash_dir_mobile : ANN_DIAG_CRASH_DIR_MOBILE;
	const char *root_dir = (ops != NULL && ops->crash_dir_root != NULL)
	    ? ops->crash_dir_root : ANN_DIAG_CRASH_DIR_ROOT;
	collect_crash_dir(mob_dir, crashes, &crash_count, ANN_DIAG_CRASH_LIST_MAX);
	collect_crash_dir(root_dir, crashes, &crash_count, ANN_DIAG_CRASH_LIST_MAX);
	if (crash_count == 0) {
		rb_printf(&rb, "(none)\n");
	} else {
		qsort(crashes, crash_count, sizeof(crashes[0]), cmp_crash_desc);
		for (size_t i = 0; i < crash_count; i++) {
			char cts[32];
			format_utc_time(crashes[i].mtime, cts, sizeof(cts));
			rb_printf(&rb, "%s %lldB ", cts, (long long)crashes[i].size);
			rb_append_sanitized(&rb, crashes[i].name, strlen(crashes[i].name), &stats);
			rb_printf(&rb, "\n");
		}
	}
	rb_printf(&rb, "\n");

	rb.cap = ANN_DIAG_MAX_OUTPUT_BYTES;
	rb_printf(&rb,
	    "[redaction_summary]\n"
	    "total=%u mac=%u ip=%u kv_secret=%u path=%u telecom_id=%u cred_url=%u truncated=%d\n",
	    stats.total, stats.mac_count, stats.ip_count, stats.kv_secret_count,
	    stats.path_count, stats.telecom_id_count, stats.cred_url_count,
	    rb.truncated ? 1 : 0);

	int wrc = write_file_atomic_safe(out_path, rb.data, rb.len);
	if (wrc == 0 && out_res != NULL) {
		out_res->bytes_written = rb.len;
		out_res->truncated = rb.truncated;
		out_res->stats = stats;
	}
	free(buf);
	return wrc;
}
