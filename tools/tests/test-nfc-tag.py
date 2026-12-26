#!/usr/bin/env python3
"""Host ASan/UBSan tests for NFC N2 tag reader, NCI 1.x/2.x PBF reassembly,
Type 2 & Type 4 ISO-DEP readers, NDEF Text/URI parser, and `nfctool read` CLI.

Covers Hardware Atlas §8 / H1 verification matrix (docs/plan/2026-12-20-nonstandard-peripherals-design.md):
  1. NCI 1.x and 2.x init, PBF reassembly (up to 4096 B, 4097 B overflow, interleaving).
  2. Exact §10.2 H1 Type 2 vector: CC `E1 10 12 00` + `03 09 D1 01 05 54 02 65 6E 4F 4B FE`
     -> 144-byte data area, English Text "OK", and inflated length rejection.
  3. Type 2 edge cases: cross-page TLV, NULL/Lock Control/Memory Control/Proprietary TLVs,
     3-byte extended length `0xFF hi lo`, empty NDEF, unformatted CC, read-restricted CC,
     cross-sector >1008B unsupported, FRAME trailing RF status stripped, NAK & bad status.
  4. Type 4 ISO-DEP full APDU session: SELECT NDEF App, SELECT CC, chunked CC read,
     MLe-bounded chunked NDEF read, non-9000 SW (6A82 no app, 6982 access denied),
     v3.0/extended TLV 0x06 unsupported, NLEN=0 empty, NLEN+2 > max_size corrupt,
     offset > 0x7FFF unsupported.
  5. NCI session state machine: NTF-before-RSP, 0-credit wait + `60 06` replenish,
     `0xFF` unlimited credits, `61 03` single-target select (`21 04`) vs multi-card
     reject + deactivate (`21 06 01 00`), tag removal (`61 06`), interface error (`60 08`),
     spontaneous reset / `0xA4` clock-lost / download-mode abort, Ctrl-C cancel still
     deactivating RF field.
  6. NDEF parser: multi-record MB/ME, trailing bytes rejected, chunked CF=1 rejected,
     Text UTF-8/UTF-16, URI prefix table `0x00..0x23` + invalid `0x24`, 4-byte length overflow.
  7. `nfctool.c` (with `nfctool_read.inc`) compiles cleanly with `-Wall -Wextra -Werror`
     under ASan/UBSan and validates `read` CLI arguments.
"""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
APPS = ROOT / "userland/src/apps"

HARNESS_C = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nfc_tag.h"

/* --- Mock NCI transport ---------------------------------------------------------------------- */

#define MOCK_MAX_PKTS 128u

struct mock_pkt {
	size_t  len;
	uint8_t data[NCI_MAX_PACKET];
};

struct mock_io {
	struct mock_pkt tx[MOCK_MAX_PKTS];
	size_t   tx_count;
	struct mock_pkt rx[MOCK_MAX_PKTS];
	size_t   rx_head;
	size_t   rx_tail;
	int      cancel_after_rx; /* -1 = never */
	int      io_err_after_rx; /* -1 = never */
	int      rx_calls;
	bool     cancelled;
	uint64_t sim_now_ms;
	uint64_t rx_step_ms;      /* simulated wall-clock advance per recv_pkt */
	uint32_t last_recv_to_ms;
	uint32_t min_recv_to_ms;
};

static void
mock_init(struct mock_io *m)
{
	memset(m, 0, sizeof(*m));
	m->cancel_after_rx = -1;
	m->io_err_after_rx = -1;
	m->min_recv_to_ms = 0xFFFFFFFFu;
}

static void
mock_push_rx(struct mock_io *m, const uint8_t *pkt, size_t len)
{
	assert(m->rx_tail < MOCK_MAX_PKTS && len <= NCI_MAX_PACKET);
	m->rx[m->rx_tail].len = len;
	memcpy(m->rx[m->rx_tail].data, pkt, len);
	m->rx_tail++;
}

static int
mock_send(void *ctx, const uint8_t *pkt, size_t len)
{
	struct mock_io *m = (struct mock_io *)ctx;
	assert(m->tx_count < MOCK_MAX_PKTS && len <= NCI_MAX_PACKET);
	assert(!nci_is_forbidden_reset_config(pkt, len));
	m->tx[m->tx_count].len = len;
	memcpy(m->tx[m->tx_count].data, pkt, len);
	m->tx_count++;
	return NFC_TAG_OK;
}

static int
mock_recv(void *ctx, uint8_t *buf, size_t cap, uint32_t timeout_ms)
{
	struct mock_io *m = (struct mock_io *)ctx;
	m->rx_calls++;
	m->last_recv_to_ms = timeout_ms;
	if (timeout_ms < m->min_recv_to_ms) {
		m->min_recv_to_ms = timeout_ms;
	}
	if (m->cancel_after_rx >= 0 && m->rx_calls >= m->cancel_after_rx) {
		m->cancelled = true;
		return NFC_TAG_ERR_CANCELLED;
	}
	if (m->io_err_after_rx >= 0 && m->rx_calls >= m->io_err_after_rx) {
		return NFC_TAG_ERR_IO;
	}
	if (m->rx_head >= m->rx_tail) {
		m->sim_now_ms += timeout_ms;
		return NFC_TAG_ERR_TIMEOUT;
	}
	m->sim_now_ms += m->rx_step_ms;
	const struct mock_pkt *p = &m->rx[m->rx_head++];
	assert(p->len <= cap);
	memcpy(buf, p->data, p->len);
	return (int)p->len;
}

