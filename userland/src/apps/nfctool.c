/*
 * nfctool: diagnostics and silent-tap eSE card emulation control for
 * /dev/annibale-nfc (NXP SN220U on REDMI K90 / annibale).
 *
 * usage: nfctool status
 *        nfctool check-owner
 *        nfctool init [--timeout MS]
 *        nfctool read [--ndef] [--show-payload] [--timeout MS]
 *        nfctool ce-start [ESE_ID] [--power-state HEX]
 *        nfctool ce-stop
 *        nfctool raw [--timeout MS] [--max-rx N] <HEX...>
 */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "annibale_nfc.h"
#include "nfc_nci.h"

#define NFCTOOL_MAX_NFCEES          16u
#define NFCTOOL_MAX_SKIP_NTF        16u
#define NFCTOOL_DEFAULT_RAW_TIMEOUT 1000u
#define NFCTOOL_DRAIN_TIMEOUT       200u
#define NFCTOOL_DEFAULT_RAW_MAX_RX  8u

static int
usage(void)
{
	fprintf(stderr,
	    "usage: nfctool status\n"
	    "       nfctool check-owner\n"
	    "       nfctool init [--timeout MS]\n"
	    "       nfctool read [--ndef] [--show-payload] [--timeout MS]\n"
	    "       nfctool ce-start [ESE_ID] [--power-state HEX]\n"
	    "       nfctool ce-stop\n"
	    "       nfctool raw [--timeout MS] [--max-rx N] <HEX...>\n");
	return 2;
}

static bool
parse_u32(const char *text, int base, unsigned long low, unsigned long high, uint32_t *out)
{
	char *end = NULL;
	unsigned long val;

	if (text == NULL || text[0] == '\0' || text[0] == '-' || text[0] == '+') {
		return false;
	}
	errno = 0;
	val = strtoul(text, &end, base);
	if (errno != 0 || end == text || *end != '\0' || val < low || val > high) {
		return false;
	}
	*out = (uint32_t)val;
	return true;
}

static bool
parse_hex_byte(const char *text, uint8_t *out)
{
	uint32_t v = 0;
	const char *p = text;

	if (p == NULL || p[0] == '\0') {
		return false;
	}
	if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
		p += 2;
		if (p[0] == '\0') {
			return false;
		}
	}
	if (strlen(p) > 2u) {
		return false;
	}
	if (!parse_u32(p, 16, 0u, 0xFFu, &v)) {
		return false;
	}
	*out = (uint8_t)v;
	return true;
}

static const char *
owner_str(uint32_t owner)
{
	switch (owner) {
	case ANNIBALE_NFC_OWNER_UNKNOWN: return "UNKNOWN";
	case ANNIBALE_NFC_OWNER_AP:      return "AP";
	case ANNIBALE_NFC_OWNER_SECURE:  return "SECURE";
	default:                         return "INVALID";
	}
}

static const char *
state_str(uint32_t state)
{
	switch (state) {
	case ANNIBALE_NFC_STATE_OFF:       return "OFF";
	case ANNIBALE_NFC_STATE_OWNED:     return "OWNED";
	case ANNIBALE_NFC_STATE_READY:     return "READY";
	case ANNIBALE_NFC_STATE_CE_ACTIVE: return "CE_ACTIVE";
	case ANNIBALE_NFC_STATE_DESYNCED:  return "DESYNCED";
	case ANNIBALE_NFC_STATE_FAULT:     return "FAULT";
	default:                           return "INVALID";
	}
}

static const char *
screen_str(uint32_t screen)
{
	switch (screen) {
	case ANNIBALE_NFC_SCREEN_ON_UNLOCKED: return "ON_UNLOCKED";
	case ANNIBALE_NFC_SCREEN_OFF_LOCKED:  return "OFF_LOCKED";
	case ANNIBALE_NFC_SCREEN_UNKNOWN:     return "UNKNOWN";
	default:                              return "OTHER";
	}
}

static void
print_hex_bytes(const uint8_t *buf, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		printf("%s%02x", i == 0u ? "" : " ", buf[i]);
	}
}

