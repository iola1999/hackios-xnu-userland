/*
 * nfc_ndef.h: pure C11 NFC-A Type 2 (FRAME) & Type 4 (ISO-DEP) tag parsers
 * and NDEF Message/Record/Text/URI decoder for REDMI K90 (annibale, SN220U).
 *
 * Host-testable with zero OS dependencies (standard C11 headers only).
 * Implements docs/plan/2026-12-20-nonstandard-peripherals-design.md §6.2-6.3 & §10.2.
 */
#ifndef _ANNIBALE_NFC_NDEF_H_
#define _ANNIBALE_NFC_NDEF_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "nfc_nci.h"

#define NCI_REASM_MAX_PAYLOAD       4096u
#define NCI_DISC_MODE_POLL_A        0x00u
#define NCI_RF_MAP_MODE_POLL        0x01u

#define NCI_CREDITS_UNLIMITED       0xFFu
#define NCI_CONN_ID_STATIC_RF       0x00u

#define NFC_TAG_MAX_UID             10u
#define NFC_TAG_MAX_CANDIDATES      16u
#define NFC_TAG_MAX_NDEF            4096u
#define NFC_TAG_MAX_RECORDS         32u
#define NFC_T2T_MAX_DATA_BYTES      1008u /* pages 4..255 (single sector 0, 252 pages) */
#define NFC_T2T_MAX_RESERVED        8u
#define NFC_T4T_MAX_CC_LEN          256u
#define NFC_T4T_MAX_SHORT_OFFSET    0x7FFFu
#define NFC_TAG_MAX_LOOP_PKTS       32u

enum nfc_tag_err {
	NFC_TAG_OK = 0,
	NFC_TAG_STATUS_EMPTY = 1,          /* Valid formatted tag with empty NDEF */
	NFC_TAG_ERR_INVALID = -1,          /* Bad caller arguments or malformed frame */
	NFC_TAG_ERR_IO = -2,               /* Transport write/read error */
	NFC_TAG_ERR_TIMEOUT = -3,          /* Discovery or response timeout */
	NFC_TAG_ERR_CANCELLED = -4,        /* User / signal cancellation */
	NFC_TAG_ERR_PROTO = -5,            /* NCI protocol / state violation */
	NFC_TAG_ERR_DOWNLOAD_MODE = -6,    /* SNxxx ROM download-mode frame */
	NFC_TAG_ERR_CLOCK_LOST = -7,       /* CORE_RESET_NTF 0xA4 INPUT_CLOCK_LOST */
	NFC_TAG_ERR_UNEXPECTED_RESET = -8, /* Spontaneous CORE_RESET_NTF */
	NFC_TAG_ERR_MULTI_CARD = -9,       /* Multiple tags in field */
	NFC_TAG_ERR_UNSUPPORTED = -10,     /* Unsupported tag/mapping/extended format */
	NFC_TAG_ERR_UNFORMATTED = -11,     /* Missing Type 2 CC magic (0xE1) */
	NFC_TAG_ERR_NO_NDEF_APP = -12,     /* ISO-DEP tag without NDEF application */
	NFC_TAG_ERR_ACCESS_DENIED = -13,   /* Read access denied by CC or SW */
	NFC_TAG_ERR_CORRUPT = -14,         /* Length overflow / corrupt TLV or NDEF */
	NFC_TAG_ERR_TOO_LARGE = -15,       /* NDEF exceeds caller buffer */
	NFC_TAG_ERR_NAK = -16,             /* Type 2 NAK response */
	NFC_TAG_ERR_RF_ERROR = -17,        /* Non-zero FRAME RF status / interface error */
	NFC_TAG_ERR_REMOVED = -18,         /* Tag removed / RF_DEACTIVATE_NTF */
	NFC_TAG_ERR_APDU_STATUS = -19,     /* Type 4 R-APDU SW1/SW2 != 9000 */
	NFC_TAG_ERR_OVERFLOW = -20,        /* PBF reassembly > 4096 B */
	NFC_TAG_ERR_INTERLEAVE = -21,      /* Interleaved PBF segments */
	NFC_TAG_ERR_NO_CREDITS = -22,      /* Timed out waiting for CORE_CONN_CREDITS_NTF */
	NFC_TAG_ERR_CHUNKED_NDEF = -23,    /* Chunked NDEF (CF=1) unsupported in v1 */
};

