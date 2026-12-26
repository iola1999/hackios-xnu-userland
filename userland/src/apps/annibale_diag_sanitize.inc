/*
 * annibale_diag_sanitize.inc - Pure-C11 privacy scrubber helpers included by
 * annibale_diag_export.c (UX-15).
 *
 * Redacts URL credentials, personal host paths, sensitive key/value & JSON
 * fields, MAC addresses, non-sentinel IPv4/IPv6 addresses, and standalone
 * IMEI/IMSI/ICCID numbers while preserving benign kernel telemetry.
 */

static bool
is_hex_ch(unsigned char c)
{
	return (c >= '0' && c <= '9') ||
	    (c >= 'a' && c <= 'f') ||
	    (c >= 'A' && c <= 'F');
}

static bool
is_word_ch(unsigned char c)
{
	return isalnum(c) || c == '_';
}

static bool
is_path_delim(unsigned char c)
{
	return c == '\0' || c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
	    c == '"' || c == '\'' || c == ',' || c == ';' ||
	    c == ')' || c == ']' || c == '}' || c == '>' || c == '<';
}

static bool
is_val_delim(unsigned char c)
{
	return c == '\0' || c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
	    c == ',' || c == ';' || c == ')' || c == ']' || c == '}' ||
	    c == '"' || c == '\'' || c == '>';
}

static bool
is_line_val_delim(unsigned char c)
{
	return c == '\0' || c == '\n' || c == '\r' ||
	    c == ',' || c == ';' || c == ')' || c == ']' || c == '}';
}

static bool
ci_prefix(const char *s, size_t rem, const char *lit, size_t lit_len)
{
	if (rem < lit_len) {
		return false;
	}
	for (size_t i = 0; i < lit_len; i++) {
		if (tolower((unsigned char)s[i]) != tolower((unsigned char)lit[i])) {
			return false;
		}
	}
	return true;
}

static void
buf_append(char *out, size_t out_cap, size_t *pos, const char *src, size_t len)
{
	if (out == NULL || out_cap == 0 || *pos + 1 >= out_cap) {
		return;
	}
	size_t avail = out_cap - 1 - *pos;
	size_t n = (len < avail) ? len : avail;
	if (n > 0) {
		memcpy(out + *pos, src, n);
		*pos += n;
	}
}

static void
buf_append_str(char *out, size_t out_cap, size_t *pos, const char *s)
{
	buf_append(out, out_cap, pos, s, strlen(s));
}

struct kv_key_rule {
	const char *name;
	size_t len;
	bool consume_spaces;
	bool strict_punct_left; /* block '-' or '.' before short 3-letter keys like mac/mlb */
};

#define KV_RULE(lit, sp, strict) { (lit), sizeof(lit) - 1, (sp), (strict) }

