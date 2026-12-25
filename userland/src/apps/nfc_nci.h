/*
 * nfc_nci.h: pure C NCI 2.x packet validation, command builders, and
 * response/notification decoders for NXP SN220U on REDMI K90 (annibale).
 *
 * Host-testable with zero device or OS dependencies (standard C11 headers only).
 * Follows NFC Forum NCI 2.0/2.1 and docs/analysis/2026-12-25-nfc-access-card-feasibility.md.
 */
#ifndef _ANNIBALE_NFC_NCI_H_
#define _ANNIBALE_NFC_NCI_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define NCI_HDR_LEN                 3u
#define NCI_MAX_PAYLOAD             255u
#define NCI_MAX_PACKET              258u

/* Message Type (byte 0, bits 7..5) */
#define NCI_MT_DATA                 0x00u
#define NCI_MT_CMD                  0x01u
#define NCI_MT_RSP                  0x02u
#define NCI_MT_NTF                  0x03u

/* Group Identifiers (byte 0, bits 3..0 for control packets) */
#define NCI_GID_CORE                0x00u
#define NCI_GID_RF                  0x01u
#define NCI_GID_NFCEE               0x02u
#define NCI_GID_PROP                0x0Fu

/* Core OIDs (GID 0x00) */
#define NCI_OID_CORE_RESET          0x00u
#define NCI_OID_CORE_INIT           0x01u
#define NCI_OID_CORE_SET_CONFIG     0x02u
#define NCI_OID_CORE_GET_CONFIG     0x03u
#define NCI_OID_CORE_CONN_CREDITS   0x06u
#define NCI_OID_CORE_GENERIC_ERROR  0x07u
#define NCI_OID_CORE_INTF_ERROR     0x08u
#define NCI_OID_CORE_SET_PWR_STATE  0x09u

/* RF Management OIDs (GID 0x01) */
#define NCI_OID_RF_DISCOVER_MAP     0x00u
#define NCI_OID_RF_SET_ROUTING      0x01u
#define NCI_OID_RF_GET_ROUTING      0x02u
#define NCI_OID_RF_DISCOVER         0x03u
#define NCI_OID_RF_DISCOVER_SELECT  0x04u
#define NCI_OID_RF_INTF_ACTIVATED   0x05u
#define NCI_OID_RF_DEACTIVATE       0x06u
#define NCI_OID_RF_FIELD_INFO       0x07u
#define NCI_OID_RF_NFCEE_ACTION     0x09u
#define NCI_OID_RF_NFCEE_DISC_REQ   0x0Au

/* NFCEE Management OIDs (GID 0x02) */
#define NCI_OID_NFCEE_DISCOVER      0x00u
#define NCI_OID_NFCEE_MODE_SET      0x01u
#define NCI_OID_NFCEE_STATUS        0x02u
#define NCI_OID_NFCEE_PWR_LINK_CTRL 0x03u

/* Status codes */
#define NCI_STATUS_OK               0x00u
#define NCI_STATUS_REJECTED         0x01u
#define NCI_STATUS_FAILED           0x03u
#define NCI_STATUS_NOT_INITIALIZED  0x04u
#define NCI_STATUS_SYNTAX_ERROR     0x05u
#define NCI_STATUS_SEMANTIC_ERROR   0x06u
#define NCI_STATUS_INVALID_PARAM    0x09u
#define NCI_STATUS_MSG_SIZE_EXCEED  0x0Au

/* CORE_RESET_CMD reset type: ONLY 0x00 (Keep Config) may ever be sent to SN220U. */
#define NCI_RESET_KEEP_CONFIG       0x00u
#define NCI_RESET_CLEAR_CONFIG      0x01u

/* CORE_RESET_NTF reset trigger codes */
#define NCI_RESET_TRIG_UNRECOVERABLE 0x00u
#define NCI_RESET_TRIG_POWER_ON      0x01u
#define NCI_RESET_TRIG_CMD_RECEIVED  0x02u
#define NCI_RESET_TRIG_NXP_CLK_LOST  0xA4u /* NXP INPUT_CLOCK_LOST */

/* CORE_INIT_RSP NFCC feature bits (NCI 2.0, 4-byte LE bitmask) */
#define NCI_FEAT_DISC_FREQ_CFG       (1u << 0)
#define NCI_FEAT_DISC_CFG_NFCEE      (1u << 1)
#define NCI_FEAT_HCI_NETWORK         (1u << 2)
#define NCI_FEAT_ACTIVE_COMM         (1u << 3)
#define NCI_FEAT_TECH_ROUTING        (1u << 9)
#define NCI_FEAT_PROTO_ROUTING       (1u << 10)
#define NCI_FEAT_AID_ROUTING         (1u << 11)
#define NCI_FEAT_SC_ROUTING          (1u << 12)
#define NCI_FEAT_APDU_ROUTING        (1u << 13)
#define NCI_FEAT_FORCED_NFCEE_ROUTE  (1u << 14)
#define NCI_FEAT_BATTERY_OFF         (1u << 16)
#define NCI_FEAT_SWITCHED_OFF        (1u << 17)
#define NCI_FEAT_SWITCHED_ON_SUB     (1u << 18)
#define NCI_FEAT_RF_CFG_SWITCHED_OFF (1u << 19)

/* Power sub-states for CORE_SET_POWER_SUB_STATE_CMD (20 09 01 <state>) */
#define NCI_PWR_SUB_ON_UNLOCKED      0x00u
#define NCI_PWR_SUB_OFF_UNLOCKED     0x01u
#define NCI_PWR_SUB_ON_LOCKED        0x02u
#define NCI_PWR_SUB_OFF_LOCKED       0x03u