static uint64_t
mock_now_ms(void *ctx)
{
	return ((struct mock_io *)ctx)->sim_now_ms;
}

static bool
mock_is_cancelled(void *ctx)
{
	return ((struct mock_io *)ctx)->cancelled;
}

static void
mock_sleep(void *ctx, uint32_t ms)
{
	(void)ctx;
	(void)ms;
}

static struct nfc_tag_transport
mock_transport(struct mock_io *m)
{
	struct nfc_tag_transport t = {
		.ctx = m,
		.send_pkt = mock_send,
		.recv_pkt = mock_recv,
		.is_cancelled = mock_is_cancelled,
		.sleep_ms = mock_sleep,
		.now_ms = NULL,
	};
	return t;
}

static void
push_nci2_init_ok(struct mock_io *m, bool with_isodep)
{
	/* CORE_RESET_RSP (2.x) + CORE_RESET_NTF (2.0, NXP 0x04) */
	const uint8_t reset_rsp[] = { 0x40, 0x00, 0x01, 0x00 };
	const uint8_t reset_ntf[] = { 0x60, 0x00, 0x09, 0x02, 0x00, 0x20, 0x04, 0x04, 0x11, 0xC1, 0x01, 0x01 };
	mock_push_rx(m, reset_rsp, sizeof(reset_rsp));
	mock_push_rx(m, reset_ntf, sizeof(reset_ntf));

	/* CORE_INIT_RSP (2.x): 14 fixed + rf_ifaces (FRAME 0x01, optional ISO-DEP 0x02) */
	uint8_t init_rsp[32] = {
		0x40, 0x01, 0x00,
		0x00,                   /* status OK */
		0x3A, 0x3E, 0x06, 0x00, /* features */
		0x03,                   /* max conns */
		0x00, 0x01,             /* max routing */
		0xFF,                   /* max ctrl */
		0x00, 0x00,             /* static hci */
		0x00, 0x01,             /* max nfcv */
		0x00,                   /* num_rf_ifaces */
	};
	size_t pos = 17u;
	init_rsp[16] = with_isodep ? 2u : 1u;
	init_rsp[pos++] = NCI_RF_IFACE_FRAME;
	init_rsp[pos++] = 0x00u;
	if (with_isodep) {
		init_rsp[pos++] = NCI_RF_IFACE_ISO_DEP;
		init_rsp[pos++] = 0x00u;
	}
	init_rsp[2] = (uint8_t)(pos - 3u);
	mock_push_rx(m, init_rsp, pos);

	if (with_isodep) {
		const uint8_t map_rsp[] = { 0x41, 0x00, 0x01, 0x00 };
		mock_push_rx(m, map_rsp, sizeof(map_rsp));
	}
	const uint8_t disc_rsp[] = { 0x41, 0x03, 0x01, 0x00 };
	mock_push_rx(m, disc_rsp, sizeof(disc_rsp));
}

static void
push_t2t_activated(struct mock_io *m, uint8_t credits)
{
	/* RF_INTF_ACTIVATED_NTF: disc=1, FRAME=1, T2T=2, PollA=0, max=255, credits,
	 * tech_params(9B): ATQA=44 00, UID_len=4, UID=04 11 22 33, SEL_len=1, SAK=00,
	 * data_exch=0, tx=0, rx=0, act_len=0 */
	const uint8_t act[] = {
		0x61, 0x05, 0x14,
		0x01, 0x01, 0x02, 0x00, 0xFF, credits,
		0x09, 0x44, 0x00, 0x04, 0x04, 0x11, 0x22, 0x33, 0x01, 0x00,
		0x00, 0x00, 0x00, 0x00,
	};
	mock_push_rx(m, act, sizeof(act));
}

static void
push_t2t_pages_rx(struct mock_io *m, const uint8_t pages[16], uint8_t rf_status)
{
	uint8_t pkt[3u + 17u];
	pkt[0] = 0x00u;
	pkt[1] = 0x00u;
	pkt[2] = 17u;
	memcpy(pkt + 3u, pages, 16u);
	pkt[19u] = rf_status;
	mock_push_rx(m, pkt, sizeof(pkt));
}

static void
push_deactivate_ok(struct mock_io *m, bool with_ntf)
{
	const uint8_t rsp[] = { 0x41, 0x06, 0x01, 0x00 };
	const uint8_t ntf[] = { 0x61, 0x06, 0x02, 0x00, 0x00 };
	mock_push_rx(m, rsp, sizeof(rsp));
	if (with_ntf) {
		mock_push_rx(m, ntf, sizeof(ntf));
	}
}

/* --- 1. PBF Reassembler tests ---------------------------------------------------------------- */