/* Ordered longest-prefix-first where names share a prefix. */
static const struct kv_key_rule k_sensitive_keys[] = {
	KV_RULE("mac-address-bluetooth0", false, false),
	KV_RULE("ioplatformserialnumber", false, false),
	KV_RULE("mac-address-wifi0", false, false),
	KV_RULE("mlb-serial-number", false, false),
	KV_RULE("mlb_serial_number", false, false),
	KV_RULE("ro.boot.serialno", false, false),
	KV_RULE("unique-device-id", false, false),
	KV_RULE("unique_device_id", false, false),
	KV_RULE("mlbserialnumber", false, false),
	KV_RULE("uniquedeviceid", false, false),
	KV_RULE("unique-chip-id", false, false),
	KV_RULE("unique_chip_id", false, false),
	KV_RULE("ioplatformuuid", false, false),
	KV_RULE("serial_number", false, false),
	KV_RULE("serial-number", false, false),
	KV_RULE("authorization", true, false),
	KV_RULE("serialnumber", false, false),
	KV_RULE("uniquechipid", false, false),
	KV_RULE("network_name", true, false),
	KV_RULE("access_token", false, false),
	KV_RULE("ro.serialno", false, false),
	KV_RULE("private_key", false, false),
	KV_RULE("mlb_serial", false, false),
	KV_RULE("mlb-serial", false, false),
	KV_RULE("passphrase", true, false),
	KV_RULE("set-cookie", true, false),
	KV_RULE("auth_token", false, false),
	KV_RULE("auth-token", false, false),
	KV_RULE("android_id", false, false),
	KV_RULE("wifi_ssid", true, false),
	KV_RULE("wifi-ssid", true, false),
	KV_RULE("client_ip", false, false),
	KV_RULE("device_id", false, false),
	KV_RULE("host_name", false, false),
	KV_RULE("local_ip", false, false),
	KV_RULE("mac_addr", false, false),
	KV_RULE("password", true, false),
	KV_RULE("serialno", false, false),
	KV_RULE("wifi_mac", false, false),
	KV_RULE("wifi-mac", false, false),
	KV_RULE("hostname", false, false),
	KV_RULE("api_key", false, false),
	KV_RULE("api-key", false, false),
	KV_RULE("macaddr", false, false),
	KV_RULE("ip_addr", false, false),
	KV_RULE("chip_id", false, false),
	KV_RULE("cookie", true, false),
	KV_RULE("passwd", true, false),
	KV_RULE("bearer", true, false),
	KV_RULE("serial", false, false),
	KV_RULE("hwaddr", false, false),
	KV_RULE("lladdr", false, false),
	KV_RULE("bt_mac", false, false),
	KV_RULE("bt-mac", false, false),
	KV_RULE("apikey", false, false),
	KV_RULE("secret", false, false),
	KV_RULE("ipaddr", false, false),
	KV_RULE("iccid", false, false),
	KV_RULE("bssid", false, false),
	KV_RULE("imei2", false, false),
	KV_RULE("ether", false, false),
	KV_RULE("token", false, false),
	KV_RULE("imei", false, false),
	KV_RULE("imsi", false, false),
	KV_RULE("meid", false, false),
	KV_RULE("udid", false, false),
	KV_RULE("ecid", false, false),
	KV_RULE("ssid", true, false),
	KV_RULE("ipv4", false, false),
	KV_RULE("ipv6", false, false),
	KV_RULE("psk", true, true),
	KV_RULE("mlb", false, true),
	KV_RULE("esn", false, true),
	KV_RULE("mac", false, true),
};

static bool
match_url_cred(const char *in, size_t len, size_t i, size_t *out_colon_end, size_t *out_at)
{
	if (i + 5 >= len || in[i] != ':' || in[i + 1] != '/' || in[i + 2] != '/') {
		return false;
	}
	size_t p = i + 3;
	bool saw_colon = false;
	size_t at_pos = 0;
	while (p < len) {
		unsigned char c = (unsigned char)in[p];
		if (c == '@') {
			at_pos = p;
			break;
		}
		if (c == '/' || c == '?' || c == '#' || isspace(c) || c == '"' || c == '\'') {
			return false;
		}
		if (c == ':') {
			saw_colon = true;
		}
		p++;
	}
	if (!saw_colon || at_pos <= i + 3 || at_pos + 1 >= len) {
		return false;
	}
	*out_colon_end = i + 3;
	*out_at = at_pos;
	return true;
}

static size_t
match_personal_path(const char *in, size_t len, size_t i)
{
	if (i > 0 && is_word_ch((unsigned char)in[i - 1])) {
		return 0;
	}
	size_t rem = len - i;
	size_t prefix_len = 0;
	if (ci_prefix(in + i, rem, "/Users/", 7)) {
		prefix_len = 7;
	} else if (ci_prefix(in + i, rem, "/home/", 6)) {
		prefix_len = 6;
	} else if (ci_prefix(in + i, rem, "/Volumes/", 9)) {
		prefix_len = 9;
	} else if (rem >= 10 && isalpha((unsigned char)in[i]) && in[i + 1] == ':' &&
	    ci_prefix(in + i + 2, rem - 2, "\\Users\\", 7)) {
		prefix_len = 9;
	} else {
		return 0;
	}
	if (prefix_len >= rem || is_path_delim((unsigned char)in[i + prefix_len])) {
		return 0;
	}
	size_t p = i + prefix_len;
	while (p < len && !is_path_delim((unsigned char)in[p])) {
		p++;
	}
	return p - i;
}

