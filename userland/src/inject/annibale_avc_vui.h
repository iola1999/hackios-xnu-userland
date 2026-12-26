/*
 * Clean-room ISO/IEC 14496-10 (H.264 §7.3.2.1.1 / Annex E §E.1.1) SPS VUI timing
 * injector and full-range-to-video-range NV12 color-level conversion helpers.
 *
 * Screen-sharing and CarPlay ('ftvc') receivers may buffer several frames to estimate
 * cadence when an H.264 SPS carries VUI metadata without timing_info_present_flag.
 * Injecting a nominal variable-rate clock (num_units_in_tick=1, time_scale=2*fps,
 * fixed_frame_rate_flag=0) allows immediate display of the first picture.
 */
#ifndef ANNIBALE_AVC_VUI_H
#define ANNIBALE_AVC_VUI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct annibale_bit_reader {
	const uint8_t *rbsp;
	size_t bit_pos;
	size_t bit_end;
	bool overflow;
};

static inline uint32_t
annibale_br_read_bits(struct annibale_bit_reader *br, unsigned count)
{
	if (count == 0u) {
		return 0u;
	}
	if (count > 32u || br->overflow || br->bit_pos > br->bit_end ||
	    count > br->bit_end - br->bit_pos) {
		br->overflow = true;
		return 0u;
	}
	uint32_t val = 0u;
	for (unsigned k = 0; k < count; k++) {
		size_t idx = br->bit_pos++;
		uint32_t bit = (uint32_t)((br->rbsp[idx >> 3] >> (7u - (idx & 7u))) & 1u);
		val = (val << 1) | bit;
	}
	return val;
}

static inline uint32_t
annibale_br_read_ue(struct annibale_bit_reader *br)
{
	unsigned leading_zeros = 0u;
	while (annibale_br_read_bits(br, 1u) == 0u) {
		if (br->overflow || ++leading_zeros > 30u) {
			br->overflow = true;
			return 0u;
		}
	}
	if (leading_zeros == 0u) {
		return 0u;
	}
	uint32_t suffix = annibale_br_read_bits(br, leading_zeros);
	return ((1u << leading_zeros) - 1u) + suffix;
}

/*
 * Locate timing_info_present_flag inside a progressive 8-bit 4:2:0 H.264 SPS RBSP
 * (Baseline 66, Main 77, High 100) with VUI present, no existing timing info, and no HRD.
 * Returns the bit offset of timing_info_present_flag, or 0 if unsupported or already timed.
 */