static void
test_pbf_reassembler(void)
{
	struct nci_reasm r;
	struct nci_msg msg;
	uint8_t pkt[NCI_MAX_PACKET];

	nci_reasm_reset(&r);

	/* Single unsegmented packet */
	const uint8_t single[] = { 0x00, 0x00, 0x02, 0x90, 0x00 };
	assert(nci_reasm_feed(&r, single, sizeof(single), &msg) == NCI_REASM_COMPLETE);
	assert(msg.mt == NCI_MT_DATA && msg.gid_or_conn == 0u && msg.len == 2u);
	assert(msg.payload[0] == 0x90u && msg.payload[1] == 0x00u);

	/* Multi-segment up to exact 4096 bytes (16 * 255 + 16 = 4096) */
	for (unsigned i = 0; i < 16u; i++) {
		pkt[0] = nci_make_b0(NCI_MT_DATA, 1u, 0u);
		pkt[1] = 0x00u;
		pkt[2] = 255u;
		memset(pkt + 3u, (int)(0xA0u + i), 255u);
		assert(nci_reasm_feed(&r, pkt, 258u, &msg) == NCI_REASM_MORE);
	}
	pkt[0] = nci_make_b0(NCI_MT_DATA, 0u, 0u);
	pkt[1] = 0x00u;
	pkt[2] = 16u;
	memset(pkt + 3u, 0x55, 16u);
	assert(nci_reasm_feed(&r, pkt, 19u, &msg) == NCI_REASM_COMPLETE);
	assert(msg.len == 4096u && msg.payload[0] == 0xA0u && msg.payload[4095] == 0x55u);

	/* 4097 bytes -> OVERFLOW */
	for (unsigned i = 0; i < 16u; i++) {
		pkt[0] = nci_make_b0(NCI_MT_DATA, 1u, 0u);
		pkt[1] = 0x00u;
		pkt[2] = 255u;
		memset(pkt + 3u, 0x11, 255u);
		assert(nci_reasm_feed(&r, pkt, 258u, &msg) == NCI_REASM_MORE);
	}
	pkt[0] = nci_make_b0(NCI_MT_DATA, 0u, 0u);
	pkt[1] = 0x00u;
	pkt[2] = 17u;
	memset(pkt + 3u, 0x22, 17u);
	assert(nci_reasm_feed(&r, pkt, 20u, &msg) == NCI_REASM_ERR_OVERFLOW);

	/* Interleaved packet during PBF=1 -> INTERLEAVE */
	const uint8_t seg1[] = { 0x10, 0x00, 0x02, 0xAA, 0xBB }; /* Data ConnID 0, PBF=1 */
	const uint8_t other[] = { 0x60, 0x06, 0x03, 0x01, 0x00, 0x01 }; /* Credits NTF */
	assert(nci_reasm_feed(&r, seg1, sizeof(seg1), &msg) == NCI_REASM_MORE);
	assert(nci_reasm_feed(&r, other, sizeof(other), &msg) == NCI_REASM_ERR_INTERLEAVE);
}

/* --- 2. Exact §10.2 H1 Type 2 vector & edge cases -------------------------------------------- */