/* Listen mode routing power-state bitmask */
#define NCI_PWR_SWITCHED_ON          0x01u
#define NCI_PWR_SWITCHED_OFF         0x02u
#define NCI_PWR_BATTERY_OFF          0x04u
#define NCI_PWR_SCREEN_OFF_UNLOCKED  0x08u
#define NCI_PWR_SCREEN_ON_LOCKED     0x10u
#define NCI_PWR_SCREEN_OFF_LOCKED    0x20u
#define NCI_PWR_STATE_ESE_DEFAULT    0x3Bu
#define NCI_PWR_STATE_VALID_MASK     0x3Fu

/* Listen mode routing entry type (low nibble) and qualifiers (high nibble) */
#define NCI_ROUTE_TYPE_MASK          0x0Fu
#define NCI_ROUTE_QUAL_MASK          0xF0u
#define NCI_ROUTE_TYPE_TECH          0x00u
#define NCI_ROUTE_TYPE_PROTO         0x01u
#define NCI_ROUTE_TYPE_AID           0x02u
#define NCI_ROUTE_TYPE_SYSTEM_CODE   0x03u
#define NCI_ROUTE_TYPE_APDU_PATTERN  0x04u

#define NCI_ROUTE_QUAL_LONG_SELECT   0x10u
#define NCI_ROUTE_QUAL_SHORT_SELECT  0x20u
#define NCI_ROUTE_QUAL_BLOCK_ROUTE   0x40u
#define NCI_ROUTE_QUAL_RFU_BIT       0x80u

#define NCI_ROUTE_TAG_AID_PREFIX     (NCI_ROUTE_TYPE_AID | NCI_ROUTE_QUAL_LONG_SELECT)
#define NCI_ROUTE_TAG_AID_PREFIX_BLK (NCI_ROUTE_TYPE_AID | NCI_ROUTE_QUAL_LONG_SELECT | NCI_ROUTE_QUAL_BLOCK_ROUTE)

/* RF technologies and Listen-only discovery modes */
#define NCI_RF_TECH_A                0x00u
#define NCI_RF_TECH_B                0x01u
#define NCI_RF_TECH_F                0x02u
#define NCI_RF_TECH_V                0x03u

#define NCI_TECH_MASK_A              0x01u
#define NCI_TECH_MASK_B              0x02u
#define NCI_TECH_MASK_F              0x04u
#define NCI_TECH_MASK_ABF            0x07u

#define NCI_DISC_MODE_LISTEN_A       0x80u
#define NCI_DISC_MODE_LISTEN_B       0x81u
#define NCI_DISC_MODE_LISTEN_F       0x82u

/* RF protocols */
#define NCI_RF_PROTO_UNDETERMINED    0x00u
#define NCI_RF_PROTO_T1T             0x01u
#define NCI_RF_PROTO_T2T             0x02u
#define NCI_RF_PROTO_T3T             0x03u
#define NCI_RF_PROTO_ISO_DEP         0x04u
#define NCI_RF_PROTO_NFC_DEP         0x05u
#define NCI_RF_PROTO_T5T             0x06u
#define NCI_RF_PROTO_NDEF            0x07u
#define NCI_RF_PROTO_MIFARE          0x80u

/* RF interfaces */
#define NCI_RF_IFACE_NFCEE_DIRECT    0x00u
#define NCI_RF_IFACE_FRAME           0x01u
#define NCI_RF_IFACE_ISO_DEP         0x02u
#define NCI_RF_IFACE_NFC_DEP         0x03u
#define NCI_RF_IFACE_NXP_MIFARE      0x80u

/* RF deactivate types */
#define NCI_DEACTIVATE_IDLE          0x00u
#define NCI_DEACTIVATE_SLEEP         0x01u
#define NCI_DEACTIVATE_SLEEP_AF      0x02u
#define NCI_DEACTIVATE_DISCOVERY     0x03u

/* NFCEE IDs, status, protocols/interfaces, TLV tags */
#define NCI_NFCEE_ID_DH              0x00u
#define NCI_NFCEE_ID_HCI_NETWORK     0x01u
#define NCI_NFCEE_ID_T4T_NDEF        0x10u

#define NCI_NFCEE_STATUS_ENABLED     0x00u
#define NCI_NFCEE_STATUS_DISABLED    0x01u
#define NCI_NFCEE_STATUS_UNRESPONSIVE 0x02u

#define NCI_NFCEE_MODE_DISABLE       0x00u
#define NCI_NFCEE_MODE_ENABLE        0x01u

#define NCI_NFCEE_PROTO_APDU         0x00u
#define NCI_NFCEE_PROTO_HCI_ACCESS   0x01u
#define NCI_NFCEE_PROTO_T3T          0x02u
#define NCI_NFCEE_PROTO_TRANSPARENT  0x03u
#define NCI_NFCEE_PROTO_NDEF         0x04u

#define NCI_NFCEE_TLV_HW_ID          0x00u
#define NCI_NFCEE_TLV_ATR            0x01u
#define NCI_NFCEE_TLV_T3T_INFO       0x02u
#define NCI_NFCEE_TLV_HCI_HOST_ID    0x03u
#define NCI_NFCEE_TLV_NDEF_STORAGE   0x04u

#define NCI_MFR_ID_NXP               0x04u /* ISO/IEC 7816-6 NXP Semiconductors (live SN220U) */

#define NCI_MAX_MFR_INFO             250u
#define NCI_INIT_MAX_IFACES          16u
#define NCI_INIT_MAX_EXTS            8u
#define NCI_ROUTE_MAX_VAL            64u
#define NCI_MAX_ROUTING_ENTRIES      64u
#define NCI_NFCEE_MAX_PROTOS         16u
#define NCI_NFCEE_MAX_TLVS           16u
#define NCI_NFCEE_MAX_TLV_VAL        64u

