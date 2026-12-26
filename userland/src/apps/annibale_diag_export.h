/*
 * annibale_diag_export.h - Sanitized diagnostic report builder & privacy scrubber
 * for annibale-settingsd and AnnibaleControl.app (UX-15).
 *
 * Strips device identifiers (serials, IMEI/IMSI/ICCID, UDID/ECID), wireless
 * identifiers (SSID/BSSID/MAC), IPv4/IPv6 addresses, credentials/tokens, and
 * personal filesystem paths before writing an atomic 0644 report readable by
 * the UIKit control app.
 */
#ifndef ANNIBALE_DIAG_EXPORT_H
#define ANNIBALE_DIAG_EXPORT_H

#include "annibale_settings_core.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Root-owned directory prevents non-root symlink planting while remaining 0644-readable by mobile. */
#define ANN_DIAG_EXPORT_PATH_DEFAULT    "/private/var/annibale-settings/diagnostic-latest.txt"
#define ANN_DIAG_PANIC_LOG_DEFAULT      "/private/var/db/panic.log"
#define ANN_DIAG_CRASH_DIR_MOBILE       "/private/var/mobile/Library/Logs/CrashReporter"
#define ANN_DIAG_CRASH_DIR_ROOT         "/private/var/root/Library/Logs/CrashReporter"

#define ANN_DIAG_MAX_OUTPUT_BYTES       (128u * 1024u)
#define ANN_DIAG_PANIC_TAIL_MAX         (12u * 1024u)
#define ANN_DIAG_KMSGBUF_TAIL_MAX       (24u * 1024u)
#define ANN_DIAG_CRASH_LIST_MAX         24u

struct ann_diag_redact_stats {
	uint32_t mac_count;
	uint32_t ip_count;
	uint32_t kv_secret_count;
	uint32_t path_count;
	uint32_t telecom_id_count;
	uint32_t cred_url_count;
	uint32_t total;
};

struct ann_diag_ops {
	int (*sysctl_get_int)(void *opaque, const char *name, int32_t *out_val);
	int (*sysctl_get_str)(void *opaque, const char *name, char *buf, size_t cap);
	int (*read_kmsgbuf)(void *opaque, char *buf, size_t cap, size_t *out_len);
	int64_t (*now_epoch_sec)(void *opaque);
	const char *panic_log_path;
	const char *crash_dir_mobile;
	const char *crash_dir_root;
	void *opaque;
};

struct ann_diag_result {
	size_t bytes_written;
	bool truncated;
	struct ann_diag_redact_stats stats;
};

/*
 * Sanitize raw diagnostic text into out[0..out_cap-1] (always NUL-terminated when out_cap > 0).
 * Returns the number of bytes written (excluding NUL). Accumulates redaction counters into stats
 * if non-NULL.
 */
size_t ann_diag_sanitize_text(const char *in, size_t in_len,
    char *out, size_t out_cap, struct ann_diag_redact_stats *stats);

/*
 * Validate an output path for diagnostic export: must be absolute, contain no ".." segments,
 * reside under an approved prefix (/private/var/annibale-settings/, /private/var/tmp/, or /tmp/),
 * and not point to a symlink.
 */
bool ann_diag_export_path_allowed(const char *path);

/*
 * Collect settings, curated sysctls, panic log tail, kernel message buffer tail, and recent
 * crash report filenames; sanitize every dynamic value; and atomically write to out_path.
 * Returns 0 on success or an errno code on failure.
 */
int ann_diag_export_to_file(const char *out_path,
    const struct ann_settings_state *state,
    const struct ann_diag_ops *ops,
    struct ann_diag_result *out_res);

#ifdef __cplusplus
}
#endif

#endif /* ANNIBALE_DIAG_EXPORT_H */