static bool
match_sensitive_kv(const char *in, size_t len, size_t i,
    size_t *out_prefix_len, size_t *out_total_len)
{
	if (i > 0 && is_word_ch((unsigned char)in[i - 1])) {
		return false;
	}
	bool prev_punct = (i > 0 && (in[i - 1] == '-' || in[i - 1] == '.'));
	size_t rem = len - i;
	const struct kv_key_rule *hit = NULL;
	for (size_t k = 0; k < sizeof(k_sensitive_keys) / sizeof(k_sensitive_keys[0]); k++) {
		if (prev_punct && k_sensitive_keys[k].strict_punct_left) {
			continue;
		}
		if (ci_prefix(in + i, rem, k_sensitive_keys[k].name, k_sensitive_keys[k].len)) {
			hit = &k_sensitive_keys[k];
			break;
		}
	}
	if (hit == NULL) {
		return false;
	}
	size_t p = i + hit->len;
	if (p < len && (in[p] == '"' || in[p] == '\'')) {
		p++;
	}
	while (p < len && (in[p] == ' ' || in[p] == '\t')) {
		p++;
	}
	if (p >= len || (in[p] != '=' && in[p] != ':')) {
		return false;
	}
	p++;
	while (p < len && (in[p] == ' ' || in[p] == '\t')) {
		p++;
	}
	if (p >= len || in[p] == '\n' || in[p] == '\r') {
		return false;
	}

	size_t val_start = p;
	size_t val_end = p;
	if (in[p] == '"' || in[p] == '\'') {
		char q = in[p++];
		while (p < len && in[p] != '\n' && in[p] != '\r') {
			if (in[p] == '\\' && p + 1 < len) {
				p += 2;
				continue;
			}
			if (in[p] == q) {
				p++;
				break;
			}
			p++;
		}
		val_end = p;
	} else if (in[p] == '<') {
		p++;
		while (p < len && in[p] != '\n' && in[p] != '\r') {
			if (in[p] == '>') {
				p++;
				break;
			}
			p++;
		}
		val_end = p;
	} else if (hit->consume_spaces) {
		while (p < len && !is_line_val_delim((unsigned char)in[p])) {
			p++;
		}
		while (p > val_start && (in[p - 1] == ' ' || in[p - 1] == '\t')) {
			p--;
		}
		val_end = p;
	} else {
		while (p < len && !is_val_delim((unsigned char)in[p])) {
			p++;
		}
		val_end = p;
	}

	if (val_end <= val_start) {
		return false;
	}
	if (ci_prefix(in + val_start, val_end - val_start, "[REDACTED", 9)) {
		return false;
	}
	*out_prefix_len = val_start - i;
	*out_total_len = val_end - i;
	return true;
}

static size_t
match_mac_addr(const char *in, size_t len, size_t i)
{
	if (i + 17 > len) {
		return 0;
	}
	if (i > 0 && is_hex_ch((unsigned char)in[i - 1])) {
		return 0;
	}
	char sep = in[i + 2];
	if (sep != ':' && sep != '-') {
		return 0;
	}
	if (i > 0 && in[i - 1] == sep) {
		return 0;
	}
	for (size_t g = 0; g < 6; g++) {
		size_t off = i + g * 3;
		if (!is_hex_ch((unsigned char)in[off]) || !is_hex_ch((unsigned char)in[off + 1])) {
			return 0;
		}
		if (g < 5 && in[off + 2] != sep) {
			return 0;
		}
	}
	if (i + 17 < len && (is_hex_ch((unsigned char)in[i + 17]) || in[i + 17] == sep)) {
		return 0;
	}
	return 17;
}