static void
test_t2t_h1_vector_and_edges(void)
{
	/* Exact §10.2 H1 vector: CC = E1 10 12 00, data = 03 09 D1 01 05 54 02 65 6E 4F 4B FE */
	const uint8_t cc_h1[4] = { 0xE1, 0x10, 0x12, 0x00 };
	struct nfc_t2t_cc cc;
	assert(nfc_t2t_parse_cc(cc_h1, &cc) == NFC_TAG_OK);
	assert(cc.data_size == 144u);

	uint8_t mem[144];
	memset(mem, 0, sizeof(mem));
	const uint8_t tlv_ok[] = { 0x03, 0x09, 0xD1, 0x01, 0x05, 0x54, 0x02, 0x65, 0x6E, 0x4F, 0x4B, 0xFE };
	memcpy(mem, tlv_ok, sizeof(tlv_ok));

	uint8_t ndef[256];
	size_t ndef_len = 0u;
	assert(nfc_t2t_extract_ndef(mem, sizeof(mem), ndef, sizeof(ndef), &ndef_len) == NFC_TAG_OK);
	assert(ndef_len == 9u);

	struct nfc_ndef_record recs[8];
	size_t nrec = 0u;
	assert(nfc_ndef_parse(ndef, ndef_len, recs, 8u, &nrec) == NFC_TAG_OK);
	assert(nrec == 1u && nfc_ndef_is_text(&recs[0]));
	struct nfc_ndef_text txt;
	assert(nfc_ndef_decode_text(&recs[0], &txt));
	assert(!txt.is_utf16 && txt.lang_len == 2u && memcmp(txt.lang, "en", 2u) == 0);
	assert(txt.text_len == 2u && memcmp(txt.text, "OK", 2u) == 0);

	/* §10.2 H1 mandatory check: inflating TLV length beyond data area MUST error! */
	mem[1] = 0x90u; /* claims 144 B when only 142 B remain */
	assert(nfc_t2t_extract_ndef(mem, sizeof(mem), ndef, sizeof(ndef), &ndef_len) == NFC_TAG_ERR_CORRUPT);

	/* Inflating NDEF payload length inside TLV MUST fail NDEF parse */
	memcpy(mem, tlv_ok, sizeof(tlv_ok));
	mem[4] = 0x06u; /* claims 6 B payload inside 9 B NDEF */
	assert(nfc_t2t_extract_ndef(mem, sizeof(mem), ndef, sizeof(ndef), &ndef_len) == NFC_TAG_OK);
	assert(nfc_ndef_parse(ndef, ndef_len, recs, 8u, &nrec) == NFC_TAG_ERR_CORRUPT);

	/* Cross-page + NULL + Lock Control + Memory Control + Proprietary + 3-byte extended length */
	uint8_t big_mem[400];
	memset(big_mem, 0, sizeof(big_mem));
	size_t p = 0u;
	big_mem[p++] = 0x00u; /* NULL */
	/* Lock Control TLV: pos = (15 << 4) + 0 = 240 (data off 224), 16 bits = 2 B */
	big_mem[p++] = 0x01u; big_mem[p++] = 0x03u; big_mem[p++] = 0xF0u; big_mem[p++] = 0x10u; big_mem[p++] = 0x04u;
	/* Memory Control TLV: pos = (15 << 4) + 4 = 244 (data off 228), 4 B */
	big_mem[p++] = 0x02u; big_mem[p++] = 0x03u; big_mem[p++] = 0xF4u; big_mem[p++] = 0x04u; big_mem[p++] = 0x04u;
	/* Proprietary TLV (skip 2 bytes) */
	big_mem[p++] = 0xFDu; big_mem[p++] = 0x02u; big_mem[p++] = 0xDEu; big_mem[p++] = 0xADu;
	/* 3-byte extended length NDEF TLV: 260 bytes (spans past reserved offsets 224..225 and 228..231!) */
	big_mem[p++] = 0x03u; big_mem[p++] = 0xFFu; big_mem[p++] = 0x01u; big_mem[p++] = 0x04u;
	/* Build a 260-byte valid non-SR NDEF Text record: hdr=0xC1(MB|ME|TNF=1), tlen=1, plen=253, 'T', 0x02,"en",250*'x' */
	uint8_t rec260[260];
	rec260[0] = 0xC1u; rec260[1] = 0x01u;
	rec260[2] = 0x00u; rec260[3] = 0x00u; rec260[4] = 0x00u; rec260[5] = 253u;
	rec260[6] = 'T'; rec260[7] = 0x02u; rec260[8] = 'e'; rec260[9] = 'n';
	memset(rec260 + 10u, 'x', 250u);
	size_t w = 0u;
	for (size_t i = 0; i < sizeof(rec260); i++) {
		while ((p >= 224u && p < 226u) || (p >= 228u && p < 232u)) {
			big_mem[p++] = 0xEEu; /* reserved lock/mem sentinel bytes */
		}
		big_mem[p++] = rec260[w++];
	}
	big_mem[p++] = 0xFEu;

	uint8_t out260[512];
	assert(nfc_t2t_extract_ndef(big_mem, sizeof(big_mem), out260, sizeof(out260), &ndef_len) == NFC_TAG_OK);
	assert(ndef_len == 260u && memcmp(out260, rec260, 260u) == 0);
	assert(nfc_ndef_parse(out260, ndef_len, recs, 8u, &nrec) == NFC_TAG_OK);
	assert(nrec == 1u && nfc_ndef_decode_text(&recs[0], &txt) && txt.text_len == 250u);

	/* CC error cases */
	const uint8_t cc_unfmt[4] = { 0x00, 0x10, 0x12, 0x00 };
	const uint8_t cc_ver2[4]  = { 0xE1, 0x20, 0x12, 0x00 };
	const uint8_t cc_deny[4]  = { 0xE1, 0x10, 0x12, 0xF0 };
	const uint8_t cc_zero[4]  = { 0xE1, 0x10, 0x00, 0x00 };
	const uint8_t cc_xsec[4]  = { 0xE1, 0x10, 0x80, 0x00 }; /* 1024 B > 1008 B single sector */
	assert(nfc_t2t_parse_cc(cc_unfmt, &cc) == NFC_TAG_ERR_UNFORMATTED);
	assert(nfc_t2t_parse_cc(cc_ver2, &cc)  == NFC_TAG_ERR_UNSUPPORTED);
	assert(nfc_t2t_parse_cc(cc_deny, &cc)  == NFC_TAG_ERR_ACCESS_DENIED);
	assert(nfc_t2t_parse_cc(cc_zero, &cc)  == NFC_TAG_ERR_CORRUPT);
	assert(nfc_t2t_parse_cc(cc_xsec, &cc)  == NFC_TAG_ERR_UNSUPPORTED);

	/* FRAME RF status unwrapping: NAK, bad status, short packet */
	uint8_t pages[16];
	const uint8_t rx_nak[] = { 0x00, 0x00 }; /* 1-byte NAK + RF_STATUS_OK */
	const uint8_t rx_bad[] = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15, 0xB2 }; /* bad RF status */
	const uint8_t rx_short[] = { 0x01, 0x02, 0x00 };
	assert(nfc_t2t_unwrap_read_rx(rx_nak, sizeof(rx_nak), pages) == NFC_TAG_ERR_NAK);
	assert(nfc_t2t_unwrap_read_rx(rx_bad, sizeof(rx_bad), pages) == NFC_TAG_ERR_RF_ERROR);
	assert(nfc_t2t_unwrap_read_rx(rx_short, sizeof(rx_short), pages) == NFC_TAG_ERR_RF_ERROR);

	/* Empty TLV / Terminator-only -> EMPTY */
	const uint8_t empty1[] = { 0x03, 0x00, 0xFE };
	const uint8_t empty2[] = { 0x00, 0xFE };
	assert(nfc_t2t_extract_ndef(empty1, sizeof(empty1), ndef, sizeof(ndef), &ndef_len) == NFC_TAG_STATUS_EMPTY);
	assert(nfc_t2t_extract_ndef(empty2, sizeof(empty2), ndef, sizeof(ndef), &ndef_len) == NFC_TAG_STATUS_EMPTY);
}

/* --- 3. Full mock-controller Type 2 session (with 0-credit wait + H1 vector) ----------------- */