static inline const char *
nfc_tag_err_str(int err)
{
	switch (err) {
	case NFC_TAG_OK:                   return "OK";
	case NFC_TAG_STATUS_EMPTY:         return "EMPTY_TAG";
	case NFC_TAG_ERR_INVALID:          return "INVALID";
	case NFC_TAG_ERR_IO:               return "IO_ERROR";
	case NFC_TAG_ERR_TIMEOUT:          return "TIMEOUT";
	case NFC_TAG_ERR_CANCELLED:        return "CANCELLED";
	case NFC_TAG_ERR_PROTO:            return "PROTOCOL_ERROR";
	case NFC_TAG_ERR_DOWNLOAD_MODE:    return "DOWNLOAD_MODE";
	case NFC_TAG_ERR_CLOCK_LOST:       return "INPUT_CLOCK_LOST";
	case NFC_TAG_ERR_UNEXPECTED_RESET: return "UNEXPECTED_RESET";
	case NFC_TAG_ERR_MULTI_CARD:       return "MULTIPLE_TAGS";
	case NFC_TAG_ERR_UNSUPPORTED:      return "UNSUPPORTED";
	case NFC_TAG_ERR_UNFORMATTED:      return "UNFORMATTED";
	case NFC_TAG_ERR_NO_NDEF_APP:      return "NO_NDEF_APPLICATION";
	case NFC_TAG_ERR_ACCESS_DENIED:    return "ACCESS_DENIED";
	case NFC_TAG_ERR_CORRUPT:          return "CORRUPT_DATA";
	case NFC_TAG_ERR_TOO_LARGE:        return "TOO_LARGE";
	case NFC_TAG_ERR_NAK:              return "TAG_NAK";
	case NFC_TAG_ERR_RF_ERROR:         return "RF_ERROR";
	case NFC_TAG_ERR_REMOVED:          return "TAG_REMOVED";
	case NFC_TAG_ERR_APDU_STATUS:      return "APDU_ERROR";
	case NFC_TAG_ERR_OVERFLOW:         return "REASM_OVERFLOW";
	case NFC_TAG_ERR_INTERLEAVE:       return "REASM_INTERLEAVE";
	case NFC_TAG_ERR_NO_CREDITS:       return "CREDIT_TIMEOUT";
	case NFC_TAG_ERR_CHUNKED_NDEF:     return "CHUNKED_NDEF_UNSUPPORTED";
	default:                           return "UNKNOWN_ERROR";
	}
}

/* --- NFC-A Type 2 Tag (FRAME RF interface) --------------------------------------------------- */

struct nfc_t2t_cc {
	uint8_t magic;
	uint8_t version;
	uint8_t mlen_div8;
	uint8_t access;
	size_t  data_size;
};

static inline int
nfc_t2t_parse_cc(const uint8_t cc[4], struct nfc_t2t_cc *out)
{
	size_t data_size;

	if (cc == NULL || out == NULL) {
		return NFC_TAG_ERR_INVALID;
	}
	memset(out, 0, sizeof(*out));
	out->magic = cc[0];
	out->version = cc[1];
	out->mlen_div8 = cc[2];
	out->access = cc[3];
	if (cc[0] != 0xE1u) {
		return NFC_TAG_ERR_UNFORMATTED;
	}
	if ((cc[1] >> 4) != 1u) {
		return NFC_TAG_ERR_UNSUPPORTED;
	}
	if ((cc[3] >> 4) != 0x0u) {
		return NFC_TAG_ERR_ACCESS_DENIED;
	}
	if (cc[2] == 0u) {
		return NFC_TAG_ERR_CORRUPT;
	}
	data_size = (size_t)cc[2] * 8u;
	if (data_size > NFC_T2T_MAX_DATA_BYTES) {
		return NFC_TAG_ERR_UNSUPPORTED; /* Cross-sector read unsupported in v1 */
	}
	out->data_size = data_size;
	return NFC_TAG_OK;
}

/*
 * Unwrap a Type 2 READ (0x30) response received over NCI FRAME RF interface.
 * Trailing byte is the NCI RF status (0x00 == OK); never counted as tag payload.
 */
