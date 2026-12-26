/*
 * annibale_builtin_app.h - First-boot & firmware-upgrade auto-installer for the
 * bundled AnnibaleControl.ipa staged in root.apfs (/annibale/share/AnnibaleControl.ipa).
 *
 * Tracks the SHA-256 digest of the installed firmware IPA in a root-owned marker
 * file (/private/var/annibale-settings/control-app.sha256):
 *   - First boot after flashing (no marker): installs via trollstorehelper and writes marker.
 *   - Newer firmware flashed (SHA-256 changed): upgrades via trollstorehelper and updates marker.
 *   - Same firmware version (marker matches): skips cleanly, respecting user uninstall.
 */
#ifndef ANNIBALE_BUILTIN_APP_H
#define ANNIBALE_BUILTIN_APP_H

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ANN_BUILTIN_CONTROL_IPA_DEFAULT    "/annibale/share/AnnibaleControl.ipa"
#define ANN_BUILTIN_CONTROL_MARKER_DEFAULT "/private/var/annibale-settings/control-app.sha256"
#define ANN_BUILTIN_HELPER_DEFAULT         "/annibale/bin/trollstorehelper"
#define ANN_BUILTIN_READY_DIR_DEFAULT      "/private/var/containers/Bundle/Application"

#define ANN_SHA256_HEX_LEN                 64u

enum ann_builtin_app_status {
	ANN_BUILTIN_INSTALLED = 0,
	ANN_BUILTIN_UP_TO_DATE = 1,
	ANN_BUILTIN_NO_IPA = 2,
	ANN_BUILTIN_NO_HELPER = 3,
	ANN_BUILTIN_FAILED = 4,
	ANN_BUILTIN_STOPPED = 5,
};

struct ann_builtin_app_cfg {
	const char *ipa_path;
	const char *marker_path;
	const char *helper_path;
	const char *ready_dir;
	uint32_t max_attempts;
	uint32_t initial_delay_ms;
	uint32_t retry_delay_ms;
	bool force;
	volatile sig_atomic_t *stop_flag;
	int (*install_fn)(void *opaque, const char *helper_path, const char *ipa_path);
	void (*sleep_ms_fn)(void *opaque, uint32_t ms);
	void *opaque;
};

struct ann_builtin_app_result {
	enum ann_builtin_app_status status;
	uint32_t attempts;
	int last_rc;
	char ipa_sha256[ANN_SHA256_HEX_LEN + 1];
};

/* Populate cfg with safe device defaults. */
void ann_builtin_app_cfg_init(struct ann_builtin_app_cfg *cfg);

/* Compute lowercase 64-hex SHA-256 digest of a regular file. Returns 0 or errno. */
int ann_sha256_file_hex(const char *path, char out_hex[ANN_SHA256_HEX_LEN + 1]);

/* Synchronize the bundled IPA against its SHA-256 marker. */
enum ann_builtin_app_status ann_builtin_app_sync(
    const struct ann_builtin_app_cfg *cfg,
    struct ann_builtin_app_result *out_res);

const char *ann_builtin_app_status_name(enum ann_builtin_app_status st);

#ifdef __cplusplus
}
#endif

#endif /* ANNIBALE_BUILTIN_APP_H */