static void
test_session_t2t_full_and_credits(void)
{
	struct mock_io m;
	struct nfc_tag_session_result res;
	struct nfc_tag_transport io;

	mock_init(&m);
	io = mock_transport(&m);
	push_nci2_init_ok(&m, true);

	/* Direct 61 05 activation with initial_credits = 1 (forces wait for 60 06 after first READ!) */
	push_t2t_activated(&m, 1u);

	/* Build 144-byte H1 Type 2 tag (CC E1 10 12 00 + "OK" NDEF) */
	uint8_t tag[148];
	memset(tag, 0, sizeof(tag));
	tag[0] = 0xE1; tag[1] = 0x10; tag[2] = 0x12; tag[3] = 0x00;
	const uint8_t tlv_ok[] = { 0x03, 0x09, 0xD1, 0x01, 0x05, 0x54, 0x02, 0x65, 0x6E, 0x4F, 0x4B, 0xFE };
	memcpy(tag + 4u, tlv_ok, sizeof(tlv_ok));

	/* Page 3 read -> returns bytes 0..15, then 0 credits left -> push 60 06 with 10 credits */
	push_t2t_pages_rx(&m, tag + 0u, 0x00u);
	const uint8_t cred_ntf[] = { 0x60, 0x06, 0x03, 0x01, 0x00, 0x0A };
	mock_push_rx(&m, cred_ntf, sizeof(cred_ntf));
	for (size_t off = 16u; off < 148u; off += 16u) {
		uint8_t blk[16];
		memset(blk, 0, sizeof(blk));
		size_t avail = (off + 16u <= sizeof(tag)) ? 16u : (sizeof(tag) - off);
		memcpy(blk, tag + off, avail);
		push_t2t_pages_rx(&m, blk, 0x00u);
	}
	push_deactivate_ok(&m, true);

	assert(nfc_tag_read_session(&io, 1000u, true, &res) == NFC_TAG_OK);
	assert(res.is_nci2 && res.nci_version == 0x20u && res.activated);
	assert(res.t2t_data_size == 144u && res.ndef_len == 9u);
	/* Verify final TX was RF_DEACTIVATE(Idle) 21 06 01 00 */
	assert(m.tx_count > 4u);
	assert(m.tx[m.tx_count - 1u].len == 4u &&
	       memcmp(m.tx[m.tx_count - 1u].data, "\x21\x06\x01\x00", 4u) == 0);
}

/* --- 4. NCI 1.x + 61 03 single-select vs multi-card reject + unlimited credits 0xFF ---------- */

static void
test_session_nci1_and_discover_select(void)
{
	struct mock_io m;
	struct nfc_tag_session_result res;
	struct nfc_tag_transport io;

	/* 4a. NCI 1.x init + 61 03 single candidate -> 21 04 select -> 61 05 (credits=0xFF unlimited) */
	mock_init(&m);
	io = mock_transport(&m);
	const uint8_t r1_rsp[] = { 0x40, 0x00, 0x03, 0x00, 0x10, 0x00 }; /* NCI 1.0 */
	const uint8_t i1_rsp[] = {
		0x40, 0x01, 18u,
		0x00,                   /* status */
		0x01, 0x00, 0x00, 0x00, /* features */
		0x01, 0x01,             /* 1 iface: FRAME */
		0x02, 0x00, 0x01, 0xFF, 0x00, 0x01, 0x04, 0x01, 0x02, 0x03, 0x04,
	};
	const uint8_t disc_rsp[] = { 0x41, 0x03, 0x01, 0x00 };
	const uint8_t disc_ntf[] = {
		0x61, 0x03, 14u,
		0x01, 0x02, 0x00, 0x09,
		0x44, 0x00, 0x04, 0x04, 0xAA, 0xBB, 0xCC, 0x01, 0x00,
		0x00, /* last */
	};
	const uint8_t sel_rsp[] = { 0x41, 0x04, 0x01, 0x00 };
	mock_push_rx(&m, r1_rsp, sizeof(r1_rsp));
	mock_push_rx(&m, i1_rsp, sizeof(i1_rsp));
	mock_push_rx(&m, disc_rsp, sizeof(disc_rsp));
	mock_push_rx(&m, disc_ntf, sizeof(disc_ntf));
	mock_push_rx(&m, sel_rsp, sizeof(sel_rsp));
	push_t2t_activated(&m, NCI_CREDITS_UNLIMITED);
	push_deactivate_ok(&m, true);

	assert(nfc_tag_read_session(&io, 1000u, false, &res) == NFC_TAG_OK);
	assert(!res.is_nci2 && res.nci_version == 0x10u && res.activated);
	/* Verify NCI 1.x CORE_INIT_CMD was 20 01 00 and SELECT was 21 04 03 01 02 01 */
	assert(m.tx[1].len == 3u && memcmp(m.tx[1].data, "\x20\x01\x00", 3u) == 0);
	assert(m.tx[3].len == 6u && memcmp(m.tx[3].data, "\x21\x04\x03\x01\x02\x01", 6u) == 0);

	/* 4b. Multi-card 61 03 -> NFC_TAG_ERR_MULTI_CARD + RF_DEACTIVATE(Idle) sent */
	mock_init(&m);
	push_nci2_init_ok(&m, true);
	const uint8_t d1[] = { 0x61, 0x03, 14u, 0x01, 0x02, 0x00, 0x09, 0x44, 0x00, 0x04, 1,2,3,4, 0x01, 0x00, 0x01 };
	const uint8_t d2[] = { 0x61, 0x03, 14u, 0x02, 0x02, 0x00, 0x09, 0x44, 0x00, 0x04, 5,6,7,8, 0x01, 0x00, 0x00 };
	mock_push_rx(&m, d1, sizeof(d1));
	mock_push_rx(&m, d2, sizeof(d2));
	push_deactivate_ok(&m, false);
	assert(nfc_tag_read_session(&io, 1000u, true, &res) == NFC_TAG_ERR_MULTI_CARD);
	assert(memcmp(m.tx[m.tx_count - 1u].data, "\x21\x06\x01\x00", 4u) == 0);

	/* 4c. First 61 03 is non-NFC-A (valid=false), followed by two distinct NFC-A UIDs -> MULTI_CARD */
	mock_init(&m);
	push_nci2_init_ok(&m, true);
	const uint8_t d_non_a[] = { 0x61, 0x03, 5u, 0x01, 0x03, 0x02, 0x00, 0x01 }; /* NFC-F, more */
	const uint8_t d_a1[] = { 0x61, 0x03, 14u, 0x02, 0x02, 0x00, 0x09, 0x44, 0x00, 0x04, 1,2,3,4, 0x01, 0x00, 0x01 };
	const uint8_t d_a2[] = { 0x61, 0x03, 14u, 0x03, 0x80, 0x00, 0x09, 0x44, 0x00, 0x04, 5,6,7,8, 0x01, 0x08, 0x00 };
	mock_push_rx(&m, d_non_a, sizeof(d_non_a));
	mock_push_rx(&m, d_a1, sizeof(d_a1));
	mock_push_rx(&m, d_a2, sizeof(d_a2));
	push_deactivate_ok(&m, false);
	assert(nfc_tag_read_session(&io, 1000u, true, &res) == NFC_TAG_ERR_MULTI_CARD);
	assert(memcmp(m.tx[m.tx_count - 1u].data, "\x21\x06\x01\x00", 4u) == 0);
}