static inline int
nfc_t2t_unwrap_read_rx(const uint8_t *rx, size_t rlen, uint8_t out_pages[16])
{
	uint8_t rf_status;
	size_t plen;

	if (rx == NULL || out_pages == NULL || rlen < 1u) {
		return NFC_TAG_ERR_RF_ERROR;
	}
	rf_status = rx[rlen - 1u];
	plen = rlen - 1u;
	if (rf_status != NCI_STATUS_OK) {
		return NFC_TAG_ERR_RF_ERROR;
	}
	if (plen == 1u) {
		return NFC_TAG_ERR_NAK;
	}
	if (plen != 16u) {
		return NFC_TAG_ERR_RF_ERROR;
	}
	memcpy(out_pages, rx, 16u);
	return NFC_TAG_OK;
}

struct nfc_t2t_reserved_area {
	size_t start; /* Byte offset relative to page 4 (data area start) */
	size_t len;
};

static inline bool
nfc_t2t_offset_reserved(size_t off, const struct nfc_t2t_reserved_area *res, size_t nres)
{
	for (size_t i = 0; i < nres; i++) {
		if (off >= res[i].start && off - res[i].start < res[i].len) {
			return true;
		}
	}
	return false;
}

static inline bool
nfc_t2t_next_byte(const uint8_t *data, size_t data_size, size_t *pos,
    const struct nfc_t2t_reserved_area *res, size_t nres, uint8_t *out)
{
	while (*pos < data_size && nfc_t2t_offset_reserved(*pos, res, nres)) {
		(*pos)++;
	}
	if (*pos >= data_size) {
		return false;
	}
	*out = data[(*pos)++];
	return true;
}

static inline void
nfc_t2t_add_control_area(const uint8_t v[3], bool is_lock,
    struct nfc_t2t_reserved_area *res, size_t *nres)
{
	uint32_t pages_addr = (uint32_t)(v[0] >> 4);
	uint32_t byte_off = (uint32_t)(v[0] & 0x0Fu);
	uint32_t bpp_shift = (uint32_t)(v[2] & 0x0Fu);
	uint32_t abs_off;
	uint32_t area_bytes;

	if (*nres >= NFC_T2T_MAX_RESERVED || bpp_shift > 12u) {
		return;
	}
	abs_off = (pages_addr << bpp_shift) + byte_off;
	if (is_lock) {
		uint32_t bits = (v[1] == 0u) ? 256u : (uint32_t)v[1];
		area_bytes = (bits + 7u) / 8u;
	} else {
		area_bytes = (v[1] == 0u) ? 256u : (uint32_t)v[1];
	}
	/* Data area starts at page 4 (byte 16). */
	if (abs_off < 16u || area_bytes == 0u) {
		return;
	}
	res[*nres].start = (size_t)(abs_off - 16u);
	res[*nres].len = (size_t)area_bytes;
	(*nres)++;
}

/*
 * Parse TLV stream across Type 2 data area (bytes starting at page 4).
 * Handles NULL (0x00), Lock Control (0x01), Memory Control (0x02), NDEF (0x03),
 * Proprietary (0xFD), Terminator (0xFE), and 3-byte extended lengths (0xFF hi lo).
 */
