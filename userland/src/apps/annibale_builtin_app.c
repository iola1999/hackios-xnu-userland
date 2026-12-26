/*
 * annibale_builtin_app.c - Pure-C11 SHA-256 + idempotent boot-time auto-installer
 * for /annibale/share/AnnibaleControl.ipa via /annibale/bin/trollstorehelper.
 */
#include "annibale_builtin_app.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

/* --- Compact Pure-C11 FIPS 180-4 SHA-256 --- */

struct sha256_ctx {
	uint32_t state[8];
	uint64_t total_bits;
	uint8_t buf[64];
	size_t buf_len;
};

static const uint32_t k_sha256_k[64] = {
	0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
	0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
	0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
	0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
	0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
	0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
	0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
	0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
	0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
	0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
	0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
	0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
	0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
	0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
	0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
	0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static uint32_t
rotr32(uint32_t x, unsigned n)
{
	return (x >> n) | (x << (32u - n));
}

static void
sha256_compress(struct sha256_ctx *c, const uint8_t block[64])
{
	uint32_t w[64];
	for (int i = 0; i < 16; i++) {
		w[i] = ((uint32_t)block[i * 4] << 24) |
		    ((uint32_t)block[i * 4 + 1] << 16) |
		    ((uint32_t)block[i * 4 + 2] << 8) |
		    (uint32_t)block[i * 4 + 3];
	}
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	uint32_t a = c->state[0], b = c->state[1], cc = c->state[2], d = c->state[3];
	uint32_t e = c->state[4], f = c->state[5], g = c->state[6], h = c->state[7];
	for (int i = 0; i < 64; i++) {
		uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
		uint32_t ch = (e & f) ^ ((~e) & g);
		uint32_t t1 = h + S1 + ch + k_sha256_k[i] + w[i];
		uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
		uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
		uint32_t t2 = S0 + maj;
		h = g; g = f; f = e; e = d + t1;
		d = cc; cc = b; b = a; a = t1 + t2;
	}
	c->state[0] += a; c->state[1] += b; c->state[2] += cc; c->state[3] += d;
	c->state[4] += e; c->state[5] += f; c->state[6] += g; c->state[7] += h;
}

static void
sha256_init(struct sha256_ctx *c)
{
	c->state[0] = 0x6a09e667u; c->state[1] = 0xbb67ae85u;
	c->state[2] = 0x3c6ef372u; c->state[3] = 0xa54ff53au;
	c->state[4] = 0x510e527fu; c->state[5] = 0x9b05688cu;
	c->state[6] = 0x1f83d9abu; c->state[7] = 0x5be0cd19u;
	c->total_bits = 0;
	c->buf_len = 0;
}

static void
sha256_update(struct sha256_ctx *c, const uint8_t *data, size_t len)
{
	c->total_bits += (uint64_t)len * 8u;
	while (len > 0) {
		size_t take = 64u - c->buf_len;
		if (take > len) {
			take = len;
		}
		memcpy(c->buf + c->buf_len, data, take);
		c->buf_len += take;
		data += take;
		len -= take;
		if (c->buf_len == 64u) {
			sha256_compress(c, c->buf);
			c->buf_len = 0;
		}
	}
}

static void
sha256_final_hex(struct sha256_ctx *c, char out_hex[ANN_SHA256_HEX_LEN + 1])
{
	uint64_t bits = c->total_bits;
	c->buf[c->buf_len++] = 0x80u;
	if (c->buf_len > 56u) {
		memset(c->buf + c->buf_len, 0, 64u - c->buf_len);
		sha256_compress(c, c->buf);
		c->buf_len = 0;
	}
	memset(c->buf + c->buf_len, 0, 56u - c->buf_len);
	for (int i = 0; i < 8; i++) {
		c->buf[56 + i] = (uint8_t)(bits >> (56 - i * 8));
	}
	sha256_compress(c, c->buf);

	static const char hex[] = "0123456789abcdef";
	for (int i = 0; i < 8; i++) {
		uint32_t v = c->state[i];
		for (int b = 0; b < 4; b++) {
			uint8_t byte = (uint8_t)(v >> (24 - b * 8));
			out_hex[(i * 4 + b) * 2] = hex[byte >> 4];
			out_hex[(i * 4 + b) * 2 + 1] = hex[byte & 0x0fu];
		}
	}
	out_hex[ANN_SHA256_HEX_LEN] = '\0';
}

int
ann_sha256_file_hex(const char *path, char out_hex[ANN_SHA256_HEX_LEN + 1])
{
	if (path == NULL || out_hex == NULL) {
		return EINVAL;
	}
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		return errno;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		int e = errno ? errno : EINVAL;
		close(fd);
		return e;
	}
	struct sha256_ctx ctx;
	sha256_init(&ctx);
	uint8_t chunk[8192];
	for (;;) {
		ssize_t r = read(fd, chunk, sizeof(chunk));
		if (r < 0) {
			if (errno == EINTR) {
				continue;
			}
			int e = errno;
			close(fd);
			return e;
		}
		if (r == 0) {
			break;
		}
		sha256_update(&ctx, chunk, (size_t)r);
	}
	close(fd);
	sha256_final_hex(&ctx, out_hex);
	return 0;
}

