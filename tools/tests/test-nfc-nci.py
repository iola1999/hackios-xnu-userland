#!/usr/bin/env python3
"""Host ASan/UBSan tests for userland NFC NCI 2.x library (nfc_nci.h),
shared ABI parity (annibale_nfc.h), and nfctool CLI validation.

Tests:
  1. Byte-for-byte parity of userland/src/apps/annibale_nfc.h against
     hackios-xnu-kernel/xnu/files/bsd/sys/annibale_nfc.h, plus fixed-width
     struct sizes and ioctl command encoding sanity.
  2. NCI 2.x packet framing validation (3..258 B, len == 3 + byte2, MT/PBF/GID/OID,
     RFU bit checks, destructive CORE_RESET(0x01) guard, download-mode detection).
  3. Every NCI 2.x command builder and response/notification decoder:
     - CORE_RESET_CMD(0x00), CORE_RESET_RSP (NCI 2.x & 1.x), CORE_RESET_NTF
       (NCI 2.x, manufacturer info, 0xA4 INPUT_CLOCK_LOST, download-mode frames)
     - CORE_INIT_CMD (20 01 02 00 00) & CORE_INIT_RSP (features, limits, RF interfaces)
     - RF_GET_LISTEN_MODE_ROUTING_CMD (21 02 00) & 61 02 decoder (Tech/Proto/AID/
       0x12 prefix/0x52 block-prefix/System Code/APDU pattern/power-state mask)
     - NFCEE_DISCOVER_CMD (22 00 00), 42 00 & 62 00 parser (protocols, APDU/HCI/
       Wired Mode detection, TLVs, NCI 2.0 power supply byte) + dynamic eSE
       selection skipping 0x01 HCI network, 0x10 T4T NFCEE, and unresponsive entries
     - NFCEE_MODE_SET_CMD, RF_SET_LISTEN_MODE_ROUTING_CMD (0x3B + 0x12/0x52),
       RF_DISCOVER_CMD Listen-only (80/81/82, zero Poll), RF_DEACTIVATE_CMD,
       CORE_SET_POWER_SUB_STATE_CMD
     - Exhaustive corrupt/truncated/overflow packet rejection under ASan/UBSan.
  4. Host compilation of nfctool.c under -Wall -Wextra -Werror -fsanitize=address,undefined
     and CLI argument validation / safety-guard checks.
"""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
APPS = ROOT / "userland/src/apps"