static void
show_info(const struct annibale_nfc_info *info)
{
	static const char *const pin_names[ANNIBALE_NFC_GPIO_COUNT] = {
		"sda32", "scl33", "ven34", "clkreq35", "irq75",
	};

	printf("nfc: abi=%u owner=%s(%u) state=%s(%u) gen=%u timeout_ms=%u last_errno=%d\n",
	    info->version, owner_str(info->owner), info->owner,
	    state_str(info->state), info->state,
	    info->generation, info->timeout_ms, info->last_errno);
	printf("io: tx=%u rx=%u timeouts=%u short_io=%u i2c_nack_retries=%u\n",
	    info->tx_packets, info->rx_packets, info->timeouts,
	    info->short_io, info->i2c_nack_retries);
	printf("qtee: transport_err=%d open_res=%d invoke_res=%d raw_len=%u sec_state=%u\n",
	    info->qtee_transport_err, info->qtee_open_res, info->qtee_invoke_res,
	    info->qtee_raw_len, info->qtee_sec_state);
	printf("gpio:");
	for (unsigned i = 0; i < ANNIBALE_NFC_GPIO_COUNT; i++) {
		uint32_t cfg = info->gpio_cfg[i];
		uint32_t io = info->gpio_io[i];
		uint32_t egpio_p = (cfg >> 11) & 1u;
		uint32_t egpio_en = (cfg >> 12) & 1u;
		uint32_t i2c_pull = (cfg >> 13) & 1u;
		uint32_t in_lvl = io & 1u;
		printf(" %s(cfg=0x%08x,io=0x%08x,egpio_p=%u,egpio_en=%u,i2c_pull=%u,in=%u)",
		    pin_names[i], cfg, io, egpio_p, egpio_en, i2c_pull, in_lvl);
	}
	printf("\n");
	printf("hw: egpio_blocked_mask=0x%x se0_cbcr_start=0x%08x se0_cbcr_end=0x%08x "
	    "se0_clk_seen_on=%u ven=%u irq=%u\n",
	    info->egpio_blocked_mask, info->se0_cbcr_start, info->se0_cbcr_end,
	    info->se0_clk_seen_on, info->ven_level, info->irq_level);
	printf("ce: ese_id=0x%02x screen=%s(0x%x) power_updates=%u errors=%u "
	    "clock_lost=%u nfcee_count=%u routing_entries=%u\n",
	    info->ce_ese_id, screen_str(info->ce_screen_state), info->ce_screen_state,
	    info->ce_power_updates, info->ce_errors, info->ce_clock_lost_count,
	    info->ce_nfcee_count, info->ce_routing_entries);
}

static int
open_nfc_device(void)
{
	int fd = open(ANNIBALE_NFC_DEVICE, O_RDWR);

	if (fd < 0) {
		fprintf(stderr, "nfctool: %s: %s\n", ANNIBALE_NFC_DEVICE, strerror(errno));
	}
	return fd;
}

static bool
set_timeout_ms(int fd, uint32_t ms)
{
	if (ioctl(fd, ANNIBALE_NFC_IOC_SET_TIMEOUT, &ms) != 0) {
		fprintf(stderr, "nfctool: SET_TIMEOUT(%u ms): %s\n", ms, strerror(errno));
		return false;
	}
	return true;
}

static bool
send_nci_pkt(int fd, const uint8_t *pkt, size_t len)
{
	ssize_t n;

	if (!nci_pkt_valid(pkt, len)) {
		fprintf(stderr, "nfctool: refusing to send invalid NCI packet (len=%zu)\n", len);
		return false;
	}
	if (nci_is_forbidden_reset_config(pkt, len)) {
		fprintf(stderr, "nfctool: refusing CORE_RESET(Reset Config=0x01) to protect SN220U NV flash\n");
		return false;
	}
	n = write(fd, pkt, len);
	if (n < 0) {
		fprintf(stderr, "nfctool: write (%zu B): %s\n", len, strerror(errno));
		return false;
	}
	if ((size_t)n != len) {
		fprintf(stderr, "nfctool: short write (%zd / %zu B)\n", n, len);
		return false;
	}
	return true;
}

static ssize_t
recv_nci_pkt(int fd, uint8_t *buf, size_t cap, int *err_out)
{
	ssize_t n;

	if (err_out != NULL) {
		*err_out = 0;
	}
	if (cap < NCI_MAX_PACKET) {
		if (err_out != NULL) {
			*err_out = EMSGSIZE;
		}
		return -1;
	}
	n = read(fd, buf, cap);
	if (n < 0) {
		if (err_out != NULL) {
			*err_out = errno;
		}
		return -1;
	}
	return n;
}

static bool
check_abort_frame(const uint8_t *buf, size_t len, const char *ctx, bool allow_spontaneous_reset)
{
	struct nci_core_reset_ntf ntf;

	if (nci_is_download_mode_frame(buf, len)) {
		fprintf(stderr, "nfctool: %s: download-mode frame detected (", ctx);
		for (size_t i = 0; i < len; i++) {
			fprintf(stderr, "%s%02x", i == 0u ? "" : " ", buf[i]);
		}
		fprintf(stderr, "), aborting\n");
		return true;
	}
	if (nci_parse_core_reset_ntf(buf, len, &ntf)) {
		if (ntf.is_clock_lost) {
			fprintf(stderr, "nfctool: %s: CORE_RESET_NTF trigger=0xA4 (INPUT_CLOCK_LOST), aborting\n", ctx);
			return true;
		}
		if (ntf.trigger == NCI_RESET_TRIG_UNRECOVERABLE || ntf.trigger >= 0xA0u) {
			fprintf(stderr, "nfctool: %s: fatal CORE_RESET_NTF trigger=%s(0x%02x), aborting\n",
			    ctx, nci_reset_trigger_str(ntf.trigger), ntf.trigger);
			return true;
		}
		if (!allow_spontaneous_reset) {
			fprintf(stderr, "nfctool: %s: unexpected CORE_RESET_NTF trigger=%s(0x%02x), aborting\n",
			    ctx, nci_reset_trigger_str(ntf.trigger), ntf.trigger);
			return true;
		}
	}
	return false;
}

