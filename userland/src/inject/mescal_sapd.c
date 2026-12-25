/*
 * mescal_sapd.c: see mescal_sapd.h. Blocking HTTP/1.1 POST /sign to loopback
 * sapd with per-phase timeouts, written so the fall-back path is taken on any
 * deviation rather than guessing a signature.
 */
#include "mescal_sapd.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define SAPD_DEFAULT_TIMEOUT_MS 8000
#define SAPD_MAX_RESPONSE       (1u << 20) /* 1 MiB ceiling on the reply */

static int
set_phase_timeout(int fd, int option, int timeout_ms)
{
	struct timeval tv;
	tv.tv_sec = timeout_ms / 1000;
	tv.tv_usec = (timeout_ms % 1000) * 1000;
	return setsockopt(fd, SOL_SOCKET, option, &tv, sizeof(tv));
}

static int
write_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = buf;
	while (len > 0) {
		ssize_t n = send(fd, p, len, 0);
		if (n <= 0) {
			if (n < 0 && errno == EINTR)
				continue;
			return -1;
		}
		p += (size_t)n;
		len -= (size_t)n;
	}
	return 0;
}

/* Read until the peer closes or the cap is hit. sapd sends Connection: close. */
static uint8_t *
read_response(int fd, size_t *total_out)
{
	size_t cap = 4096, total = 0;
	uint8_t *buf = malloc(cap);
	if (buf == NULL)
		return NULL;

	for (;;) {
		if (total == cap) {
			if (cap >= SAPD_MAX_RESPONSE)
				break;
			size_t ncap = cap * 2;
			if (ncap > SAPD_MAX_RESPONSE)
				ncap = SAPD_MAX_RESPONSE;
			uint8_t *nbuf = realloc(buf, ncap);
			if (nbuf == NULL) {
				free(buf);
				return NULL;
			}
			buf = nbuf;
			cap = ncap;
		}
		ssize_t n = recv(fd, buf + total, cap - total, 0);
		if (n == 0)
			break;
		if (n < 0) {
			if (errno == EINTR)
				continue;
			free(buf);
			return NULL;
		}
		total += (size_t)n;
	}

	*total_out = total;
	return buf;
}

/*
 * Parse an HTTP/1.1 reply: require a 200 status line, find the header/body
 * separator, and honour Content-Length when present (the body may contain NUL,
 * so the length cannot come from strlen). Returns 0 and points body/body_len at
 * a slice of resp on success.
 */
static int
parse_200_body(const uint8_t *resp, size_t resp_len,
               const uint8_t **body_out, size_t *body_len_out)
{
	const char *status_end = memchr(resp, '\n', resp_len);
	if (status_end == NULL)
		return -1;
	size_t status_len = (size_t)((const uint8_t *)status_end - resp);
	/* "HTTP/1.x 200" -- compare the code without trusting the reason text. */
	if (status_len < 12 || memcmp(resp, "HTTP/1.", 7) != 0)
		return -1;
	if (memcmp(resp + 9, "200", 3) != 0)
		return -1;

	static const uint8_t sep[4] = { '\r', '\n', '\r', '\n' };
	const uint8_t *hdr_end = NULL;
	for (size_t i = 0; i + 4 <= resp_len; i++) {
		if (memcmp(resp + i, sep, 4) == 0) {
			hdr_end = resp + i + 4;
			break;
		}
	}
	if (hdr_end == NULL)
		return -1;

	size_t body_len = resp_len - (size_t)(hdr_end - resp);

	/* Clamp to Content-Length if the header gives a smaller, valid value. */
	for (const uint8_t *h = resp; h + 15 < hdr_end; h++) {
		if (strncasecmp((const char *)h, "Content-Length:", 15) == 0) {
			long declared = strtol((const char *)h + 15, NULL, 10);
			if (declared >= 0 && (size_t)declared <= body_len)
				body_len = (size_t)declared;
			break;
		}
	}

	if (body_len == 0)
		return -1;

	*body_out = hdr_end;
	*body_len_out = body_len;
	return 0;
}

int
mescal_sapd_sign(uint16_t port, const void *in, size_t in_len,
                 void **out, size_t *out_len, int timeout_ms)
{
	if (in == NULL || in_len == 0 || out == NULL || out_len == NULL)
		return -1;
	if (timeout_ms <= 0)
		timeout_ms = SAPD_DEFAULT_TIMEOUT_MS;

	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;

	int rc = -1;
	if (set_phase_timeout(fd, SO_SNDTIMEO, timeout_ms) != 0 ||
	    set_phase_timeout(fd, SO_RCVTIMEO, timeout_ms) != 0)
		goto done;

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (connect(fd, (const struct sockaddr *)&addr, sizeof(addr)) != 0)
		goto done;

	char header[160];
	int header_len = snprintf(header, sizeof(header),
	    "POST /sign HTTP/1.1\r\nHost: 127.0.0.1\r\n"
	    "Content-Type: application/octet-stream\r\n"
	    "Content-Length: %zu\r\nConnection: close\r\n\r\n", in_len);
	if (header_len <= 0 || header_len >= (int)sizeof(header))
		goto done;
	if (write_all(fd, header, (size_t)header_len) != 0 ||
	    write_all(fd, in, in_len) != 0)
		goto done;

	size_t resp_len = 0;
	uint8_t *resp = read_response(fd, &resp_len);
	if (resp == NULL)
		goto done;

	const uint8_t *body = NULL;
	size_t body_len = 0;
	if (parse_200_body(resp, resp_len, &body, &body_len) == 0) {
		void *copy = malloc(body_len);
		if (copy != NULL) {
			memcpy(copy, body, body_len);
			*out = copy;
			*out_len = body_len;
			rc = 0;
		}
	}
	free(resp);

done:
	close(fd);
	return rc;
}