/* Header bit-field helpers */
static inline uint8_t nci_mt(uint8_t b0) { return (uint8_t)((b0 >> 5) & 0x07u); }
static inline uint8_t nci_pbf(uint8_t b0) { return (uint8_t)((b0 >> 4) & 0x01u); }
static inline uint8_t nci_gid(uint8_t b0) { return (uint8_t)(b0 & 0x0Fu); }
static inline uint8_t nci_conn_id(uint8_t b0) { return (uint8_t)(b0 & 0x0Fu); }
static inline uint8_t nci_oid(uint8_t b1) { return (uint8_t)(b1 & 0x3Fu); }

static inline uint8_t
nci_make_b0(uint8_t mt, uint8_t pbf, uint8_t gid)
{
	return (uint8_t)(((mt & 0x07u) << 5) | ((pbf & 0x01u) << 4) | (gid & 0x0Fu));
}

/*
 * Detect NXP SNxxx ROM firmware download-mode (DNLD) frames.
 *
 * In DNLD mode over I2C, frames begin with [0x00|0x04, dnld_len >= 1, ..., crc16].
 * Valid NCI Data packets (MT=0) always carry byte 1 == 0x00 (RFU), so a leading
 * 0x00 or 0x04 followed by non-zero byte 1 identifies a DNLD frame both on raw
 * captures (len == 4 + buf[1]) and when framed through a 2-stage NCI reader
 * (len == 3 + buf[2]).
 */
static inline bool
nci_is_download_mode_frame(const uint8_t *buf, size_t len)
{
	if (buf == NULL || len < NCI_HDR_LEN) {
		return false;
	}
	if ((buf[0] == 0x00u || buf[0] == 0x04u) && buf[1] != 0x00u) {
		return true;
	}
	return false;
}

/* Strict NCI packet structural validation. */
static inline bool
nci_pkt_valid(const uint8_t *buf, size_t len)
{
	uint8_t mt;

	if (buf == NULL || len < NCI_HDR_LEN || len > NCI_MAX_PACKET) {
		return false;
	}
	if (len != NCI_HDR_LEN + (size_t)buf[2]) {
		return false;
	}
	mt = nci_mt(buf[0]);
	if (mt > NCI_MT_NTF) {
		return false;
	}
	if (mt == NCI_MT_DATA) {
		if (buf[1] != 0x00u) {
			return false;
		}
	} else {
		if ((buf[1] & 0xC0u) != 0x00u) {
			return false;
		}
	}
	return true;
}

static inline bool
nci_is_ctrl(const uint8_t *buf, size_t len, uint8_t mt, uint8_t gid, uint8_t oid)
{
	if (!nci_pkt_valid(buf, len)) {
		return false;
	}
	return nci_mt(buf[0]) == mt && nci_pbf(buf[0]) == 0u &&
	       nci_gid(buf[0]) == gid && nci_oid(buf[1]) == oid;
}

/* Guard against destructive CORE_RESET_CMD(Reset Configuration = 0x01). */
static inline bool
nci_is_forbidden_reset_config(const uint8_t *buf, size_t len)
{
	if (buf == NULL || len < 4u) {
		return false;
	}
	if (nci_mt(buf[0]) == NCI_MT_CMD && nci_gid(buf[0]) == NCI_GID_CORE &&
	    nci_oid(buf[1]) == NCI_OID_CORE_RESET && buf[2] >= 1u && buf[3] != NCI_RESET_KEEP_CONFIG) {
		return true;
	}
	return false;
}

/* --- Command builders ------------------------------------------------------------------------- */

/* CORE_RESET_CMD(Keep Configuration = 0x00): 20 00 01 00. NEVER emits 0x01. */
static inline size_t
nci_build_core_reset_keep(uint8_t *out, size_t cap)
{
	if (out == NULL || cap < 4u) {
		return 0u;
	}
	out[0] = nci_make_b0(NCI_MT_CMD, 0u, NCI_GID_CORE);
	out[1] = NCI_OID_CORE_RESET;
	out[2] = 0x01u;
	out[3] = NCI_RESET_KEEP_CONFIG;
	return 4u;
}

/* CORE_INIT_CMD (NCI 2.x): 20 01 02 00 00. */
static inline size_t
nci_build_core_init_v2(uint8_t *out, size_t cap)
{
	if (out == NULL || cap < 5u) {
		return 0u;
	}
	out[0] = nci_make_b0(NCI_MT_CMD, 0u, NCI_GID_CORE);
	out[1] = NCI_OID_CORE_INIT;
	out[2] = 0x02u;
	out[3] = 0x00u;
	out[4] = 0x00u;
	return 5u;
}

/* RF_GET_LISTEN_MODE_ROUTING_CMD: 21 02 00. */
static inline size_t
nci_build_rf_get_listen_routing(uint8_t *out, size_t cap)
{
	if (out == NULL || cap < 3u) {
		return 0u;
	}
	out[0] = nci_make_b0(NCI_MT_CMD, 0u, NCI_GID_RF);
	out[1] = NCI_OID_RF_GET_ROUTING;
	out[2] = 0x00u;
	return 3u;
}

/* NFCEE_DISCOVER_CMD (NCI 2.x, 0-byte payload): 22 00 00. */
static inline size_t
nci_build_nfcee_discover(uint8_t *out, size_t cap)
{
	if (out == NULL || cap < 3u) {
		return 0u;
	}
	out[0] = nci_make_b0(NCI_MT_CMD, 0u, NCI_GID_NFCEE);
	out[1] = NCI_OID_NFCEE_DISCOVER;
	out[2] = 0x00u;
	return 3u;
}