static void
print_routing_entry(unsigned idx, const struct nci_routing_entry *e)
{
	printf("  route[%u]: type=0x%02x(", idx, e->raw_type);
	switch (e->base_type) {
	case NCI_ROUTE_TYPE_TECH:         printf("TECH"); break;
	case NCI_ROUTE_TYPE_PROTO:        printf("PROTO"); break;
	case NCI_ROUTE_TYPE_AID:          printf("AID"); break;
	case NCI_ROUTE_TYPE_SYSTEM_CODE:  printf("SYSTEM_CODE"); break;
	case NCI_ROUTE_TYPE_APDU_PATTERN: printf("APDU_PATTERN"); break;
	default:                          printf("OTHER"); break;
	}
	if ((e->qualifier & NCI_ROUTE_QUAL_LONG_SELECT) != 0u) {
		printf("+LONG");
	}
	if ((e->qualifier & NCI_ROUTE_QUAL_SHORT_SELECT) != 0u) {
		printf("+SHORT");
	}
	if ((e->qualifier & NCI_ROUTE_QUAL_BLOCK_ROUTE) != 0u) {
		printf("+BLOCK");
	}
	printf(") dest=0x%02x pwr=0x%02x ", e->route, e->power_state);
	if (e->base_type == NCI_ROUTE_TYPE_TECH && e->stored_val_len == 1u) {
		printf("tech=%s(0x%02x)\n", nci_rf_tech_str(e->val[0]), e->val[0]);
	} else if (e->base_type == NCI_ROUTE_TYPE_PROTO && e->stored_val_len == 1u) {
		printf("proto=%s(0x%02x)\n", nci_rf_proto_str(e->val[0]), e->val[0]);
	} else if (e->base_type == NCI_ROUTE_TYPE_AID) {
		if (e->val_len == 0u) {
			printf("aid=<empty>\n");
		} else {
			printf("aid=");
			print_hex_bytes(e->val, e->stored_val_len);
			printf("\n");
		}
	} else {
		printf("val(%uB)=", e->val_len);
		print_hex_bytes(e->val, e->stored_val_len);
		printf("\n");
	}
}

static void
print_nfcee_info(unsigned idx, const struct nci_nfcee_info *ee)
{
	printf("  nfcee[%u]: id=0x%02x status=%s(0x%02x) protos=[",
	    idx, ee->nfcee_id, nci_nfcee_status_str(ee->status), ee->status);
	for (uint8_t i = 0; i < ee->stored_protos; i++) {
		printf("%s%s(0x%02x)", i == 0u ? "" : ",",
		    nci_nfcee_proto_str(ee->protos[i]), ee->protos[i]);
	}
	printf("] apdu=%u hci=%u wired=%u",
	    ee->has_apdu ? 1u : 0u, ee->has_hci ? 1u : 0u,
	    nci_nfcee_exposes_wired_mode(ee) ? 1u : 0u);
	if (ee->has_hci_host_id) {
		printf(" hci_host_id=0x%02x", ee->hci_host_id);
	}
	if (ee->has_power_supply) {
		printf(" pwr_supply=0x%02x", ee->power_supply);
	}
	printf(" tlvs=%u\n", ee->num_tlvs);
	for (uint8_t i = 0; i < ee->stored_tlvs; i++) {
		const struct nci_nfcee_tlv *t = &ee->tlvs[i];
		printf("    tlv[%u]: tag=0x%02x len=%u val=", i, t->tag, t->len);
		print_hex_bytes(t->val, t->stored_len);
		printf("\n");
	}
}

static void
print_core_init_rsp(const struct nci_core_init_rsp *rsp)
{
	printf("core_init: status=%s(0x%02x) features=0x%08x max_conns=%u max_routing=%u "
	    "max_ctrl=%u static_hci_max=%u static_hci_credits=%u max_nfcv=%u\n",
	    nci_status_str(rsp->status), rsp->status, rsp->features,
	    rsp->max_logical_conns, rsp->max_routing_table_size,
	    rsp->max_ctrl_payload, rsp->static_hci_max_payload,
	    rsp->static_hci_credits, rsp->max_nfcv_frame_size);
	printf("core_init_flags: hci_net=%u tech_rt=%u proto_rt=%u aid_rt=%u sc_rt=%u "
	    "apdu_rt=%u battery_off=%u switched_off=%u pwr_substate=%u\n",
	    (rsp->features & NCI_FEAT_HCI_NETWORK) ? 1u : 0u,
	    (rsp->features & NCI_FEAT_TECH_ROUTING) ? 1u : 0u,
	    (rsp->features & NCI_FEAT_PROTO_ROUTING) ? 1u : 0u,
	    (rsp->features & NCI_FEAT_AID_ROUTING) ? 1u : 0u,
	    (rsp->features & NCI_FEAT_SC_ROUTING) ? 1u : 0u,
	    (rsp->features & NCI_FEAT_APDU_ROUTING) ? 1u : 0u,
	    (rsp->features & NCI_FEAT_BATTERY_OFF) ? 1u : 0u,
	    (rsp->features & NCI_FEAT_SWITCHED_OFF) ? 1u : 0u,
	    (rsp->features & NCI_FEAT_SWITCHED_ON_SUB) ? 1u : 0u);
	printf("core_init_ifaces(%u):", rsp->num_rf_ifaces);
	for (uint8_t i = 0; i < rsp->stored_rf_ifaces; i++) {
		const struct nci_rf_iface_cap *c = &rsp->rf_ifaces[i];
		printf(" %s(0x%02x,ext=%u)", nci_rf_iface_str(c->iface), c->iface, c->num_ext);
	}
	printf("\n");
}