static inline size_t
annibale_avc_find_vui_timing_flag(const uint8_t *rbsp, size_t stop_bit_pos)
{
	struct annibale_bit_reader br = { rbsp, 0u, stop_bit_pos, false };
	uint32_t profile_idc = annibale_br_read_bits(&br, 8u);
	(void)annibale_br_read_bits(&br, 16u); /* constraint flags + level_idc */
	(void)annibale_br_read_ue(&br);        /* seq_parameter_set_id */

	if (profile_idc == 100u) {
		uint32_t chroma_fmt = annibale_br_read_ue(&br);
		uint32_t bd_luma = annibale_br_read_ue(&br);
		uint32_t bd_chroma = annibale_br_read_ue(&br);
		uint32_t qpprime_bypass = annibale_br_read_bits(&br, 1u);
		uint32_t scaling_present = annibale_br_read_bits(&br, 1u);
		if (chroma_fmt != 1u || bd_luma != 0u || bd_chroma != 0u ||
		    qpprime_bypass != 0u || scaling_present != 0u) {
			return 0u;
		}
	} else if (profile_idc != 66u && profile_idc != 77u) {
		return 0u;
	}

	(void)annibale_br_read_ue(&br); /* log2_max_frame_num_minus4 */
	uint32_t poc_type = annibale_br_read_ue(&br);
	if (poc_type == 0u) {
		(void)annibale_br_read_ue(&br); /* log2_max_pic_order_cnt_lsb_minus4 */
	} else if (poc_type != 2u) {
		return 0u;
	}
	(void)annibale_br_read_ue(&br);        /* max_num_ref_frames */
	(void)annibale_br_read_bits(&br, 1u);  /* gaps_in_frame_num_value_allowed_flag */
	(void)annibale_br_read_ue(&br);        /* pic_width_in_mbs_minus1 */
	(void)annibale_br_read_ue(&br);        /* pic_height_in_map_units_minus1 */
	if (annibale_br_read_bits(&br, 1u) == 0u) {
		return 0u; /* interlaced (frame_mbs_only_flag == 0) unsupported */
	}
	(void)annibale_br_read_bits(&br, 1u); /* direct_8x8_inference_flag */
	if (annibale_br_read_bits(&br, 1u) != 0u) {
		for (int i = 0; i < 4; i++) {
			(void)annibale_br_read_ue(&br);
		}
	}
	if (annibale_br_read_bits(&br, 1u) == 0u) {
		return 0u; /* vui_parameters_present_flag == 0 */
	}

	/* Annex E.1.1 vui_parameters() */
	if (annibale_br_read_bits(&br, 1u) != 0u) {
		if (annibale_br_read_bits(&br, 8u) == 255u) {
			(void)annibale_br_read_bits(&br, 32u); /* sar_width + sar_height */
		}
	}
	if (annibale_br_read_bits(&br, 1u) != 0u) {
		(void)annibale_br_read_bits(&br, 1u); /* overscan_appropriate_flag */
	}
	if (annibale_br_read_bits(&br, 1u) != 0u) {
		(void)annibale_br_read_bits(&br, 4u); /* video_format(3) + video_full_range_flag(1) */
		if (annibale_br_read_bits(&br, 1u) != 0u) {
			(void)annibale_br_read_bits(&br, 24u); /* primaries + transfer + matrix */
		}
	}
	if (annibale_br_read_bits(&br, 1u) != 0u) {
		(void)annibale_br_read_ue(&br);
		(void)annibale_br_read_ue(&br);
	}

	size_t timing_bit = br.bit_pos;
	if (annibale_br_read_bits(&br, 1u) != 0u) {
		return 0u; /* existing timing_info_present_flag wins */
	}
	if (annibale_br_read_bits(&br, 2u) != 0u) {
		return 0u; /* nal_hrd or vcl_hrd present */
	}
	(void)annibale_br_read_bits(&br, 1u); /* pic_struct_present_flag */
	if (annibale_br_read_bits(&br, 1u) != 0u) {
		(void)annibale_br_read_bits(&br, 1u); /* motion_vectors_over_pic_boundaries_flag */
		for (int i = 0; i < 6; i++) {
			(void)annibale_br_read_ue(&br);
		}
	}
	if (br.overflow || br.bit_pos != stop_bit_pos) {
		return 0u;
	}
	return timing_bit;
}

/*
 * Inject VUI timing_info (num_units_in_tick=1, time_scale=2*fps, fixed_frame_rate_flag=0)
 * into a raw SPS NAL unit (NAL header byte included, no Annex B start code).
 * Returns output byte count, or 0 to leave the original SPS untouched.
 */
