/*
 * nfctool_read.inc: `nfctool read [--ndef] [--show-payload] [--timeout MS]`
 * N2 NFC-A Type 2 / Type 4 tag reader & NDEF summary/display over /dev/annibale-nfc.
 *
 * Included by nfctool.c to keep every file well under 1200 lines without build-list drift.
 * Privacy rule (docs/plan/2026-12-20-nonstandard-peripherals-design.md §10.2 N2):
 *   - Default output prints protocol, interface, record TNF/type, and byte lengths only.
 *   - Text/URI payloads are printed only when `--show-payload` is explicitly passed.
 *   - Never auto-opens URIs and never writes tag contents to log or cache files.
 */
#ifndef _NFCTOOL_READ_INC_
#define _NFCTOOL_READ_INC_

#include <signal.h>
#include <time.h>
#include "nfc_tag.h"

static volatile sig_atomic_t nfctool_read_interrupted;

static void
nfctool_read_on_signal(int sig)
{
	(void)sig;
	nfctool_read_interrupted = 1;
}

struct nfctool_dev_ctx {
	int         fd;
	uint32_t    cur_timeout_ms;
	int         last_errno;
	const char *last_op;
};

static int
nfctool_dev_send(void *vctx, const uint8_t *pkt, size_t len)
{
	struct nfctool_dev_ctx *c = (struct nfctool_dev_ctx *)vctx;
	ssize_t n;

	if (nci_is_forbidden_reset_config(pkt, len)) {
		return NFC_TAG_ERR_INVALID;
	}
	n = write(c->fd, pkt, len);
	if (n < 0) {
		c->last_errno = errno;
		c->last_op = "write";
		if (errno == EINTR) {
			return NFC_TAG_ERR_CANCELLED;
		}
		return NFC_TAG_ERR_IO;
	}
	if ((size_t)n != len) {
		c->last_errno = EIO;
		c->last_op = "short_write";
		return NFC_TAG_ERR_IO;
	}
	return NFC_TAG_OK;
}

static int
nfctool_dev_recv(void *vctx, uint8_t *buf, size_t cap, uint32_t timeout_ms)
{
	struct nfctool_dev_ctx *c = (struct nfctool_dev_ctx *)vctx;
	ssize_t n;

	if (timeout_ms != c->cur_timeout_ms) {
		uint32_t clamped = timeout_ms;
		if (clamped < ANNIBALE_NFC_TIMEOUT_MIN_MS) {
			clamped = ANNIBALE_NFC_TIMEOUT_MIN_MS;
		} else if (clamped > ANNIBALE_NFC_TIMEOUT_MAX_MS) {
			clamped = ANNIBALE_NFC_TIMEOUT_MAX_MS;
		}
		if (ioctl(c->fd, ANNIBALE_NFC_IOC_SET_TIMEOUT, &clamped) != 0) {
			c->last_errno = errno;
			c->last_op = "set_timeout";
			return NFC_TAG_ERR_IO;
		}
		c->cur_timeout_ms = clamped;
	}
	n = read(c->fd, buf, cap);
	if (n < 0) {
		c->last_errno = errno;
		c->last_op = "read";
		if (errno == ETIMEDOUT) {
			return NFC_TAG_ERR_TIMEOUT;
		}
		if (errno == EINTR) {
			return NFC_TAG_ERR_CANCELLED;
		}
		return NFC_TAG_ERR_IO;
	}
	return (int)n;
}

static uint64_t
nfctool_dev_now_ms(void *vctx)
{
	struct timespec ts;
	(void)vctx;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return 0u;
	}
	return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static bool
nfctool_dev_cancelled(void *vctx)
{
	(void)vctx;
	return nfctool_read_interrupted != 0;
}

static void
nfctool_dev_sleep_ms(void *vctx, uint32_t ms)
{
	(void)vctx;
	usleep((useconds_t)ms * 1000u);
}