/* NFCEE_MODE_SET_CMD: 22 01 02 <nfcee_id> <0x00|0x01>. */
static inline size_t
nci_build_nfcee_mode_set(uint8_t *out, size_t cap, uint8_t nfcee_id, bool enable)
{
	if (out == NULL || cap < 5u || nfcee_id == NCI_NFCEE_ID_DH) {
		return 0u;
	}
	out[0] = nci_make_b0(NCI_MT_CMD, 0u, NCI_GID_NFCEE);
	out[1] = NCI_OID_NFCEE_MODE_SET;
	out[2] = 0x02u;
	out[3] = nfcee_id;
	out[4] = enable ? NCI_NFCEE_MODE_ENABLE : NCI_NFCEE_MODE_DISABLE;
	return 5u;
}

/*
 * RF_SET_LISTEN_MODE_ROUTING_CMD: 21 01 <len> 00 <count> <entries...>.
 *
 * Emits Listen routing entries targeting `route_id` with `power_state`
 * (defaults to 0x3B if 0) in NCI 2.0 / SN220U priority order:
 *   1. Empty-AID prefix fallback (0x12, or 0x52 with block_route)
 *   2. ISO-DEP protocol (0x01, proto 0x04)
 *   3. Selected Tech A/B/F entries (0x00)
 * Live K90 SN220U rejects TECH-before-AID/PROTO with STATUS_FAILED (0x03).
 */
static inline size_t
nci_build_rf_set_listen_routing(uint8_t *out, size_t cap, uint8_t route_id,
    uint8_t power_state, uint8_t tech_mask, bool include_isodep,
    bool include_empty_aid_prefix, bool block_route)
{
	size_t pos = 5u;
	uint8_t count = 0u;
	uint8_t pwr = power_state != 0u ? power_state : NCI_PWR_STATE_ESE_DEFAULT;

	if (out == NULL || route_id == NCI_NFCEE_ID_HCI_NETWORK ||
	    (pwr & ~NCI_PWR_STATE_VALID_MASK) != 0u ||
	    (tech_mask & ~NCI_TECH_MASK_ABF) != 0u) {
		return 0u;
	}

	if (include_empty_aid_prefix) {
		if (pos + 4u > cap || pos + 4u > NCI_MAX_PACKET) {
			return 0u;
		}
		out[pos++] = block_route ? NCI_ROUTE_TAG_AID_PREFIX_BLK : NCI_ROUTE_TAG_AID_PREFIX;
		out[pos++] = 0x02u;
		out[pos++] = route_id;
		out[pos++] = pwr;
		count++;
	}

	if (include_isodep) {
		if (pos + 5u > cap || pos + 5u > NCI_MAX_PACKET) {
			return 0u;
		}
		out[pos++] = NCI_ROUTE_TYPE_PROTO;
		out[pos++] = 0x03u;
		out[pos++] = route_id;
		out[pos++] = pwr;
		out[pos++] = NCI_RF_PROTO_ISO_DEP;
		count++;
	}

	static const uint8_t techs[3] = { NCI_RF_TECH_A, NCI_RF_TECH_B, NCI_RF_TECH_F };
	for (unsigned i = 0; i < 3u; i++) {
		if ((tech_mask & (1u << i)) == 0u) {
			continue;
		}
		if (pos + 5u > cap || pos + 5u > NCI_MAX_PACKET) {
			return 0u;
		}
		out[pos++] = NCI_ROUTE_TYPE_TECH;
		out[pos++] = 0x03u;
		out[pos++] = route_id;
		out[pos++] = pwr;
		out[pos++] = techs[i];
		count++;
	}

	if (count == 0u) {
		return 0u;
	}

	out[0] = nci_make_b0(NCI_MT_CMD, 0u, NCI_GID_RF);
	out[1] = NCI_OID_RF_SET_ROUTING;
	out[2] = (uint8_t)(pos - NCI_HDR_LEN);
	out[3] = 0x00u; /* More = 0 (last message) */
	out[4] = count;
	return pos;
}

/* Standard 5-entry eSE silent-CE Listen routing table (29 bytes, payload 0x1A). */
static inline size_t
nci_build_rf_set_listen_routing_ese(uint8_t *out, size_t cap, uint8_t ese_id, uint8_t power_state)
{
	if (ese_id == NCI_NFCEE_ID_DH || ese_id == NCI_NFCEE_ID_HCI_NETWORK ||
	    ese_id == NCI_NFCEE_ID_T4T_NDEF) {
		return 0u;
	}
	return nci_build_rf_set_listen_routing(out, cap, ese_id, power_state,
	    NCI_TECH_MASK_ABF, true, true, false);
}

/*
 * RF_DISCOVER_CMD (Listen-only, zero Poll entries).
 * With NCI_TECH_MASK_ABF: 21 03 07 03 80 01 81 01 82 01 (10 bytes).
 */
static inline size_t
nci_build_rf_discover_listen_only(uint8_t *out, size_t cap, uint8_t tech_mask)
{
	static const uint8_t modes[3] = {
		NCI_DISC_MODE_LISTEN_A,
		NCI_DISC_MODE_LISTEN_B,
		NCI_DISC_MODE_LISTEN_F,
	};
	size_t pos = 4u;
	uint8_t count = 0u;

	if (out == NULL || tech_mask == 0u || (tech_mask & ~NCI_TECH_MASK_ABF) != 0u) {
		return 0u;
	}
	for (unsigned i = 0; i < 3u; i++) {
		if ((tech_mask & (1u << i)) == 0u) {
			continue;
		}
		if (pos + 2u > cap) {
			return 0u;
		}
		out[pos++] = modes[i];
		out[pos++] = 0x01u; /* discovery frequency = 1 */
		count++;
	}
	out[0] = nci_make_b0(NCI_MT_CMD, 0u, NCI_GID_RF);
	out[1] = NCI_OID_RF_DISCOVER;
	out[2] = (uint8_t)(pos - NCI_HDR_LEN);
	out[3] = count;
	return pos;
}

