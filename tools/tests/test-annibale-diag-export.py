#!/usr/bin/env python3
"""Host ASan+UBSan regression tests for annibale_diag_export.{h,c} and
annibale-settingsd EXPORT_DIAG RPC (UX-15).

Verifies:
  1. Privacy scrubber redacts MACs, IPv4s, IPv6s (including %zone), sensitive
     key=value / JSON fields (serial, IMEI, IMSI, ICCID, UDID, ECID, SSID with
     spaces, BSSID, password, token, cookie, authorization), URL credentials,
     personal host paths (/Users/..., /home/..., /Volumes/..., C:\\Users\\...),
     and bare 15-digit Luhn IMEIs / 20-digit ICCIDs.
  2. Preserves harmless telemetry (127.0.0.1, 0.0.0.0, ::1, version numbers
     26.6.2 / 12377.121.6, timestamps 12:34:56 / 123456789012345ns, C++ scopes
     MiniFramebuffer::setMatrix, non-sensitive keys like machine=arm64).
  3. Export path allowlist blocks traversal, arbitrary /etc paths, and existing
     destination symlinks (ELOOP).
  4. End-to-end ann_diag_export_to_file() and live AF_UNIX EXPORT_DIAG RPC:
     collects settings, curated sysctls, panic.log tail (> 12 KiB truncation),
     kmsgbuf tail, and CrashReporter filenames (never raw bodies); confirms
     zero raw synthetic secret tokens remain anywhere in the written 0644 file.
"""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
APPS = ROOT / "userland/src/apps"

CORE_C = APPS / "annibale_settings_core.c"
DIAG_C = APPS / "annibale_diag_export.c"