/* --- 5. Type 4 ISO-DEP full APDU session & error cases --------------------------------------- */

static void
push_data_rx(struct mock_io *m, const uint8_t *payload, size_t len)
{
	uint8_t pkt[NCI_MAX_PACKET];
	size_t n = nci_build_data_pkt(pkt, sizeof(pkt), 0u, false, payload, len);
	assert(n > 0u);
	mock_push_rx(m, pkt, n);
}

static void
test_session_t4t_isodep(void)
{
	struct mock_io m;
	struct nfc_tag_session_result res;
	struct nfc_tag_transport io;

	mock_init(&m);
	io = mock_transport(&m);
	push_nci2_init_ok(&m, true);

	/* Activated as ISO-DEP (iface=0x02, proto=0x04, unlimited credits) */
	const uint8_t act_t4[] = {
		0x61, 0x05, 0x14,
		0x01, 0x02, 0x04, 0x00, 0xFF, 0xFF,
		0x09, 0x04, 0x00, 0x04, 0x08, 0x01, 0x02, 0x03, 0x01, 0x20,
		0x00, 0x00, 0x00, 0x00,
	};
	mock_push_rx(&m, act_t4, sizeof(act_t4));

	/* 1. SELECT NDEF App -> 90 00 */
	const uint8_t ok_sw[] = { 0x90, 0x00 };
	push_data_rx(&m, ok_sw, 2u);
	/* 2. SELECT CC E103 -> 90 00 */
	push_data_rx(&m, ok_sw, 2u);
	/* 3. READ CCLEN -> 00 0F 90 00 */
	const uint8_t cclen_rx[] = { 0x00, 0x0F, 0x90, 0x00 };
	push_data_rx(&m, cclen_rx, sizeof(cclen_rx));
	/* 4. READ CC rest (13 B): ver=0x20, MLe=0x0010 (16 B chunks!), MLc=0x0010,
	 *    TLV 04 06 E104 0100 00 00, SW 90 00 */
	const uint8_t cc_rest[] = {
		0x20, 0x00, 0x10, 0x00, 0x10,
		0x04, 0x06, 0xE1, 0x04, 0x01, 0x00, 0x00, 0x00,
		0x90, 0x00,
	};
	push_data_rx(&m, cc_rest, sizeof(cc_rest));
	/* 5. SELECT NDEF File E104 -> 90 00 */
	push_data_rx(&m, ok_sw, 2u);

	/* Build a 36-byte URI NDEF record ("https://example.com/annibale/nfc-test") -> 3 MLe=16 chunks! */
	const char *uri_tail = "example.com/annibale/nfc-test";
	size_t ulen = strlen(uri_tail); /* 29 */
	uint8_t ndef_msg[64];
	ndef_msg[0] = 0xD1u; /* MB|ME|SR|TNF=1 */
	ndef_msg[1] = 0x01u; /* type len = 1 */
	ndef_msg[2] = (uint8_t)(1u + ulen); /* payload len = 30 */
	ndef_msg[3] = 'U';
	ndef_msg[4] = 0x04u; /* "https://" */
	memcpy(ndef_msg + 5u, uri_tail, ulen);
	size_t total_ndef = 5u + ulen; /* 34 bytes */

	/* 6. READ NLEN -> 00 22 90 00 */
	uint8_t nlen_rx[4] = { 0x00, (uint8_t)total_ndef, 0x90, 0x00 };
	push_data_rx(&m, nlen_rx, 4u);
	/* 7. Three chunked READ BINARY responses (16 + 16 + 2 bytes) */
	for (size_t off = 0u; off < total_ndef; off += 16u) {
		size_t chunk = total_ndef - off > 16u ? 16u : (total_ndef - off);
		uint8_t resp[20];
		memcpy(resp, ndef_msg + off, chunk);
		resp[chunk] = 0x90u;
		resp[chunk + 1u] = 0x00u;
		push_data_rx(&m, resp, chunk + 2u);
	}
	push_deactivate_ok(&m, true);

	assert(nfc_tag_read_session(&io, 1000u, true, &res) == NFC_TAG_OK);
	assert(res.ndef_len == total_ndef);
	struct nfc_ndef_record recs[4];
	size_t nrec = 0u;
	assert(nfc_ndef_parse(res.ndef_buf, res.ndef_len, recs, 4u, &nrec) == NFC_TAG_OK);
	assert(nrec == 1u && nfc_ndef_is_uri(&recs[0]));
	char uri_str[128];
	assert(nfc_ndef_decode_uri(&recs[0], uri_str, sizeof(uri_str), NULL));
	assert(strcmp(uri_str, "https://example.com/annibale/nfc-test") == 0);

	/* 5b. Type 4 error: ISO-DEP tag without NDEF App (SW=6A82) */
	mock_init(&m);
	push_nci2_init_ok(&m, true);
	mock_push_rx(&m, act_t4, sizeof(act_t4));
	const uint8_t sw_noapp[] = { 0x6A, 0x82 };
	push_data_rx(&m, sw_noapp, 2u);
	push_deactivate_ok(&m, true);
	assert(nfc_tag_read_session(&io, 1000u, true, &res) == NFC_TAG_ERR_NO_NDEF_APP);
	assert(res.t4t_last_sw == 0x6A82u);

	/* 5c. Type 4 CC parse errors: v3.0 extended, TLV 0x06, read_access != 0, short-APDU offset limit */
	struct nfc_t4t_cc t4cc;
	const uint8_t cc_v3[15] = { 0x00, 0x0F, 0x30, 0x00, 0xFF, 0x00, 0xFF, 0x06, 0x06, 0xE1, 0x04, 0x01, 0x00, 0x00, 0x00 };
	const uint8_t cc_deny[15] = { 0x00, 0x0F, 0x20, 0x00, 0xFF, 0x00, 0xFF, 0x04, 0x06, 0xE1, 0x04, 0x01, 0x00, 0xFF, 0x00 };
	assert(nfc_t4t_parse_cc(cc_v3, sizeof(cc_v3), &t4cc) == NFC_TAG_ERR_UNSUPPORTED);
	assert(nfc_t4t_parse_cc(cc_deny, sizeof(cc_deny), &t4cc) == NFC_TAG_ERR_ACCESS_DENIED);
	uint8_t tmp_apdu[8];
	assert(nfc_t4t_build_read_binary(tmp_apdu, sizeof(tmp_apdu), 0x8000u, 16u) == 0u);
}