static void
print_ascii_sanitized(const uint8_t *buf, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		uint8_t ch = buf[i];
		if ((ch >= 0x20u && ch < 0x7Fu) || ch >= 0x80u) {
			putchar((int)ch);
		} else {
			printf("\\x%02x", ch);
		}
	}
}

static void
print_tag_activation(const struct nfc_tag_session_result *res)
{
	printf("tag: nci=0x%02x proto=%s(0x%02x) iface=%s(0x%02x) tech_mode=0x%02x "
	    "max_payload=%u credits=%u",
	    res->nci_version,
	    nci_rf_proto_str(res->act.rf_proto), res->act.rf_proto,
	    nci_rf_iface_str(res->act.rf_iface), res->act.rf_iface,
	    res->act.act_tech_mode,
	    res->act.max_data_payload, res->act.initial_credits);
	if (res->act.nfca.valid) {
		printf(" atqa=%02x%02x", res->act.nfca.sens_res[0], res->act.nfca.sens_res[1]);
		if (res->act.nfca.has_sak) {
			printf(" sak=0x%02x", res->act.nfca.sak);
		}
		printf(" uid_len=%u", res->act.nfca.uid_len);
	}
	if (res->t2t_data_size > 0u) {
		printf(" t2t_data_bytes=%zu", res->t2t_data_size);
	}
	printf("\n");
}

static int
print_ndef_records(const uint8_t *ndef, size_t ndef_len, bool show_payload)
{
	struct nfc_ndef_record recs[NFC_TAG_MAX_RECORDS];
	size_t nrec = 0u;
	int err = nfc_ndef_parse(ndef, ndef_len, recs, NFC_TAG_MAX_RECORDS, &nrec);

	if (err == NFC_TAG_STATUS_EMPTY) {
		printf("ndef: empty\n");
		return 0;
	}
	if (err != NFC_TAG_OK) {
		fprintf(stderr, "nfctool: NDEF parse failed: %s (%d)\n", nfc_tag_err_str(err), err);
		return 1;
	}
	printf("ndef: bytes=%zu records=%zu\n", ndef_len, nrec);
	for (size_t i = 0; i < nrec; i++) {
		const struct nfc_ndef_record *r = &recs[i];
		printf("  record[%zu]: tnf=%s(%u) type_len=%zu payload_len=%zu",
		    i, nfc_ndef_tnf_str(r->tnf), r->tnf, r->type_len, r->payload_len);
		if (r->type_len > 0u && r->type != NULL) {
			printf(" type=");
			print_ascii_sanitized(r->type, r->type_len);
		}
		if (nfc_ndef_is_text(r)) {
			struct nfc_ndef_text txt;
			if (nfc_ndef_decode_text(r, &txt)) {
				printf(" kind=TEXT enc=%s lang=", txt.is_utf16 ? "UTF-16" : "UTF-8");
				if (txt.lang_len > 0u) {
					print_ascii_sanitized(txt.lang, txt.lang_len);
				}
				printf(" text_bytes=%zu", txt.text_len);
				if (show_payload && !txt.is_utf16 && txt.text != NULL) {
					printf(" text=\"");
					print_ascii_sanitized(txt.text, txt.text_len);
					printf("\"");
				}
			}
		} else if (nfc_ndef_is_uri(r)) {
			char uri_buf[1024];
			size_t ulen = 0u;
			if (nfc_ndef_decode_uri(r, uri_buf, sizeof(uri_buf), &ulen)) {
				printf(" kind=URI uri_bytes=%zu", ulen);
				if (show_payload) {
					printf(" uri=\"");
					print_ascii_sanitized((const uint8_t *)uri_buf, ulen);
					printf("\"");
				}
			}
		}
		printf("\n");
	}
	return 0;
}