static int
cmd_status(void)
{
	struct annibale_nfc_info info;
	int fd = open_nfc_device();

	if (fd < 0) {
		return 1;
	}
	memset(&info, 0, sizeof(info));
	if (ioctl(fd, ANNIBALE_NFC_IOC_GET_INFO, &info) != 0) {
		fprintf(stderr, "nfctool: GET_INFO: %s\n", strerror(errno));
		close(fd);
		return 1;
	}
	show_info(&info);
	close(fd);
	return 0;
}

static bool
pin_is_ap_pullup(uint32_t cfg)
{
	bool pull_up = ((cfg & 0x3u) == 0x3u) || ((cfg & (1u << 13)) != 0u);
	bool ap_enabled = ((cfg & (1u << 11)) == 0u) || ((cfg & (1u << 12)) != 0u);

	return pull_up && ap_enabled;
}

static int
cmd_check_owner(void)
{
	struct annibale_nfc_info info;
	bool owner_ok, egpio_ok, se0_clk_ok, sda_hi, scl_hi, both_ap_pullup, pullup_ok, pass;
	const char *pullup_label;
	int fd = open_nfc_device();

	if (fd < 0) {
		return 1;
	}
	memset(&info, 0, sizeof(info));
	if (ioctl(fd, ANNIBALE_NFC_IOC_CHECK_OWNER, &info) != 0) {
		fprintf(stderr, "nfctool: CHECK_OWNER: %s\n", strerror(errno));
		close(fd);
		return 1;
	}
	show_info(&info);
	close(fd);

	owner_ok = (info.owner == ANNIBALE_NFC_OWNER_AP);
	egpio_ok = (info.egpio_blocked_mask == 0u);
	se0_clk_ok = (info.se0_clk_seen_on == 0u);
	sda_hi = (info.gpio_io[ANNIBALE_NFC_PIN_IDX_SDA] & 1u) != 0u;
	scl_hi = (info.gpio_io[ANNIBALE_NFC_PIN_IDX_SCL] & 1u) != 0u;
	both_ap_pullup = pin_is_ap_pullup(info.gpio_cfg[ANNIBALE_NFC_PIN_IDX_SDA]) &&
	    pin_is_ap_pullup(info.gpio_cfg[ANNIBALE_NFC_PIN_IDX_SCL]);
	if (sda_hi && scl_hi) {
		pullup_ok = true;
		pullup_label = "PASS";
	} else if (both_ap_pullup) {
		pullup_ok = false;
		pullup_label = "FAIL";
	} else {
		pullup_ok = true;
		pullup_label = "COLD_PD";
	}
	pass = owner_ok && egpio_ok && se0_clk_ok && pullup_ok;

	printf("n0_gate: owner=%s egpio=%s se0_clk_halted=%s i2c_1v8_pullup=%s -> %s\n",
	    owner_ok ? "PASS" : "FAIL",
	    egpio_ok ? "PASS" : "FAIL",
	    se0_clk_ok ? "PASS" : "FAIL",
	    pullup_label,
	    pass ? "PASS" : "FAIL");
	return pass ? 0 : 1;
}

static bool
wait_for_ctrl_pkt(int fd, uint8_t want_mt, uint8_t want_gid, uint8_t want_oid,
    bool allow_reset_ntf, uint8_t *rx_out, size_t *rx_len_out, const char *ctx)
{
	for (unsigned attempt = 0; attempt < NFCTOOL_MAX_SKIP_NTF; attempt++) {
		int err = 0;
		ssize_t n = recv_nci_pkt(fd, rx_out, NCI_MAX_PACKET, &err);
		if (n < 0) {
			fprintf(stderr, "nfctool: %s: read failed: %s\n", ctx, strerror(err));
			return false;
		}
		if (check_abort_frame(rx_out, (size_t)n, ctx, allow_reset_ntf)) {
			return false;
		}
		if (!nci_pkt_valid(rx_out, (size_t)n)) {
			fprintf(stderr, "nfctool: %s: invalid NCI packet (%zd B)\n", ctx, n);
			return false;
		}
		if (nci_is_ctrl(rx_out, (size_t)n, want_mt, want_gid, want_oid)) {
			*rx_len_out = (size_t)n;
			return true;
		}
		printf("  [%s skipped msg] ", ctx);
		print_hex_bytes(rx_out, (size_t)n);
		printf("\n");
	}
	fprintf(stderr, "nfctool: %s: too many unexpected packets before target message\n", ctx);
	return false;
}