static size_t
match_ipv4(const char *in, size_t len, size_t i)
{
	if (i > 0) {
		unsigned char prev = (unsigned char)in[i - 1];
		if (isalnum(prev) || prev == '.' || prev == '_') {
			return 0;
		}
	}
	size_t p = i;
	unsigned int octets[4] = { 0, 0, 0, 0 };
	for (int g = 0; g < 4; g++) {
		if (p >= len || !isdigit((unsigned char)in[p])) {
			return 0;
		}
		size_t start = p;
		unsigned int val = 0;
		while (p < len && isdigit((unsigned char)in[p]) && (p - start) < 4) {
			val = val * 10u + (unsigned int)(in[p] - '0');
			p++;
		}
		size_t digits = p - start;
		if (digits == 0 || digits > 3 || val > 255u) {
			return 0;
		}
		if (digits > 1 && in[start] == '0') {
			return 0;
		}
		octets[g] = val;
		if (g < 3) {
			if (p >= len || in[p] != '.') {
				return 0;
			}
			p++;
		}
	}
	if (p < len) {
		unsigned char next = (unsigned char)in[p];
		if (isdigit(next) || next == '.' || isalpha(next)) {
			return 0;
		}
	}
	if ((octets[0] == 127 && octets[1] == 0 && octets[2] == 0 && octets[3] == 1) ||
	    (octets[0] == 0 && octets[1] == 0 && octets[2] == 0 && octets[3] == 0) ||
	    (octets[0] == 255 && octets[1] == 255 && octets[2] == 255 && octets[3] == 255)) {
		return 0;
	}
	return p - i;
}

static size_t
match_ipv6(const char *in, size_t len, size_t i)
{
	if (i > 0) {
		unsigned char prev = (unsigned char)in[i - 1];
		if (is_word_ch(prev) || prev == ':') {
			return 0;
		}
	}
	size_t p = i;
	int colons = 0;
	int double_colons = 0;
	int groups = 0;
	int cur_hex = 0;
	bool saw_non_zero = false;

	while (p < len) {
		unsigned char c = (unsigned char)in[p];
		if (is_hex_ch(c)) {
			cur_hex++;
			if (cur_hex > 4) {
				return 0;
			}
			if (c != '0') {
				saw_non_zero = true;
			}
			p++;
		} else if (c == ':') {
			if (cur_hex > 0) {
				groups++;
				cur_hex = 0;
			}
			colons++;
			if (p + 1 < len && in[p + 1] == ':') {
				double_colons++;
				colons++;
				p += 2;
				if (p < len && in[p] == ':') {
					return 0;
				}
			} else {
				p++;
			}
		} else {
			break;
		}
	}
	if (cur_hex > 0) {
		groups++;
	}
	if (p < len && is_word_ch((unsigned char)in[p])) {
		return 0;
	}
	if (double_colons > 1 || colons < 2 || colons > 7) {
		return 0;
	}
	if (double_colons == 0 && groups != 8) {
		return 0;
	}
	if (double_colons == 1 && groups == 0) {
		return 0;
	}
	if (p - i == 3 && in[i] == ':' && in[i + 1] == ':' && in[i + 2] == '1') {
		return 0;
	}
	if (!saw_non_zero) {
		return 0;
	}
	if (p < len && in[p] == '%') {
		size_t z = p + 1;
		while (z < len && (is_word_ch((unsigned char)in[z]) || in[z] == '.' || in[z] == '-')) {
			z++;
		}
		if (z > p + 1) {
			p = z;
		}
	}
	return p - i;
}

static bool
luhn_valid(const char *digits, size_t n)
{
	int sum = 0;
	bool dbl = false;
	for (size_t idx = n; idx > 0; idx--) {
		int d = digits[idx - 1] - '0';
		if (dbl) {
			d *= 2;
			if (d > 9) {
				d -= 9;
			}
		}
		sum += d;
		dbl = !dbl;
	}
	return (sum % 10) == 0;
}

static bool
imsi_mcc_prefix(const char *d)
{
	static const char *const mccs[] = {
		"460", "310", "311", "208", "234", "262", "440", "450", "505", "525", "454", "466",
	};
	for (size_t k = 0; k < sizeof(mccs) / sizeof(mccs[0]); k++) {
		if (memcmp(d, mccs[k], 3) == 0) {
			return true;
		}
	}
	return false;
}