/* --- Marker Read & Atomic Write --- */

static bool
is_valid_sha256_hex(const char *s)
{
	if (s == NULL) {
		return false;
	}
	for (size_t i = 0; i < ANN_SHA256_HEX_LEN; i++) {
		unsigned char c = (unsigned char)s[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
			return false;
		}
	}
	return s[ANN_SHA256_HEX_LEN] == '\0';
}

static bool
read_marker_sha256(const char *path, char out_hex[ANN_SHA256_HEX_LEN + 1])
{
	out_hex[0] = '\0';
	if (path == NULL || path[0] == '\0') {
		return false;
	}
	int fd = open(path, O_RDONLY | O_NOFOLLOW);
	if (fd < 0) {
		return false;
	}
	char buf[128];
	ssize_t r = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (r < (ssize_t)ANN_SHA256_HEX_LEN) {
		return false;
	}
	buf[r] = '\0';
	size_t len = (size_t)r;
	while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' ||
	    buf[len - 1] == ' ' || buf[len - 1] == '\t')) {
		buf[--len] = '\0';
	}
	if (len != ANN_SHA256_HEX_LEN) {
		return false;
	}
	for (size_t i = 0; i < ANN_SHA256_HEX_LEN; i++) {
		out_hex[i] = (char)tolower((unsigned char)buf[i]);
	}
	out_hex[ANN_SHA256_HEX_LEN] = '\0';
	return is_valid_sha256_hex(out_hex);
}

static int
write_marker_atomic(const char *path, const char sha_hex[ANN_SHA256_HEX_LEN + 1])
{
	if (path == NULL || path[0] != '/') {
		return EINVAL;
	}
	struct stat st;
	if (lstat(path, &st) == 0 && S_ISLNK(st.st_mode)) {
		return ELOOP;
	}
	const char *slash = strrchr(path, '/');
	if (slash != NULL && slash > path) {
		char dir[512];
		size_t dlen = (size_t)(slash - path);
		if (dlen < sizeof(dir)) {
			memcpy(dir, path, dlen);
			dir[dlen] = '\0';
			(void)mkdir(dir, 0755);
		}
	}
	char tmp[560];
	snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
	(void)unlink(tmp);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
	if (fd < 0) {
		return errno;
	}
	char line[ANN_SHA256_HEX_LEN + 2];
	memcpy(line, sha_hex, ANN_SHA256_HEX_LEN);
	line[ANN_SHA256_HEX_LEN] = '\n';
	line[ANN_SHA256_HEX_LEN + 1] = '\0';

	ssize_t w = write(fd, line, ANN_SHA256_HEX_LEN + 1);
	int err = (w == (ssize_t)(ANN_SHA256_HEX_LEN + 1)) ? 0 : (errno ? errno : EIO);
	if (err == 0 && fsync(fd) != 0) {
		err = errno;
	}
	if (close(fd) != 0 && err == 0) {
		err = errno;
	}
	if (err == 0) {
		(void)chmod(tmp, 0644);
		if (rename(tmp, path) != 0) {
			err = errno;
		}
	}
	if (err != 0) {
		(void)unlink(tmp);
	}
	return err;
}

/* --- Default Subprocess Runner & Interruptible Sleep --- */

static int
default_run_trollstorehelper(void *opaque, const char *helper_path, const char *ipa_path)
{
	(void)opaque;
	if (helper_path == NULL || ipa_path == NULL) {
		return EINVAL;
	}
	char *argv[] = {
		(char *)(uintptr_t)helper_path,
		(char *)"install",
		(char *)(uintptr_t)ipa_path,
		NULL,
	};
	pid_t pid = 0;
	int sp = posix_spawn(&pid, helper_path, NULL, NULL, argv, environ);
	if (sp != 0) {
		return sp;
	}
	int status = 0;
	while (waitpid(pid, &status, 0) < 0) {
		if (errno == EINTR) {
			continue;
		}
		return errno;
	}
	if (WIFEXITED(status)) {
		return WEXITSTATUS(status);
	}
	return EIO;
}

static bool
sleep_interruptible(const struct ann_builtin_app_cfg *cfg, uint32_t total_ms)
{
	if (total_ms == 0) {
		return cfg->stop_flag != NULL && *cfg->stop_flag != 0;
	}
	if (cfg->sleep_ms_fn != NULL) {
		cfg->sleep_ms_fn(cfg->opaque, total_ms);
		return cfg->stop_flag != NULL && *cfg->stop_flag != 0;
	}
	uint32_t rem = total_ms;
	while (rem > 0) {
		if (cfg->stop_flag != NULL && *cfg->stop_flag != 0) {
			return true;
		}
		uint32_t step = (rem > 200u) ? 200u : rem;
		usleep(step * 1000u);
		rem -= step;
	}
	return cfg->stop_flag != NULL && *cfg->stop_flag != 0;
}

/* --- Public API --- */