static inline int
nfc_t2t_extract_ndef(const uint8_t *data, size_t data_size,
    uint8_t *ndef_out, size_t ndef_cap, size_t *ndef_len_out)
{
	struct nfc_t2t_reserved_area res[NFC_T2T_MAX_RESERVED];
	size_t nres = 0u;
	size_t pos = 0u;

	if (data == NULL || ndef_out == NULL || ndef_len_out == NULL || data_size == 0u) {
		return NFC_TAG_ERR_INVALID;
	}
	*ndef_len_out = 0u;

	while (pos < data_size) {
		uint8_t tag = 0u, l0 = 0u;
		size_t vlen = 0u;

		if (!nfc_t2t_next_byte(data, data_size, &pos, res, nres, &tag)) {
			break;
		}
		if (tag == 0x00u) {
			continue; /* NULL TLV */
		}
		if (tag == 0xFEu) {
			return NFC_TAG_STATUS_EMPTY; /* Terminator before NDEF */
		}
		if (!nfc_t2t_next_byte(data, data_size, &pos, res, nres, &l0)) {
			return NFC_TAG_ERR_CORRUPT;
		}
		if (l0 == 0xFFu) {
			uint8_t hi = 0u, lo = 0u;
			if (!nfc_t2t_next_byte(data, data_size, &pos, res, nres, &hi) ||
			    !nfc_t2t_next_byte(data, data_size, &pos, res, nres, &lo)) {
				return NFC_TAG_ERR_CORRUPT;
			}
			vlen = ((size_t)hi << 8) | (size_t)lo;
		} else {
			vlen = (size_t)l0;
		}

		if (tag == 0x01u || tag == 0x02u) {
			uint8_t cv[3];
			if (vlen != 3u) {
				return NFC_TAG_ERR_CORRUPT;
			}
			for (size_t i = 0; i < 3u; i++) {
				if (!nfc_t2t_next_byte(data, data_size, &pos, res, nres, &cv[i])) {
					return NFC_TAG_ERR_CORRUPT;
				}
			}
			nfc_t2t_add_control_area(cv, tag == 0x01u, res, &nres);
		} else if (tag == 0x03u) {
			if (vlen == 0u) {
				return NFC_TAG_STATUS_EMPTY;
			}
			if (vlen > ndef_cap) {
				return NFC_TAG_ERR_TOO_LARGE;
			}
			for (size_t i = 0; i < vlen; i++) {
				if (!nfc_t2t_next_byte(data, data_size, &pos, res, nres, &ndef_out[i])) {
					return NFC_TAG_ERR_CORRUPT;
				}
			}
			*ndef_len_out = vlen;
			return NFC_TAG_OK;
		} else if (tag == 0xFDu) {
			uint8_t sink = 0u;
			for (size_t i = 0; i < vlen; i++) {
				if (!nfc_t2t_next_byte(data, data_size, &pos, res, nres, &sink)) {
					return NFC_TAG_ERR_CORRUPT;
				}
			}
		} else {
			return NFC_TAG_ERR_UNSUPPORTED;
		}
	}
	return NFC_TAG_STATUS_EMPTY;
}

/* --- NFC-A Type 4 Tag (ISO-DEP APDU) --------------------------------------------------------- */

struct nfc_t4t_cc {
	uint16_t cclen;
	uint8_t  mapping_version;
	uint16_t mle;
	uint16_t mlc;
	uint16_t ndef_file_id;
	uint16_t ndef_max_size;
	uint8_t  read_access;
	uint8_t  write_access;
};

static inline uint16_t
nfc_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline size_t
nfc_t4t_build_select_ndef_app(uint8_t *out, size_t cap)
{
	static const uint8_t apdu[13] = {
		0x00, 0xA4, 0x04, 0x00, 0x07,
		0xD2, 0x76, 0x00, 0x00, 0x85, 0x01, 0x01,
		0x00,
	};
	if (out == NULL || cap < sizeof(apdu)) {
		return 0u;
	}
	memcpy(out, apdu, sizeof(apdu));
	return sizeof(apdu);
}

static inline size_t
nfc_t4t_build_select_file(uint8_t *out, size_t cap, uint16_t file_id)
{
	if (out == NULL || cap < 7u) {
		return 0u;
	}
	out[0] = 0x00u;
	out[1] = 0xA4u;
	out[2] = 0x00u;
	out[3] = 0x0Cu;
	out[4] = 0x02u;
	out[5] = (uint8_t)(file_id >> 8);
	out[6] = (uint8_t)(file_id & 0xFFu);
	return 7u;
}

static inline size_t
nfc_t4t_build_read_binary(uint8_t *out, size_t cap, uint32_t offset, uint8_t le)
{
	if (out == NULL || cap < 5u || offset > NFC_T4T_MAX_SHORT_OFFSET || le == 0u) {
		return 0u;
	}
	out[0] = 0x00u;
	out[1] = 0xB0u;
	out[2] = (uint8_t)((offset >> 8) & 0x7Fu);
	out[3] = (uint8_t)(offset & 0xFFu);
	out[4] = le;
	return 5u;
}