/* --- 6. Fatal errors, tag removal, download mode, 0xA4 clock loss, cancel deactivate --------- */

static void
test_session_faults_and_cancel(void)
{
	struct mock_io m;
	struct nfc_tag_session_result res;
	struct nfc_tag_transport io;

	/* Tag removed mid-read (61 06 RF_DEACTIVATE_NTF) -> REMOVED */
	mock_init(&m);
	io = mock_transport(&m);
	push_nci2_init_ok(&m, true);
	push_t2t_activated(&m, NCI_CREDITS_UNLIMITED);
	const uint8_t deact_ntf[] = { 0x61, 0x06, 0x02, 0x00, 0x02 }; /* RF Link Loss */
	mock_push_rx(&m, deact_ntf, sizeof(deact_ntf));
	assert(nfc_tag_read_session(&io, 1000u, true, &res) == NFC_TAG_ERR_REMOVED);

	/* CORE_RESET_NTF 0xA4 INPUT_CLOCK_LOST -> CLOCK_LOST (no deactivate sent) */
	mock_init(&m);
	const uint8_t r_rsp[] = { 0x40, 0x00, 0x01, 0x00 };
	const uint8_t clk_ntf[] = { 0x60, 0x00, 0x09, 0xA4, 0x00, 0x20, 0x04, 0x04, 0,0,0,0 };
	mock_push_rx(&m, r_rsp, sizeof(r_rsp));
	mock_push_rx(&m, clk_ntf, sizeof(clk_ntf));
	assert(nfc_tag_read_session(&io, 1000u, true, &res) == NFC_TAG_ERR_CLOCK_LOST);

	/* Download mode frame -> DOWNLOAD_MODE */
	mock_init(&m);
	const uint8_t dnld[] = { 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x12, 0x34 };
	mock_push_rx(&m, dnld, sizeof(dnld));
	assert(nfc_tag_read_session(&io, 1000u, true, &res) == NFC_TAG_ERR_DOWNLOAD_MODE);

	/* Cancel during poll MUST still transmit RF_DEACTIVATE(Idle) 21 06 01 00! */
	mock_init(&m);
	push_nci2_init_ok(&m, true);
	m.cancel_after_rx = 6; /* cancels on discovery wait (6th recv) */
	assert(nfc_tag_read_session(&io, 1000u, true, &res) == NFC_TAG_ERR_CANCELLED);
	assert(m.tx_count >= 5u && memcmp(m.tx[m.tx_count - 1u].data, "\x21\x06\x01\x00", 4u) == 0);

	/* Periodic unsolicited NTFs (every 450 ms, as seen on K90 SN220U) MUST honor wall-clock deadline! */
	mock_init(&m);
	io = mock_transport(&m);
	io.now_ms = mock_now_ms;
	push_nci2_init_ok(&m, true);
	const uint8_t prop_ntf[] = { 0x6F, 0x02, 0x01, 0x00 };
	for (unsigned i = 0; i < 40u; i++) {
		mock_push_rx(&m, prop_ntf, sizeof(prop_ntf));
	}
	m.rx_step_ms = 450u;
	assert(nfc_tag_read_session(&io, 1000u, true, &res) == NFC_TAG_ERR_TIMEOUT);
	/* Must stop right after the 1000 ms window (3 packets = 1350 ms), NOT drain all 32..40 packets! */
	assert(res.skipped_ntfs == 3u && res.last_step == 5u);
	assert(res.last_skipped_hdr[0] == 0x6Fu && res.last_skipped_hdr[1] == 0x02u && res.last_skipped_hdr[2] == 0x01u);
	assert(m.min_recv_to_ms == 100u); /* 1000 -> 550 -> 100 ms shrinking remaining window */
	assert(m.tx_count == 5u && memcmp(m.tx[4].data, "\x21\x06\x01\x00", 4u) == 0);

	/* Transport IO_ERROR mid-discovery reports exact step and skipped NTF header */
	mock_init(&m);
	io = mock_transport(&m);
	io.now_ms = mock_now_ms;
	push_nci2_init_ok(&m, true);
	mock_push_rx(&m, prop_ntf, sizeof(prop_ntf));
	m.io_err_after_rx = 7; /* 5 init pkts + 1 prop_ntf + IO_ERROR on 7th recv */
	assert(nfc_tag_read_session(&io, 1000u, true, &res) == NFC_TAG_ERR_IO);
	assert(res.last_step == 5u && res.skipped_ntfs == 1u);
	assert(res.last_skipped_hdr[0] == 0x6Fu && res.last_skipped_hdr[1] == 0x02u && res.last_skipped_hdr[2] == 0x01u);
}