static int
cmd_read(bool read_ndef, bool show_payload, uint32_t timeout_ms)
{
	struct annibale_nfc_info info;
	struct nfctool_dev_ctx dctx;
	struct nfc_tag_transport io;
	struct nfc_tag_session_result res;
	struct sigaction sa_new, sa_old_int, sa_old_term;
	int fd, err, rc = 1;

	fd = open_nfc_device();
	if (fd < 0) {
		return 1;
	}
	memset(&info, 0, sizeof(info));
	if (ioctl(fd, ANNIBALE_NFC_IOC_GET_INFO, &info) != 0) {
		fprintf(stderr, "nfctool: GET_INFO: %s\n", strerror(errno));
		close(fd);
		return 1;
	}
	if (info.owner != ANNIBALE_NFC_OWNER_AP) {
		fprintf(stderr, "nfctool: owner is %s; run 'nfctool check-owner' first\n",
		    owner_str(info.owner));
		close(fd);
		return 1;
	}
	if (!set_timeout_ms(fd, timeout_ms)) {
		close(fd);
		return 1;
	}
	if (ioctl(fd, ANNIBALE_NFC_IOC_RESET) != 0) {
		fprintf(stderr, "nfctool: RESET: %s\n", strerror(errno));
		close(fd);
		return 1;
	}

	nfctool_read_interrupted = 0;
	memset(&sa_new, 0, sizeof(sa_new));
	sa_new.sa_handler = nfctool_read_on_signal;
	sigemptyset(&sa_new.sa_mask);
	(void)sigaction(SIGINT, &sa_new, &sa_old_int);
	(void)sigaction(SIGTERM, &sa_new, &sa_old_term);

	dctx.fd = fd;
	dctx.cur_timeout_ms = timeout_ms;
	dctx.last_errno = 0;
	dctx.last_op = "none";
	io.ctx = &dctx;
	io.send_pkt = nfctool_dev_send;
	io.recv_pkt = nfctool_dev_recv;
	io.is_cancelled = nfctool_dev_cancelled;
	io.sleep_ms = nfctool_dev_sleep_ms;
	io.now_ms = nfctool_dev_now_ms;

	err = nfc_tag_read_session(&io, timeout_ms, read_ndef, &res);

	(void)sigaction(SIGINT, &sa_old_int, NULL);
	(void)sigaction(SIGTERM, &sa_old_term, NULL);

	if (res.activated) {
		print_tag_activation(&res);
	}
	if (err == NFC_TAG_OK) {
		rc = read_ndef ? print_ndef_records(res.ndef_buf, res.ndef_len, show_payload) : 0;
	} else if (err == NFC_TAG_STATUS_EMPTY) {
		printf("ndef: empty\n");
		rc = 0;
	} else if (err == NFC_TAG_ERR_MULTI_CARD) {
		fprintf(stderr, "nfctool: multiple tags detected; remove extra tags and retry\n");
		rc = 1;
	} else if (err == NFC_TAG_ERR_APDU_STATUS) {
		fprintf(stderr, "nfctool: read failed: %s (SW=0x%04x)\n",
		    nfc_tag_err_str(err), res.t4t_last_sw);
		rc = 1;
	} else {
		fprintf(stderr, "nfctool: read failed: %s (%d)\n", nfc_tag_err_str(err), err);
		if (res.skipped_ntfs > 0u) {
			fprintf(stderr, "nfctool: skipped %u unsolicited frame(s) (last hdr=%02x %02x %02x)\n",
			    res.skipped_ntfs, res.last_skipped_hdr[0],
			    res.last_skipped_hdr[1], res.last_skipped_hdr[2]);
		}
		if (err == NFC_TAG_ERR_IO) {
			fprintf(stderr, "nfctool: io detail: op=%s errno=%d (%s) step=%u\n",
			    dctx.last_op, dctx.last_errno, strerror(dctx.last_errno), res.last_step);
			memset(&info, 0, sizeof(info));
			if (ioctl(fd, ANNIBALE_NFC_IOC_GET_INFO, &info) == 0) {
				show_info(&info);
			}
		}
		rc = 1;
	}

	close(fd);
	return rc;
}

#endif /* _NFCTOOL_READ_INC_ */