/* RF_DEACTIVATE_CMD: 21 06 01 <type>. */
static inline size_t
nci_build_rf_deactivate(uint8_t *out, size_t cap, uint8_t deactivate_type)
{
	if (out == NULL || cap < 4u || deactivate_type > NCI_DEACTIVATE_DISCOVERY) {
		return 0u;
	}
	out[0] = nci_make_b0(NCI_MT_CMD, 0u, NCI_GID_RF);
	out[1] = NCI_OID_RF_DEACTIVATE;
	out[2] = 0x01u;
	out[3] = deactivate_type;
	return 4u;
}

/* CORE_SET_POWER_SUB_STATE_CMD: 20 09 01 <sub_state> (0x00..0x03). */
static inline size_t
nci_build_core_set_power_sub_state(uint8_t *out, size_t cap, uint8_t sub_state)
{
	if (out == NULL || cap < 4u || sub_state > NCI_PWR_SUB_OFF_LOCKED) {
		return 0u;
	}
	out[0] = nci_make_b0(NCI_MT_CMD, 0u, NCI_GID_CORE);
	out[1] = NCI_OID_CORE_SET_PWR_STATE;
	out[2] = 0x01u;
	out[3] = sub_state;
	return 4u;
}

/* --- Response and notification decoders ------------------------------------------------------- */

/* Parse a 1-byte status RSP or NTF (e.g. 41 01 01 00, 41 02 01 00, 42 01 01 00, 62 01 01 00). */
static inline bool
nci_parse_status_msg(const uint8_t *buf, size_t len, uint8_t mt, uint8_t gid,
    uint8_t oid, uint8_t *status_out)
{
	if (status_out == NULL || !nci_is_ctrl(buf, len, mt, gid, oid) || buf[2] != 1u) {
		return false;
	}
	*status_out = buf[3];
	return true;
}

struct nci_core_reset_rsp {
	uint8_t status;
	bool    is_nci2;
	uint8_t nci_version;   /* NCI 1.x only */
	uint8_t config_status; /* NCI 1.x only */
};

static inline bool
nci_parse_core_reset_rsp(const uint8_t *buf, size_t len, struct nci_core_reset_rsp *out)
{
	if (out == NULL || !nci_is_ctrl(buf, len, NCI_MT_RSP, NCI_GID_CORE, NCI_OID_CORE_RESET)) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	if (buf[2] == 1u) {
		out->status = buf[3];
		out->is_nci2 = true;
		return true;
	}
	if (buf[2] == 3u) {
		out->status = buf[3];
		out->is_nci2 = false;
		out->nci_version = buf[4];
		out->config_status = buf[5];
		return true;
	}
	return false;
}

struct nci_core_reset_ntf {
	uint8_t trigger;
	uint8_t config_status;
	bool    has_version;
	bool    is_nci2;
	bool    is_clock_lost;
	uint8_t nci_version;
	uint8_t mfr_id;
	uint8_t mfr_len;
	uint8_t mfr_info[NCI_MAX_MFR_INFO];
};

static inline bool
nci_parse_core_reset_ntf(const uint8_t *buf, size_t len, struct nci_core_reset_ntf *out)
{
	const uint8_t *p;
	size_t plen;

	if (out == NULL || !nci_is_ctrl(buf, len, NCI_MT_NTF, NCI_GID_CORE, NCI_OID_CORE_RESET)) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	p = buf + NCI_HDR_LEN;
	plen = buf[2];

	if (plen == 2u) {
		/* NCI 1.x CORE_RESET_NTF: [reason, config_status] */
		out->trigger = p[0];
		out->config_status = p[1];
		out->has_version = false;
		out->is_nci2 = false;
		out->is_clock_lost = (p[0] == NCI_RESET_TRIG_NXP_CLK_LOST);
		return true;
	}
	if (plen < 5u) {
		return false;
	}
	if (5u + (size_t)p[4] != plen) {
		return false;
	}
	out->trigger = p[0];
	out->config_status = p[1];
	out->nci_version = p[2];
	out->mfr_id = p[3];
	out->mfr_len = p[4];
	out->has_version = true;
	out->is_nci2 = ((p[2] & 0xF0u) == 0x20u);
	out->is_clock_lost = (p[0] == NCI_RESET_TRIG_NXP_CLK_LOST);
	if (out->mfr_len > 0u) {
		memcpy(out->mfr_info, p + 5u, out->mfr_len);
	}
	return true;
}

struct nci_rf_iface_cap {
	uint8_t iface;
	uint8_t num_ext;
	uint8_t ext[NCI_INIT_MAX_EXTS];
};

struct nci_core_init_rsp {
	uint8_t  status;
	bool     has_details;
	uint32_t features;
	uint8_t  max_logical_conns;
	uint16_t max_routing_table_size;
	uint8_t  max_ctrl_payload;
	uint8_t  static_hci_max_payload;
	uint8_t  static_hci_credits;
	uint16_t max_nfcv_frame_size;
	uint8_t  num_rf_ifaces;
	uint8_t  stored_rf_ifaces;
	struct nci_rf_iface_cap rf_ifaces[NCI_INIT_MAX_IFACES];
};