static size_t
match_telecom_id(const char *in, size_t len, size_t i, const char **out_tag)
{
	if (i > 0 && is_word_ch((unsigned char)in[i - 1])) {
		return 0;
	}
	if (!isdigit((unsigned char)in[i])) {
		return 0;
	}
	size_t p = i;
	while (p < len && isdigit((unsigned char)in[p])) {
		p++;
	}
	size_t n = p - i;
	if (p < len && (is_word_ch((unsigned char)in[p]) || in[p] == '.')) {
		return 0;
	}
	if ((n == 19 || n == 20) && in[i] == '8' && in[i + 1] == '9') {
		*out_tag = "[REDACTED_ICCID]";
		return n;
	}
	if (n == 15 && (luhn_valid(in + i, 15) || imsi_mcc_prefix(in + i))) {
		*out_tag = "[REDACTED_IMEI_IMSI]";
		return n;
	}
	return 0;
}

size_t
ann_diag_sanitize_text(const char *in, size_t in_len,
    char *out, size_t out_cap, struct ann_diag_redact_stats *stats)
{
	if (out == NULL || out_cap == 0) {
		return 0;
	}
	if (in == NULL || in_len == 0) {
		out[0] = '\0';
		return 0;
	}

	size_t pos = 0;
	size_t i = 0;
	while (i < in_len && pos + 1 < out_cap) {
		size_t url_pfx = 0, url_at = 0;
		if (in[i] == ':' && match_url_cred(in, in_len, i, &url_pfx, &url_at)) {
			buf_append(out, out_cap, &pos, "://[REDACTED_CRED]", 18);
			if (stats != NULL) {
				stats->cred_url_count++;
				stats->total++;
			}
			i = url_at;
			continue;
		}

		size_t path_len = match_personal_path(in, in_len, i);
		if (path_len > 0) {
			buf_append_str(out, out_cap, &pos, "[REDACTED_PATH]");
			if (stats != NULL) {
				stats->path_count++;
				stats->total++;
			}
			i += path_len;
			continue;
		}

		size_t kv_pfx = 0, kv_tot = 0;
		if (isalpha((unsigned char)in[i]) && match_sensitive_kv(in, in_len, i, &kv_pfx, &kv_tot)) {
			buf_append(out, out_cap, &pos, in + i, kv_pfx);
			buf_append_str(out, out_cap, &pos, "[REDACTED]");
			if (stats != NULL) {
				stats->kv_secret_count++;
				stats->total++;
			}
			i += kv_tot;
			continue;
		}

		size_t mac_len = match_mac_addr(in, in_len, i);
		if (mac_len > 0) {
			buf_append_str(out, out_cap, &pos, "[REDACTED_MAC]");
			if (stats != NULL) {
				stats->mac_count++;
				stats->total++;
			}
			i += mac_len;
			continue;
		}

		size_t ipv4_len = match_ipv4(in, in_len, i);
		if (ipv4_len > 0) {
			buf_append_str(out, out_cap, &pos, "[REDACTED_IP]");
			if (stats != NULL) {
				stats->ip_count++;
				stats->total++;
			}
			i += ipv4_len;
			continue;
		}

		size_t ipv6_len = match_ipv6(in, in_len, i);
		if (ipv6_len > 0) {
			buf_append_str(out, out_cap, &pos, "[REDACTED_IP6]");
			if (stats != NULL) {
				stats->ip_count++;
				stats->total++;
			}
			i += ipv6_len;
			continue;
		}

		const char *tel_tag = NULL;
		size_t tel_len = match_telecom_id(in, in_len, i, &tel_tag);
		if (tel_len > 0 && tel_tag != NULL) {
			buf_append_str(out, out_cap, &pos, tel_tag);
			if (stats != NULL) {
				stats->telecom_id_count++;
				stats->total++;
			}
			i += tel_len;
			continue;
		}

		unsigned char c = (unsigned char)in[i++];
		if (c == '\r') {
			if (i < in_len && in[i] == '\n') {
				i++;
			}
			out[pos++] = '\n';
		} else if (c == '\n' || c == '\t' || (c >= 0x20 && c != 0x7F)) {
			out[pos++] = (char)c;
		} else {
			out[pos++] = '?';
		}
	}
	out[pos] = '\0';
	return pos;
}