static int
cmd_init(uint32_t timeout_ms)
{
	uint8_t tx[NCI_MAX_PACKET];
	uint8_t rx[NCI_MAX_PACKET];
	size_t tx_len;
	size_t rx_len = 0;
	struct nci_core_reset_rsp reset_rsp;
	struct nci_core_reset_ntf reset_ntf;
	struct nci_core_init_rsp init_rsp;
	struct annibale_nfc_info info;
	struct nci_nfcee_info nfcees[NFCTOOL_MAX_NFCEES];
	size_t nfcee_stored = 0;
	uint8_t status = 0;
	uint8_t num_nfcee = 0;
	uint8_t ese_id = 0;
	unsigned total_routes = 0;
	int fd = open_nfc_device();
	int rc = 1;

	if (fd < 0) {
		return 1;
	}
	if (!set_timeout_ms(fd, timeout_ms)) {
		goto out;
	}
	if (ioctl(fd, ANNIBALE_NFC_IOC_RESET) != 0) {
		fprintf(stderr, "nfctool: RESET: %s (run 'nfctool check-owner' first)\n", strerror(errno));
		goto dump_info;
	}

	/* 1. CORE_RESET_CMD(0x00, Keep Config) */
	tx_len = nci_build_core_reset_keep(tx, sizeof(tx));
	if (!send_nci_pkt(fd, tx, tx_len)) {
		goto dump_info;
	}
	usleep(10000);

	if (!wait_for_ctrl_pkt(fd, NCI_MT_RSP, NCI_GID_CORE, NCI_OID_CORE_RESET,
	    true, rx, &rx_len, "CORE_RESET_RSP")) {
		goto dump_info;
	}
	if (!nci_parse_core_reset_rsp(rx, rx_len, &reset_rsp) || reset_rsp.status != NCI_STATUS_OK) {
		fprintf(stderr, "nfctool: CORE_RESET_RSP failed (status=0x%02x)\n", reset_rsp.status);
		goto dump_info;
	}
	if (!reset_rsp.is_nci2) {
		fprintf(stderr, "nfctool: expected NCI 2.x CORE_RESET_RSP, got NCI 1.x (ver=0x%02x)\n",
		    reset_rsp.nci_version);
		goto dump_info;
	}

	if (!wait_for_ctrl_pkt(fd, NCI_MT_NTF, NCI_GID_CORE, NCI_OID_CORE_RESET,
	    true, rx, &rx_len, "CORE_RESET_NTF")) {
		goto dump_info;
	}
	if (!nci_parse_core_reset_ntf(rx, rx_len, &reset_ntf)) {
		fprintf(stderr, "nfctool: malformed CORE_RESET_NTF\n");
		goto dump_info;
	}
	printf("core_reset: trigger=%s(0x%02x) cfg_status=0x%02x nci_ver=0x%02x mfr_id=0x%02x mfr_info(%uB)=",
	    nci_reset_trigger_str(reset_ntf.trigger), reset_ntf.trigger,
	    reset_ntf.config_status, reset_ntf.nci_version, reset_ntf.mfr_id, reset_ntf.mfr_len);
	print_hex_bytes(reset_ntf.mfr_info, reset_ntf.mfr_len);
	printf("\n");
	if (reset_ntf.is_clock_lost || !reset_ntf.is_nci2) {
		fprintf(stderr, "nfctool: aborting init (clock_lost=%u is_nci2=%u)\n",
		    reset_ntf.is_clock_lost ? 1u : 0u, reset_ntf.is_nci2 ? 1u : 0u);
		goto dump_info;
	}

	/* 2. CORE_INIT_CMD (20 01 02 00 00) */
	tx_len = nci_build_core_init_v2(tx, sizeof(tx));
	if (!send_nci_pkt(fd, tx, tx_len)) {
		goto dump_info;
	}
	if (!wait_for_ctrl_pkt(fd, NCI_MT_RSP, NCI_GID_CORE, NCI_OID_CORE_INIT,
	    false, rx, &rx_len, "CORE_INIT_RSP")) {
		goto dump_info;
	}
	if (!nci_parse_core_init_rsp_v2(rx, rx_len, &init_rsp) || init_rsp.status != NCI_STATUS_OK ||
	    !init_rsp.has_details) {
		fprintf(stderr, "nfctool: CORE_INIT_RSP failed (status=0x%02x)\n", init_rsp.status);
		goto dump_info;
	}
	print_core_init_rsp(&init_rsp);

	/* 3. RF_GET_LISTEN_MODE_ROUTING_CMD (21 02 00) */
	tx_len = nci_build_rf_get_listen_routing(tx, sizeof(tx));
	if (!send_nci_pkt(fd, tx, tx_len)) {
		goto dump_info;
	}
	if (!wait_for_ctrl_pkt(fd, NCI_MT_RSP, NCI_GID_RF, NCI_OID_RF_GET_ROUTING,
	    false, rx, &rx_len, "RF_GET_ROUTING_RSP")) {
		goto dump_info;
	}
	if (!nci_parse_status_msg(rx, rx_len, NCI_MT_RSP, NCI_GID_RF, NCI_OID_RF_GET_ROUTING, &status)) {
		fprintf(stderr, "nfctool: malformed RF_GET_LISTEN_MODE_ROUTING_RSP\n");
		goto dump_info;
	}
	printf("nv_routing: rsp_status=%s(0x%02x)\n", nci_status_str(status), status);
	if (status == NCI_STATUS_OK) {
		bool got_last_frag = false;
		for (unsigned frag = 0; frag < 32u; frag++) {
			struct nci_routing_ntf rntf;
			if (!wait_for_ctrl_pkt(fd, NCI_MT_NTF, NCI_GID_RF, NCI_OID_RF_GET_ROUTING,
			    false, rx, &rx_len, "RF_GET_ROUTING_NTF")) {
				goto dump_info;
			}
			if (!nci_parse_rf_get_routing_ntf(rx, rx_len, &rntf)) {
				fprintf(stderr, "nfctool: malformed RF_GET_LISTEN_MODE_ROUTING_NTF\n");
				goto dump_info;
			}
			for (uint8_t i = 0; i < rntf.stored_entries; i++) {
				print_routing_entry(total_routes++, &rntf.entries[i]);
			}
			if (rntf.more == 0u) {
				got_last_frag = true;
				break;
			}
		}
		if (!got_last_frag) {
			fprintf(stderr, "nfctool: RF_GET_LISTEN_MODE_ROUTING_NTF exceeded 32 fragments\n");
			goto dump_info;
		}
		printf("nv_routing_total: %u entries\n", total_routes);
	}

	/* 4. NFCEE_DISCOVER_CMD (22 00 00) */
	tx_len = nci_build_nfcee_discover(tx, sizeof(tx));
	if (!send_nci_pkt(fd, tx, tx_len)) {
		goto dump_info;
	}
	if (!wait_for_ctrl_pkt(fd, NCI_MT_RSP, NCI_GID_NFCEE, NCI_OID_NFCEE_DISCOVER,
	    false, rx, &rx_len, "NFCEE_DISCOVER_RSP")) {
		goto dump_info;
	}
	if (!nci_parse_nfcee_discover_rsp(rx, rx_len, &status, &num_nfcee) || status != NCI_STATUS_OK) {
		fprintf(stderr, "nfctool: NFCEE_DISCOVER_RSP failed (status=0x%02x)\n", status);
		goto dump_info;
	}
	printf("nfcee_discover: count=%u\n", num_nfcee);
	for (uint8_t i = 0; i < num_nfcee; i++) {
		struct nci_nfcee_info ee;
		if (!wait_for_ctrl_pkt(fd, NCI_MT_NTF, NCI_GID_NFCEE, NCI_OID_NFCEE_DISCOVER,
		    false, rx, &rx_len, "NFCEE_DISCOVER_NTF")) {
			goto dump_info;
		}
		if (!nci_parse_nfcee_discover_ntf(rx, rx_len, &ee)) {
			fprintf(stderr, "nfctool: malformed NFCEE_DISCOVER_NTF\n");
			goto dump_info;
		}
		print_nfcee_info(i, &ee);
		if (nfcee_stored < NFCTOOL_MAX_NFCEES) {
			nfcees[nfcee_stored++] = ee;
		}
	}
	if (nci_select_ese_nfcee(nfcees, nfcee_stored, &ese_id)) {
		printf("selected_ese: 0x%02x\n", ese_id);
	} else {
		printf("selected_ese: none\n");
	}
	rc = 0;

dump_info:
	memset(&info, 0, sizeof(info));
	if (ioctl(fd, ANNIBALE_NFC_IOC_GET_INFO, &info) == 0) {
		show_info(&info);
	}
out:
	close(fd);
	return rc;
}