HARNESS_C = r'''
#define ANN_SETTINGSD_NO_DARWIN_IO 1
#define ANN_SETTINGSD_NO_MAIN 1

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "annibale_settings_core.h"
#include "annibale_diag_export.h"
#include "annibale_settingsd.c"

static void
assert_not_contains(const char *haystack, const char *needle)
{
	if (strstr(haystack, needle) != NULL) {
		fprintf(stderr, "PRIVACY LEAK: found forbidden token '%s' in sanitized output!\n", needle);
		abort();
	}
}

static void
test_sanitizer_adversarial(void)
{
	const char *sample =
	    "boot: Darwin Kernel Version 25.4.0 xnu-12377.121.6 machine=arm64 iOS 26.6.2\n"
	    "time=12:34:56 delta=123456789012345ns class=MiniFramebuffer::setMatrix\n"
	    "loopback=127.0.0.1 zero=0.0.0.0 v6lo=::1 ver=v1.2.3.4\n"
	    "wifi: assoc ssid=My Private Home WiFi, bssid=aa:bb:cc:dd:ee:ff ip=192.168.50.142\n"
	    "eth: lladdr 11-22-33-44-55-66 gateway 10.20.30.40 pub 8.8.4.4\n"
	    "v6: link fe80::1a2b:3c4d:5e6f:7a8b%en0 global 2001:0db8:85a3:0000:0000:8a2e:0370:7334\n"
	    "json: {\"imei\": \"356938035643809\", \"serial-number\": \"SN99887766XYZ\", \"udid\": \"00008130-0011223344556677\"}\n"
	    "modem: bare imei 490154203237518 and iccid 89860012345678901234 and imsi 460001234567890\n"
	    "http: https://alice:SuperSecret99@proxy.internal.example/api Authorization: Bearer tok_live_abc123XYZ\n"
	    "hdr: Cookie: session=deadbeef9988; token=ghp_fakeSecretToken42 x-auth-token: xt_999888\n"
	    "dotted: hw.serial=HW_SN_12345 wifi.ssid=My Dotted Net, device.imei=356938035643809 build-mac=ok\n"
	    "ioreg: \"IOPlatformSerialNumber\" = \"K90DERIV99\" \"IOPlatformUUID\" = \"11223344-5566-7788-99AA-BBCCDDEEFF00\"\n"
	    "dt: \"mlb-serial-number\" = <4d4c4258 31323334> \"unique-chip-id\" = <0100304e 4e410000>\n"
	    "dtmac: \"mac-address-wifi0\" = <02ab12cd 34ef> \"mac-address-bluetooth0\" = <02de56fa 78bc>\n"
	    "mg: UniqueDeviceID=00008150-001A2B3C4D5E6F70 UniqueChipID=0x001a2b3c4d5e6f70 SerialNumber=Q8R7T6V5W4 MLBSerialNumber=M9N8P7Q6R5S4T3V2W\n"
	    "paths: /Users/alice/Documents/keys.txt /home/bob/.ssh/id_ed25519 /Volumes/BackupNAS/dump.bin C:\\Users\\bob\\notes.txt\n"
	    "ctl: bad\x01\x02" "byte\r\n";

	char out[8192];
	struct ann_diag_redact_stats st;
	memset(&st, 0, sizeof(st));
	size_t n = ann_diag_sanitize_text(sample, strlen(sample), out, sizeof(out), &st);
	assert(n > 0 && n < sizeof(out));

	/* Zero raw secret leakage */
	assert_not_contains(out, "My Private Home WiFi");
	assert_not_contains(out, "aa:bb:cc:dd:ee:ff");
	assert_not_contains(out, "11-22-33-44-55-66");
	assert_not_contains(out, "192.168.50.142");
	assert_not_contains(out, "10.20.30.40");
	assert_not_contains(out, "8.8.4.4");
	assert_not_contains(out, "fe80::1a2b");
	assert_not_contains(out, "2001:0db8:85a3");
	assert_not_contains(out, "356938035643809");
	assert_not_contains(out, "SN99887766XYZ");
	assert_not_contains(out, "00008130-0011223344556677");
	assert_not_contains(out, "490154203237518");
	assert_not_contains(out, "89860012345678901234");
	assert_not_contains(out, "460001234567890");
	assert_not_contains(out, "alice:SuperSecret99");
	assert_not_contains(out, "tok_live_abc123XYZ");
	assert_not_contains(out, "deadbeef9988");
	assert_not_contains(out, "ghp_fakeSecretToken42");
	assert_not_contains(out, "xt_999888");
	assert_not_contains(out, "HW_SN_12345");
	assert_not_contains(out, "My Dotted Net");
	assert_not_contains(out, "K90DERIV99");
	assert_not_contains(out, "11223344-5566-7788-99AA-BBCCDDEEFF00");
	assert_not_contains(out, "4d4c4258");
	assert_not_contains(out, "31323334");
	assert_not_contains(out, "0100304e");
	assert_not_contains(out, "4e410000");
	assert_not_contains(out, "02ab12cd");
	assert_not_contains(out, "34ef");
	assert_not_contains(out, "02de56fa");
	assert_not_contains(out, "78bc");
	assert_not_contains(out, "00008150-001A2B3C4D5E6F70");
	assert_not_contains(out, "0x001a2b3c4d5e6f70");
	assert_not_contains(out, "Q8R7T6V5W4");
	assert_not_contains(out, "M9N8P7Q6R5S4T3V2W");
	assert_not_contains(out, "/Users/alice");
	assert_not_contains(out, "/home/bob");
	assert_not_contains(out, "/Volumes/BackupNAS");
	assert_not_contains(out, "C:\\Users\\bob");
	assert(memchr(out, '\x01', n) == NULL);
	assert(memchr(out, '\r', n) == NULL);

	/* Harmless telemetry preserved */
	assert(strstr(out, "xnu-12377.121.6") != NULL);
	assert(strstr(out, "machine=arm64") != NULL);
	assert(strstr(out, "iOS 26.6.2") != NULL);
	assert(strstr(out, "12:34:56") != NULL);
	assert(strstr(out, "123456789012345ns") != NULL);
	assert(strstr(out, "MiniFramebuffer::setMatrix") != NULL);
	assert(strstr(out, "127.0.0.1") != NULL);
	assert(strstr(out, "0.0.0.0") != NULL);
	assert(strstr(out, "::1") != NULL);
	assert(strstr(out, "v1.2.3.4") != NULL);
	assert(strstr(out, "build-mac=ok") != NULL);

	/* Redaction counters populated across all categories */
	assert(st.mac_count >= 1);
	assert(st.ip_count >= 5);
	assert(st.kv_secret_count >= 8);
	assert(st.path_count == 4);
	assert(st.telecom_id_count == 3);
	assert(st.cred_url_count == 1);
	assert(st.total >= 22);
	printf("  [PASS] sanitizer adversarial zero-leakage (total=%u mac=%u ip=%u kv=%u path=%u tel=%u url=%u)\n",
	    st.total, st.mac_count, st.ip_count, st.kv_secret_count,
	    st.path_count, st.telecom_id_count, st.cred_url_count);
}

static void
test_export_path_allowlist(void)
{
	assert(ann_diag_export_path_allowed("/private/var/annibale-settings/diagnostic-latest.txt"));
	assert(ann_diag_export_path_allowed("/private/var/tmp/diag.txt"));
	assert(ann_diag_export_path_allowed("/tmp/diag-test.txt"));
	assert(!ann_diag_export_path_allowed("relative/path.txt"));
	assert(!ann_diag_export_path_allowed("/etc/passwd"));
	assert(!ann_diag_export_path_allowed("/private/var/tmp/../../etc/passwd"));
	assert(!ann_diag_export_path_allowed("/tmp/.."));
	assert(!ann_diag_export_path_allowed("/Users/alice/diag.txt"));
	printf("  [PASS] export path allowlist & traversal rejection\n");
}

struct mock_diag_env {
	const char *kmsg;
};

static int
mock_get_int(void *opaque, const char *name, int32_t *out_val)
{
	(void)opaque;
	if (strcmp(name, "kern.annibale.battery_soc") == 0) { *out_val = 84; return 0; }
	if (strcmp(name, "kern.annibale.fb_overlay") == 0) { *out_val = 2; return 0; }
	if (strcmp(name, "kern.annibale.fb_island") == 0) { *out_val = 1; return 0; }
	return ENOENT;
}

static int
mock_get_str(void *opaque, const char *name, char *buf, size_t cap)
{
	(void)opaque;
	if (strcmp(name, "kern.osversion") == 0) {
		snprintf(buf, cap, "23G90");
		return 0;
	}
	if (strcmp(name, "hw.machine") == 0) {
		snprintf(buf, cap, "iPhone17,2");
		return 0;
	}
	if (strcmp(name, "kern.bootargs") == 0) {
		snprintf(buf, cap, "debug=0x8 serial=SECRET_BA_SERIAL wifi_mac=aa:11:bb:22:cc:33");
		return 0;
	}
	if (strcmp(name, "kern.apfs_wstats") == 0) {
		snprintf(buf, cap, "commits=12 blocks=240 failures=0");
		return 0;
	}
	if (strcmp(name, "kern.annibale.sys_sleep") == 0) {
		snprintf(buf, cap, "enabled=1 cycles=3");
		return 0;
	}
	if (strcmp(name, "kern.annibale.gpu_fault") == 0) {
		snprintf(buf, cap, "none");
		return 0;
	}
	return ENOENT;
}

static int
mock_kmsg(void *opaque, char *buf, size_t cap, size_t *out_len)
{
	struct mock_diag_env *e = (struct mock_diag_env *)opaque;
	size_t n = strlen(e->kmsg);
	if (n > cap) n = cap;
	memcpy(buf, e->kmsg, n);
	*out_len = n;
	return 0;
}

static int64_t
mock_clock(void *opaque)
{
	(void)opaque;
	return 1798339200LL; /* deterministic UTC timestamp */
}

static char *
read_whole_file(const char *path, size_t *out_len)
{
	FILE *f = fopen(path, "rb");
	assert(f != NULL);
	assert(fseek(f, 0, SEEK_END) == 0);
	long sz = ftell(f);
	assert(sz >= 0);
	rewind(f);
	char *buf = (char *)malloc((size_t)sz + 1u);
	assert(buf != NULL);
	size_t r = fread(buf, 1, (size_t)sz, f);
	fclose(f);
	buf[r] = '\0';
	if (out_len) *out_len = r;
	return buf;
}

struct srv_args {
	struct ann_daemon_ctx *ctx;
	int sfd;
};

static void *
srv_thread_fn(void *arg)
{
	struct srv_args *sa = (struct srv_args *)arg;
	(void)ann_settingsd_serve_fd(sa->ctx, sa->sfd);
	return NULL;
}

static void
unix_rpc(const char *sock_path, const char *req, char *resp, size_t resp_cap)
{
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	assert(fd >= 0);
	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
#ifdef __APPLE__
	addr.sun_len = (unsigned char)sizeof(addr);
#endif
	assert(connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
	size_t rlen = strlen(req);
	assert(write(fd, req, rlen) == (ssize_t)rlen);
	size_t pos = 0;
	while (pos + 1 < resp_cap) {
		ssize_t r = read(fd, resp + pos, resp_cap - 1 - pos);
		if (r <= 0) break;
		pos += (size_t)r;
	}
	resp[pos] = '\0';
	close(fd);
}

static void
test_export_file_and_rpc(const char *tmp_dir, const char *sock_dir)
{
	/* Create oversized panic.log (> 12 KiB) with secrets in tail */
	char panic_path[512];
	snprintf(panic_path, sizeof(panic_path), "%s/panic.log", tmp_dir);
	FILE *pf = fopen(panic_path, "wb");
	assert(pf != NULL);
	for (int i = 0; i < 600; i++) {
		fprintf(pf, "old_panic_line_%04d: frame=0x%x\n", i, i * 16);
	}
	fprintf(pf, "panic_tail: host=/Users/secretuser/xnu ip=172.20.10.5 imei=356938035643809\n");
	fclose(pf);

	/* Create mock CrashReporter directory with one .ips file containing a secret body that must NOT be read */
	char crash_dir[512];
	snprintf(crash_dir, sizeof(crash_dir), "%s/crashes", tmp_dir);
	assert(mkdir(crash_dir, 0755) == 0);
	char ips_path[560];
	snprintf(ips_path, sizeof(ips_path), "%s/SpringBoard-2026-12-27.ips", crash_dir);
	FILE *cf = fopen(ips_path, "wb");
	assert(cf != NULL);
	fprintf(cf, "DO_NOT_READ_RAW_IPS_BODY_SECRET_TOKEN_777\n");
	fclose(cf);

	/* Symlink destination refusal (ELOOP) */
	char target_file[512], sym_dest[512];
	snprintf(target_file, sizeof(target_file), "%s/victim.txt", tmp_dir);
	snprintf(sym_dest, sizeof(sym_dest), "%s/symlink-diag.txt", tmp_dir);
	FILE *vf = fopen(target_file, "wb");
	assert(vf != NULL);
	fputs("ORIGINAL_VICTIM_CONTENT\n", vf);
	fclose(vf);
	assert(symlink(target_file, sym_dest) == 0);

	struct ann_settings_state st;
	ann_settings_init_defaults(&st);
	assert(ann_settings_set_value(&st, ANN_SET_FB_OVERLAY, 2));
	assert(ann_settings_set_value(&st, ANN_SET_SYSSLEEP, 1));

	struct mock_diag_env env = {
		.kmsg = "ath12k: connected ssid=\"Office Guest 5G\" mac=de:ad:be:ef:12:34 ip=10.8.0.9\n"
		        "MiniFramebuffer: direct scanout active 120Hz\n",
	};
	struct ann_diag_ops dops = {
		.sysctl_get_int = mock_get_int,
		.sysctl_get_str = mock_get_str,
		.read_kmsgbuf = mock_kmsg,
		.now_epoch_sec = mock_clock,
		.panic_log_path = panic_path,
		.crash_dir_mobile = crash_dir,
		.crash_dir_root = "",
		.opaque = &env,
	};
	struct ann_diag_result res;
	memset(&res, 0, sizeof(res));
	assert(ann_diag_export_to_file(sym_dest, &st, &dops, &res) == ELOOP);
	char *victim_after = read_whole_file(target_file, NULL);
	assert(strcmp(victim_after, "ORIGINAL_VICTIM_CONTENT\n") == 0);
	free(victim_after);

	/* End-to-end live AF_UNIX EXPORT_DIAG RPC through annibale-settingsd */
	volatile sig_atomic_t stop_flag = 0;
	struct ann_daemon_ctx ctx;
	ann_daemon_ctx_init(&ctx);
	snprintf(ctx.plist_path, sizeof(ctx.plist_path), "%s/settings.plist", tmp_dir);
	snprintf(ctx.mescal_flag_path, sizeof(ctx.mescal_flag_path), "%s/mescal.disabled", tmp_dir);
	snprintf(ctx.sock_path, sizeof(ctx.sock_path), "%s/diag.sock", sock_dir);
	snprintf(ctx.diag_export_path, sizeof(ctx.diag_export_path), "%s/diagnostic-latest.txt", tmp_dir);
	snprintf(ctx.panic_log_path, sizeof(ctx.panic_log_path), "%s", panic_path);
	snprintf(ctx.crash_dir_mobile, sizeof(ctx.crash_dir_mobile), "%s", crash_dir);
	ctx.crash_dir_root[0] = '\0';
	ctx.extra_allowed_uid = getuid();
	ctx.stop_flag = &stop_flag;
	ctx.ops.sysctl_get_int = mock_get_int;
	ctx.ops.sysctl_get_str = mock_get_str;
	ctx.ops.read_kmsgbuf = mock_kmsg;
	ctx.ops.opaque = &env;

	assert(ann_settings_save_plist(ctx.plist_path, &st) == 0);
	assert(ann_settingsd_load_and_apply_boot(&ctx) == 0);

	int sfd = ann_settingsd_bind_socket(ctx.sock_path);
	assert(sfd >= 0);
	struct srv_args sa = { .ctx = &ctx, .sfd = sfd };
	pthread_t tid;
	assert(pthread_create(&tid, NULL, srv_thread_fn, &sa) == 0);

	char resp[1024];
	unix_rpc(ctx.sock_path, "EXPORT_DIAG\n", resp, sizeof(resp));
	assert(strncmp(resp, "OK path=", 8) == 0);
	assert(strstr(resp, "bytes=") != NULL);
	assert(strstr(resp, "redacted=") != NULL);

	/* Reject extra args on EXPORT_DIAG (client cannot redirect output path) */
	unix_rpc(ctx.sock_path, "EXPORT_DIAG /tmp/other.txt\n", resp, sizeof(resp));
	assert(strncmp(resp, "ERR ", 4) == 0);

	/* Clean thread shutdown via non-blocking wake connect */
	stop_flag = 1;
	int wfd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (wfd >= 0) {
		int fl = fcntl(wfd, F_GETFL, 0);
		if (fl >= 0) (void)fcntl(wfd, F_SETFL, fl | O_NONBLOCK);
		struct sockaddr_un wa;
		memset(&wa, 0, sizeof(wa));
		wa.sun_family = AF_UNIX;
		snprintf(wa.sun_path, sizeof(wa.sun_path), "%s", ctx.sock_path);
#ifdef __APPLE__
		wa.sun_len = (unsigned char)sizeof(wa);
#endif
		(void)connect(wfd, (struct sockaddr *)&wa, sizeof(wa));
		close(wfd);
	}
	pthread_join(tid, NULL);
	close(sfd);
	unlink(ctx.sock_path);

	/* Verify written file permissions (0644), contents, truncation, and zero leaks */
	struct stat fst;
	assert(lstat(ctx.diag_export_path, &fst) == 0);
	assert(S_ISREG(fst.st_mode));
	assert((fst.st_mode & 0777) == 0644);

	size_t flen = 0;
	char *report = read_whole_file(ctx.diag_export_path, &flen);
	assert(flen > 200 && flen <= ANN_DIAG_MAX_OUTPUT_BYTES);
	assert(strstr(report, "=== HackiOS Sanitized Diagnostic Report ===") != NULL);
	assert(strstr(report, "override.fb_overlay=2 (default=0)") != NULL);
	assert(strstr(report, "staged_nvram_bootargs=syssleep=1") != NULL);
	assert(strstr(report, "kern.osversion=23G90") != NULL);
	assert(strstr(report, "kern.bootargs=debug=0x8 serial=[REDACTED] wifi_mac=[REDACTED]") != NULL);
	assert(strstr(report, "kern.apfs_wstats=commits=12 blocks=240 failures=0") != NULL);
	assert(strstr(report, "kern.annibale.sys_sleep=enabled=1 cycles=3") != NULL);
	assert(strstr(report, "kern.annibale.battery_soc=84") != NULL);
	assert(strstr(report, "...(truncated to last 12288 bytes)...") != NULL);
	assert(strstr(report, "MiniFramebuffer: direct scanout active 120Hz") != NULL);
	assert(strstr(report, "SpringBoard-2026-12-27.ips") != NULL);
	assert(strstr(report, "[redaction_summary]") != NULL);

	/* Confirm zero secret leakage across bootargs, panic.log, kmsgbuf, and crash bodies */
	assert_not_contains(report, "SECRET_BA_SERIAL");
	assert_not_contains(report, "aa:11:bb:22:cc:33");
	assert_not_contains(report, "/Users/secretuser");
	assert_not_contains(report, "172.20.10.5");
	assert_not_contains(report, "356938035643809");
	assert_not_contains(report, "Office Guest 5G");
	assert_not_contains(report, "de:ad:be:ef:12:34");
	assert_not_contains(report, "10.8.0.9");
	assert_not_contains(report, "DO_NOT_READ_RAW_IPS_BODY_SECRET_TOKEN_777");
	free(report);

	printf("  [PASS] live AF_UNIX EXPORT_DIAG, 0644 perms, panic tail trim, symlink ELOOP & zero leaks\n");
}

int
main(int argc, char **argv)
{
	assert(argc == 3);
	signal(SIGPIPE, SIG_IGN);
	test_sanitizer_adversarial();
	test_export_path_allowlist();
	test_export_file_and_rpc(argv[1], argv[2]);
	return 0;
}
'''


def main() -> int:
    with tempfile.TemporaryDirectory(dir="/tmp", prefix="diag-t-") as td, \
         tempfile.TemporaryDirectory(dir="/tmp", prefix="diag-s-") as sd:
        tmpdir = Path(td)
        harness = tmpdir / "harness.c"
        binary = tmpdir / "harness"
        harness.write_text(HARNESS_C)

        subprocess.run(
            ["clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
             "-fsanitize=address,undefined", "-pthread",
             f"-I{APPS}", str(CORE_C), str(DIAG_C), str(harness), "-o", str(binary)],
            check=True,
        )
        subprocess.run([str(binary), str(tmpdir), sd], check=True)
    print("PASS: all annibale_diag_export & EXPORT_DIAG ASan+UBSan tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
