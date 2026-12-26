/*
 * nfc_tag.h: pure C11 NCI 1.x/2.x PBF reassembler, NFC-A Poll discovery &
 * activation codecs, credit flow control, and end-to-end tag read session
 * for REDMI K90 (annibale, NXP SN220U).
 *
 * Host-testable with zero OS dependencies (standard C11 headers only).
 * Implements docs/plan/2026-12-20-nonstandard-peripherals-design.md §6 & §10.2.
 */
#ifndef _ANNIBALE_NFC_TAG_H_
#define _ANNIBALE_NFC_TAG_H_

#include "nfc_ndef.h"

/* --- NCI 1.x CORE_INIT helpers --------------------------------------------------------------- */

static inline size_t
nci_build_core_init_v1(uint8_t *out, size_t cap)
{
	if (out == NULL || cap < 3u) {
		return 0u;
	}
	out[0] = nci_make_b0(NCI_MT_CMD, 0u, NCI_GID_CORE);
	out[1] = NCI_OID_CORE_INIT;
	out[2] = 0x00u;
	return 3u;
}

static inline bool
nci_parse_core_init_rsp_v1(const uint8_t *buf, size_t len, struct nci_core_init_rsp *out)
{
	const uint8_t *p;
	size_t plen;
	size_t n;

	if (out == NULL || !nci_is_ctrl(buf, len, NCI_MT_RSP, NCI_GID_CORE, NCI_OID_CORE_INIT)) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	p = buf + NCI_HDR_LEN;
	plen = buf[2];
	if (plen < 1u) {
		return false;
	}
	out->status = p[0];
	if (out->status != NCI_STATUS_OK && plen == 1u) {
		out->has_details = false;
		return true;
	}
	if (plen < 6u) {
		return false;
	}
	out->features = (uint32_t)p[1] | ((uint32_t)p[2] << 8) |
	    ((uint32_t)p[3] << 16) | ((uint32_t)p[4] << 24);
	out->num_rf_ifaces = p[5];
	n = (size_t)out->num_rf_ifaces;
	if (plen != 17u + n) {
		return false;
	}
	for (size_t i = 0; i < n; i++) {
		if (out->stored_rf_ifaces < NCI_INIT_MAX_IFACES) {
			out->rf_ifaces[out->stored_rf_ifaces++].iface = p[6u + i];
		}
	}
	out->max_logical_conns = p[6u + n];
	out->max_routing_table_size = (uint16_t)((uint16_t)p[7u + n] | ((uint16_t)p[8u + n] << 8));
	out->max_ctrl_payload = p[9u + n];
	out->has_details = true;
	return true;
}

static inline bool
nci_core_init_supports_iface(const struct nci_core_init_rsp *rsp, uint8_t iface)
{
	if (rsp == NULL || !rsp->has_details) {
		return false;
	}
	for (uint8_t i = 0; i < rsp->stored_rf_ifaces; i++) {
		if (rsp->rf_ifaces[i].iface == iface) {
			return true;
		}
	}
	return false;
}

/* --- NCI PBF reassembler (Control & Data, max 4096 B) ---------------------------------------- */

enum nci_reasm_state {
	NCI_REASM_MORE = 0,
	NCI_REASM_COMPLETE = 1,
	NCI_REASM_ERR_INVALID = -1,
	NCI_REASM_ERR_INTERLEAVE = -2,
	NCI_REASM_ERR_OVERFLOW = -3,
};

struct nci_msg {
	uint8_t mt;
	uint8_t gid_or_conn; /* GID for Control, ConnID for Data */
	uint8_t oid;         /* OID for Control, 0 for Data */
	size_t  len;
	const uint8_t *payload;
};

struct nci_reasm {
	bool    active;
	uint8_t mt;
	uint8_t gid_or_conn;
	uint8_t oid;
	size_t  len;
	uint8_t buf[NCI_REASM_MAX_PAYLOAD];
};

static inline void
nci_reasm_reset(struct nci_reasm *r)
{
	if (r != NULL) {
		r->active = false;
		r->len = 0u;
	}
}

static inline int
nci_reasm_feed(struct nci_reasm *r, const uint8_t *pkt, size_t pkt_len, struct nci_msg *out)
{
	uint8_t mt, pbf, key1, key2;
	size_t plen;

	if (r == NULL || out == NULL || !nci_pkt_valid(pkt, pkt_len)) {
		return NCI_REASM_ERR_INVALID;
	}
	mt = nci_mt(pkt[0]);
	pbf = nci_pbf(pkt[0]);
	key1 = (mt == NCI_MT_DATA) ? nci_conn_id(pkt[0]) : nci_gid(pkt[0]);
	key2 = (mt == NCI_MT_DATA) ? 0u : nci_oid(pkt[1]);
	plen = (size_t)pkt[2];

	if (!r->active) {
		r->mt = mt;
		r->gid_or_conn = key1;
		r->oid = key2;
		r->len = 0u;
	} else if (r->mt != mt || r->gid_or_conn != key1 || r->oid != key2) {
		r->active = false;
		r->len = 0u;
		return NCI_REASM_ERR_INTERLEAVE;
	}

	if (plen > NCI_REASM_MAX_PAYLOAD - r->len) {
		r->active = false;
		r->len = 0u;
		return NCI_REASM_ERR_OVERFLOW;
	}
	if (plen > 0u) {
		memcpy(r->buf + r->len, pkt + NCI_HDR_LEN, plen);
		r->len += plen;
	}
	if (pbf != 0u) {
		r->active = true;
		return NCI_REASM_MORE;
	}
	r->active = false;
	out->mt = r->mt;
	out->gid_or_conn = r->gid_or_conn;
	out->oid = r->oid;
	out->len = r->len;
	out->payload = r->buf;
	return NCI_REASM_COMPLETE;
}

/* --- Poll discovery, select, activation, credits, error codecs ------------------------------- */