static int
cmd_ce_start(uint32_t ese_id, uint32_t power_state)
{
	struct annibale_nfc_ce_cfg cfg;
	struct annibale_nfc_info info;
	int fd = open_nfc_device();
	int err = 0;

	if (fd < 0) {
		return 1;
	}
	memset(&cfg, 0, sizeof(cfg));
	cfg.flags = 0u;
	cfg.ese_id = ese_id;
	cfg.power_state = power_state;
	if (ioctl(fd, ANNIBALE_NFC_IOC_CE_START, &cfg) != 0) {
		err = errno;
		fprintf(stderr, "nfctool: CE_START: %s\n", strerror(err));
	} else {
		printf("ce_start: ok ese_id=0x%02x power_state=0x%02x\n",
		    cfg.ese_id, cfg.power_state != 0u ? cfg.power_state : ANNIBALE_NFC_DEFAULT_POWER_STATE);
	}
	memset(&info, 0, sizeof(info));
	if (ioctl(fd, ANNIBALE_NFC_IOC_GET_INFO, &info) == 0) {
		show_info(&info);
	} else if (err == 0) {
		err = errno;
		fprintf(stderr, "nfctool: GET_INFO: %s\n", strerror(err));
	}
	close(fd);
	return (err == 0 && info.state == ANNIBALE_NFC_STATE_CE_ACTIVE) ? 0 : 1;
}