static inline bool
nfc_t4t_check_rapdu(const uint8_t *rx, size_t rlen, uint16_t *sw_out, size_t *data_len_out)
{
	if (rx == NULL || rlen < 2u) {
		return false;
	}
	if (sw_out != NULL) {
		*sw_out = nfc_be16(rx + rlen - 2u);
	}
	if (data_len_out != NULL) {
		*data_len_out = rlen - 2u;
	}
	return true;
}

static inline uint8_t
nfc_t4t_next_read_le(size_t remaining, uint16_t mle, uint8_t max_nci_payload)
{
	size_t lim = remaining;
	size_t nci_lim = (max_nci_payload > 2u) ? (size_t)(max_nci_payload - 2u) : 1u;

	if (mle > 0u && (size_t)mle < lim) {
		lim = (size_t)mle;
	}
	if (nci_lim < lim) {
		lim = nci_lim;
	}
	if (lim > 255u) {
		lim = 255u;
	}
	return (uint8_t)lim;
}

static inline bool
nfc_t4t_file_id_valid(uint16_t fid)
{
	return fid != 0x0000u && fid != 0xE102u && fid != 0xE103u &&
	       fid != 0x3F00u && fid != 0x3FFFu && fid != 0xFFFFu;
}

static inline int
nfc_t4t_parse_cc(const uint8_t *cc, size_t cc_len, struct nfc_t4t_cc *out)
{
	size_t pos = 7u;
	bool found = false;

	if (cc == NULL || out == NULL || cc_len < 15u) {
		return NFC_TAG_ERR_CORRUPT;
	}
	memset(out, 0, sizeof(*out));
	out->cclen = nfc_be16(cc);
	if (out->cclen < 15u || (size_t)out->cclen > cc_len) {
		return NFC_TAG_ERR_CORRUPT;
	}
	out->mapping_version = cc[2];
	if ((out->mapping_version >> 4) == 0x03u) {
		return NFC_TAG_ERR_UNSUPPORTED; /* Extended 4-byte NLEN unsupported in v1 */
	}
	if ((out->mapping_version >> 4) != 0x02u) {
		return NFC_TAG_ERR_UNSUPPORTED;
	}
	out->mle = nfc_be16(cc + 3u);
	out->mlc = nfc_be16(cc + 5u);
	if (out->mle < 0x000Fu) {
		return NFC_TAG_ERR_CORRUPT;
	}

	while (pos < (size_t)out->cclen) {
		uint8_t t, l;
		if (pos + 2u > (size_t)out->cclen) {
			return NFC_TAG_ERR_CORRUPT;
		}
		t = cc[pos++];
		l = cc[pos++];
		if ((size_t)l > (size_t)out->cclen - pos) {
			return NFC_TAG_ERR_CORRUPT;
		}
		if (t == 0x04u) {
			if (l != 6u) {
				return NFC_TAG_ERR_CORRUPT;
			}
			out->ndef_file_id = nfc_be16(cc + pos);
			out->ndef_max_size = nfc_be16(cc + pos + 2u);
			out->read_access = cc[pos + 4u];
			out->write_access = cc[pos + 5u];
			if (!nfc_t4t_file_id_valid(out->ndef_file_id) || out->ndef_max_size < 5u) {
				return NFC_TAG_ERR_CORRUPT;
			}
			if (out->read_access != 0x00u) {
				return NFC_TAG_ERR_ACCESS_DENIED;
			}
			found = true;
			break;
		} else if (t == 0x06u) {
			return NFC_TAG_ERR_UNSUPPORTED; /* Extended NDEF File Control TLV */
		}
		pos += (size_t)l;
	}
	return found ? NFC_TAG_OK : NFC_TAG_ERR_CORRUPT;
}

/* --- NDEF Message & Record Decoder (Well-Known Text & URI) ----------------------------------- */

#define NDEF_TNF_EMPTY              0x00u
#define NDEF_TNF_WELL_KNOWN         0x01u
#define NDEF_TNF_MIME               0x02u
#define NDEF_TNF_ABSOLUTE_URI       0x03u
#define NDEF_TNF_EXTERNAL           0x04u
#define NDEF_TNF_UNKNOWN            0x05u
#define NDEF_TNF_UNCHANGED          0x06u

struct nfc_ndef_record {
	uint8_t tnf;
	uint8_t flags;
	const uint8_t *type;
	size_t  type_len;
	const uint8_t *id;
	size_t  id_len;
	const uint8_t *payload;
	size_t  payload_len;
};