static inline size_t
nci_build_rf_discover_map_isodep(uint8_t *out, size_t cap)
{
	if (out == NULL || cap < 7u) {
		return 0u;
	}
	/* 21 00 04 01  04 01 02: 1 mapping (ISO-DEP, Poll, ISO-DEP interface) */
	out[0] = nci_make_b0(NCI_MT_CMD, 0u, NCI_GID_RF);
	out[1] = NCI_OID_RF_DISCOVER_MAP;
	out[2] = 0x04u;
	out[3] = 0x01u;
	out[4] = NCI_RF_PROTO_ISO_DEP;
	out[5] = NCI_RF_MAP_MODE_POLL;
	out[6] = NCI_RF_IFACE_ISO_DEP;
	return 7u;
}

static inline size_t
nci_build_rf_discover_poll_a(uint8_t *out, size_t cap)
{
	if (out == NULL || cap < 6u) {
		return 0u;
	}
	/* 21 03 03 01  00 01: 1 config (NFC-A Passive Poll, freq 1) */
	out[0] = nci_make_b0(NCI_MT_CMD, 0u, NCI_GID_RF);
	out[1] = NCI_OID_RF_DISCOVER;
	out[2] = 0x03u;
	out[3] = 0x01u;
	out[4] = NCI_DISC_MODE_POLL_A;
	out[5] = 0x01u;
	return 6u;
}

static inline size_t
nci_build_rf_discover_select(uint8_t *out, size_t cap, uint8_t disc_id, uint8_t proto, uint8_t iface)
{
	if (out == NULL || cap < 6u || disc_id == 0u || disc_id == 0xFFu) {
		return 0u;
	}
	out[0] = nci_make_b0(NCI_MT_CMD, 0u, NCI_GID_RF);
	out[1] = NCI_OID_RF_DISCOVER_SELECT;
	out[2] = 0x03u;
	out[3] = disc_id;
	out[4] = proto;
	out[5] = iface;
	return 6u;
}

static inline size_t
nci_build_data_pkt(uint8_t *out, size_t cap, uint8_t conn_id, bool pbf,
    const uint8_t *payload, size_t payload_len)
{
	if (out == NULL || conn_id > 0x0Fu || payload_len > NCI_MAX_PAYLOAD ||
	    cap < NCI_HDR_LEN + payload_len || (payload_len > 0u && payload == NULL)) {
		return 0u;
	}
	out[0] = nci_make_b0(NCI_MT_DATA, pbf ? 1u : 0u, conn_id);
	out[1] = 0x00u;
	out[2] = (uint8_t)payload_len;
	if (payload_len > 0u) {
		memcpy(out + NCI_HDR_LEN, payload, payload_len);
	}
	return NCI_HDR_LEN + payload_len;
}

struct nci_nfca_poll_params {
	bool    valid;
	uint8_t sens_res[2];
	uint8_t uid_len;
	uint8_t uid[NFC_TAG_MAX_UID];
	bool    has_sak;
	uint8_t sak;
};

static inline bool
nci_parse_nfca_poll_params(const uint8_t *tp, size_t tpl, struct nci_nfca_poll_params *out)
{
	size_t pos;
	uint8_t uid_len, sel_len;

	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	if (tp == NULL || tpl < 4u) {
		return false;
	}
	out->sens_res[0] = tp[0];
	out->sens_res[1] = tp[1];
	uid_len = tp[2];
	if (uid_len > NFC_TAG_MAX_UID || 3u + (size_t)uid_len + 1u > tpl) {
		return false;
	}
	if (uid_len > 0u) {
		memcpy(out->uid, tp + 3u, uid_len);
	}
	out->uid_len = uid_len;
	pos = 3u + (size_t)uid_len;
	sel_len = tp[pos++];
	if (sel_len > 1u || pos + (size_t)sel_len > tpl) {
		return false;
	}
	if (sel_len == 1u) {
		out->has_sak = true;
		out->sak = tp[pos++];
	}
	/* NCI 2.0 optional HRx (0 or 2 bytes) may follow on some tags; reject garbage lengths. */
	if (pos != tpl && pos + 2u != tpl) {
		return false;
	}
	out->valid = true;
	return true;
}

struct nci_rf_discover_ntf {
	uint8_t disc_id;
	uint8_t rf_proto;
	uint8_t rf_tech_mode;
	uint8_t ntf_type; /* 0 = last, 1 = more, 2 = last (limit) */
	struct nci_nfca_poll_params nfca;
};

static inline bool
nci_parse_rf_discover_ntf(const uint8_t *payload, size_t plen, struct nci_rf_discover_ntf *out)
{
	size_t tpl;

	if (payload == NULL || out == NULL || plen < 5u) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	tpl = (size_t)payload[3];
	if (5u + tpl != plen || payload[4u + tpl] > 2u) {
		return false;
	}
	out->disc_id = payload[0];
	out->rf_proto = payload[1];
	out->rf_tech_mode = payload[2];
	out->ntf_type = payload[4u + tpl];
	if (out->rf_tech_mode == NCI_DISC_MODE_POLL_A) {
		if (!nci_parse_nfca_poll_params(payload + 4u, tpl, &out->nfca)) {
			return false;
		}
	}
	return true;
}

struct nci_rf_activated_ntf {
	uint8_t disc_id;
	uint8_t rf_iface;
	uint8_t rf_proto;
	uint8_t act_tech_mode;
	uint8_t max_data_payload;
	uint8_t initial_credits;
	uint8_t data_exch_tech_mode;
	uint8_t tx_bitrate;
	uint8_t rx_bitrate;
	struct nci_nfca_poll_params nfca;
};

static inline bool
nci_parse_rf_intf_activated_ntf(const uint8_t *payload, size_t plen, struct nci_rf_activated_ntf *out)
{
	size_t tpl, apl, pos;

	if (payload == NULL || out == NULL || plen < 11u) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->disc_id = payload[0];
	out->rf_iface = payload[1];
	out->rf_proto = payload[2];
	out->act_tech_mode = payload[3];
	out->max_data_payload = payload[4];
	out->initial_credits = payload[5];
	tpl = (size_t)payload[6];
	if (11u + tpl > plen) {
		return false;
	}
	if (out->act_tech_mode == NCI_DISC_MODE_POLL_A && tpl > 0u) {
		if (!nci_parse_nfca_poll_params(payload + 7u, tpl, &out->nfca)) {
			return false;
		}
	}
	pos = 7u + tpl;
	out->data_exch_tech_mode = payload[pos++];
	out->tx_bitrate = payload[pos++];
	out->rx_bitrate = payload[pos++];
	apl = (size_t)payload[pos++];
	if (pos + apl != plen) {
		return false;
	}
	return true;
}