/* Parse NCI 2.x CORE_INIT_RSP (40 01 <len> ...). */
static inline bool
nci_parse_core_init_rsp_v2(const uint8_t *buf, size_t len, struct nci_core_init_rsp *out)
{
	const uint8_t *p;
	size_t plen;
	size_t pos;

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
	if (plen < 14u) {
		return false;
	}

	out->features = (uint32_t)p[1] |
	    ((uint32_t)p[2] << 8) |
	    ((uint32_t)p[3] << 16) |
	    ((uint32_t)p[4] << 24);
	out->max_logical_conns = p[5];
	out->max_routing_table_size = (uint16_t)((uint16_t)p[6] | ((uint16_t)p[7] << 8));
	out->max_ctrl_payload = p[8];
	out->static_hci_max_payload = p[9];
	out->static_hci_credits = p[10];
	out->max_nfcv_frame_size = (uint16_t)((uint16_t)p[11] | ((uint16_t)p[12] << 8));
	out->num_rf_ifaces = p[13];

	pos = 14u;
	for (uint8_t i = 0; i < out->num_rf_ifaces; i++) {
		uint8_t iface;
		uint8_t num_ext;

		if (pos + 2u > plen) {
			return false;
		}
		iface = p[pos++];
		num_ext = p[pos++];
		if (pos + (size_t)num_ext > plen) {
			return false;
		}
		if (out->stored_rf_ifaces < NCI_INIT_MAX_IFACES) {
			struct nci_rf_iface_cap *cap = &out->rf_ifaces[out->stored_rf_ifaces++];
			size_t copy_ext = num_ext <= NCI_INIT_MAX_EXTS ? num_ext : NCI_INIT_MAX_EXTS;
			cap->iface = iface;
			cap->num_ext = num_ext;
			if (copy_ext > 0u) {
				memcpy(cap->ext, p + pos, copy_ext);
			}
		}
		pos += num_ext;
	}
	if (pos != plen) {
		return false;
	}
	out->has_details = true;
	return true;
}

struct nci_routing_entry {
	uint8_t raw_type;
	uint8_t base_type;
	uint8_t qualifier;
	uint8_t route;
	uint8_t power_state;
	uint8_t val_len;
	uint8_t stored_val_len;
	uint8_t val[NCI_ROUTE_MAX_VAL];
};

struct nci_routing_ntf {
	uint8_t more;
	uint8_t num_entries;
	uint8_t stored_entries;
	struct nci_routing_entry entries[NCI_MAX_ROUTING_ENTRIES];
};

/* Parse RF_GET_LISTEN_MODE_ROUTING_NTF (61 02 <len> <more> <count> <entries...>). */
static inline bool
nci_parse_rf_get_routing_ntf(const uint8_t *buf, size_t len, struct nci_routing_ntf *out)
{
	const uint8_t *p;
	size_t plen;
	size_t pos;

	if (out == NULL || !nci_is_ctrl(buf, len, NCI_MT_NTF, NCI_GID_RF, NCI_OID_RF_GET_ROUTING)) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	p = buf + NCI_HDR_LEN;
	plen = buf[2];
	if (plen < 2u || p[0] > 1u) {
		return false;
	}
	out->more = p[0];
	out->num_entries = p[1];
	pos = 2u;

	for (uint8_t i = 0; i < out->num_entries; i++) {
		uint8_t raw_type;
		uint8_t base_type;
		uint8_t qualifier;
		uint8_t elen;
		uint8_t vlen;

		if (pos + 2u > plen) {
			return false;
		}
		raw_type = p[pos++];
		elen = p[pos++];
		if ((raw_type & NCI_ROUTE_QUAL_RFU_BIT) != 0u || elen < 2u || pos + (size_t)elen > plen) {
			return false;
		}
		base_type = (uint8_t)(raw_type & NCI_ROUTE_TYPE_MASK);
		qualifier = (uint8_t)(raw_type & NCI_ROUTE_QUAL_MASK);
		vlen = (uint8_t)(elen - 2u);

		if ((base_type == NCI_ROUTE_TYPE_TECH || base_type == NCI_ROUTE_TYPE_PROTO) && vlen != 1u) {
			return false;
		}
		if (base_type == NCI_ROUTE_TYPE_AID && vlen > 16u) {
			return false;
		}
		if ((base_type == NCI_ROUTE_TYPE_SYSTEM_CODE || base_type == NCI_ROUTE_TYPE_APDU_PATTERN) &&
		    (vlen % 2u) != 0u) {
			return false;
		}

		if (out->stored_entries < NCI_MAX_ROUTING_ENTRIES) {
			struct nci_routing_entry *e = &out->entries[out->stored_entries++];
			size_t copy_n = vlen <= NCI_ROUTE_MAX_VAL ? vlen : NCI_ROUTE_MAX_VAL;
			e->raw_type = raw_type;
			e->base_type = base_type;
			e->qualifier = qualifier;
			e->route = p[pos];
			e->power_state = p[pos + 1u];
			e->val_len = vlen;
			e->stored_val_len = (uint8_t)copy_n;
			if (copy_n > 0u) {
				memcpy(e->val, p + pos + 2u, copy_n);
			}
		}
		pos += elen;
	}
	return pos == plen;
}

/* Parse NFCEE_DISCOVER_RSP: 42 00 02 <status> <num_nfcee> (or 42 00 01 <err>). */
static inline bool
nci_parse_nfcee_discover_rsp(const uint8_t *buf, size_t len, uint8_t *status_out, uint8_t *num_nfcee_out)
{
	if (status_out == NULL || num_nfcee_out == NULL ||
	    !nci_is_ctrl(buf, len, NCI_MT_RSP, NCI_GID_NFCEE, NCI_OID_NFCEE_DISCOVER)) {
		return false;
	}
	if (buf[2] == 2u) {
		*status_out = buf[3];
		*num_nfcee_out = buf[4];
		return true;
	}
	if (buf[2] == 1u && buf[3] != NCI_STATUS_OK) {
		*status_out = buf[3];
		*num_nfcee_out = 0u;
		return true;
	}
	return false;
}

struct nci_nfcee_tlv {
	uint8_t tag;
	uint8_t len;
	uint8_t stored_len;
	uint8_t val[NCI_NFCEE_MAX_TLV_VAL];
};

