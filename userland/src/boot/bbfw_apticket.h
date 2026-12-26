/*
 * bbfw_apticket.h: pure-C11 unsigned IM4M APTicket DER builder matching userland/mkbbfw.py.
 *
 * Encodes an unsigned IM4M manifest containing MANB -> MANP -> {BORD, CEPO=0, CHIP, ECID, SDOM=1}
 * using canonical ASN.1 DER rules so BBUpdater's FDR setup accepts the live per-device
 * IODeviceTree:/chosen/{chip-id,board-id,unique-chip-id} identity without baking a fixed ECID
 * into the read-only flashboot.apfs volume.
 */
#ifndef BBFW_APTICKET_H
#define BBFW_APTICKET_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define BBFW_DEFAULT_AP_CHIP_ID   0x8150u
#define BBFW_DEFAULT_AP_BOARD_ID  0x08u
#define BBFW_DEFAULT_AP_ECID      0x0000414e4e30001ULL
#define BBFW_APTICKET_MAX_SIZE    512u

static size_t
bbfw_der_len_bytes(size_t body_len, uint8_t out[9])
{
	if (body_len < 0x80u) {
		out[0] = (uint8_t)body_len;
		return 1u;
	}
	size_t n = 0u;
	size_t tmp = body_len;
	while (tmp > 0u) {
		n++;
		tmp >>= 8;
	}
	out[0] = (uint8_t)(0x80u | n);
	for (size_t i = 0u; i < n; i++) {
		out[1u + i] = (uint8_t)(body_len >> ((n - 1u - i) * 8u));
	}
	return 1u + n;
}

static size_t
bbfw_der_wrap(const uint8_t *tag, size_t tag_len, const uint8_t *body, size_t body_len,
    uint8_t *out, size_t cap)
{
	uint8_t len_buf[9];
	size_t len_n = bbfw_der_len_bytes(body_len, len_buf);
	size_t total = tag_len + len_n + body_len;

	if (total > cap) {
		return 0u;
	}
	memcpy(out, tag, tag_len);
	memcpy(out + tag_len, len_buf, len_n);
	if (body_len > 0u) {
		memcpy(out + tag_len + len_n, body, body_len);
	}
	return total;
}

static size_t
bbfw_der_private_tag(const char name[4], uint8_t out[8])
{
	uint32_t number = ((uint32_t)(uint8_t)name[0] << 24) |
	    ((uint32_t)(uint8_t)name[1] << 16) |
	    ((uint32_t)(uint8_t)name[2] << 8) |
	    (uint32_t)(uint8_t)name[3];
	uint8_t digits[5];
	size_t count = 0u;

	do {
		digits[count++] = (uint8_t)(number & 0x7fu);
		number >>= 7;
	} while (number != 0u);

	out[0] = 0xffu;
	for (size_t i = 0u; i < count; i++) {
		uint8_t d = digits[count - 1u - i];
		out[1u + i] = (i + 1u < count) ? (uint8_t)(d | 0x80u) : d;
	}
	return 1u + count;
}

static size_t
bbfw_der_integer(uint64_t value, uint8_t *out, size_t cap)
{
	static const uint8_t tag = 0x02u;
	size_t bits = 0u;
	uint64_t tmp = value;

	while (tmp != 0u) {
		bits++;
		tmp >>= 1;
	}
	/* Matches Python value.to_bytes(value.bit_length() // 8 + 1, "big"):
	 * always emits a leading 0x00 byte whenever the high bit of the value byte is set. */
	size_t n = bits / 8u + 1u;
	uint8_t body[9];

	for (size_t i = 0u; i < n; i++) {
		size_t shift = (n - 1u - i) * 8u;
		body[i] = (shift >= 64u) ? 0u : (uint8_t)(value >> shift);
	}
	return bbfw_der_wrap(&tag, 1u, body, n, out, cap);
}

static size_t
bbfw_der_ia5(const char name[4], uint8_t *out, size_t cap)
{
	static const uint8_t tag = 0x16u;
	return bbfw_der_wrap(&tag, 1u, (const uint8_t *)name, 4u, out, cap);
}