static int
cmd_ce_stop(void)
{
	struct annibale_nfc_info info;
	int fd = open_nfc_device();
	int err = 0;

	if (fd < 0) {
		return 1;
	}
	if (ioctl(fd, ANNIBALE_NFC_IOC_CE_STOP) != 0) {
		err = errno;
		fprintf(stderr, "nfctool: CE_STOP: %s\n", strerror(err));
	} else {
		printf("ce_stop: ok\n");
	}
	memset(&info, 0, sizeof(info));
	if (ioctl(fd, ANNIBALE_NFC_IOC_GET_INFO, &info) == 0) {
		show_info(&info);
	}
	close(fd);
	return err == 0 ? 0 : 1;
}

static void
annotate_raw_rx(const uint8_t *rx, size_t len)
{
	struct nci_core_reset_ntf rntf;

	if (nci_is_download_mode_frame(rx, len)) {
		printf(" [DOWNLOAD_MODE]");
		return;
	}
	if (!nci_pkt_valid(rx, len)) {
		printf(" [INVALID_NCI]");
		return;
	}
	if (nci_parse_core_reset_ntf(rx, len, &rntf)) {
		printf(" [CORE_RESET_NTF trig=%s(0x%02x) ver=0x%02x]",
		    nci_reset_trigger_str(rntf.trigger), rntf.trigger, rntf.nci_version);
	} else if (nci_mt(rx[0]) == NCI_MT_RSP && rx[2] == 1u) {
		printf(" [RSP gid=0x%x oid=0x%02x status=%s(0x%02x)]",
		    nci_gid(rx[0]), nci_oid(rx[1]), nci_status_str(rx[3]), rx[3]);
	} else {
		printf(" [mt=%u gid=0x%x oid=0x%02x plen=%u]",
		    nci_mt(rx[0]), nci_gid(rx[0]), nci_oid(rx[1]), rx[2]);
	}
}

static int
cmd_raw(const uint8_t *tx, size_t tx_len, uint32_t timeout_ms, uint32_t max_rx)
{
	uint8_t rx[NCI_MAX_PACKET];
	uint32_t received = 0;
	int fd;

	if (!nci_pkt_valid(tx, tx_len)) {
		fprintf(stderr, "nfctool: raw packet violates NCI framing (len=%zu, expected 3+byte2)\n", tx_len);
		return 2;
	}
	if (nci_is_forbidden_reset_config(tx, tx_len)) {
		fprintf(stderr, "nfctool: refusing CORE_RESET(Reset Config=0x01) to protect SN220U NV flash\n");
		return 2;
	}

	fd = open_nfc_device();
	if (fd < 0) {
		return 1;
	}
	if (!set_timeout_ms(fd, timeout_ms)) {
		close(fd);
		return 1;
	}
	printf("TX (%zuB): ", tx_len);
	print_hex_bytes(tx, tx_len);
	printf("\n");
	if (!send_nci_pkt(fd, tx, tx_len)) {
		close(fd);
		return 1;
	}

	for (uint32_t i = 0; i < max_rx; i++) {
		int err = 0;
		ssize_t n;

		if (i == 1u && timeout_ms > NFCTOOL_DRAIN_TIMEOUT) {
			(void)set_timeout_ms(fd, NFCTOOL_DRAIN_TIMEOUT);
		}
		n = recv_nci_pkt(fd, rx, sizeof(rx), &err);
		if (n < 0) {
			if (err == ETIMEDOUT) {
				if (received == 0u) {
					fprintf(stderr, "nfctool: raw: timed out waiting for response\n");
					close(fd);
					return 1;
				}
				break;
			}
			fprintf(stderr, "nfctool: raw: read failed: %s\n", strerror(err));
			close(fd);
			return 1;
		}
		printf("RX[%u] (%zdB): ", received, n);
		print_hex_bytes(rx, (size_t)n);
		annotate_raw_rx(rx, (size_t)n);
		printf("\n");
		received++;
	}

	close(fd);
	return 0;
}

#include "nfctool_read.inc"

