#!/usr/bin/env python3
"""Host ASan+UBSan tests for annibale_builtin_app.{h,c} (boot-time auto-install
and SHA-256 upgrade/uninstall-preservation state machine for AnnibaleControl.ipa).
"""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
APPS = ROOT / "userland/src/apps"
BUILTIN_C = APPS / "annibale_builtin_app.c"

HARNESS_C = r'''
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "annibale_builtin_app.h"

struct mock_state {
	int fail_first_n;
	int calls;
	int sleeps;
	uint32_t slept_ms;
	char last_helper[256];
	char last_ipa[256];
	volatile sig_atomic_t *trigger_stop_on_sleep;
};

static int
mock_install(void *opaque, const char *helper_path, const char *ipa_path)
{
	struct mock_state *m = (struct mock_state *)opaque;
	m->calls++;
	snprintf(m->last_helper, sizeof(m->last_helper), "%s", helper_path);
	snprintf(m->last_ipa, sizeof(m->last_ipa), "%s", ipa_path);
	if (m->calls <= m->fail_first_n) {
		return 170;
	}
	return 0;
}

static void
mock_sleep(void *opaque, uint32_t ms)
{
	struct mock_state *m = (struct mock_state *)opaque;
	m->sleeps++;
	m->slept_ms += ms;
	if (m->trigger_stop_on_sleep != NULL) {
		*m->trigger_stop_on_sleep = 1;
	}
}

static void
write_bytes(const char *path, const char *data)
{
	FILE *f = fopen(path, "wb");
	assert(f != NULL);
	size_t n = strlen(data);
	assert(fwrite(data, 1, n, f) == n);
	fclose(f);
}

static void
read_trimmed(const char *path, char *buf, size_t cap)
{
	FILE *f = fopen(path, "rb");
	assert(f != NULL);
	size_t r = fread(buf, 1, cap - 1, f);
	fclose(f);
	buf[r] = '\0';
	while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == '\r')) {
		buf[--r] = '\0';
	}
}

static void
test_sha256_vectors(const char *dir)
{
	char p[512], hex[ANN_SHA256_HEX_LEN + 1];

	snprintf(p, sizeof(p), "%s/empty.bin", dir);
	write_bytes(p, "");
	assert(ann_sha256_file_hex(p, hex) == 0);
	assert(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);

	snprintf(p, sizeof(p), "%s/abc.bin", dir);
	write_bytes(p, "abc");
	assert(ann_sha256_file_hex(p, hex) == 0);
	assert(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);

	/* Multi-block input (> 64 bytes) */
	snprintf(p, sizeof(p), "%s/long.bin", dir);
	write_bytes(p, "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq");
	assert(ann_sha256_file_hex(p, hex) == 0);
	assert(strcmp(hex, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1") == 0);
	printf("  [PASS] pure-C11 FIPS 180-4 SHA-256 test vectors\n");
}

static void
test_lifecycle_states(const char *dir)
{
	char ipa[512], marker[512], ready[512], missing_ready[512];
	snprintf(ipa, sizeof(ipa), "%s/AnnibaleControl.ipa", dir);
	snprintf(marker, sizeof(marker), "%s/state/control-app.sha256", dir);
	snprintf(ready, sizeof(ready), "%s/BundleApp", dir);
	snprintf(missing_ready, sizeof(missing_ready), "%s/NotReadyYet", dir);
	assert(mkdir(ready, 0755) == 0);

	struct mock_state m;
	struct ann_builtin_app_cfg cfg;
	struct ann_builtin_app_result res;

	/* 1. Missing IPA -> NO_IPA, zero installs */
	memset(&m, 0, sizeof(m));
	ann_builtin_app_cfg_init(&cfg);
	cfg.ipa_path = ipa;
	cfg.marker_path = marker;
	cfg.helper_path = "/annibale/bin/trollstorehelper";
	cfg.ready_dir = ready;
	cfg.initial_delay_ms = 0;
	cfg.retry_delay_ms = 100;
	cfg.max_attempts = 4;
	cfg.install_fn = mock_install;
	cfg.sleep_ms_fn = mock_sleep;
	cfg.opaque = &m;
	assert(ann_builtin_app_sync(&cfg, &res) == ANN_BUILTIN_NO_IPA);
	assert(m.calls == 0);

	/* 2. First boot after flashing: transient failures on attempts 1..2, succeeds on 3 */
	write_bytes(ipa, "FIRMWARE_V1_CONTROL_IPA_PAYLOAD");
	memset(&m, 0, sizeof(m));
	m.fail_first_n = 2;
	assert(ann_builtin_app_sync(&cfg, &res) == ANN_BUILTIN_INSTALLED);
	assert(m.calls == 3 && res.attempts == 3 && res.last_rc == 0);
	assert(m.sleeps == 2 && m.slept_ms == 300); /* 100*1 + 100*2 */
	char saved1[128];
	read_trimmed(marker, saved1, sizeof(saved1));
	assert(strcmp(saved1, res.ipa_sha256) == 0);

	/* 3. Subsequent boot on same firmware (even if user uninstalled app): UP_TO_DATE, 0 calls */
	memset(&m, 0, sizeof(m));
	assert(ann_builtin_app_sync(&cfg, &res) == ANN_BUILTIN_UP_TO_DATE);
	assert(m.calls == 0 && m.sleeps == 0);

	/* 4. Explicit --force reinstalls even when SHA matches */
	memset(&m, 0, sizeof(m));
	cfg.force = true;
	assert(ann_builtin_app_sync(&cfg, &res) == ANN_BUILTIN_INSTALLED);
	assert(m.calls == 1);
	cfg.force = false;

	/* 5. Newer firmware flashed (SHA changes): upgrades & updates marker */
	write_bytes(ipa, "FIRMWARE_V2_CONTROL_IPA_WITH_NEW_ICON");
	memset(&m, 0, sizeof(m));
	assert(ann_builtin_app_sync(&cfg, &res) == ANN_BUILTIN_INSTALLED);
	assert(m.calls == 1);
	char saved2[128];
	read_trimmed(marker, saved2, sizeof(saved2));
	assert(strcmp(saved2, res.ipa_sha256) == 0);
	assert(strcmp(saved2, saved1) != 0);

	/* 6. Permanent helper failure must NOT overwrite marker so next boot retries */
	write_bytes(ipa, "FIRMWARE_V3_FAILING_INSTALL");
	memset(&m, 0, sizeof(m));
	m.fail_first_n = 99;
	cfg.max_attempts = 3;
	assert(ann_builtin_app_sync(&cfg, &res) == ANN_BUILTIN_FAILED);
	assert(m.calls == 3 && res.last_rc == 170);
	char saved_still[128];
	read_trimmed(marker, saved_still, sizeof(saved_still));
	assert(strcmp(saved_still, saved2) == 0);

	/* 7. stop_flag aborts wait immediately without invoking helper */
	volatile sig_atomic_t stop = 0;
	memset(&m, 0, sizeof(m));
	m.trigger_stop_on_sleep = &stop;
	cfg.stop_flag = &stop;
	cfg.initial_delay_ms = 500;
	assert(ann_builtin_app_sync(&cfg, &res) == ANN_BUILTIN_STOPPED);
	assert(m.calls == 0);
	cfg.stop_flag = NULL;
	cfg.initial_delay_ms = 0;

	/* 8. Symlink marker destination refused with ELOOP */
	char victim[512], sym_marker[512];
	snprintf(victim, sizeof(victim), "%s/victim.txt", dir);
	snprintf(sym_marker, sizeof(sym_marker), "%s/sym.sha256", dir);
	write_bytes(victim, "KEEP_ME");
	assert(symlink(victim, sym_marker) == 0);
	memset(&m, 0, sizeof(m));
	cfg.marker_path = sym_marker;
	cfg.max_attempts = 1;
	assert(ann_builtin_app_sync(&cfg, &res) == ANN_BUILTIN_FAILED);
	assert(res.last_rc == ELOOP);
	char check_victim[64];
	read_trimmed(victim, check_victim, sizeof(check_victim));
	assert(strcmp(check_victim, "KEEP_ME") == 0);

	/* 9. Real posix_spawn execution with synthetic helper script */
	char helper_sh[512], spawn_log[512], spawn_marker[512];
	snprintf(helper_sh, sizeof(helper_sh), "%s/fake-helper.sh", dir);
	snprintf(spawn_log, sizeof(spawn_log), "%s/spawn.log", dir);
	snprintf(spawn_marker, sizeof(spawn_marker), "%s/spawn.sha256", dir);
	FILE *sf = fopen(helper_sh, "wb");
	assert(sf != NULL);
	fprintf(sf, "#!/bin/sh\nprintf '%%s|%%s\\n' \"$1\" \"$2\" > \"%s\"\nexit 0\n", spawn_log);
	fclose(sf);
	assert(chmod(helper_sh, 0755) == 0);

	ann_builtin_app_cfg_init(&cfg);
	cfg.ipa_path = ipa;
	cfg.marker_path = spawn_marker;
	cfg.helper_path = helper_sh;
	cfg.ready_dir = ready;
	cfg.initial_delay_ms = 0;
	cfg.retry_delay_ms = 0;
	cfg.max_attempts = 1;
	assert(ann_builtin_app_sync(&cfg, &res) == ANN_BUILTIN_INSTALLED);
	char logged[1024];
	read_trimmed(spawn_log, logged, sizeof(logged));
	char expected_log[600];
	snprintf(expected_log, sizeof(expected_log), "install|%s", ipa);
	assert(strcmp(logged, expected_log) == 0);

	/* 10. Missing helper returns NO_HELPER */
	cfg.helper_path = "/nonexistent/trollstorehelper";
	cfg.force = true;
	assert(ann_builtin_app_sync(&cfg, &res) == ANN_BUILTIN_NO_HELPER);

	printf("  [PASS] first-boot install, uninstall respect, firmware upgrade, retry/fail, stop, ELOOP, posix_spawn\n");
}

int
main(int argc, char **argv)
{
	assert(argc == 2);
	test_sha256_vectors(argv[1]);
	test_lifecycle_states(argv[1]);
	return 0;
}
'''


def main() -> int:
    with tempfile.TemporaryDirectory(dir="/tmp", prefix="builtin-app-") as td:
        tmpdir = Path(td)
        harness = tmpdir / "harness.c"
        binary = tmpdir / "harness"
        harness.write_text(HARNESS_C)
        subprocess.run(
            ["clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
             "-fsanitize=address,undefined",
             f"-I{APPS}", str(BUILTIN_C), str(harness), "-o", str(binary)],
            check=True,
        )
        subprocess.run([str(binary), str(tmpdir)], check=True)
    print("PASS: all annibale_builtin_app ASan+UBSan tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