struct nci_conn_credits {
	bool     unlimited;
	uint32_t available;
};

static inline void
nci_credits_init(struct nci_conn_credits *c, uint8_t initial)
{
	if (c == NULL) {
		return;
	}
	c->unlimited = (initial == NCI_CREDITS_UNLIMITED);
	c->available = c->unlimited ? 0u : (uint32_t)initial;
}

static inline bool
nci_credits_apply_ntf(struct nci_conn_credits *c, uint8_t target_conn_id,
    const uint8_t *payload, size_t plen)
{
	uint8_t n;

	if (c == NULL || payload == NULL || plen < 1u) {
		return false;
	}
	n = payload[0];
	if (1u + 2u * (size_t)n != plen) {
		return false;
	}
	if (c->unlimited) {
		return true;
	}
	for (uint8_t i = 0; i < n; i++) {
		uint8_t cid = payload[1u + 2u * (size_t)i];
		uint8_t add = payload[2u + 2u * (size_t)i];
		if (cid == target_conn_id) {
			if (c->available <= 0xFFFFu - (uint32_t)add) {
				c->available += (uint32_t)add;
			}
		}
	}
	return true;
}

static inline bool
nci_credits_take(struct nci_conn_credits *c)
{
	if (c == NULL) {
		return false;
	}
	if (c->unlimited) {
		return true;
	}
	if (c->available == 0u) {
		return false;
	}
	c->available--;
	return true;
}

/* --- End-to-end Tag Read Session (abstract transport for device + host tests) ---------------- */

struct nfc_tag_transport {
	void *ctx;
	int  (*send_pkt)(void *ctx, const uint8_t *pkt, size_t len);
	/* Returns packet len > 0, or negative nfc_tag_err (TIMEOUT/CANCELLED/IO). */
	int  (*recv_pkt)(void *ctx, uint8_t *buf, size_t cap, uint32_t timeout_ms);
	bool (*is_cancelled)(void *ctx);
	void (*sleep_ms)(void *ctx, uint32_t ms);
	/* Optional monotonic ms clock to bound wait loops across unsolicited NTFs. */
	uint64_t (*now_ms)(void *ctx);
};

struct nfc_tag_session_result {
	uint8_t nci_version;
	bool    is_nci2;
	bool    activated;
	struct nci_rf_activated_ntf act;
	uint16_t t4t_last_sw;
	size_t  t2t_data_size;
	size_t  ndef_len;
	uint8_t ndef_buf[NFC_TAG_MAX_NDEF];
	uint8_t last_step;
	uint32_t skipped_ntfs;
	uint8_t last_skipped_hdr[3];
};

static inline uint32_t
nfc_tag_rem_ms(const struct nfc_tag_transport *io, uint64_t deadline, uint32_t fallback_ms, bool *expired)
{
	*expired = false;
	if (io->now_ms == NULL) {
		return fallback_ms;
	}
	uint64_t now = io->now_ms(io->ctx);
	if (now >= deadline) {
		*expired = true;
		return 0u;
	}
	uint64_t rem = deadline - now;
	return rem > (uint64_t)fallback_ms ? fallback_ms : (uint32_t)rem;
}

static inline void
nfc_tag_note_skipped(struct nfc_tag_session_result *res, const struct nci_msg *msg)
{
	res->skipped_ntfs++;
	res->last_skipped_hdr[0] = nci_make_b0(msg->mt, 0u, msg->gid_or_conn);
	res->last_skipped_hdr[1] = msg->oid;
	res->last_skipped_hdr[2] = msg->len > 255u ? 255u : (uint8_t)msg->len;
}

static inline int
nfc_tag_recv_msg(const struct nfc_tag_transport *io, struct nci_reasm *reasm,
    uint32_t timeout_ms, bool allow_reset_ntf, bool ignore_cancel, struct nci_msg *msg_out)
{
	uint8_t raw[NCI_MAX_PACKET];

	for (unsigned seg = 0; seg < 64u; seg++) {
		int n, rrc;
		if (!ignore_cancel && io->is_cancelled != NULL && io->is_cancelled(io->ctx)) {
			return NFC_TAG_ERR_CANCELLED;
		}
		n = io->recv_pkt(io->ctx, raw, sizeof(raw), timeout_ms);
		if (n < 0) {
			return n;
		}
		if (nci_is_download_mode_frame(raw, (size_t)n)) {
			return NFC_TAG_ERR_DOWNLOAD_MODE;
		}
		if (!nci_pkt_valid(raw, (size_t)n)) {
			return NFC_TAG_ERR_PROTO;
		}
		rrc = nci_reasm_feed(reasm, raw, (size_t)n, msg_out);
		if (rrc == NCI_REASM_ERR_INTERLEAVE) {
			return NFC_TAG_ERR_INTERLEAVE;
		}
		if (rrc == NCI_REASM_ERR_OVERFLOW) {
			return NFC_TAG_ERR_OVERFLOW;
		}
		if (rrc < 0) {
			return NFC_TAG_ERR_PROTO;
		}
		if (rrc == NCI_REASM_MORE) {
			continue;
		}
		if (msg_out->mt == NCI_MT_NTF && msg_out->gid_or_conn == NCI_GID_CORE &&
		    msg_out->oid == NCI_OID_CORE_RESET) {
			uint8_t trig = msg_out->len >= 1u ? msg_out->payload[0] : 0u;
			if (trig == NCI_RESET_TRIG_NXP_CLK_LOST) {
				return NFC_TAG_ERR_CLOCK_LOST;
			}
			if (trig == NCI_RESET_TRIG_UNRECOVERABLE || trig >= 0xA0u) {
				return NFC_TAG_ERR_UNEXPECTED_RESET;
			}
			if (!allow_reset_ntf) {
				return NFC_TAG_ERR_UNEXPECTED_RESET;
			}
		}
		return NFC_TAG_OK;
	}
	return NFC_TAG_ERR_OVERFLOW;
}