HARNESS_C = r"""
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "annibale_nfc.h"
#include "nfc_nci.h"

static void
check_abi_layout(void)
{
	assert(ANNIBALE_NFC_ABI_VERSION == 1u);
	assert(sizeof(struct annibale_nfc_info) == 156u);
	assert(sizeof(struct annibale_nfc_ce_cfg) == 16u);
	assert(ANNIBALE_NFC_OWNER_UNKNOWN == 0);
	assert(ANNIBALE_NFC_OWNER_AP == 1);
	assert(ANNIBALE_NFC_OWNER_SECURE == 2);
	assert(ANNIBALE_NFC_STATE_OFF == 0);
	assert(ANNIBALE_NFC_STATE_OWNED == 1);
	assert(ANNIBALE_NFC_STATE_READY == 2);
	assert(ANNIBALE_NFC_STATE_CE_ACTIVE == 3);
	assert(ANNIBALE_NFC_STATE_DESYNCED == 4);
	assert(ANNIBALE_NFC_STATE_FAULT == 5);
	assert(ANNIBALE_NFC_IOC_RESET != ANNIBALE_NFC_IOC_GET_INFO);
	assert(ANNIBALE_NFC_IOC_CHECK_OWNER != ANNIBALE_NFC_IOC_GET_INFO);
	assert(ANNIBALE_NFC_IOC_CE_START != ANNIBALE_NFC_IOC_CE_STOP);
}

static void
check_framing_and_dnld(void)
{
	uint8_t max_pkt[NCI_MAX_PACKET];
	uint8_t over_pkt[NCI_MAX_PACKET + 1];

	/* Valid 0-length control packet: 21 02 00 */
	const uint8_t p_zero[] = { 0x21, 0x02, 0x00 };
	assert(nci_pkt_valid(p_zero, sizeof(p_zero)));
	assert(nci_mt(p_zero[0]) == NCI_MT_CMD);
	assert(nci_pbf(p_zero[0]) == 0u);
	assert(nci_gid(p_zero[0]) == NCI_GID_RF);
	assert(nci_oid(p_zero[1]) == NCI_OID_RF_GET_ROUTING);
	assert(!nci_is_download_mode_frame(p_zero, sizeof(p_zero)));

	/* Valid max 258-byte control packet */
	memset(max_pkt, 0x5A, sizeof(max_pkt));
	max_pkt[0] = 0x61;
	max_pkt[1] = 0x02;
	max_pkt[2] = 0xFF;
	assert(nci_pkt_valid(max_pkt, sizeof(max_pkt)));
	assert(!nci_pkt_valid(max_pkt, sizeof(max_pkt) - 1u));
	memset(over_pkt, 0, sizeof(over_pkt));
	over_pkt[0] = 0x61;
	over_pkt[1] = 0x02;
	over_pkt[2] = 0xFF;
	assert(!nci_pkt_valid(over_pkt, sizeof(over_pkt)));

	/* Valid NCI Data packet (MT=0, byte 1 RFU == 0) */
	const uint8_t data_ok[] = { 0x00, 0x00, 0x02, 0x30, 0x03 };
	assert(nci_pkt_valid(data_ok, sizeof(data_ok)));
	assert(nci_conn_id(data_ok[0]) == 0x00u);
	assert(!nci_is_download_mode_frame(data_ok, sizeof(data_ok)));

	/* Segmented packet (PBF=1) valid structurally but not matched by nci_is_ctrl */
	const uint8_t seg[] = { 0x71, 0x02, 0x01, 0xAA };
	assert(nci_pkt_valid(seg, sizeof(seg)));
	assert(nci_pbf(seg[0]) == 1u);
	assert(!nci_is_ctrl(seg, sizeof(seg), NCI_MT_NTF, NCI_GID_RF, NCI_OID_RF_GET_ROUTING));

	/* Null, short, mismatched length, invalid MT (4..7), non-zero RFU bits */
	assert(!nci_pkt_valid(NULL, 3u));
	assert(!nci_pkt_valid(p_zero, 0u));
	assert(!nci_pkt_valid(p_zero, 2u));
	const uint8_t bad_len[] = { 0x20, 0x00, 0x02, 0x00 };
	assert(!nci_pkt_valid(bad_len, sizeof(bad_len)));
	const uint8_t bad_mt[] = { 0x80, 0x00, 0x00 };
	assert(!nci_pkt_valid(bad_mt, sizeof(bad_mt)));
	const uint8_t bad_ctrl_rfu[] = { 0x20, 0xC0, 0x00 };
	assert(!nci_pkt_valid(bad_ctrl_rfu, sizeof(bad_ctrl_rfu)));

	/* NXP DNLD mode frames: both raw I2C capture and 2-stage NCI reader truncation */
	const uint8_t dnld_raw[] = { 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x12, 0x34 };
	assert(nci_is_download_mode_frame(dnld_raw, sizeof(dnld_raw)));
	assert(!nci_pkt_valid(dnld_raw, sizeof(dnld_raw)));

	const uint8_t dnld_2stage[] = { 0x00, 0x04, 0x00 };
	assert(nci_is_download_mode_frame(dnld_2stage, sizeof(dnld_2stage)));
	assert(!nci_pkt_valid(dnld_2stage, sizeof(dnld_2stage)));

	const uint8_t dnld_chain[] = { 0x04, 0x10, 0x00 };
	assert(nci_is_download_mode_frame(dnld_chain, sizeof(dnld_chain)));
	assert(!nci_pkt_valid(dnld_chain, sizeof(dnld_chain)));

	/* Destructive CORE_RESET(0x01) guard */
	const uint8_t reset_keep[] = { 0x20, 0x00, 0x01, 0x00 };
	const uint8_t reset_wipe[] = { 0x20, 0x00, 0x01, 0x01 };
	assert(!nci_is_forbidden_reset_config(reset_keep, sizeof(reset_keep)));
	assert(nci_is_forbidden_reset_config(reset_wipe, sizeof(reset_wipe)));
}

static void
check_core_reset_and_init(void)
{
	uint8_t buf[64];
	size_t n;

	/* CORE_RESET_CMD(0x00) builder */
	assert(nci_build_core_reset_keep(buf, 3u) == 0u);
	assert(nci_build_core_reset_keep(NULL, sizeof(buf)) == 0u);
	n = nci_build_core_reset_keep(buf, sizeof(buf));
	const uint8_t want_reset[] = { 0x20, 0x00, 0x01, 0x00 };
	assert(n == sizeof(want_reset) && memcmp(buf, want_reset, n) == 0);
	assert(buf[3] == 0x00u);

	/* CORE_RESET_RSP NCI 2.x */
	struct nci_core_reset_rsp rrsp;
	const uint8_t rsp2[] = { 0x40, 0x00, 0x01, 0x00 };
	assert(nci_parse_core_reset_rsp(rsp2, sizeof(rsp2), &rrsp));
	assert(rrsp.status == NCI_STATUS_OK && rrsp.is_nci2);

	/* CORE_RESET_RSP NCI 1.x */
	const uint8_t rsp1[] = { 0x40, 0x00, 0x03, 0x00, 0x10, 0x00 };
	assert(nci_parse_core_reset_rsp(rsp1, sizeof(rsp1), &rrsp));
	assert(rrsp.status == NCI_STATUS_OK && !rrsp.is_nci2 && rrsp.nci_version == 0x10u);

	/* Malformed CORE_RESET_RSP */
	const uint8_t rsp_bad[] = { 0x40, 0x00, 0x02, 0x00, 0x20 };
	assert(!nci_parse_core_reset_rsp(rsp_bad, sizeof(rsp_bad), &rrsp));

	/* CORE_RESET_NTF NCI 2.0 (live K90 SN220U: mfr_id=0x04 NXP, 5B mfr info) */
	struct nci_core_reset_ntf rntf;
	const uint8_t ntf2[] = { 0x60, 0x00, 0x0A, 0x02, 0x00, 0x20, 0x04, 0x05, 0x11, 0xC1, 0x01, 0x01, 0x3F };
	assert(nci_parse_core_reset_ntf(ntf2, sizeof(ntf2), &rntf));
	assert(rntf.trigger == NCI_RESET_TRIG_CMD_RECEIVED);
	assert(rntf.config_status == 0x00u);
	assert(rntf.has_version && rntf.is_nci2 && !rntf.is_clock_lost);
	assert(rntf.nci_version == 0x20u && rntf.mfr_id == NCI_MFR_ID_NXP && rntf.mfr_len == 5u);
	assert(rntf.mfr_info[0] == 0x11u && rntf.mfr_info[4] == 0x3Fu);

	/* CORE_RESET_NTF 0xA4 INPUT_CLOCK_LOST detection */
	const uint8_t ntf_clk[] = { 0x60, 0x00, 0x09, 0xA4, 0x00, 0x20, 0x02, 0x04, 0x01, 0x12, 0x03, 0x45 };
	assert(nci_parse_core_reset_ntf(ntf_clk, sizeof(ntf_clk), &rntf));
	assert(rntf.trigger == 0xA4u && rntf.is_clock_lost);
	assert(strcmp(nci_reset_trigger_str(rntf.trigger), "NXP_INPUT_CLOCK_LOST") == 0);

	/* CORE_RESET_NTF NCI 1.x (2B payload) with 0xA4 */
	const uint8_t ntf1_clk[] = { 0x60, 0x00, 0x02, 0xA4, 0x00 };
	assert(nci_parse_core_reset_ntf(ntf1_clk, sizeof(ntf1_clk), &rntf));
	assert(!rntf.is_nci2 && !rntf.has_version && rntf.is_clock_lost);

	/* CORE_RESET_NTF corrupt mfr_len mismatch or truncated */
	const uint8_t ntf_bad1[] = { 0x60, 0x00, 0x08, 0x02, 0x00, 0x20, 0x02, 0x04, 0x01, 0x12, 0x03 };
	const uint8_t ntf_bad2[] = { 0x60, 0x00, 0x04, 0x02, 0x00, 0x20, 0x02 };
	assert(!nci_parse_core_reset_ntf(ntf_bad1, sizeof(ntf_bad1), &rntf));
	assert(!nci_parse_core_reset_ntf(ntf_bad2, sizeof(ntf_bad2), &rntf));

	/* CORE_INIT_CMD (NCI 2.x) */
	assert(nci_build_core_init_v2(buf, 4u) == 0u);
	n = nci_build_core_init_v2(buf, sizeof(buf));
	const uint8_t want_init[] = { 0x20, 0x01, 0x02, 0x00, 0x00 };
	assert(n == sizeof(want_init) && memcmp(buf, want_init, n) == 0);

	/* CORE_INIT_RSP (NCI 2.0, realistic SN220U 30-byte payload) */
	const uint8_t init_rsp_wire[] = {
		0x40, 0x01, 0x1C,
		0x00,                   /* status = OK */
		0x07, 0x7E, 0x0F, 0x00, /* features = 0x000F7E07 (HCI, routing, switched-off, sub-states) */
		0x04,                   /* max logical connections */
		0x02, 0x04,             /* max routing table size = 1026 (0x0402 LE) */
		0xFF,                   /* max ctrl payload = 255 */
		0xFF,                   /* static HCI max payload = 255 */
		0x01,                   /* static HCI credits = 1 */
		0x00, 0x01,             /* max NFC-V frame size = 256 (0x0100 LE) */
		0x06,                   /* 6 supported RF interfaces */
		0x00, 0x00,             /* NFCEE Direct, 0 ext */
		0x01, 0x00,             /* Frame RF, 0 ext */
		0x02, 0x01, 0x00,       /* ISO-DEP, 1 ext [0x00] */
		0x03, 0x01, 0x00,       /* NFC-DEP, 1 ext [0x00] */
		0x80, 0x00,             /* NXP MIFARE, 0 ext */
		0x82, 0x00,             /* NXP Prop, 0 ext */
	};
	struct nci_core_init_rsp irsp;
	assert(nci_parse_core_init_rsp_v2(init_rsp_wire, sizeof(init_rsp_wire), &irsp));
	assert(irsp.status == NCI_STATUS_OK && irsp.has_details);
	assert(irsp.features == 0x000F7E07u);
	assert((irsp.features & NCI_FEAT_SWITCHED_ON_SUB) != 0u);
	assert((irsp.features & NCI_FEAT_HCI_NETWORK) != 0u);
	assert(irsp.max_logical_conns == 4u);
	assert(irsp.max_routing_table_size == 1026u);
	assert(irsp.max_ctrl_payload == 255u);
	assert(irsp.static_hci_max_payload == 255u && irsp.static_hci_credits == 1u);
	assert(irsp.max_nfcv_frame_size == 256u);
	assert(irsp.num_rf_ifaces == 6u && irsp.stored_rf_ifaces == 6u);
	assert(irsp.rf_ifaces[2].iface == NCI_RF_IFACE_ISO_DEP && irsp.rf_ifaces[2].num_ext == 1u);
	assert(irsp.rf_ifaces[4].iface == NCI_RF_IFACE_NXP_MIFARE);

	/* CORE_INIT_RSP error-only 1-byte payload */
	const uint8_t init_err[] = { 0x40, 0x01, 0x01, 0x03 };
	assert(nci_parse_core_init_rsp_v2(init_err, sizeof(init_err), &irsp));
	assert(irsp.status == NCI_STATUS_FAILED && !irsp.has_details);

	/* CORE_INIT_RSP truncated / trailing garbage rejected */
	const uint8_t init_trunc[] = { 0x40, 0x01, 0x0D, 0x00, 0, 0, 0, 0, 4, 0, 4, 255, 255, 1, 0, 1 };
	assert(!nci_parse_core_init_rsp_v2(init_trunc, sizeof(init_trunc), &irsp));
	uint8_t init_extra[sizeof(init_rsp_wire) + 1];
	memcpy(init_extra, init_rsp_wire, sizeof(init_rsp_wire));
	init_extra[2] = (uint8_t)(init_rsp_wire[2] + 1u);
	init_extra[sizeof(init_rsp_wire)] = 0xAA;
	assert(!nci_parse_core_init_rsp_v2(init_extra, sizeof(init_extra), &irsp));
}

static void
check_routing(void)
{
	uint8_t buf[64];
	size_t n;

	/* RF_GET_LISTEN_MODE_ROUTING_CMD: 21 02 00 */
	n = nci_build_rf_get_listen_routing(buf, sizeof(buf));
	assert(n == 3u && buf[0] == 0x21u && buf[1] == 0x02u && buf[2] == 0x00u);

	/* RF_SET_LISTEN_MODE_ROUTING_CMD default eSE (0xC0, 0x3B, NCI 2.0 priority AID -> PROTO -> TECH) */
	n = nci_build_rf_set_listen_routing_ese(buf, sizeof(buf), 0xC0u, 0u);
	const uint8_t want_set[] = {
		0x21, 0x01, 0x1A, 0x00, 0x05,
		0x12, 0x02, 0xC0, 0x3B,       /* Empty AID prefix (0x12) */
		0x01, 0x03, 0xC0, 0x3B, 0x04, /* Proto ISO-DEP */
		0x00, 0x03, 0xC0, 0x3B, 0x00, /* Tech A */
		0x00, 0x03, 0xC0, 0x3B, 0x01, /* Tech B */
		0x00, 0x03, 0xC0, 0x3B, 0x02, /* Tech F */
	};
	assert(n == sizeof(want_set) && memcmp(buf, want_set, n) == 0);

	/* Reject invalid eSE targets 0x00, 0x01, 0x10 and bad power-state bits */
	assert(nci_build_rf_set_listen_routing_ese(buf, sizeof(buf), 0x00u, 0x3Bu) == 0u);
	assert(nci_build_rf_set_listen_routing_ese(buf, sizeof(buf), 0x01u, 0x3Bu) == 0u);
	assert(nci_build_rf_set_listen_routing_ese(buf, sizeof(buf), 0x10u, 0x3Bu) == 0u);
	assert(nci_build_rf_set_listen_routing_ese(buf, sizeof(buf), 0xC0u, 0x80u) == 0u);

	/* Round-trip: convert 21 01 -> 61 02 and decode with nci_parse_rf_get_routing_ntf */
	buf[0] = 0x61;
	buf[1] = 0x02;
	struct nci_routing_ntf rntf;
	assert(nci_parse_rf_get_routing_ntf(buf, n, &rntf));
	assert(rntf.more == 0u && rntf.num_entries == 5u && rntf.stored_entries == 5u);
	assert(rntf.entries[0].raw_type == 0x12u && rntf.entries[0].base_type == NCI_ROUTE_TYPE_AID);
	assert(rntf.entries[0].qualifier == NCI_ROUTE_QUAL_LONG_SELECT);
	assert(rntf.entries[0].route == 0xC0u && rntf.entries[0].power_state == 0x3Bu && rntf.entries[0].val_len == 0u);
	assert(rntf.entries[1].base_type == NCI_ROUTE_TYPE_PROTO && rntf.entries[1].val[0] == NCI_RF_PROTO_ISO_DEP);
	assert(rntf.entries[2].base_type == NCI_ROUTE_TYPE_TECH && rntf.entries[2].val[0] == NCI_RF_TECH_A);
	assert(rntf.entries[3].base_type == NCI_ROUTE_TYPE_TECH && rntf.entries[3].val[0] == NCI_RF_TECH_B);
	assert(rntf.entries[4].base_type == NCI_ROUTE_TYPE_TECH && rntf.entries[4].val[0] == NCI_RF_TECH_F);

	/* Block-route AID prefix (0x52) + explicit AID + fragmented more=1 */
	const uint8_t ntf_52[] = {
		0x61, 0x02, 0x0F, 0x01, 0x02,
		0x52, 0x02, 0x82, 0x3B,                         /* 0x52 empty AID prefix+block */
		0x12, 0x07, 0x82, 0x3B, 0xA0, 0x00, 0x00, 0x01, 0x51, /* 5B AID prefix */
	};
	assert(nci_parse_rf_get_routing_ntf(ntf_52, sizeof(ntf_52), &rntf));
	assert(rntf.more == 1u && rntf.num_entries == 2u);
	assert(rntf.entries[0].raw_type == 0x52u);
	assert(rntf.entries[0].qualifier == (NCI_ROUTE_QUAL_LONG_SELECT | NCI_ROUTE_QUAL_BLOCK_ROUTE));
	assert(rntf.entries[1].val_len == 5u && rntf.entries[1].val[0] == 0xA0u && rntf.entries[1].val[4] == 0x51u);

	/* Empty routing table notification */
	const uint8_t ntf_empty[] = { 0x61, 0x02, 0x02, 0x00, 0x00 };
	assert(nci_parse_rf_get_routing_ntf(ntf_empty, sizeof(ntf_empty), &rntf));
	assert(rntf.more == 0u && rntf.num_entries == 0u);

	/* Corrupt routing notifications: bad more=2, RFU bit 0x80, wrong tech len, AID > 16B, truncation */
	const uint8_t bad_more[] = { 0x61, 0x02, 0x02, 0x02, 0x00 };
	const uint8_t bad_rfu[] = { 0x61, 0x02, 0x06, 0x00, 0x01, 0x82, 0x02, 0xC0, 0x3B };
	const uint8_t bad_tech[] = { 0x61, 0x02, 0x06, 0x00, 0x01, 0x00, 0x02, 0xC0, 0x3B };
	const uint8_t bad_aid17[] = {
		0x61, 0x02, 0x17, 0x00, 0x01, 0x02, 0x13, 0xC0, 0x3B,
		1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17
	};
	const uint8_t bad_trunc[] = { 0x61, 0x02, 0x05, 0x00, 0x01, 0x12, 0x02, 0xC0 };
	assert(!nci_parse_rf_get_routing_ntf(bad_more, sizeof(bad_more), &rntf));
	assert(!nci_parse_rf_get_routing_ntf(bad_rfu, sizeof(bad_rfu), &rntf));
	assert(!nci_parse_rf_get_routing_ntf(bad_tech, sizeof(bad_tech), &rntf));
	assert(!nci_parse_rf_get_routing_ntf(bad_aid17, sizeof(bad_aid17), &rntf));
	assert(!nci_parse_rf_get_routing_ntf(bad_trunc, sizeof(bad_trunc), &rntf));
}

static void
check_nfcee_discover_and_selection(void)
{
	uint8_t buf[64];
	size_t n;
	uint8_t status = 0xFF, num_ee = 0xFF;

	/* NFCEE_DISCOVER_CMD: 22 00 00 */
	n = nci_build_nfcee_discover(buf, sizeof(buf));
	assert(n == 3u && buf[0] == 0x22u && buf[1] == 0x00u && buf[2] == 0x00u);

	/* NFCEE_DISCOVER_RSP: 42 00 02 00 03 */
	const uint8_t rsp_ok[] = { 0x42, 0x00, 0x02, 0x00, 0x03 };
	assert(nci_parse_nfcee_discover_rsp(rsp_ok, sizeof(rsp_ok), &status, &num_ee));
	assert(status == NCI_STATUS_OK && num_ee == 3u);

	/* Parse 3 realistic SN220U 62 00 notifications:
	 *  [0] 0x01 HCI Network (enabled, HCI proto 0x01, pwr_supply=0x00)
	 *  [1] 0x10 T4T NDEF NFCEE (enabled, NDEF proto 0x04, TLV tag 0x04 storage, pwr_supply=0x00)
	 *  [2] 0x82 eSE (disabled, APDU 0x00 + HCI 0x01, TLV tag 0x03 host=0xC0, pwr_supply=0x01)
	 */
	const uint8_t ntf_hci[] = { 0x62, 0x00, 0x06, 0x01, 0x00, 0x01, 0x01, 0x00, 0x00 };
	const uint8_t ntf_t4t[] = { 0x62, 0x00, 0x09, 0x10, 0x00, 0x01, 0x04, 0x01, 0x04, 0x01, 0x01, 0x00 };
	const uint8_t ntf_ese82[] = {
		0x62, 0x00, 0x0A,
		0x82, 0x01,             /* id=0x82, status=DISABLED */
		0x02, 0x00, 0x01,       /* 2 protos: APDU (0x00), HCI (0x01) */
		0x01, 0x03, 0x01, 0xC0, /* 1 TLV: HCI_HOST_ID = 0xC0 */
		0x01,                   /* NCI 2.0 NFCEE Power Supply = 1 */
	};
	struct nci_nfcee_info list[4];
	assert(nci_parse_nfcee_discover_ntf(ntf_hci, sizeof(ntf_hci), &list[0]));
	assert(nci_parse_nfcee_discover_ntf(ntf_t4t, sizeof(ntf_t4t), &list[1]));
	assert(nci_parse_nfcee_discover_ntf(ntf_ese82, sizeof(ntf_ese82), &list[2]));

	assert(list[0].nfcee_id == 0x01u && list[0].has_hci && !nci_nfcee_exposes_wired_mode(&list[0]));
	assert(list[1].nfcee_id == 0x10u && list[1].has_ndef && list[1].has_ndef_storage);
	assert(!nci_nfcee_exposes_wired_mode(&list[1]));
	assert(list[2].nfcee_id == 0x82u && list[2].status == NCI_NFCEE_STATUS_DISABLED);
	assert(list[2].has_apdu && list[2].has_hci && list[2].has_hci_host_id && list[2].hci_host_id == 0xC0u);
	assert(list[2].has_power_supply && list[2].power_supply == 0x01u);
	assert(nci_nfcee_exposes_wired_mode(&list[2]));

	/* Dynamic eSE selection skips 0x01 & 0x10 and picks 0x82 */
	uint8_t ese = 0;
	assert(nci_select_ese_nfcee(list, 3u, &ese) && ese == 0x82u);

	/* If both UICC 0x80 (enabled) and eSE 0xC0 (disabled) exist, prefers 0xC0 */
	const uint8_t ntf_uicc[] = { 0x62, 0x00, 0x06, 0x80, 0x00, 0x01, 0x01, 0x00, 0x00 };
	const uint8_t ntf_esec0[] = { 0x62, 0x00, 0x06, 0xC0, 0x01, 0x01, 0x00, 0x00, 0x01 };
	assert(nci_parse_nfcee_discover_ntf(ntf_uicc, sizeof(ntf_uicc), &list[2]));
	assert(nci_parse_nfcee_discover_ntf(ntf_esec0, sizeof(ntf_esec0), &list[3]));
	assert(nci_select_ese_nfcee(list, 4u, &ese) && ese == 0xC0u);

	/* Only 0x01 and 0x10 -> no eSE */
	assert(!nci_select_ese_nfcee(list, 2u, &ese) && ese == 0u);

	/* Unresponsive 0xC0 skipped in favor of connected 0x86 */
	const uint8_t ntf_c0_dead[] = { 0x62, 0x00, 0x05, 0xC0, 0x02, 0x00, 0x00, 0x00 };
	const uint8_t ntf_86_ok[] = { 0x62, 0x00, 0x06, 0x86, 0x01, 0x01, 0x80, 0x00, 0x00 };
	assert(nci_parse_nfcee_discover_ntf(ntf_c0_dead, sizeof(ntf_c0_dead), &list[2]));
	assert(nci_parse_nfcee_discover_ntf(ntf_86_ok, sizeof(ntf_86_ok), &list[3]));
	assert(list[3].has_proprietary);
	assert(nci_select_ese_nfcee(list, 4u, &ese) && ese == 0x86u);

	/* Live K90 SN220U 62 00 with empty protocol list + HCI host ID TLV must report wired=0 */
	const uint8_t ntf_k90_c0[] = { 0x62, 0x00, 0x08, 0xC0, 0x01, 0x00, 0x01, 0x03, 0x01, 0xC0, 0x01 };
	struct nci_nfcee_info k90_ee;
	assert(nci_parse_nfcee_discover_ntf(ntf_k90_c0, sizeof(ntf_k90_c0), &k90_ee));
	assert(k90_ee.nfcee_id == 0xC0u && k90_ee.num_protos == 0u && k90_ee.has_hci_host_id && k90_ee.hci_host_id == 0xC0u);
	assert(!nci_nfcee_exposes_wired_mode(&k90_ee));

	/* NCI 1.0 62 00 without trailing power supply byte also parses cleanly */
	const uint8_t ntf_v1[] = { 0x62, 0x00, 0x05, 0x84, 0x00, 0x01, 0x00, 0x00 };
	struct nci_nfcee_info ee1;
	assert(nci_parse_nfcee_discover_ntf(ntf_v1, sizeof(ntf_v1), &ee1));
	assert(!ee1.has_power_supply && ee1.nfcee_id == 0x84u && ee1.has_apdu);

	/* Corrupt 62 00 rejected (truncated TLV, extra trailing bytes, short payload) */
	const uint8_t ee_trunc_tlv[] = { 0x62, 0x00, 0x07, 0xC0, 0x00, 0x00, 0x01, 0x03, 0x05, 0xC0 };
	const uint8_t ee_extra[] = { 0x62, 0x00, 0x07, 0xC0, 0x00, 0x00, 0x00, 0x01, 0xAA, 0xBB };
	const uint8_t ee_short[] = { 0x62, 0x00, 0x03, 0xC0, 0x00, 0x00 };
	assert(!nci_parse_nfcee_discover_ntf(ee_trunc_tlv, sizeof(ee_trunc_tlv), &ee1));
	assert(!nci_parse_nfcee_discover_ntf(ee_extra, sizeof(ee_extra), &ee1));
	assert(!nci_parse_nfcee_discover_ntf(ee_short, sizeof(ee_short), &ee1));
}

static void
check_remaining_builders(void)
{
	uint8_t buf[32];
	size_t n;
	uint8_t st = 0xFF;

	/* NFCEE_MODE_SET_CMD: 22 01 02 <id> 01 / 00 */
	assert(nci_build_nfcee_mode_set(buf, sizeof(buf), 0x00u, true) == 0u);
	n = nci_build_nfcee_mode_set(buf, sizeof(buf), 0xC0u, true);
	const uint8_t want_ms_on[] = { 0x22, 0x01, 0x02, 0xC0, 0x01 };
	assert(n == sizeof(want_ms_on) && memcmp(buf, want_ms_on, n) == 0);
	n = nci_build_nfcee_mode_set(buf, sizeof(buf), 0x82u, false);
	const uint8_t want_ms_off[] = { 0x22, 0x01, 0x02, 0x82, 0x00 };
	assert(n == sizeof(want_ms_off) && memcmp(buf, want_ms_off, n) == 0);

	/* NFCEE_MODE_SET RSP (42 01 01 00) & NTF (62 01 01 00) */
	const uint8_t ms_rsp[] = { 0x42, 0x01, 0x01, 0x00 };
	const uint8_t ms_ntf[] = { 0x62, 0x01, 0x01, 0x00 };
	assert(nci_parse_status_msg(ms_rsp, sizeof(ms_rsp), NCI_MT_RSP, NCI_GID_NFCEE, NCI_OID_NFCEE_MODE_SET, &st));
	assert(st == 0x00u);
	assert(nci_parse_status_msg(ms_ntf, sizeof(ms_ntf), NCI_MT_NTF, NCI_GID_NFCEE, NCI_OID_NFCEE_MODE_SET, &st));
	assert(st == 0x00u);

	/* RF_DISCOVER_CMD Listen-only (80/81/82, zero Poll) */
	n = nci_build_rf_discover_listen_only(buf, sizeof(buf), NCI_TECH_MASK_ABF);
	const uint8_t want_disc[] = { 0x21, 0x03, 0x07, 0x03, 0x80, 0x01, 0x81, 0x01, 0x82, 0x01 };
	assert(n == sizeof(want_disc) && memcmp(buf, want_disc, n) == 0);
	/* Verify every mode byte is Listen (>= 0x80), zero Poll modes */
	for (uint8_t i = 0; i < buf[3]; i++) {
		assert(buf[4u + i * 2u] >= 0x80u);
	}
	assert(nci_build_rf_discover_listen_only(buf, sizeof(buf), 0u) == 0u);
	assert(nci_build_rf_discover_listen_only(buf, sizeof(buf), 0x08u) == 0u);

	/* RF_DEACTIVATE_CMD(Idle): 21 06 01 00 */
	n = nci_build_rf_deactivate(buf, sizeof(buf), NCI_DEACTIVATE_IDLE);
	const uint8_t want_deact[] = { 0x21, 0x06, 0x01, 0x00 };
	assert(n == sizeof(want_deact) && memcmp(buf, want_deact, n) == 0);
	assert(nci_build_rf_deactivate(buf, sizeof(buf), 0x04u) == 0u);

	/* CORE_SET_POWER_SUB_STATE_CMD: 20 09 01 00 (on) / 20 09 01 03 (off) */
	n = nci_build_core_set_power_sub_state(buf, sizeof(buf), NCI_PWR_SUB_ON_UNLOCKED);
	const uint8_t want_on[] = { 0x20, 0x09, 0x01, 0x00 };
	assert(n == sizeof(want_on) && memcmp(buf, want_on, n) == 0);
	n = nci_build_core_set_power_sub_state(buf, sizeof(buf), NCI_PWR_SUB_OFF_LOCKED);
	const uint8_t want_off[] = { 0x20, 0x09, 0x01, 0x03 };
	assert(n == sizeof(want_off) && memcmp(buf, want_off, n) == 0);
	assert(nci_build_core_set_power_sub_state(buf, sizeof(buf), 0x04u) == 0u);
}

int
main(void)
{
	check_abi_layout();
	check_framing_and_dnld();
	check_core_reset_and_init();
	check_routing();
	check_nfcee_discover_and_selection();
	check_remaining_builders();
	printf("nfc_nci_unit: all checks passed\n");
	return 0;
}
"""