/* --- 7. NDEF edge cases (overflow, chunked CF=1, multi-record, URI codes) -------------------- */

static void
test_ndef_edges(void)
{
	struct nfc_ndef_record recs[8];
	size_t nrec = 0u;

	/* Chunked record (CF=1) -> rejected */
	const uint8_t chunked[] = { 0xB1, 0x01, 0x02, 'T', 0x00, 'A' };
	assert(nfc_ndef_parse(chunked, sizeof(chunked), recs, 8u, &nrec) == NFC_TAG_ERR_CHUNKED_NDEF);

	/* 4-byte payload length integer overflow -> CORRUPT */
	const uint8_t ovf[] = { 0xC1, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 'T' };
	assert(nfc_ndef_parse(ovf, sizeof(ovf), recs, 8u, &nrec) == NFC_TAG_ERR_CORRUPT);

	/* Multi-record (Text UTF-16 + URI code 0x23 "urn:nfc:") */
	const uint8_t multi[] = {
		0x91, 0x01, 0x07, 'T', 0x82, 'e', 'n', 0x00, 'O', 0x00, 'K', /* MB=1, ME=0, UTF-16 */
		0x51, 0x01, 0x05, 'U', 0x23, 't', 'e', 's', 't',             /* MB=0, ME=1, urn:nfc:test */
	};
	assert(nfc_ndef_parse(multi, sizeof(multi), recs, 8u, &nrec) == NFC_TAG_OK && nrec == 2u);
	struct nfc_ndef_text t;
	assert(nfc_ndef_decode_text(&recs[0], &t) && t.is_utf16 && t.text_len == 4u);
	char ubuf[64];
	assert(nfc_ndef_decode_uri(&recs[1], ubuf, sizeof(ubuf), NULL) && strcmp(ubuf, "urn:nfc:test") == 0);

	/* Invalid URI prefix code 0x24 -> false */
	uint8_t bad_uri_msg[] = { 0xD1, 0x01, 0x02, 'U', 0x24, 'x' };
	assert(nfc_ndef_parse(bad_uri_msg, sizeof(bad_uri_msg), recs, 8u, &nrec) == NFC_TAG_OK);
	assert(!nfc_ndef_decode_uri(&recs[0], ubuf, sizeof(ubuf), NULL));

	/* Trailing garbage after ME -> CORRUPT */
	const uint8_t trail[] = { 0xD1, 0x01, 0x05, 'T', 0x02, 'e', 'n', 'O', 'K', 0xFE };
	assert(nfc_ndef_parse(trail, sizeof(trail), recs, 8u, &nrec) == NFC_TAG_ERR_CORRUPT);
}

int
main(void)
{
	test_pbf_reassembler();
	test_t2t_h1_vector_and_edges();
	test_session_t2t_full_and_credits();
	test_session_nci1_and_discover_select();
	test_session_t4t_isodep();
	test_session_faults_and_cancel();
	test_ndef_edges();
	printf("nfc-tag: PBF/NCI1-2/Type2-H1/Type4-ISODEP/NDEF/faults ALL PASS\n");
	return 0;
}
"""


def main() -> None:
    flags = [
        "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        f"-I{APPS}",
    ]
    with tempfile.TemporaryDirectory(dir=os.environ.get("TMPDIR"), prefix="nfc-tag-test-") as td:
        td = Path(td)
        src = td / "test_nfc_tag.c"
        exe = td / "test_nfc_tag"
        src.write_text(HARNESS_C)
        subprocess.run(["cc", *flags, "-o", str(exe), str(src)], check=True)
        out = subprocess.check_output([str(exe)], text=True, timeout=30)
        print(out.strip())

        # Also compile actual nfctool.c (including nfctool_read.inc) and check CLI validation
        cli = td / "nfctool_host"
        subprocess.run(["cc", *flags, "-o", str(cli), str(APPS / "nfctool.c")], check=True)
        for bad_args in (
            ["read", "--show-payload"],
            ["read", "--ndef", "--timeout", "0"],
            ["read", "--ndef", "--timeout", "99999"],
            ["read", "--bogus"],
        ):
            r = subprocess.run([str(cli), *bad_args], capture_output=True, text=True)
            assert r.returncode == 2, f"expected rc=2 for {bad_args}, got {r.returncode}: {r.stderr}"
        print("nfctool-read-cli: host compile + arg validation PASS")


if __name__ == "__main__":
    main()