static inline const char *
nfc_ndef_tnf_str(uint8_t tnf)
{
	switch (tnf) {
	case NDEF_TNF_EMPTY:        return "EMPTY";
	case NDEF_TNF_WELL_KNOWN:   return "WELL_KNOWN";
	case NDEF_TNF_MIME:         return "MIME";
	case NDEF_TNF_ABSOLUTE_URI: return "ABSOLUTE_URI";
	case NDEF_TNF_EXTERNAL:     return "EXTERNAL";
	case NDEF_TNF_UNKNOWN:      return "UNKNOWN";
	case NDEF_TNF_UNCHANGED:    return "UNCHANGED";
	default:                    return "INVALID";
	}
}

static inline int
nfc_ndef_parse(const uint8_t *msg, size_t msg_len,
    struct nfc_ndef_record *records, size_t max_records, size_t *count_out)
{
	size_t pos = 0u;
	size_t count = 0u;
	bool saw_me = false;

	if (msg == NULL || records == NULL || count_out == NULL || max_records == 0u) {
		return NFC_TAG_ERR_INVALID;
	}
	*count_out = 0u;
	if (msg_len == 0u) {
		return NFC_TAG_STATUS_EMPTY;
	}

	while (pos < msg_len) {
		uint8_t hdr, tnf;
		bool mb, me, cf, sr, il;
		uint8_t type_len, id_len = 0u;
		uint32_t payload_len;

		if (saw_me) {
			return NFC_TAG_ERR_CORRUPT; /* Trailing bytes after ME */
		}
		if (count >= max_records) {
			return NFC_TAG_ERR_TOO_LARGE;
		}
		hdr = msg[pos++];
		mb = (hdr & 0x80u) != 0u;
		me = (hdr & 0x40u) != 0u;
		cf = (hdr & 0x20u) != 0u;
		sr = (hdr & 0x10u) != 0u;
		il = (hdr & 0x08u) != 0u;
		tnf = (uint8_t)(hdr & 0x07u);

		if (count == 0u && !mb) {
			return NFC_TAG_ERR_CORRUPT;
		}
		if (count > 0u && mb) {
			return NFC_TAG_ERR_CORRUPT;
		}
		if (cf || tnf == NDEF_TNF_UNCHANGED) {
			return NFC_TAG_ERR_CHUNKED_NDEF;
		}
		if (tnf > NDEF_TNF_UNCHANGED) {
			return NFC_TAG_ERR_CORRUPT;
		}
		if (pos >= msg_len) {
			return NFC_TAG_ERR_CORRUPT;
		}
		type_len = msg[pos++];

		if (sr) {
			if (pos >= msg_len) {
				return NFC_TAG_ERR_CORRUPT;
			}
			payload_len = (uint32_t)msg[pos++];
		} else {
			if (msg_len - pos < 4u) {
				return NFC_TAG_ERR_CORRUPT;
			}
			payload_len = ((uint32_t)msg[pos] << 24) |
			    ((uint32_t)msg[pos + 1u] << 16) |
			    ((uint32_t)msg[pos + 2u] << 8) |
			    (uint32_t)msg[pos + 3u];
			pos += 4u;
		}
		if (il) {
			if (pos >= msg_len) {
				return NFC_TAG_ERR_CORRUPT;
			}
			id_len = msg[pos++];
		}
		if (tnf == NDEF_TNF_EMPTY && (type_len != 0u || id_len != 0u || payload_len != 0u)) {
			return NFC_TAG_ERR_CORRUPT;
		}

		/* Overflow-safe slicing checks */
		if ((size_t)type_len > msg_len - pos) {
			return NFC_TAG_ERR_CORRUPT;
		}
		const uint8_t *type_ptr = type_len ? (msg + pos) : NULL;
		pos += (size_t)type_len;

		if ((size_t)id_len > msg_len - pos) {
			return NFC_TAG_ERR_CORRUPT;
		}
		const uint8_t *id_ptr = id_len ? (msg + pos) : NULL;
		pos += (size_t)id_len;

		if ((size_t)payload_len > msg_len - pos) {
			return NFC_TAG_ERR_CORRUPT;
		}
		const uint8_t *pay_ptr = payload_len ? (msg + pos) : NULL;
		pos += (size_t)payload_len;

		records[count].tnf = tnf;
		records[count].flags = (uint8_t)(hdr & 0xF8u);
		records[count].type = type_ptr;
		records[count].type_len = type_len;
		records[count].id = id_ptr;
		records[count].id_len = id_len;
		records[count].payload = pay_ptr;
		records[count].payload_len = payload_len;
		count++;
		saw_me = me;
	}