void
ann_builtin_app_cfg_init(struct ann_builtin_app_cfg *cfg)
{
	if (cfg == NULL) {
		return;
	}
	memset(cfg, 0, sizeof(*cfg));
	cfg->ipa_path = ANN_BUILTIN_CONTROL_IPA_DEFAULT;
	cfg->marker_path = ANN_BUILTIN_CONTROL_MARKER_DEFAULT;
	cfg->helper_path = ANN_BUILTIN_HELPER_DEFAULT;
	cfg->ready_dir = ANN_BUILTIN_READY_DIR_DEFAULT;
	cfg->max_attempts = 8u;
	cfg->initial_delay_ms = 4000u;
	cfg->retry_delay_ms = 5000u;
	cfg->force = false;
}

const char *
ann_builtin_app_status_name(enum ann_builtin_app_status st)
{
	switch (st) {
	case ANN_BUILTIN_INSTALLED:  return "installed";
	case ANN_BUILTIN_UP_TO_DATE: return "up_to_date";
	case ANN_BUILTIN_NO_IPA:     return "no_ipa";
	case ANN_BUILTIN_NO_HELPER:  return "no_helper";
	case ANN_BUILTIN_FAILED:     return "failed";
	case ANN_BUILTIN_STOPPED:    return "stopped";
	}
	return "unknown";
}

enum ann_builtin_app_status
ann_builtin_app_sync(const struct ann_builtin_app_cfg *cfg,
    struct ann_builtin_app_result *out_res)
{
	struct ann_builtin_app_result local;
	memset(&local, 0, sizeof(local));

	if (cfg == NULL || cfg->ipa_path == NULL || cfg->marker_path == NULL || cfg->helper_path == NULL) {
		local.status = ANN_BUILTIN_FAILED;
		local.last_rc = EINVAL;
		if (out_res != NULL) *out_res = local;
		return local.status;
	}

	int hrc = ann_sha256_file_hex(cfg->ipa_path, local.ipa_sha256);
	if (hrc != 0) {
		local.status = (hrc == ENOENT) ? ANN_BUILTIN_NO_IPA : ANN_BUILTIN_FAILED;
		local.last_rc = hrc;
		if (out_res != NULL) *out_res = local;
		return local.status;
	}

	char have_sha[ANN_SHA256_HEX_LEN + 1];
	if (!cfg->force && read_marker_sha256(cfg->marker_path, have_sha) &&
	    strcmp(have_sha, local.ipa_sha256) == 0) {
		local.status = ANN_BUILTIN_UP_TO_DATE;
		if (out_res != NULL) *out_res = local;
		return local.status;
	}

	int (*runner)(void *, const char *, const char *) =
	    (cfg->install_fn != NULL) ? cfg->install_fn : default_run_trollstorehelper;
	if (cfg->install_fn == NULL && access(cfg->helper_path, X_OK) != 0) {
		local.status = ANN_BUILTIN_NO_HELPER;
		local.last_rc = errno;
		if (out_res != NULL) *out_res = local;
		return local.status;
	}

	if (sleep_interruptible(cfg, cfg->initial_delay_ms)) {
		local.status = ANN_BUILTIN_STOPPED;
		if (out_res != NULL) *out_res = local;
		return local.status;
	}

	uint32_t max_tries = (cfg->max_attempts > 0u) ? cfg->max_attempts : 1u;
	for (uint32_t attempt = 1; attempt <= max_tries; attempt++) {
		if (cfg->stop_flag != NULL && *cfg->stop_flag != 0) {
			local.status = ANN_BUILTIN_STOPPED;
			if (out_res != NULL) *out_res = local;
			return local.status;
		}
		if (cfg->ready_dir != NULL && cfg->ready_dir[0] != '\0' && attempt < max_tries) {
			struct stat rst;
			if (stat(cfg->ready_dir, &rst) != 0 || !S_ISDIR(rst.st_mode)) {
				local.attempts = attempt;
				local.last_rc = ENOENT;
				if (sleep_interruptible(cfg, cfg->retry_delay_ms)) {
					local.status = ANN_BUILTIN_STOPPED;
					if (out_res != NULL) *out_res = local;
					return local.status;
				}
				continue;
			}
		}

		local.attempts = attempt;
		int rc = runner(cfg->opaque, cfg->helper_path, cfg->ipa_path);
		local.last_rc = rc;
		if (rc == 0) {
			int wrc = write_marker_atomic(cfg->marker_path, local.ipa_sha256);
			if (wrc != 0) {
				local.status = ANN_BUILTIN_FAILED;
				local.last_rc = wrc;
			} else {
				local.status = ANN_BUILTIN_INSTALLED;
			}
			if (out_res != NULL) *out_res = local;
			return local.status;
		}

		if (attempt < max_tries) {
			uint32_t backoff = cfg->retry_delay_ms * attempt;
			if (backoff > 15000u) {
				backoff = 15000u;
			}
			if (sleep_interruptible(cfg, backoff)) {
				local.status = ANN_BUILTIN_STOPPED;
				if (out_res != NULL) *out_res = local;
				return local.status;
			}
		}
	}

	local.status = ANN_BUILTIN_FAILED;
	if (out_res != NULL) *out_res = local;
	return local.status;
}