static inline int
nfc_tag_send_ctrl_wait_rsp(const struct nfc_tag_transport *io, struct nci_reasm *reasm,
    const uint8_t *cmd, size_t cmd_len, uint32_t timeout_ms, uint32_t post_tx_ms,
    bool allow_reset_ntf, struct nci_msg *rsp_out)
{
	uint8_t gid, oid;
	int err;

	if (!nci_pkt_valid(cmd, cmd_len) || nci_is_forbidden_reset_config(cmd, cmd_len)) {
		return NFC_TAG_ERR_INVALID;
	}
	err = io->send_pkt(io->ctx, cmd, cmd_len);
	if (err != NFC_TAG_OK) {
		return err;
	}
	if (post_tx_ms > 0u && io->sleep_ms != NULL) {
		io->sleep_ms(io->ctx, post_tx_ms);
	}
	gid = nci_gid(cmd[0]);
	oid = nci_oid(cmd[1]);
	for (unsigned i = 0; i < NFC_TAG_MAX_LOOP_PKTS; i++) {
		err = nfc_tag_recv_msg(io, reasm, timeout_ms, allow_reset_ntf, false, rsp_out);
		if (err != NFC_TAG_OK) {
			return err;
		}
		if (rsp_out->mt == NCI_MT_RSP && rsp_out->gid_or_conn == gid && rsp_out->oid == oid) {
			return NFC_TAG_OK;
		}
		if (rsp_out->mt == NCI_MT_NTF && rsp_out->gid_or_conn == NCI_GID_CORE &&
		    rsp_out->oid == NCI_OID_CORE_INTF_ERROR) {
			return NFC_TAG_ERR_RF_ERROR;
		}
	}
	return NFC_TAG_ERR_PROTO;
}

static inline int
nfc_tag_data_xchg(const struct nfc_tag_transport *io, struct nci_reasm *reasm,
    struct nci_conn_credits *credits, uint8_t max_payload, uint32_t timeout_ms,
    const uint8_t *tx, size_t tx_len, struct nci_msg *rx_out)
{
	uint8_t pkt[NCI_MAX_PACKET];
	size_t off = 0u;
	int err;

	if (max_payload == 0u) {
		return NFC_TAG_ERR_PROTO;
	}
	while (off < tx_len) {
		size_t chunk = tx_len - off;
		bool pbf = false;
		if (chunk > (size_t)max_payload) {
			chunk = (size_t)max_payload;
			pbf = true;
		}
		/* Wait for credit before transmitting if ConnID 0 has 0 credits. */
		for (unsigned wait_i = 0; !nci_credits_take(credits); wait_i++) {
			struct nci_msg ntf;
			if (wait_i >= NFC_TAG_MAX_LOOP_PKTS) {
				return NFC_TAG_ERR_NO_CREDITS;
			}
			err = nfc_tag_recv_msg(io, reasm, timeout_ms, false, false, &ntf);
			if (err == NFC_TAG_ERR_TIMEOUT) {
				return NFC_TAG_ERR_NO_CREDITS;
			}
			if (err != NFC_TAG_OK) {
				return err;
			}
			if (ntf.mt == NCI_MT_NTF && ntf.gid_or_conn == NCI_GID_CORE &&
			    ntf.oid == NCI_OID_CORE_CONN_CREDITS) {
				if (!nci_credits_apply_ntf(credits, NCI_CONN_ID_STATIC_RF, ntf.payload, ntf.len)) {
					return NFC_TAG_ERR_PROTO;
				}
			} else if (ntf.mt == NCI_MT_NTF && ntf.gid_or_conn == NCI_GID_RF &&
			    ntf.oid == NCI_OID_RF_DEACTIVATE) {
				return NFC_TAG_ERR_REMOVED;
			} else if (ntf.mt == NCI_MT_NTF && ntf.gid_or_conn == NCI_GID_CORE &&
			    (ntf.oid == NCI_OID_CORE_INTF_ERROR || ntf.oid == NCI_OID_CORE_GENERIC_ERROR)) {
				return NFC_TAG_ERR_RF_ERROR;
			}
		}

		size_t plen = nci_build_data_pkt(pkt, sizeof(pkt), NCI_CONN_ID_STATIC_RF, pbf, tx + off, chunk);
		if (plen == 0u) {
			return NFC_TAG_ERR_INVALID;
		}
		err = io->send_pkt(io->ctx, pkt, plen);
		if (err != NFC_TAG_OK) {
			return err;
		}
		off += chunk;
	}

	for (unsigned i = 0; i < NFC_TAG_MAX_LOOP_PKTS; i++) {
		err = nfc_tag_recv_msg(io, reasm, timeout_ms, false, false, rx_out);
		if (err != NFC_TAG_OK) {
			return err;
		}
		if (rx_out->mt == NCI_MT_DATA && rx_out->gid_or_conn == NCI_CONN_ID_STATIC_RF) {
			return NFC_TAG_OK;
		}
		if (rx_out->mt == NCI_MT_NTF && rx_out->gid_or_conn == NCI_GID_CORE &&
		    rx_out->oid == NCI_OID_CORE_CONN_CREDITS) {
			if (!nci_credits_apply_ntf(credits, NCI_CONN_ID_STATIC_RF, rx_out->payload, rx_out->len)) {
				return NFC_TAG_ERR_PROTO;
			}
		} else if (rx_out->mt == NCI_MT_NTF && rx_out->gid_or_conn == NCI_GID_RF &&
		    rx_out->oid == NCI_OID_RF_DEACTIVATE) {
			return NFC_TAG_ERR_REMOVED;
		} else if (rx_out->mt == NCI_MT_NTF && rx_out->gid_or_conn == NCI_GID_CORE &&
		    (rx_out->oid == NCI_OID_CORE_INTF_ERROR || rx_out->oid == NCI_OID_CORE_GENERIC_ERROR)) {
			return NFC_TAG_ERR_RF_ERROR;
		}
	}
	return NFC_TAG_ERR_PROTO;
}