MOCK_NFCTOOL_C = r"""
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "annibale_nfc.h"

struct mock_pkt {
	uint8_t data[258];
	size_t  len;
};

static const char *g_mode = "";
static int g_fd_open = 0;
static struct annibale_nfc_info g_info;
static struct mock_pkt g_rx[16];
static size_t g_rx_count = 0;
static size_t g_rx_pos = 0;
static struct mock_pkt g_tx[16];
static size_t g_tx_count = 0;
static uint32_t g_last_timeout = 0;
static uint32_t g_reset_calls = 0;
static uint32_t g_ce_stop_calls = 0;
static struct annibale_nfc_ce_cfg g_last_ce_cfg;

static void
push_rx(const uint8_t *p, size_t n)
{
	assert(g_rx_count < 16u && n <= 258u);
	memcpy(g_rx[g_rx_count].data, p, n);
	g_rx[g_rx_count].len = n;
	g_rx_count++;
}

static void
setup_scenario(void)
{
	g_mode = getenv("NFC_MOCK_MODE");
	if (g_mode == NULL) {
		g_mode = "status";
	}
	memset(&g_info, 0, sizeof(g_info));
	g_info.version = ANNIBALE_NFC_ABI_VERSION;
	g_info.owner = ANNIBALE_NFC_OWNER_AP;
	g_info.state = ANNIBALE_NFC_STATE_OWNED;
	g_info.generation = 2u;
	g_info.timeout_ms = 2000u;
	g_info.qtee_raw_len = 1u;
	g_info.gpio_cfg[ANNIBALE_NFC_PIN_IDX_SDA] = 0x00000801u;
	g_info.gpio_cfg[ANNIBALE_NFC_PIN_IDX_SCL] = 0x00000801u;
	g_info.gpio_cfg[ANNIBALE_NFC_PIN_IDX_VEN] = 0x00000801u;
	g_info.gpio_cfg[ANNIBALE_NFC_PIN_IDX_CLKREQ] = 0x00000801u;
	g_info.gpio_cfg[ANNIBALE_NFC_PIN_IDX_IRQ] = 0x00000001u;
	g_info.se0_cbcr_start = 0x80000000u;
	g_info.se0_cbcr_end = 0x80000000u;
	g_info.ce_screen_state = ANNIBALE_NFC_SCREEN_UNKNOWN;

	if (strcmp(g_mode, "check_pass_active") == 0) {
		g_info.gpio_cfg[ANNIBALE_NFC_PIN_IDX_SDA] = 0x00003803u;
		g_info.gpio_cfg[ANNIBALE_NFC_PIN_IDX_SCL] = 0x00003803u;
		g_info.gpio_io[ANNIBALE_NFC_PIN_IDX_SDA] = 1u;
		g_info.gpio_io[ANNIBALE_NFC_PIN_IDX_SCL] = 1u;
	} else if (strcmp(g_mode, "check_fail_owner") == 0) {
		g_info.owner = ANNIBALE_NFC_OWNER_UNKNOWN;
		g_info.qtee_open_res = 12;
	} else if (strcmp(g_mode, "check_fail_egpio") == 0) {
		g_info.egpio_blocked_mask = 0x1u;
		g_info.gpio_cfg[0] = 0x00000808u; /* conflicting FUNC=2 */
	} else if (strcmp(g_mode, "check_fail_clk") == 0) {
		g_info.se0_clk_seen_on = 1u;
	} else if (strcmp(g_mode, "check_fail_pullup") == 0) {
		g_info.gpio_cfg[ANNIBALE_NFC_PIN_IDX_SDA] = 0x00003803u;
		g_info.gpio_cfg[ANNIBALE_NFC_PIN_IDX_SCL] = 0x00003803u;
		g_info.gpio_io[ANNIBALE_NFC_PIN_IDX_SDA] = 0u;
		g_info.gpio_io[ANNIBALE_NFC_PIN_IDX_SCL] = 1u;
	} else if (strcmp(g_mode, "init_ok") == 0) {
		/* Spontaneous power-on NTF before 40 00, then full N1 replies */
		const uint8_t spont[] = { 0x60, 0x00, 0x09, 0x01, 0x00, 0x20, 0x02, 0x04, 0x01, 0x12, 0x03, 0x45 };
		const uint8_t rst_rsp[] = { 0x40, 0x00, 0x01, 0x00 };
		const uint8_t rst_ntf[] = { 0x60, 0x00, 0x09, 0x02, 0x00, 0x20, 0x02, 0x04, 0x01, 0x12, 0x03, 0x45 };
		const uint8_t init_rsp[] = {
			0x40, 0x01, 0x16, 0x00, 0x07, 0x7E, 0x0F, 0x00,
			0x04, 0x02, 0x04, 0xFF, 0xFF, 0x01, 0x00, 0x01,
			0x04, 0x00, 0x00, 0x01, 0x00, 0x02, 0x00, 0x80, 0x00
		};
		const uint8_t rt_rsp[] = { 0x41, 0x02, 0x01, 0x00 };
		const uint8_t rt_ntf1[] = { 0x61, 0x02, 0x07, 0x01, 0x01, 0x00, 0x03, 0x82, 0x3B, 0x00 };
		const uint8_t rt_ntf2[] = { 0x61, 0x02, 0x06, 0x00, 0x01, 0x12, 0x02, 0x82, 0x3B };
		const uint8_t ee_rsp[] = { 0x42, 0x00, 0x02, 0x00, 0x03 };
		const uint8_t ee_hci[] = { 0x62, 0x00, 0x06, 0x01, 0x00, 0x01, 0x01, 0x00, 0x00 };
		const uint8_t ee_t4t[] = { 0x62, 0x00, 0x09, 0x10, 0x00, 0x01, 0x04, 0x01, 0x04, 0x01, 0x01, 0x00 };
		const uint8_t ee_82[] = { 0x62, 0x00, 0x0A, 0x82, 0x01, 0x02, 0x00, 0x01, 0x01, 0x03, 0x01, 0xC0, 0x01 };
		push_rx(spont, sizeof(spont));
		push_rx(rst_rsp, sizeof(rst_rsp));
		push_rx(rst_ntf, sizeof(rst_ntf));
		push_rx(init_rsp, sizeof(init_rsp));
		push_rx(rt_rsp, sizeof(rt_rsp));
		push_rx(rt_ntf1, sizeof(rt_ntf1));
		push_rx(rt_ntf2, sizeof(rt_ntf2));
		push_rx(ee_rsp, sizeof(ee_rsp));
		push_rx(ee_hci, sizeof(ee_hci));
		push_rx(ee_t4t, sizeof(ee_t4t));
		push_rx(ee_82, sizeof(ee_82));
	} else if (strcmp(g_mode, "init_clk_lost") == 0) {
		const uint8_t rst_rsp[] = { 0x40, 0x00, 0x01, 0x00 };
		const uint8_t clk_ntf[] = { 0x60, 0x00, 0x09, 0xA4, 0x00, 0x20, 0x02, 0x04, 0x01, 0x12, 0x03, 0x45 };
		push_rx(rst_rsp, sizeof(rst_rsp));
		push_rx(clk_ntf, sizeof(clk_ntf));
	} else if (strcmp(g_mode, "init_dnld") == 0) {
		const uint8_t dnld[] = { 0x00, 0x04, 0x00 };
		push_rx(dnld, sizeof(dnld));
	} else if (strcmp(g_mode, "raw_ok") == 0) {
		const uint8_t rt_rsp[] = { 0x41, 0x02, 0x01, 0x00 };
		const uint8_t rt_ntf[] = { 0x61, 0x02, 0x06, 0x00, 0x01, 0x12, 0x02, 0xC0, 0x3B };
		push_rx(rt_rsp, sizeof(rt_rsp));
		push_rx(rt_ntf, sizeof(rt_ntf));
	}
}

static int
mock_open(const char *path, int flags, ...)
{
	(void)flags;
	if (strcmp(path, ANNIBALE_NFC_DEVICE) != 0) {
		errno = ENOENT;
		return -1;
	}
	setup_scenario();
	g_fd_open = 1;
	return 42;
}

static int
mock_close(int fd)
{
	assert(fd == 42 && g_fd_open == 1);
	g_fd_open = 0;
	if (strcmp(g_mode, "init_ok") == 0) {
		assert(g_reset_calls == 1u);
		assert(g_tx_count == 4u);
		assert(g_tx[0].len == 4u && g_tx[0].data[0] == 0x20u && g_tx[0].data[3] == 0x00u);
		assert(g_tx[1].len == 5u && g_tx[1].data[1] == 0x01u);
		assert(g_tx[2].len == 3u && g_tx[2].data[0] == 0x21u && g_tx[2].data[1] == 0x02u);
		assert(g_tx[3].len == 3u && g_tx[3].data[0] == 0x22u && g_tx[3].data[1] == 0x00u);
	} else if (strcmp(g_mode, "ce_start") == 0) {
		assert(g_last_ce_cfg.ese_id == 0xC0u && g_last_ce_cfg.power_state == 0x3Bu);
	} else if (strcmp(g_mode, "ce_stop") == 0) {
		assert(g_ce_stop_calls == 1u);
	} else if (strcmp(g_mode, "raw_ok") == 0) {
		assert(g_tx_count == 1u && g_tx[0].len == 3u && g_last_timeout == 200u);
	}
	return 0;
}

static int
mock_ioctl(int fd, unsigned long req, ...)
{
	va_list ap;
	assert(fd == 42 && g_fd_open == 1);
	va_start(ap, req);
	if (req == ANNIBALE_NFC_IOC_GET_INFO || req == ANNIBALE_NFC_IOC_CHECK_OWNER) {
		struct annibale_nfc_info *dst = va_arg(ap, struct annibale_nfc_info *);
		*dst = g_info;
	} else if (req == ANNIBALE_NFC_IOC_SET_TIMEOUT) {
		uint32_t *ms = va_arg(ap, uint32_t *);
		g_last_timeout = *ms;
		g_info.timeout_ms = *ms;
	} else if (req == ANNIBALE_NFC_IOC_RESET) {
		g_reset_calls++;
		g_info.generation++;
		g_info.state = ANNIBALE_NFC_STATE_READY;
	} else if (req == ANNIBALE_NFC_IOC_CE_START) {
		struct annibale_nfc_ce_cfg *cfg = va_arg(ap, struct annibale_nfc_ce_cfg *);
		g_last_ce_cfg = *cfg;
		if (cfg->ese_id == 0u) {
			cfg->ese_id = 0x82u;
		}
		if (cfg->power_state == 0u) {
			cfg->power_state = ANNIBALE_NFC_DEFAULT_POWER_STATE;
		}
		g_info.state = ANNIBALE_NFC_STATE_CE_ACTIVE;
		g_info.ce_ese_id = cfg->ese_id;
		g_info.ce_screen_state = ANNIBALE_NFC_SCREEN_ON_UNLOCKED;
		g_info.ce_nfcee_count = 3u;
		g_info.ce_routing_entries = 5u;
	} else if (req == ANNIBALE_NFC_IOC_CE_STOP) {
		g_ce_stop_calls++;
		g_info.state = ANNIBALE_NFC_STATE_OWNED;
	} else {
		va_end(ap);
		errno = ENOTTY;
		return -1;
	}
	va_end(ap);
	return 0;
}

static ssize_t
mock_write(int fd, const void *buf, size_t count)
{
	assert(fd == 42 && g_fd_open == 1 && count <= 258u && g_tx_count < 16u);
	memcpy(g_tx[g_tx_count].data, buf, count);
	g_tx[g_tx_count].len = count;
	g_tx_count++;
	g_info.tx_packets++;
	return (ssize_t)count;
}

static ssize_t
mock_read(int fd, void *buf, size_t count)
{
	assert(fd == 42 && g_fd_open == 1 && count >= 258u);
	if (g_rx_pos >= g_rx_count) {
		g_info.timeouts++;
		errno = ETIMEDOUT;
		return -1;
	}
	size_t n = g_rx[g_rx_pos].len;
	memcpy(buf, g_rx[g_rx_pos].data, n);
	g_rx_pos++;
	g_info.rx_packets++;
	return (ssize_t)n;
}

static int
mock_usleep(useconds_t usec)
{
	(void)usec;
	return 0;
}

#define open   mock_open
#define close  mock_close
#define ioctl  mock_ioctl
#define read   mock_read
#define write  mock_write
#define usleep mock_usleep

#include "nfctool.c"
"""