static size_t
bbfw_der_named(const char name[4], const uint8_t *val, size_t val_len, uint8_t *out, size_t cap)
{
	static const uint8_t seq_tag = 0x30u;
	uint8_t ptag[8];
	size_t ptag_len = bbfw_der_private_tag(name, ptag);
	uint8_t inner[320];
	uint8_t seq[340];

	size_t n = bbfw_der_ia5(name, inner, sizeof(inner));
	if (n == 0u || val_len > sizeof(inner) - n) {
		return 0u;
	}
	memcpy(inner + n, val, val_len);
	n += val_len;

	size_t seq_len = bbfw_der_wrap(&seq_tag, 1u, inner, n, seq, sizeof(seq));
	if (seq_len == 0u) {
		return 0u;
	}
	return bbfw_der_wrap(ptag, ptag_len, seq, seq_len, out, cap);
}

static size_t
bbfw_build_apticket_der(uint32_t chip_id, uint32_t board_id, uint64_t ecid,
    uint8_t *out, size_t cap)
{
	static const uint8_t seq_tag = 0x30u;
	static const uint8_t set_tag = 0x31u;
	static const uint8_t oct_tag = 0x04u;
	const struct {
		char     name[4];
		uint64_t value;
	} entries[5] = {
		{ { 'B', 'O', 'R', 'D' }, (uint64_t)board_id },
		{ { 'C', 'E', 'P', 'O' }, 0ULL },
		{ { 'C', 'H', 'I', 'P' }, (uint64_t)chip_id },
		{ { 'E', 'C', 'I', 'D' }, ecid },
		{ { 'S', 'D', 'O', 'M' }, 1ULL },
	};
	uint8_t props[256];
	size_t props_len = 0u;

	for (size_t i = 0u; i < 5u; i++) {
		uint8_t iv[16];
		size_t iv_len = bbfw_der_integer(entries[i].value, iv, sizeof(iv));
		if (iv_len == 0u) {
			return 0u;
		}
		size_t added = bbfw_der_named(entries[i].name, iv, iv_len,
		    props + props_len, sizeof(props) - props_len);
		if (added == 0u) {
			return 0u;
		}
		props_len += added;
	}

	uint8_t props_set[272], manp[300], manp_set[316], manb[352], manb_set[368], body[420];
	size_t props_set_len = bbfw_der_wrap(&set_tag, 1u, props, props_len, props_set, sizeof(props_set));
	size_t manp_len = props_set_len ? bbfw_der_named("MANP", props_set, props_set_len, manp, sizeof(manp)) : 0u;
	size_t manp_set_len = manp_len ? bbfw_der_wrap(&set_tag, 1u, manp, manp_len, manp_set, sizeof(manp_set)) : 0u;
	size_t manb_len = manp_set_len ? bbfw_der_named("MANB", manp_set, manp_set_len, manb, sizeof(manb)) : 0u;
	size_t manb_set_len = manb_len ? bbfw_der_wrap(&set_tag, 1u, manb, manb_len, manb_set, sizeof(manb_set)) : 0u;
	if (manb_set_len == 0u) {
		return 0u;
	}

	size_t pos = 0u;
	size_t part = bbfw_der_ia5("IM4M", body + pos, sizeof(body) - pos);
	if (part == 0u) { return 0u; }
	pos += part;
	part = bbfw_der_integer(0ULL, body + pos, sizeof(body) - pos);
	if (part == 0u) { return 0u; }
	pos += part;
	if (manb_set_len > sizeof(body) - pos) { return 0u; }
	memcpy(body + pos, manb_set, manb_set_len);
	pos += manb_set_len;
	part = bbfw_der_wrap(&oct_tag, 1u, NULL, 0u, body + pos, sizeof(body) - pos);
	if (part == 0u) { return 0u; }
	pos += part;
	part = bbfw_der_wrap(&seq_tag, 1u, NULL, 0u, body + pos, sizeof(body) - pos);
	if (part == 0u) { return 0u; }
	pos += part;

	return bbfw_der_wrap(&seq_tag, 1u, body, pos, out, cap);
}

#endif /* BBFW_APTICKET_H */