static inline int
nfc_tag_read_t2t(const struct nfc_tag_transport *io, struct nci_reasm *reasm,
    struct nci_conn_credits *credits, uint32_t timeout_ms, struct nfc_tag_session_result *res)
{
	uint8_t data[NFC_T2T_MAX_DATA_BYTES];
	uint8_t pages[16];
	uint8_t cmd[2] = { 0x30u, 0x03u };
	struct nci_msg rx;
	struct nfc_t2t_cc cc;
	size_t filled;
	uint32_t page;
	int err;

	err = nfc_tag_data_xchg(io, reasm, credits, res->act.max_data_payload, timeout_ms, cmd, 2u, &rx);
	if (err != NFC_TAG_OK) {
		return err;
	}
	err = nfc_t2t_unwrap_read_rx(rx.payload, rx.len, pages);
	if (err != NFC_TAG_OK) {
		return err;
	}
	err = nfc_t2t_parse_cc(pages, &cc);
	if (err != NFC_TAG_OK) {
		return err;
	}
	res->t2t_data_size = cc.data_size;

	filled = cc.data_size < 12u ? cc.data_size : 12u;
	memcpy(data, pages + 4u, filled);
	page = 7u;
	while (filled < cc.data_size) {
		size_t take;
		if (page > 255u) {
			return NFC_TAG_ERR_UNSUPPORTED;
		}
		cmd[1] = (uint8_t)page;
		err = nfc_tag_data_xchg(io, reasm, credits, res->act.max_data_payload, timeout_ms, cmd, 2u, &rx);
		if (err != NFC_TAG_OK) {
			return err;
		}
		err = nfc_t2t_unwrap_read_rx(rx.payload, rx.len, pages);
		if (err != NFC_TAG_OK) {
			return err;
		}
		take = cc.data_size - filled;
		if (take > 16u) {
			take = 16u;
		}
		memcpy(data + filled, pages, take);
		filled += take;
		page += 4u;
	}

	return nfc_t2t_extract_ndef(data, cc.data_size, res->ndef_buf, sizeof(res->ndef_buf), &res->ndef_len);
}

static inline int
nfc_tag_t4t_apdu(const struct nfc_tag_transport *io, struct nci_reasm *reasm,
    struct nci_conn_credits *credits, uint8_t max_payload, uint32_t timeout_ms,
    const uint8_t *apdu, size_t apdu_len, struct nci_msg *rx_out, uint16_t *sw_out, size_t *dlen_out)
{
	int err = nfc_tag_data_xchg(io, reasm, credits, max_payload, timeout_ms, apdu, apdu_len, rx_out);
	if (err != NFC_TAG_OK) {
		return err;
	}
	if (!nfc_t4t_check_rapdu(rx_out->payload, rx_out->len, sw_out, dlen_out)) {
		return NFC_TAG_ERR_PROTO;
	}
	return NFC_TAG_OK;
}

static inline bool
nfc_tag_err_is_fatal(int err)
{
	return err == NFC_TAG_ERR_DOWNLOAD_MODE ||
	       err == NFC_TAG_ERR_CLOCK_LOST ||
	       err == NFC_TAG_ERR_UNEXPECTED_RESET ||
	       err == NFC_TAG_ERR_IO;
}

static inline int
nfc_tag_read_t4t(const struct nfc_tag_transport *io, struct nci_reasm *reasm,
    struct nci_conn_credits *credits, uint32_t timeout_ms, struct nfc_tag_session_result *res)
{
	uint8_t apdu[16];
	uint8_t cc_buf[NFC_T4T_MAX_CC_LEN];
	struct nci_msg rx;
	struct nfc_t4t_cc cc;
	uint16_t sw = 0u, cclen, nlen;
	size_t alen, dlen = 0u, off;
	int err;

	if (res->act.max_data_payload < 3u) {
		return NFC_TAG_ERR_PROTO;
	}

	/* 1. SELECT NDEF Application */
	alen = nfc_t4t_build_select_ndef_app(apdu, sizeof(apdu));
	err = nfc_tag_t4t_apdu(io, reasm, credits, res->act.max_data_payload, timeout_ms,
	    apdu, alen, &rx, &sw, &dlen);
	if (err != NFC_TAG_OK) {
		return err;
	}
	res->t4t_last_sw = sw;
	if (sw == 0x6A82u) {
		return NFC_TAG_ERR_NO_NDEF_APP;
	}
	if (sw != 0x9000u) {
		return NFC_TAG_ERR_APDU_STATUS;
	}

	/* 2. SELECT CC File (E103) */
	alen = nfc_t4t_build_select_file(apdu, sizeof(apdu), 0xE103u);
	err = nfc_tag_t4t_apdu(io, reasm, credits, res->act.max_data_payload, timeout_ms,
	    apdu, alen, &rx, &sw, &dlen);
	if (err != NFC_TAG_OK) {
		return err;
	}
	res->t4t_last_sw = sw;
	if (sw != 0x9000u) {
		return NFC_TAG_ERR_APDU_STATUS;
	}

	/* 3. READ BINARY 2-byte CCLEN */
	alen = nfc_t4t_build_read_binary(apdu, sizeof(apdu), 0u, 2u);
	err = nfc_tag_t4t_apdu(io, reasm, credits, res->act.max_data_payload, timeout_ms,
	    apdu, alen, &rx, &sw, &dlen);
	if (err != NFC_TAG_OK) {
		return err;
	}
	res->t4t_last_sw = sw;
	if (sw != 0x9000u || dlen != 2u) {
		return sw != 0x9000u ? NFC_TAG_ERR_APDU_STATUS : NFC_TAG_ERR_CORRUPT;
	}
	cclen = nfc_be16(rx.payload);
	if (cclen < 15u || cclen > NFC_T4T_MAX_CC_LEN) {
		return NFC_TAG_ERR_CORRUPT;
	}
	cc_buf[0] = rx.payload[0];
	cc_buf[1] = rx.payload[1];