def main():
    # 1. Byte-for-byte parity check between userland and kernel annibale_nfc.h
    user_hdr = APPS / "annibale_nfc.h"
    assert user_hdr.is_file(), f"missing {user_hdr}"
    kernel_hdr = Path(os.environ.get("HACKIOS_KERNEL", ROOT.parent / "hackios-xnu-kernel")) / "xnu/files/bsd/sys/annibale_nfc.h"
    if kernel_hdr.is_file():
        assert kernel_hdr.read_bytes() == user_hdr.read_bytes(), "annibale_nfc.h differs from kernel copy"
        print("annibale_nfc.h matches kernel copy byte-for-byte")
    else:
        raise AssertionError(f"kernel header not found at {kernel_hdr}")

    cc_flags = [
        "cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        f"-I{APPS}",
    ]

    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = Path(tmp)

        # 2. Compile and run NCI 2.x unit harness under ASan/UBSan
        harness_src = tmp_path / "test_nci.c"
        harness_bin = tmp_path / "test_nci"
        harness_src.write_text(HARNESS_C)
        subprocess.run(cc_flags + ["-o", str(harness_bin), str(harness_src)], check=True)
        out = subprocess.run([str(harness_bin)], capture_output=True, text=True, check=True).stdout.strip()
        assert "all checks passed" in out, out
        print(out)

        # 3. Compile nfctool.c on host under ASan/UBSan and test CLI parsing & guards
        nfctool_bin = tmp_path / "nfctool_host"
        subprocess.run(cc_flags + ["-o", str(nfctool_bin), str(APPS / "nfctool.c")], check=True)

        # Usage errors return exit code 2
        for bad_argv in (
            [],
            ["bogus"],
            ["status", "extra"],
            ["check-owner", "extra"],
            ["init", "--timeout", "0"],
            ["init", "--timeout", "5001"],
            ["ce-start", "0x01"],
            ["ce-start", "0x10"],
            ["ce-start", "0xff"],
            ["ce-start", "--power-state", "0x00"],
            ["ce-start", "--power-state", "0x80"],
            ["ce-stop", "extra"],
            ["raw"],
            ["raw", "20", "00"],                # too short (< 3)
            ["raw", "20", "00", "02", "00"],    # length mismatch (3+2 != 4)
            ["raw", "20", "00", "01", "01"],    # forbidden CORE_RESET(Reset Config=0x01)
            ["raw", "zz", "00", "00"],          # invalid hex
            ["raw", "--timeout", "9999", "21", "02", "00"],
            ["raw", "--max-rx", "0", "21", "02", "00"],
        ):
            res = subprocess.run([str(nfctool_bin)] + bad_argv, capture_output=True, text=True)
            assert res.returncode == 2, f"expected rc=2 for {bad_argv}, got {res.returncode}: {res.stderr!r}"

        # Explicitly verify CORE_RESET(0x01) rejection message mentions NV flash protection
        res_wipe = subprocess.run([str(nfctool_bin), "raw", "20", "00", "01", "01"], capture_output=True, text=True)
        assert res_wipe.returncode == 2 and "0x01" in res_wipe.stderr, res_wipe.stderr

        # Valid commands pass CLI validation and reach /dev/annibale-nfc open (rc=1 on host)
        for valid_argv in (
            ["status"],
            ["check-owner"],
            ["init"],
            ["init", "--timeout", "1500"],
            ["ce-start"],
            ["ce-start", "0xc0"],
            ["ce-start", "82", "--power-state", "0x3b"],
            ["ce-stop"],
            ["raw", "20", "00", "01", "00"],
            ["raw", "--timeout", "500", "--max-rx", "2", "21", "02", "00"],
        ):
            res = subprocess.run([str(nfctool_bin)] + valid_argv, capture_output=True, text=True)
            assert res.returncode == 1 and "/dev/annibale-nfc" in res.stderr, (
                f"expected device-open rc=1 for {valid_argv}, got {res.returncode}: {res.stderr!r}"
            )

        print("nfctool_host CLI validation: all checks passed")

        # 4. End-to-end mocked-device tests of nfctool.c under ASan/UBSan
        mock_src = tmp_path / "mock_nfctool.c"
        mock_bin = tmp_path / "mock_nfctool"
        mock_src.write_text(MOCK_NFCTOOL_C)
        subprocess.run(cc_flags + ["-o", str(mock_bin), str(mock_src)], check=True)

        def run_mock(mode, argv):
            env = dict(os.environ, NFC_MOCK_MODE=mode)
            return subprocess.run([str(mock_bin)] + argv, capture_output=True, text=True, env=env)

        r = run_mock("status", ["status"])
        assert r.returncode == 0 and "owner=AP(1)" in r.stdout and "se0_cbcr_start=0x80000000" in r.stdout, r.stdout
        assert "sda32(cfg=0x00000801,io=0x00000000,egpio_p=1,egpio_en=0,i2c_pull=0,in=0)" in r.stdout, r.stdout

        r = run_mock("check_pass_cold", ["check-owner"])
        assert r.returncode == 0 and "i2c_1v8_pullup=COLD_PD -> PASS" in r.stdout, (r.returncode, r.stdout)

        r = run_mock("check_pass_active", ["check-owner"])
        assert r.returncode == 0 and "egpio_p=1,egpio_en=1,i2c_pull=1,in=1" in r.stdout, (r.returncode, r.stdout)
        assert "i2c_1v8_pullup=PASS -> PASS" in r.stdout, (r.returncode, r.stdout)

        for fail_mode in ("check_fail_owner", "check_fail_egpio", "check_fail_clk", "check_fail_pullup"):
            r = run_mock(fail_mode, ["check-owner"])
            assert r.returncode == 1 and "-> FAIL" in r.stdout, (fail_mode, r.returncode, r.stdout)

        r = run_mock("init_ok", ["init"])
        assert r.returncode == 0, (r.returncode, r.stdout, r.stderr)
        assert "nci_ver=0x20" in r.stdout and "nv_routing_total: 2 entries" in r.stdout, r.stdout
        assert "apdu=1 hci=1 wired=1" in r.stdout and "selected_ese: 0x82" in r.stdout, r.stdout

        r = run_mock("init_clk_lost", ["init"])
        assert r.returncode == 1 and "INPUT_CLOCK_LOST" in r.stderr, (r.returncode, r.stderr)

        r = run_mock("init_dnld", ["init"])
        assert r.returncode == 1 and "download-mode" in r.stderr, (r.returncode, r.stderr)

        r = run_mock("ce_start", ["ce-start", "0xc0", "--power-state", "0x3b"])
        assert r.returncode == 0 and "state=CE_ACTIVE(3)" in r.stdout and "ese_id=0xc0" in r.stdout, (r.returncode, r.stdout)

        r = run_mock("ce_stop", ["ce-stop"])
        assert r.returncode == 0 and "ce_stop: ok" in r.stdout and "state=OWNED(1)" in r.stdout, (r.returncode, r.stdout)

        r = run_mock("raw_ok", ["raw", "--timeout", "1000", "21", "02", "00"])
        assert r.returncode == 0 and "RX[0]" in r.stdout and "RX[1]" in r.stdout, (r.returncode, r.stdout, r.stderr)

        print("nfctool_mock end-to-end: all scenarios passed")


if __name__ == "__main__":
    main()