int
main(int argc, char **argv)
{
	const char *cmd = argc > 1 ? argv[1] : "";

	if (strcmp(cmd, "status") == 0 && argc == 2) {
		return cmd_status();
	}
	if (strcmp(cmd, "check-owner") == 0 && argc == 2) {
		return cmd_check_owner();
	}
	if (strcmp(cmd, "init") == 0) {
		uint32_t timeout_ms = ANNIBALE_NFC_TIMEOUT_DEFAULT_MS;
		if (argc == 4 && strcmp(argv[2], "--timeout") == 0) {
			if (!parse_u32(argv[3], 10, ANNIBALE_NFC_TIMEOUT_MIN_MS,
			    ANNIBALE_NFC_TIMEOUT_MAX_MS, &timeout_ms)) {
				fprintf(stderr, "nfctool: invalid --timeout %s (expected %u..%u)\n",
				    argv[3], ANNIBALE_NFC_TIMEOUT_MIN_MS, ANNIBALE_NFC_TIMEOUT_MAX_MS);
				return 2;
			}
		} else if (argc != 2) {
			return usage();
		}
		return cmd_init(timeout_ms);
	}
	if (strcmp(cmd, "read") == 0) {
		bool read_ndef = false;
		bool show_payload = false;
		uint32_t timeout_ms = ANNIBALE_NFC_TIMEOUT_DEFAULT_MS;

		for (int i = 2; i < argc; i++) {
			if (strcmp(argv[i], "--ndef") == 0) {
				read_ndef = true;
			} else if (strcmp(argv[i], "--show-payload") == 0) {
				show_payload = true;
			} else if (strcmp(argv[i], "--timeout") == 0) {
				if (i + 1 >= argc || !parse_u32(argv[i + 1], 10, ANNIBALE_NFC_TIMEOUT_MIN_MS,
				    ANNIBALE_NFC_TIMEOUT_MAX_MS, &timeout_ms)) {
					fprintf(stderr, "nfctool: invalid --timeout (expected %u..%u)\n",
					    ANNIBALE_NFC_TIMEOUT_MIN_MS, ANNIBALE_NFC_TIMEOUT_MAX_MS);
					return 2;
				}
				i++;
			} else {
				return usage();
			}
		}
		if (show_payload && !read_ndef) {
			fprintf(stderr, "nfctool: --show-payload requires --ndef\n");
			return 2;
		}
		return cmd_read(read_ndef, show_payload, timeout_ms);
	}
	if (strcmp(cmd, "ce-start") == 0) {
		uint32_t ese_id = 0u;
		uint32_t power_state = 0u;
		bool have_ese = false;

		for (int i = 2; i < argc; i++) {
			if (strcmp(argv[i], "--power-state") == 0) {
				uint8_t pwr = 0;
				if (i + 1 >= argc || !parse_hex_byte(argv[i + 1], &pwr) ||
				    pwr == 0u || (pwr & ~NCI_PWR_STATE_VALID_MASK) != 0u) {
					fprintf(stderr, "nfctool: invalid --power-state (expected hex 0x01..0x3f)\n");
					return 2;
				}
				power_state = pwr;
				i++;
			} else if (!have_ese && argv[i][0] != '-') {
				uint8_t id = 0;
				if (!parse_hex_byte(argv[i], &id) ||
				    id == NCI_NFCEE_ID_HCI_NETWORK || id == NCI_NFCEE_ID_T4T_NDEF || id == 0xFFu) {
					fprintf(stderr, "nfctool: invalid ESE_ID %s (cannot be 0x01, 0x10, or 0xff)\n", argv[i]);
					return 2;
				}
				ese_id = id;
				have_ese = true;
			} else {
				return usage();
			}
		}
		return cmd_ce_start(ese_id, power_state);
	}
	if (strcmp(cmd, "ce-stop") == 0 && argc == 2) {
		return cmd_ce_stop();
	}
	if (strcmp(cmd, "raw") == 0) {
		uint32_t timeout_ms = NFCTOOL_DEFAULT_RAW_TIMEOUT;
		uint32_t max_rx = NFCTOOL_DEFAULT_RAW_MAX_RX;
		uint8_t tx[NCI_MAX_PACKET];
		size_t tx_len = 0;
		int i = 2;

		while (i < argc && argv[i][0] == '-') {
			if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
				if (!parse_u32(argv[i + 1], 10, ANNIBALE_NFC_TIMEOUT_MIN_MS,
				    ANNIBALE_NFC_TIMEOUT_MAX_MS, &timeout_ms)) {
					fprintf(stderr, "nfctool: invalid --timeout %s\n", argv[i + 1]);
					return 2;
				}
				i += 2;
			} else if (strcmp(argv[i], "--max-rx") == 0 && i + 1 < argc) {
				if (!parse_u32(argv[i + 1], 10, 1u, 64u, &max_rx)) {
					fprintf(stderr, "nfctool: invalid --max-rx %s (expected 1..64)\n", argv[i + 1]);
					return 2;
				}
				i += 2;
			} else {
				return usage();
			}
		}
		for (; i < argc; i++) {
			uint8_t b = 0;
			if (tx_len >= NCI_MAX_PACKET || !parse_hex_byte(argv[i], &b)) {
				fprintf(stderr, "nfctool: invalid hex byte '%s'\n", argv[i]);
				return 2;
			}
			tx[tx_len++] = b;
		}
		if (tx_len == 0u) {
			return usage();
		}
		return cmd_raw(tx, tx_len, timeout_ms, max_rx);
	}

	return usage();
}