	/* 4. Read remaining CC bytes */
	off = 2u;
	while (off < (size_t)cclen) {
		uint8_t le = nfc_t4t_next_read_le((size_t)cclen - off, 0x000Fu, res->act.max_data_payload);
		alen = nfc_t4t_build_read_binary(apdu, sizeof(apdu), (uint32_t)off, le);
		if (alen == 0u) {
			return NFC_TAG_ERR_UNSUPPORTED;
		}
		err = nfc_tag_t4t_apdu(io, reasm, credits, res->act.max_data_payload, timeout_ms,
		    apdu, alen, &rx, &sw, &dlen);
		if (err != NFC_TAG_OK) {
			return err;
		}
		res->t4t_last_sw = sw;
		if (sw != 0x9000u || dlen != (size_t)le) {
			return sw != 0x9000u ? NFC_TAG_ERR_APDU_STATUS : NFC_TAG_ERR_CORRUPT;
		}
		memcpy(cc_buf + off, rx.payload, dlen);
		off += dlen;
	}

	err = nfc_t4t_parse_cc(cc_buf, (size_t)cclen, &cc);
	if (err != NFC_TAG_OK) {
		return err;
	}

	/* 5. SELECT NDEF File */
	alen = nfc_t4t_build_select_file(apdu, sizeof(apdu), cc.ndef_file_id);
	err = nfc_tag_t4t_apdu(io, reasm, credits, res->act.max_data_payload, timeout_ms,
	    apdu, alen, &rx, &sw, &dlen);
	if (err != NFC_TAG_OK) {
		return err;
	}
	res->t4t_last_sw = sw;
	if (sw == 0x6982u) {
		return NFC_TAG_ERR_ACCESS_DENIED;
	}
	if (sw != 0x9000u) {
		return NFC_TAG_ERR_APDU_STATUS;
	}

	/* 6. READ BINARY 2-byte NLEN */
	alen = nfc_t4t_build_read_binary(apdu, sizeof(apdu), 0u, 2u);
	err = nfc_tag_t4t_apdu(io, reasm, credits, res->act.max_data_payload, timeout_ms,
	    apdu, alen, &rx, &sw, &dlen);
	if (err != NFC_TAG_OK) {
		return err;
	}
	res->t4t_last_sw = sw;
	if (sw != 0x9000u || dlen != 2u) {
		return sw != 0x9000u ? NFC_TAG_ERR_APDU_STATUS : NFC_TAG_ERR_CORRUPT;
	}
	nlen = nfc_be16(rx.payload);
	if (nlen == 0u) {
		return NFC_TAG_STATUS_EMPTY;
	}
	if ((uint32_t)nlen + 2u > (uint32_t)cc.ndef_max_size) {
		return NFC_TAG_ERR_CORRUPT;
	}
	if ((size_t)nlen > sizeof(res->ndef_buf)) {
		return NFC_TAG_ERR_TOO_LARGE;
	}
	if ((uint32_t)nlen + 2u > NFC_T4T_MAX_SHORT_OFFSET) {
		return NFC_TAG_ERR_UNSUPPORTED;
	}

	/* 7. Chunked READ BINARY respecting MLe, NCI max payload, and short APDU bounds */
	size_t done = 0u;
	while (done < (size_t)nlen) {
		uint8_t le = nfc_t4t_next_read_le((size_t)nlen - done, cc.mle, res->act.max_data_payload);
		alen = nfc_t4t_build_read_binary(apdu, sizeof(apdu), (uint32_t)(2u + done), le);
		if (alen == 0u) {
			return NFC_TAG_ERR_UNSUPPORTED;
		}
		err = nfc_tag_t4t_apdu(io, reasm, credits, res->act.max_data_payload, timeout_ms,
		    apdu, alen, &rx, &sw, &dlen);
		if (err != NFC_TAG_OK) {
			return err;
		}
		res->t4t_last_sw = sw;
		if (sw == 0x6982u) {
			return NFC_TAG_ERR_ACCESS_DENIED;
		}
		if (sw != 0x9000u || dlen != (size_t)le) {
			return sw != 0x9000u ? NFC_TAG_ERR_APDU_STATUS : NFC_TAG_ERR_CORRUPT;
		}
		memcpy(res->ndef_buf + done, rx.payload, dlen);
		done += dlen;
	}
	res->ndef_len = (size_t)nlen;
	return NFC_TAG_OK;
}

static inline void
nfc_tag_deactivate_idle(const struct nfc_tag_transport *io, struct nci_reasm *reasm,
    bool was_activated, uint32_t timeout_ms)
{
	uint8_t cmd[4];
	struct nci_msg msg;
	size_t clen = nci_build_rf_deactivate(cmd, sizeof(cmd), NCI_DEACTIVATE_IDLE);
	uint32_t stop_to = timeout_ms < 500u ? timeout_ms : 500u;

	if (clen == 0u || io->send_pkt(io->ctx, cmd, clen) != NFC_TAG_OK) {
		return;
	}
	bool got_rsp = false, got_ntf = !was_activated;
	for (unsigned i = 0; (!got_rsp || !got_ntf) && i < 8u; i++) {
		if (nfc_tag_recv_msg(io, reasm, stop_to, false, true, &msg) != NFC_TAG_OK) {
			break;
		}
		if (msg.mt == NCI_MT_RSP && msg.gid_or_conn == NCI_GID_RF && msg.oid == NCI_OID_RF_DEACTIVATE) {
			got_rsp = true;
			if (msg.len < 1u || msg.payload[0] != NCI_STATUS_OK) {
				break;
			}
		} else if (msg.mt == NCI_MT_NTF && msg.gid_or_conn == NCI_GID_RF && msg.oid == NCI_OID_RF_DEACTIVATE) {
			got_ntf = true;
		}
	}
}

/*
 * Run one complete Poll-A tag read session (NCI 1.x or 2.x).
 * Always sends RF_DEACTIVATE(Idle) if RF discovery was started and controller
 * did not suffer a fatal reset / clock-loss / download-mode abort.
 */