struct nci_nfcee_info {
	uint8_t nfcee_id;
	uint8_t status;
	uint8_t num_protos;
	uint8_t stored_protos;
	uint8_t protos[NCI_NFCEE_MAX_PROTOS];
	uint8_t num_tlvs;
	uint8_t stored_tlvs;
	struct nci_nfcee_tlv tlvs[NCI_NFCEE_MAX_TLVS];
	bool    has_power_supply;
	uint8_t power_supply;

	/* Decoded capability flags */
	bool    has_apdu;
	bool    has_hci;
	bool    has_t3t;
	bool    has_transparent;
	bool    has_ndef;
	bool    has_proprietary;
	bool    has_hci_host_id;
	uint8_t hci_host_id;
	bool    has_ndef_storage;
};

/* Parse NFCEE_DISCOVER_NTF (62 00 <len> ...). */
static inline bool
nci_parse_nfcee_discover_ntf(const uint8_t *buf, size_t len, struct nci_nfcee_info *out)
{
	const uint8_t *p;
	size_t plen;
	size_t pos;

	if (out == NULL || !nci_is_ctrl(buf, len, NCI_MT_NTF, NCI_GID_NFCEE, NCI_OID_NFCEE_DISCOVER)) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	p = buf + NCI_HDR_LEN;
	plen = buf[2];
	if (plen < 4u) {
		return false;
	}

	out->nfcee_id = p[0];
	out->status = p[1];
	out->num_protos = p[2];
	pos = 3u;
	if (pos + (size_t)out->num_protos + 1u > plen) {
		return false;
	}

	for (uint8_t i = 0; i < out->num_protos; i++) {
		uint8_t proto = p[pos++];
		if (out->stored_protos < NCI_NFCEE_MAX_PROTOS) {
			out->protos[out->stored_protos++] = proto;
		}
		switch (proto) {
		case NCI_NFCEE_PROTO_APDU:        out->has_apdu = true; break;
		case NCI_NFCEE_PROTO_HCI_ACCESS:  out->has_hci = true; break;
		case NCI_NFCEE_PROTO_T3T:         out->has_t3t = true; break;
		case NCI_NFCEE_PROTO_TRANSPARENT: out->has_transparent = true; break;
		case NCI_NFCEE_PROTO_NDEF:        out->has_ndef = true; break;
		default:
			if (proto >= 0x80u) {
				out->has_proprietary = true;
			}
			break;
		}
	}

	out->num_tlvs = p[pos++];
	for (uint8_t i = 0; i < out->num_tlvs; i++) {
		uint8_t tag;
		uint8_t tlen;

		if (pos + 2u > plen) {
			return false;
		}
		tag = p[pos++];
		tlen = p[pos++];
		if (pos + (size_t)tlen > plen) {
			return false;
		}
		if (out->stored_tlvs < NCI_NFCEE_MAX_TLVS) {
			struct nci_nfcee_tlv *tlv = &out->tlvs[out->stored_tlvs++];
			size_t copy_n = tlen <= NCI_NFCEE_MAX_TLV_VAL ? tlen : NCI_NFCEE_MAX_TLV_VAL;
			tlv->tag = tag;
			tlv->len = tlen;
			tlv->stored_len = (uint8_t)copy_n;
			if (copy_n > 0u) {
				memcpy(tlv->val, p + pos, copy_n);
			}
		}
		if (tag == NCI_NFCEE_TLV_HCI_HOST_ID && tlen == 1u) {
			out->has_hci_host_id = true;
			out->hci_host_id = p[pos];
		} else if (tag == NCI_NFCEE_TLV_NDEF_STORAGE) {
			out->has_ndef_storage = true;
		}
		pos += tlen;
	}

	if (plen - pos == 1u) {
		out->has_power_supply = true;
		out->power_supply = p[pos++];
	} else if (plen != pos) {
		return false;
	}
	return true;
}

static inline bool
nci_nfcee_exposes_wired_mode(const struct nci_nfcee_info *info)
{
	if (info == NULL || info->nfcee_id == NCI_NFCEE_ID_DH ||
	    info->nfcee_id == NCI_NFCEE_ID_HCI_NETWORK ||
	    info->nfcee_id == NCI_NFCEE_ID_T4T_NDEF) {
		return false;
	}
	return info->has_apdu || info->has_hci;
}

static inline bool
nci_nfcee_is_ese_candidate(const struct nci_nfcee_info *info)
{
	if (info == NULL) {
		return false;
	}
	if (info->nfcee_id == NCI_NFCEE_ID_DH ||
	    info->nfcee_id == NCI_NFCEE_ID_HCI_NETWORK ||
	    info->nfcee_id == NCI_NFCEE_ID_T4T_NDEF) {
		return false;
	}
	if (info->status != NCI_NFCEE_STATUS_ENABLED &&
	    info->status != NCI_NFCEE_STATUS_DISABLED) {
		return false;
	}
	if (info->has_ndef_storage) {
		return false;
	}
	if (info->num_protos == 1u && info->stored_protos == 1u &&
	    info->protos[0] == NCI_NFCEE_PROTO_NDEF) {
		return false;
	}
	return true;
}

/*
 * Dynamically select the eSE wire NFCEE_ID from discovered NFCEEs.
 * Skips 0x00 (DH), 0x01 (HCI Network), 0x10 (T4T NDEF NFCEE), and unresponsive
 * entries. Prefers known NXP eSE wire IDs (0xC0, 0x82, 0x86), then an NFCEE
 * advertising HCI host ID 0xC0, then any remaining connected 0x80..0xFE NFCEE,
 * then any other valid candidate.
 */