	if (!saw_me || count == 0u) {
		return NFC_TAG_ERR_CORRUPT;
	}
	*count_out = count;
	return NFC_TAG_OK;
}

struct nfc_ndef_text {
	bool    is_utf16;
	const uint8_t *lang;
	size_t  lang_len;
	const uint8_t *text;
	size_t  text_len;
};

static inline bool
nfc_ndef_is_text(const struct nfc_ndef_record *r)
{
	return r != NULL && r->tnf == NDEF_TNF_WELL_KNOWN &&
	       r->type_len == 1u && r->type != NULL && r->type[0] == (uint8_t)'T';
}

static inline bool
nfc_ndef_decode_text(const struct nfc_ndef_record *r, struct nfc_ndef_text *out)
{
	uint8_t status;
	size_t llen;

	if (!nfc_ndef_is_text(r) || out == NULL || r->payload == NULL || r->payload_len < 1u) {
		return false;
	}
	status = r->payload[0];
	if ((status & 0x40u) != 0u) {
		return false; /* RFU bit 6 must be 0 */
	}
	llen = (size_t)(status & 0x3Fu);
	if (1u + llen > r->payload_len) {
		return false;
	}
	out->is_utf16 = (status & 0x80u) != 0u;
	out->lang = llen ? (r->payload + 1u) : NULL;
	out->lang_len = llen;
	out->text_len = r->payload_len - 1u - llen;
	out->text = out->text_len ? (r->payload + 1u + llen) : NULL;
	return true;
}

static inline bool
nfc_ndef_is_uri(const struct nfc_ndef_record *r)
{
	return r != NULL && r->tnf == NDEF_TNF_WELL_KNOWN &&
	       r->type_len == 1u && r->type != NULL && r->type[0] == (uint8_t)'U';
}

static inline const char *
nfc_ndef_uri_prefix(uint8_t code)
{
	static const char *const table[36] = {
		"", "http://www.", "https://www.", "http://", "https://", "tel:",
		"mailto:", "ftp://anonymous:anonymous@", "ftp://ftp.", "ftps://", "sftp://",
		"smb://", "nfs://", "ftp://", "dav://", "news:", "telnet://", "imap:",
		"rtsp://", "urn:", "pop:", "sip:", "sips:", "tftp:", "btspp://", "btl2cap://",
		"btgoep://", "tcpobex://", "irdaobex://", "file://", "urn:epc:id:",
		"urn:epc:tag:", "urn:epc:pat:", "urn:epc:raw:", "urn:epc:", "urn:nfc:",
	};
	return code < 36u ? table[code] : NULL;
}

/* Format Well-Known URI record into NUL-terminated display buffer (display only, never auto-open). */
static inline bool
nfc_ndef_decode_uri(const struct nfc_ndef_record *r, char *out, size_t out_cap, size_t *out_len)
{
	const char *prefix;
	size_t plen, rlen;

	if (!nfc_ndef_is_uri(r) || out == NULL || out_cap == 0u || r->payload == NULL || r->payload_len < 1u) {
		return false;
	}
	prefix = nfc_ndef_uri_prefix(r->payload[0]);
	if (prefix == NULL) {
		return false;
	}
	plen = strlen(prefix);
	rlen = r->payload_len - 1u;
	if (plen > out_cap - 1u || rlen > out_cap - 1u - plen) {
		return false;
	}
	if (plen > 0u) {
		memcpy(out, prefix, plen);
	}
	if (rlen > 0u) {
		memcpy(out + plen, r->payload + 1u, rlen);
	}
	out[plen + rlen] = '\0';
	if (out_len != NULL) {
		*out_len = plen + rlen;
	}
	return true;
}

#endif /* _ANNIBALE_NFC_NDEF_H_ */