static inline size_t
annibale_avc_sps_inject_vui_timing(const uint8_t *nal, size_t nal_len, uint32_t fps,
    uint8_t *out, size_t out_cap)
{
	uint8_t rbsp[256];
	if (nal == NULL || out == NULL || nal_len < 5u || nal_len > sizeof(rbsp) ||
	    out_cap == 0u || fps == 0u || fps > 240u) {
		return 0u;
	}
	if ((nal[0] & 0x9fu) != 7u || (nal[0] & 0x60u) == 0u) {
		return 0u;
	}

	/* Strip emulation-prevention 0x03 bytes while validating legal H.264 NAL byte sequences. */
	size_t rbsp_len = 0u;
	unsigned zero_run = 0u;
	for (size_t i = 1u; i < nal_len; i++) {
		uint8_t b = nal[i];
		if (zero_run == 2u && b <= 3u) {
			if (b != 3u || i + 1u == nal_len || nal[i + 1u] > 3u) {
				return 0u;
			}
			zero_run = 0u;
			continue;
		}
		rbsp[rbsp_len++] = b;
		zero_run = (b == 0u) ? (zero_run + 1u) : 0u;
	}
	if (rbsp_len == 0u || rbsp[rbsp_len - 1u] == 0u) {
		return 0u;
	}

	size_t stop_bit_pos = rbsp_len * 8u - 1u - (size_t)__builtin_ctz((unsigned)rbsp[rbsp_len - 1u]);
	size_t timing_bit = annibale_avc_find_vui_timing_flag(rbsp, stop_bit_pos);
	if (timing_bit == 0u) {
		return 0u;
	}

	/*
	 * Splice 65 inserted bits right after setting timing_info_present_flag=1:
	 *   [timing_bit]           = 1
	 *   [timing_bit+1..+32]    = num_units_in_tick (1)
	 *   [timing_bit+33..+64]   = time_scale (2 * fps)
	 *   [timing_bit+65]        = fixed_frame_rate_flag (0)
	 *   [timing_bit+66..end]   = original bits [timing_bit+1 .. stop_bit_pos]
	 */
	const uint64_t timing_word = (((uint64_t)1u) << 32) | (uint64_t)(2u * fps);
	const size_t new_stop_bit = stop_bit_pos + 65u;
	const size_t total_bits = ((new_stop_bit + 8u) / 8u) * 8u;

	out[0] = nal[0];
	size_t out_len = 1u;
	zero_run = 0u;
	uint8_t acc = 0u;

	for (size_t bit_i = 0u; bit_i < total_bits; bit_i++) {
		unsigned bit = 0u;
		if (bit_i < timing_bit) {
			bit = (unsigned)((rbsp[bit_i >> 3] >> (7u - (bit_i & 7u))) & 1u);
		} else if (bit_i == timing_bit) {
			bit = 1u;
		} else if (bit_i <= timing_bit + 64u) {
			unsigned shift = (unsigned)(timing_bit + 64u - bit_i);
			bit = (unsigned)((timing_word >> shift) & 1u);
		} else if (bit_i == timing_bit + 65u) {
			bit = 0u;
		} else {
			size_t src_i = bit_i - 65u;
			if (src_i <= stop_bit_pos) {
				bit = (unsigned)((rbsp[src_i >> 3] >> (7u - (src_i & 7u))) & 1u);
			}
		}

		acc = (uint8_t)((acc << 1) | bit);
		if ((bit_i & 7u) != 7u) {
			continue;
		}
		if (zero_run == 2u && acc <= 3u) {
			if (out_len >= out_cap) {
				return 0u;
			}
			out[out_len++] = 0x03u;
			zero_run = 0u;
		}
		if (out_len >= out_cap) {
			return 0u;
		}
		out[out_len++] = acc;
		zero_run = (acc == 0u) ? (zero_run + 1u) : 0u;
		acc = 0u;
	}
	return out_len;
}

/*
 * ITU-R BT.601/BT.709 full-range [0..255] to video-range lookup tables:
 *   Y  plane: [16..235] (span 219)
 *   UV plane: [16..240] (span 224, preserves neutral chroma 128 -> 128)
 */
static inline void
annibale_nv12_full_to_video_lut_init(uint8_t y_lut[256], uint8_t uv_lut[256])
{
	for (unsigned i = 0u; i < 256u; i++) {
		y_lut[i] = (uint8_t)(16u + (i * 219u + 127u) / 255u);
		uv_lut[i] = (uint8_t)(16u + (i * 224u + 127u) / 255u);
	}
}

static inline void
annibale_nv12_apply_lut_scalar(const uint8_t *src, size_t src_stride,
    uint8_t *dst, size_t dst_stride, size_t width, size_t rows, const uint8_t lut[256])
{
	for (size_t y = 0u; y < rows; y++) {
		const uint8_t *srow = src + y * src_stride;
		uint8_t *drow = dst + y * dst_stride;
		for (size_t x = 0u; x < width; x++) {
			drow[x] = lut[srow[x]];
		}
	}
}

#endif /* ANNIBALE_AVC_VUI_H */