static inline bool
nci_select_ese_nfcee(const struct nci_nfcee_info *list, size_t count, uint8_t *ese_id_out)
{
	static const uint8_t preferred[3] = { 0xC0u, 0x82u, 0x86u };

	if (ese_id_out == NULL) {
		return false;
	}
	*ese_id_out = 0u;
	if (list == NULL || count == 0u) {
		return false;
	}

	for (unsigned p = 0; p < 3u; p++) {
		for (size_t i = 0; i < count; i++) {
			if (nci_nfcee_is_ese_candidate(&list[i]) && list[i].nfcee_id == preferred[p]) {
				*ese_id_out = list[i].nfcee_id;
				return true;
			}
		}
	}
	for (size_t i = 0; i < count; i++) {
		if (nci_nfcee_is_ese_candidate(&list[i]) &&
		    list[i].has_hci_host_id && list[i].hci_host_id == 0xC0u) {
			*ese_id_out = list[i].nfcee_id;
			return true;
		}
	}
	for (size_t i = 0; i < count; i++) {
		if (nci_nfcee_is_ese_candidate(&list[i]) && list[i].nfcee_id >= 0x80u &&
		    list[i].nfcee_id <= 0xFEu) {
			*ese_id_out = list[i].nfcee_id;
			return true;
		}
	}
	for (size_t i = 0; i < count; i++) {
		if (nci_nfcee_is_ese_candidate(&list[i])) {
			*ese_id_out = list[i].nfcee_id;
			return true;
		}
	}
	return false;
}

/* --- Human-readable formatting helpers -------------------------------------------------------- */

static inline const char *
nci_status_str(uint8_t status)
{
	switch (status) {
	case NCI_STATUS_OK:              return "OK";
	case NCI_STATUS_REJECTED:        return "REJECTED";
	case NCI_STATUS_FAILED:          return "FAILED";
	case NCI_STATUS_NOT_INITIALIZED: return "NOT_INITIALIZED";
	case NCI_STATUS_SYNTAX_ERROR:    return "SYNTAX_ERROR";
	case NCI_STATUS_SEMANTIC_ERROR:  return "SEMANTIC_ERROR";
	case NCI_STATUS_INVALID_PARAM:   return "INVALID_PARAM";
	case NCI_STATUS_MSG_SIZE_EXCEED: return "MSG_SIZE_EXCEEDED";
	default:                         return "OTHER";
	}
}

static inline const char *
nci_reset_trigger_str(uint8_t trig)
{
	switch (trig) {
	case NCI_RESET_TRIG_UNRECOVERABLE: return "UNRECOVERABLE";
	case NCI_RESET_TRIG_POWER_ON:      return "POWER_ON";
	case NCI_RESET_TRIG_CMD_RECEIVED:  return "CMD_RECEIVED";
	case NCI_RESET_TRIG_NXP_CLK_LOST:  return "NXP_INPUT_CLOCK_LOST";
	default:                           return trig >= 0xA0u ? "PROPRIETARY" : "UNKNOWN";
	}
}

static inline const char *
nci_nfcee_status_str(uint8_t status)
{
	switch (status) {
	case NCI_NFCEE_STATUS_ENABLED:      return "ENABLED";
	case NCI_NFCEE_STATUS_DISABLED:     return "DISABLED";
	case NCI_NFCEE_STATUS_UNRESPONSIVE: return "UNRESPONSIVE";
	default:                            return "UNKNOWN";
	}
}

static inline const char *
nci_nfcee_proto_str(uint8_t proto)
{
	switch (proto) {
	case NCI_NFCEE_PROTO_APDU:        return "APDU";
	case NCI_NFCEE_PROTO_HCI_ACCESS:  return "HCI";
	case NCI_NFCEE_PROTO_T3T:         return "T3T";
	case NCI_NFCEE_PROTO_TRANSPARENT: return "TRANSPARENT";
	case NCI_NFCEE_PROTO_NDEF:        return "NDEF";
	default:                          return proto >= 0x80u ? "PROP" : "RFU";
	}
}

static inline const char *
nci_rf_iface_str(uint8_t iface)
{
	switch (iface) {
	case NCI_RF_IFACE_NFCEE_DIRECT: return "NFCEE_DIRECT";
	case NCI_RF_IFACE_FRAME:        return "FRAME";
	case NCI_RF_IFACE_ISO_DEP:      return "ISO_DEP";
	case NCI_RF_IFACE_NFC_DEP:      return "NFC_DEP";
	case NCI_RF_IFACE_NXP_MIFARE:   return "NXP_MIFARE";
	default:                        return iface >= 0x80u ? "PROP" : "RFU";
	}
}

static inline const char *
nci_rf_tech_str(uint8_t tech)
{
	switch (tech) {
	case NCI_RF_TECH_A: return "NFC-A";
	case NCI_RF_TECH_B: return "NFC-B";
	case NCI_RF_TECH_F: return "NFC-F";
	case NCI_RF_TECH_V: return "NFC-V";
	default:            return "OTHER";
	}
}

static inline const char *
nci_rf_proto_str(uint8_t proto)
{
	switch (proto) {
	case NCI_RF_PROTO_UNDETERMINED: return "UNDETERMINED";
	case NCI_RF_PROTO_T1T:          return "T1T";
	case NCI_RF_PROTO_T2T:          return "T2T";
	case NCI_RF_PROTO_T3T:          return "T3T";
	case NCI_RF_PROTO_ISO_DEP:      return "ISO_DEP";
	case NCI_RF_PROTO_NFC_DEP:      return "NFC_DEP";
	case NCI_RF_PROTO_T5T:          return "T5T";
	case NCI_RF_PROTO_NDEF:         return "NDEF";
	case NCI_RF_PROTO_MIFARE:       return "MIFARE";
	default:                        return "OTHER";
	}
}

#endif /* _ANNIBALE_NFC_NCI_H_ */