static inline int
nfc_tag_read_session(const struct nfc_tag_transport *io, uint32_t timeout_ms,
    bool read_ndef, struct nfc_tag_session_result *res)
{
	struct nci_reasm reasm;
	struct nci_msg msg;
	struct nci_core_init_rsp init_rsp;
	struct nci_conn_credits credits;
	uint8_t cmd[16];
	uint8_t raw_hdr[NCI_MAX_PACKET];
	size_t clen;
	bool rf_started = false;
	bool rf_deactivated = false;
	int err;

	if (io == NULL || io->send_pkt == NULL || io->recv_pkt == NULL || res == NULL) {
		return NFC_TAG_ERR_INVALID;
	}
	memset(res, 0, sizeof(*res));
	nci_reasm_reset(&reasm);

	/* 1. CORE_RESET_CMD(0x00 Keep Config) */
	res->last_step = 1u;
	clen = nci_build_core_reset_keep(cmd, sizeof(cmd));
	err = nfc_tag_send_ctrl_wait_rsp(io, &reasm, cmd, clen, timeout_ms, 10u, true, &msg);
	if (err != NFC_TAG_OK) {
		return err;
	}
	if (msg.len == 1u) {
		/* NCI 2.x: status only, followed by CORE_RESET_NTF */
		if (msg.payload[0] != NCI_STATUS_OK) {
			return NFC_TAG_ERR_PROTO;
		}
		bool got_reset_ntf = false;
		for (unsigned i = 0; i < 8u; i++) {
			err = nfc_tag_recv_msg(io, &reasm, timeout_ms, true, false, &msg);
			if (err != NFC_TAG_OK) {
				return err;
			}
			if (msg.mt == NCI_MT_NTF && msg.gid_or_conn == NCI_GID_CORE &&
			    msg.oid == NCI_OID_CORE_RESET) {
				got_reset_ntf = true;
				break;
			}
		}
		if (!got_reset_ntf || msg.len < 5u ||
		    5u + (size_t)msg.payload[4] != msg.len || (msg.payload[2] & 0xF0u) != 0x20u) {
			return NFC_TAG_ERR_PROTO;
		}
		res->is_nci2 = true;
		res->nci_version = msg.payload[2];
	} else if (msg.len == 3u) {
		/* NCI 1.x: [status, version, cfg_status] */
		if (msg.payload[0] != NCI_STATUS_OK || (msg.payload[1] & 0xF0u) != 0x10u) {
			return NFC_TAG_ERR_PROTO;
		}
		res->is_nci2 = false;
		res->nci_version = msg.payload[1];
	} else {
		return NFC_TAG_ERR_PROTO;
	}

	/* 2. CORE_INIT_CMD (2.x vs 1.x) */
	res->last_step = 2u;
	clen = res->is_nci2 ? nci_build_core_init_v2(cmd, sizeof(cmd)) : nci_build_core_init_v1(cmd, sizeof(cmd));
	err = nfc_tag_send_ctrl_wait_rsp(io, &reasm, cmd, clen, timeout_ms, 0u, false, &msg);
	if (err != NFC_TAG_OK) {
		return err;
	}
	if (msg.len > NCI_MAX_PAYLOAD) {
		return NFC_TAG_ERR_PROTO;
	}
	raw_hdr[0] = nci_make_b0(NCI_MT_RSP, 0u, NCI_GID_CORE);
	raw_hdr[1] = NCI_OID_CORE_INIT;
	raw_hdr[2] = (uint8_t)msg.len;
	memcpy(raw_hdr + 3u, msg.payload, msg.len);
	bool init_ok = res->is_nci2 ?
	    nci_parse_core_init_rsp_v2(raw_hdr, 3u + msg.len, &init_rsp) :
	    nci_parse_core_init_rsp_v1(raw_hdr, 3u + msg.len, &init_rsp);
	if (!init_ok || init_rsp.status != NCI_STATUS_OK || !init_rsp.has_details) {
		return NFC_TAG_ERR_PROTO;
	}

	/* 3. Map ISO-DEP Poll if controller supports ISO-DEP interface (T2T uses default FRAME) */
	res->last_step = 3u;
	bool has_isodep = nci_core_init_supports_iface(&init_rsp, NCI_RF_IFACE_ISO_DEP);
	if (has_isodep) {
		clen = nci_build_rf_discover_map_isodep(cmd, sizeof(cmd));
		err = nfc_tag_send_ctrl_wait_rsp(io, &reasm, cmd, clen, timeout_ms, 0u, false, &msg);
		if (err != NFC_TAG_OK) {
			return err;
		}
		if (msg.len != 1u || msg.payload[0] != NCI_STATUS_OK) {
			return NFC_TAG_ERR_PROTO;
		}
	}

	/* 4. Start NFC-A Passive Poll discovery (21 03 03 01 00 01) */
	res->last_step = 4u;
	clen = nci_build_rf_discover_poll_a(cmd, sizeof(cmd));
	err = nfc_tag_send_ctrl_wait_rsp(io, &reasm, cmd, clen, timeout_ms, 0u, false, &msg);
	if (err != NFC_TAG_OK) {
		return err;
	}
	if (msg.len != 1u || msg.payload[0] != NCI_STATUS_OK) {
		return NFC_TAG_ERR_PROTO;
	}
	rf_started = true;

	/* 5. Wait for direct RF_INTF_ACTIVATED_NTF (61 05) or RF_DISCOVER_NTF (61 03) list */
	res->last_step = 5u;
	struct nci_rf_discover_ntf cands[NFC_TAG_MAX_CANDIDATES];
	size_t ncand = 0u;
	bool collecting = false;
	bool disc_list_complete = false;
	uint64_t disc_deadline = (io->now_ms != NULL) ? (io->now_ms(io->ctx) + (uint64_t)timeout_ms) : 0u;
	unsigned disc_cap = (io->now_ms != NULL) ? 256u : NFC_TAG_MAX_LOOP_PKTS;

	for (unsigned i = 0; i < disc_cap; i++) {
		bool expired = false;
		uint32_t wait_ms = nfc_tag_rem_ms(io, disc_deadline, timeout_ms, &expired);
		if (expired) {
			err = NFC_TAG_ERR_TIMEOUT;
			goto done;
		}
		err = nfc_tag_recv_msg(io, &reasm, wait_ms, false, false, &msg);
		if (err != NFC_TAG_OK) {
			goto done;
		}
		if (msg.mt == NCI_MT_NTF && msg.gid_or_conn == NCI_GID_RF &&
		    msg.oid == NCI_OID_RF_INTF_ACTIVATED) {
			if (!nci_parse_rf_intf_activated_ntf(msg.payload, msg.len, &res->act)) {
				err = NFC_TAG_ERR_PROTO;
				goto done;
			}
			res->activated = true;
			break;
		}
		if (msg.mt == NCI_MT_NTF && msg.gid_or_conn == NCI_GID_RF &&
		    msg.oid == NCI_OID_RF_DISCOVER) {
			struct nci_rf_discover_ntf d;
			if (!nci_parse_rf_discover_ntf(msg.payload, msg.len, &d)) {
				err = NFC_TAG_ERR_PROTO;
				goto done;
			}
			collecting = true;
			if (ncand < NFC_TAG_MAX_CANDIDATES) {
				cands[ncand++] = d;
			}
			if (d.ntf_type != 1u) {
				disc_list_complete = true;
				break;
			}
		} else if (msg.mt == NCI_MT_NTF && msg.gid_or_conn == NCI_GID_RF &&
		    msg.oid == NCI_OID_RF_DEACTIVATE) {
			rf_deactivated = true;
			err = NFC_TAG_ERR_REMOVED;
			goto done;
		} else {
			nfc_tag_note_skipped(res, &msg);
		}
	}

	/* Handle multi-target / single-candidate selection after 61 03 */
	if (!res->activated && collecting) {
		res->last_step = 6u;
		size_t suitable = 0u;
		size_t chosen = 0u;
		bool distinct_uids = false;
		const struct nci_nfca_poll_params *first_nfca = NULL;

		if (!disc_list_complete) {
			err = NFC_TAG_ERR_PROTO;
			goto done;
		}
		for (size_t k = 0; k < ncand; k++) {
			if (cands[k].nfca.valid) {
				if (first_nfca == NULL) {
					first_nfca = &cands[k].nfca;
				} else if (cands[k].nfca.uid_len != first_nfca->uid_len ||
				    memcmp(cands[k].nfca.uid, first_nfca->uid, first_nfca->uid_len) != 0) {
					distinct_uids = true;
				}
			}
			if (cands[k].rf_tech_mode == NCI_DISC_MODE_POLL_A &&
			    (cands[k].rf_proto == NCI_RF_PROTO_T2T ||
			     (has_isodep && cands[k].rf_proto == NCI_RF_PROTO_ISO_DEP))) {
				chosen = k;
				suitable++;
			}
		}
		if (distinct_uids || suitable > 1u) {
			err = NFC_TAG_ERR_MULTI_CARD;
			goto done;
		}
		if (suitable == 0u) {
			err = NFC_TAG_ERR_UNSUPPORTED;
			goto done;
		}
		uint8_t sel_iface = (cands[chosen].rf_proto == NCI_RF_PROTO_ISO_DEP) ?
		    NCI_RF_IFACE_ISO_DEP : NCI_RF_IFACE_FRAME;
		clen = nci_build_rf_discover_select(cmd, sizeof(cmd),
		    cands[chosen].disc_id, cands[chosen].rf_proto, sel_iface);
		err = nfc_tag_send_ctrl_wait_rsp(io, &reasm, cmd, clen, timeout_ms, 0u, false, &msg);
		if (err != NFC_TAG_OK) {
			goto done;
		}
		if (msg.len != 1u || msg.payload[0] != NCI_STATUS_OK) {
			err = NFC_TAG_ERR_PROTO;
			goto done;
		}
		uint64_t sel_deadline = (io->now_ms != NULL) ? (io->now_ms(io->ctx) + (uint64_t)timeout_ms) : 0u;
		for (unsigned i = 0; i < disc_cap; i++) {
			bool expired = false;
			uint32_t wait_ms = nfc_tag_rem_ms(io, sel_deadline, timeout_ms, &expired);
			if (expired) {
				err = NFC_TAG_ERR_TIMEOUT;
				goto done;
			}
			err = nfc_tag_recv_msg(io, &reasm, wait_ms, false, false, &msg);
			if (err != NFC_TAG_OK) {
				goto done;
			}
			if (msg.mt == NCI_MT_NTF && msg.gid_or_conn == NCI_GID_RF &&
			    msg.oid == NCI_OID_RF_INTF_ACTIVATED) {
				if (!nci_parse_rf_intf_activated_ntf(msg.payload, msg.len, &res->act)) {
					err = NFC_TAG_ERR_PROTO;
					goto done;
				}
				res->activated = true;
				break;
			}
			if (msg.mt == NCI_MT_NTF && msg.gid_or_conn == NCI_GID_RF &&
			    msg.oid == NCI_OID_RF_DEACTIVATE) {
				rf_deactivated = true;
				err = NFC_TAG_ERR_REMOVED;
				goto done;
			}
			nfc_tag_note_skipped(res, &msg);
		}
	}

	if (!res->activated) {
		err = NFC_TAG_ERR_TIMEOUT;
		goto done;
	}

	if (!read_ndef) {
		err = NFC_TAG_OK;
		goto done;
	}

	res->last_step = 7u;

	nci_credits_init(&credits, res->act.initial_credits);
	if (res->act.act_tech_mode != NCI_DISC_MODE_POLL_A) {
		err = NFC_TAG_ERR_UNSUPPORTED;
		goto done;
	}
	if (res->act.rf_iface == NCI_RF_IFACE_FRAME && res->act.rf_proto == NCI_RF_PROTO_T2T) {
		err = nfc_tag_read_t2t(io, &reasm, &credits, timeout_ms, res);
	} else if (res->act.rf_iface == NCI_RF_IFACE_ISO_DEP && res->act.rf_proto == NCI_RF_PROTO_ISO_DEP) {
		err = nfc_tag_read_t4t(io, &reasm, &credits, timeout_ms, res);
	} else {
		err = NFC_TAG_ERR_UNSUPPORTED;
	}
	if (err == NFC_TAG_ERR_REMOVED) {
		rf_deactivated = true;
	}

done:
	if (rf_started && !rf_deactivated && !nfc_tag_err_is_fatal(err)) {
		nfc_tag_deactivate_idle(io, &reasm, res->activated, timeout_ms);
	}
	return err;
}

#endif /* _ANNIBALE_NFC_TAG_H_ */
