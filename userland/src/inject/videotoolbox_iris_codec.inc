/*
 * Codec capability, bitstream format admission, and VPU-aligned IOSurface
 * geometry helpers for SM8750 Iris VPU 3.5 (included by videotoolbox_iris.c).
 *
 * Covers:
 * - Unified per-codec frame/macroblock bounds (AVC, HEVC, VP9, AV1)
 * - Multi-parameter-set avcC/hvcC extraction and 4:2:2/4:4:4 refusal at start
 * - H.264 POC type 1, HEVC default display window, relaxed hvcC temporal
 *   metadata, Main Still Picture, and VUI SAR=0
 * - Full-range 420f/xf20 detection (SPS VUI, vpcC, av1C color_config)
 * - VP9 superframe/alt-ref header inspection and AV1 OBU walker
 * - VPU-aligned IOSurface allocation attributes for non-aligned dimensions
 */
#ifndef IRIS_CODEC_VP9
#define IRIS_CODEC_VP9          3u
#define IRIS_CODEC_AV1          4u
#define IRIS_CODEC_MASK_VP9     (1u << IRIS_CODEC_VP9)
#define IRIS_CODEC_MASK_AV1     (1u << IRIS_CODEC_AV1)
#endif
#ifndef IRIS_FRAME_NO_OUTPUT
#define IRIS_FRAME_NO_OUTPUT    0x20u
#endif
#ifndef kVTVideoDecoderNotAvailableNowErr
#define kVTVideoDecoderNotAvailableNowErr ((OSStatus)-12913)
#endif

enum iris_cfg_status {
	IRIS_CFG_OK = 0,
	IRIS_CFG_BAD_DATA = 1,
	IRIS_CFG_UNSUPPORTED = 2,
};

struct iris_parsed_format {
	uint8_t  nal_len_size;
	uint8_t  bit_depth;
	bool     full_range;
	bool     has_color_signal;
	bool     reduced_still;
	uint32_t coded_width;
	uint32_t coded_height;
};

struct iris_surface_attrs {
	uint32_t bytes_per_row_align;
	uint32_t plane_align;
	uint32_t allocation_bytes;
	uint32_t extended_bottom;
	uint32_t extended_right;
};

struct iris_bits {
	const uint8_t *p;
	size_t n;
	size_t byte;
	unsigned bit;
	unsigned zeros;
	bool good;
};

static inline void
iris_bits_init(struct iris_bits *b, const uint8_t *p, size_t n)
{
	b->p = p;
	b->n = n;
	b->byte = 0;
	b->bit = 0;
	b->zeros = 0;
	b->good = (p != NULL);
}

static uint32_t
iris_bits_read(struct iris_bits *b, unsigned count)
{
	if (!b->good || count > 32u) {
		b->good = false;
		return 0u;
	}
	uint32_t v = 0u;
	for (unsigned i = 0; i < count; i++) {
		if (b->bit == 0u && b->byte < b->n && b->zeros >= 2u && b->p[b->byte] == 3u) {
			b->byte++;
			b->zeros = 0u;
		}
		if (b->byte >= b->n) {
			b->good = false;
			return 0u;
		}
		v = (v << 1) | ((b->p[b->byte] >> (7u - b->bit)) & 1u);
		if (++b->bit == 8u) {
			b->zeros = b->p[b->byte] == 0u ? (b->zeros + 1u) : 0u;
			b->byte++;
			b->bit = 0u;
		}
	}
	return v;
}

static uint32_t
iris_bits_ue(struct iris_bits *b, uint32_t maximum)
{
	unsigned k = 0u;
	while (b->good && iris_bits_read(b, 1u) == 0u) {
		if (++k > 31u) {
			b->good = false;
			return 0u;
		}
	}
	if (!b->good) return 0u;
	uint32_t val = (k == 31u ? 0x7fffffffu : ((1u << k) - 1u)) + iris_bits_read(b, k);
	if (!b->good || val > maximum) {
		b->good = false;
		return 0u;
	}
	return val;
}

static int32_t
iris_bits_se(struct iris_bits *b)
{
	uint32_t v = iris_bits_ue(b, 0xfffffffeu);
	if (!b->good) return 0;
	return (v & 1u) ? (int32_t)((v + 1u) / 2u) : -(int32_t)(v / 2u);
}

static bool
iris_vt_dims_supported(uint32_t iris_codec, int32_t width, int32_t height)
{
	if (width < 64 || height < 64 || width > 4096 || height > 4096) return false;
	if (((uint32_t)width & 1u) != 0 || ((uint32_t)height & 1u) != 0) return false;
	uint64_t mbpf = (((uint64_t)width + 15u) / 16u) * (((uint64_t)height + 15u) / 16u);
	uint64_t limit = (iris_codec == IRIS_CODEC_VP9) ? 36864ULL : 139264ULL;
	return mbpf <= limit;
}

/* ---- AVC (H.264) SPS & avcC Admission -------------------------------------------------------- */

static bool
iris_avc_skip_scaling(struct iris_bits *b, unsigned count)
{
	int last = 8, next = 8;
	for (unsigned i = 0; i < count; i++) {
		if (next != 0) {
			int delta = iris_bits_se(b);
			if (!b->good || delta < -128 || delta > 127) return false;
			next = (last + delta + 256) % 256;
		}
		if (next != 0) last = next;
	}
	return b->good;
}

struct iris_avc_sps_info {
	uint32_t coded_w, coded_h;
	uint32_t crop_l, crop_r, crop_t, crop_b;
	bool     full_range;
	bool     has_color_signal;
};

static enum iris_cfg_status
iris_avc_inspect_sps(const uint8_t *nal, size_t n, struct iris_avc_sps_info *out)
{
	memset(out, 0, sizeof(*out));
	if (nal == NULL || n < 4u || (nal[0] & 0x80u) != 0 || (nal[0] & 31u) != 7u) {
		return IRIS_CFG_BAD_DATA;
	}
	uint8_t profile = nal[1];
	if (profile != 66u && profile != 77u && profile != 100u) {
		return IRIS_CFG_UNSUPPORTED;
	}
	/* 4-byte Baseline/Main synthetic SPS stub: 4:2:0 8-bit by H.264 specification. */
	if (n == 4u && (profile == 66u || profile == 77u)) {
		return IRIS_CFG_OK;
	}
	struct iris_bits b;
	iris_bits_init(&b, nal + 1, n - 1u);
	(void)iris_bits_read(&b, 8u); /* profile_idc */
	(void)iris_bits_read(&b, 8u); /* constraint_set_flags */
	uint32_t level = iris_bits_read(&b, 8u);
	(void)iris_bits_ue(&b, 31u);  /* seq_parameter_set_id */
	if (!b.good || level == 0u || level > 62u) return IRIS_CFG_UNSUPPORTED;

	if (profile == 100u) {
		uint32_t chroma = iris_bits_ue(&b, 3u);
		if (!b.good) return IRIS_CFG_BAD_DATA;
		if (chroma != 1u) return IRIS_CFG_UNSUPPORTED; /* 4:2:0 only */
		uint32_t bit_luma = iris_bits_ue(&b, 6u);
		uint32_t bit_chroma = iris_bits_ue(&b, 6u);
		uint32_t bypass = iris_bits_read(&b, 1u);
		if (!b.good) return IRIS_CFG_BAD_DATA;
		if (bit_luma != 0u || bit_chroma != 0u || bypass != 0u) return IRIS_CFG_UNSUPPORTED;
		if (iris_bits_read(&b, 1u)) {
			for (unsigned i = 0; i < 8u; i++) {
				if (iris_bits_read(&b, 1u) && !iris_avc_skip_scaling(&b, i < 6u ? 16u : 64u)) {
					return IRIS_CFG_BAD_DATA;
				}
			}
		}
	}

	uint32_t frame_bits = iris_bits_ue(&b, 12u) + 4u;
	uint32_t poc_type = iris_bits_ue(&b, 2u);
	if (!b.good || frame_bits > 16u) return IRIS_CFG_BAD_DATA;
	if (poc_type == 0u) {
		if (iris_bits_ue(&b, 12u) + 4u > 16u || !b.good) return IRIS_CFG_BAD_DATA;
	} else if (poc_type == 1u) {
		/* H.264 7.3.2.1.1 POC type 1: decoder derives order; skip SPS fields. */
		(void)iris_bits_read(&b, 1u);
		(void)iris_bits_se(&b);
		(void)iris_bits_se(&b);
		uint32_t cycle = iris_bits_ue(&b, 255u);
		if (!b.good) return IRIS_CFG_BAD_DATA;
		for (uint32_t i = 0; i < cycle; i++) (void)iris_bits_se(&b);
	}
	(void)iris_bits_ue(&b, 16u); /* max_num_ref_frames */
	(void)iris_bits_read(&b, 1u); /* gaps_in_frame_num_value_allowed_flag */
	uint32_t mbw = iris_bits_ue(&b, 511u) + 1u;
	uint32_t mbh = iris_bits_ue(&b, 511u) + 1u;
	uint32_t progressive = iris_bits_read(&b, 1u);
	if (!b.good) return IRIS_CFG_BAD_DATA;
	if (!progressive) return IRIS_CFG_UNSUPPORTED;
	out->coded_w = mbw * 16u;
	out->coded_h = mbh * 16u;
	(void)iris_bits_read(&b, 1u); /* direct_8x8_inference_flag */
	if (iris_bits_read(&b, 1u)) {
		out->crop_l = iris_bits_ue(&b, 4096u) * 2u;
		out->crop_r = iris_bits_ue(&b, 4096u) * 2u;
		out->crop_t = iris_bits_ue(&b, 4096u) * 2u;
		out->crop_b = iris_bits_ue(&b, 4096u) * 2u;
		if (!b.good || out->crop_l + out->crop_r >= out->coded_w ||
		    out->crop_t + out->crop_b >= out->coded_h) return IRIS_CFG_BAD_DATA;
	}
	if (iris_bits_read(&b, 1u)) { /* vui_parameters_present_flag */
		if (iris_bits_read(&b, 1u)) { /* aspect_ratio_info_present_flag */
			uint32_t aspect = iris_bits_read(&b, 8u);
			if (aspect == 255u) {
				uint32_t sw = iris_bits_read(&b, 16u), sh = iris_bits_read(&b, 16u);
				if (!b.good || sw == 0u || sh == 0u) return IRIS_CFG_BAD_DATA;
			} else if (aspect > 16u) {
				/* aspect_ratio_idc == 0 (Unspecified / SAR=0) is valid per Table E-1. */
				return IRIS_CFG_BAD_DATA;
			}
		}
		if (iris_bits_read(&b, 1u)) (void)iris_bits_read(&b, 1u);
		if (iris_bits_read(&b, 1u)) { /* video_signal_type_present_flag */
			(void)iris_bits_read(&b, 3u);
			out->full_range = iris_bits_read(&b, 1u) != 0u;
			if (iris_bits_read(&b, 1u)) (void)iris_bits_read(&b, 24u);
			if (b.good) out->has_color_signal = true;
		}
	}
	return b.good ? IRIS_CFG_OK : IRIS_CFG_BAD_DATA;
}

static enum iris_cfg_status
iris_validate_avcc(const uint8_t *data, size_t len, struct iris_parsed_format *fmt,
    uint8_t *out_annexb, size_t cap, size_t *out_annexb_len)
{
	if (data == NULL || len < 7u || data[0] != 1u) return IRIS_CFG_BAD_DATA;
	uint8_t profile = data[1];
	if (profile != 66u && profile != 77u && profile != 100u) return IRIS_CFG_UNSUPPORTED;
	uint8_t nls = (uint8_t)((data[4] & 0x03u) + 1u);
	if (nls == 3u) return IRIS_CFG_BAD_DATA;

	size_t off = 5u, out_len = 0u;
	uint8_t num_sps = data[off++] & 0x1fu;
	if (num_sps == 0u) return IRIS_CFG_BAD_DATA;

	struct iris_avc_sps_info first_sps;
	memset(&first_sps, 0, sizeof(first_sps));
	bool have_geom = false;
	for (uint8_t i = 0; i < num_sps; i++) {
		if (off + 2u > len) return IRIS_CFG_BAD_DATA;
		uint16_t nlen = (uint16_t)(((uint16_t)data[off] << 8) | data[off + 1u]);
		off += 2u;
		if (nlen == 0u || off + nlen > len) return IRIS_CFG_BAD_DATA;
		struct iris_avc_sps_info cur;
		enum iris_cfg_status st = iris_avc_inspect_sps(data + off, nlen, &cur);
		if (st != IRIS_CFG_OK) return st;
		if (cur.coded_w != 0u) {
			if (!have_geom) {
				first_sps = cur;
				have_geom = true;
			} else if (cur.coded_w != first_sps.coded_w || cur.coded_h != first_sps.coded_h ||
			    cur.crop_l != first_sps.crop_l || cur.crop_r != first_sps.crop_r ||
			    cur.crop_t != first_sps.crop_t || cur.crop_b != first_sps.crop_b) {
				return IRIS_CFG_UNSUPPORTED;
			}
		}
		if (!iris_append_annexb_nal(out_annexb, cap, &out_len, data + off, nlen)) {
			return IRIS_CFG_BAD_DATA;
		}
		off += nlen;
	}

	if (off + 1u > len) return IRIS_CFG_BAD_DATA;
	uint8_t num_pps = data[off++];
	if (num_pps == 0u) return IRIS_CFG_BAD_DATA;
	for (uint8_t i = 0; i < num_pps; i++) {
		if (off + 2u > len) return IRIS_CFG_BAD_DATA;
		uint16_t nlen = (uint16_t)(((uint16_t)data[off] << 8) | data[off + 1u]);
		off += 2u;
		if (nlen == 0u || off + nlen > len) return IRIS_CFG_BAD_DATA;
		if (!iris_append_annexb_nal(out_annexb, cap, &out_len, data + off, nlen)) {
			return IRIS_CFG_BAD_DATA;
		}
		off += nlen;
	}
	/* Optional ISO 14496-15 High profile chroma/bit-depth extension (4 bytes). */
	if (off + 4u <= len && profile == 100u) {
		if ((data[off] & 3u) != 1u || (data[off + 1u] & 7u) != 0u || (data[off + 2u] & 7u) != 0u) {
			return IRIS_CFG_UNSUPPORTED;
		}
	}

	fmt->nal_len_size = nls;
	fmt->bit_depth = 8u;
	fmt->full_range = first_sps.full_range;
	fmt->has_color_signal = first_sps.has_color_signal;
	fmt->coded_width = first_sps.coded_w;
	fmt->coded_height = first_sps.coded_h;
	*out_annexb_len = out_len;
	return IRIS_CFG_OK;
}

/* ---- HEVC (H.265) SPS & hvcC Admission ------------------------------------------------------- */

static bool
iris_hevc_skip_scaling(struct iris_bits *b)
{
	for (unsigned size = 0; size < 4u; size++) {
		for (unsigned m = 0; m < 6u; m += (size == 3u ? 3u : 1u)) {
			if (!iris_bits_read(b, 1u)) {
				if (iris_bits_ue(b, m) > m || !b->good) return false;
			} else {
				if (size > 1u) (void)iris_bits_se(b);
				for (unsigned i = 0; i < (size ? 64u : 16u); i++) (void)iris_bits_se(b);
			}
			if (!b->good) return false;
		}
	}
	return true;
}

static bool
iris_hevc_skip_ptl(struct iris_bits *b, uint32_t sub_layers, uint32_t *out_profile, bool *out_interlaced)
{
	uint32_t space = iris_bits_read(b, 2u);
	(void)iris_bits_read(b, 1u); /* tier */
	uint32_t prof = iris_bits_read(b, 5u);
	(void)iris_bits_read(b, 32u); /* compatibility */
	uint64_t constraints = ((uint64_t)iris_bits_read(b, 16u) << 32) | iris_bits_read(b, 32u);
	(void)iris_bits_read(b, 8u); /* level */
	if (!b->good || space != 0u) return false;
	*out_profile = prof;
	*out_interlaced = (constraints & (1ULL << 46)) != 0;

	bool sub_prof[7] = {0}, sub_lvl[7] = {0};
	for (uint32_t i = 0; i + 1u < sub_layers; i++) {
		sub_prof[i] = iris_bits_read(b, 1u) != 0u;
		sub_lvl[i] = iris_bits_read(b, 1u) != 0u;
	}
	if (sub_layers > 1u) {
		for (uint32_t i = sub_layers - 1u; i < 8u; i++) (void)iris_bits_read(b, 2u);
	}
	for (uint32_t i = 0; i + 1u < sub_layers; i++) {
		if (sub_prof[i]) {
			(void)iris_bits_read(b, 8u);
			(void)iris_bits_read(b, 32u);
			(void)iris_bits_read(b, 16u);
			(void)iris_bits_read(b, 32u);
		}
		if (sub_lvl[i]) (void)iris_bits_read(b, 8u);
	}
	return b->good;
}

struct iris_hevc_sps_info {
	uint32_t coded_w, coded_h;
	uint32_t crop_l, crop_r, crop_t, crop_b;
	uint32_t sub_layers;
	uint8_t  bit_depth;
	bool     nested;
	bool     full_range;
	bool     has_color_signal;
};

static enum iris_cfg_status
iris_hevc_inspect_sps(const uint8_t *nal, size_t n, struct iris_hevc_sps_info *out)
{
	memset(out, 0, sizeof(*out));
	if (nal == NULL || n < 3u || (nal[0] & 0x81u) != 0 || (((nal[0] >> 1) & 63u) != 33u)) {
		return IRIS_CFG_BAD_DATA;
	}
	struct iris_bits b;
	iris_bits_init(&b, nal + 2, n - 2u);
	(void)iris_bits_read(&b, 4u); /* vps_id */
	out->sub_layers = iris_bits_read(&b, 3u) + 1u;
	out->nested = iris_bits_read(&b, 1u) != 0u;
	if (!b.good || out->sub_layers < 1u || out->sub_layers > 7u) return IRIS_CFG_BAD_DATA;

	uint32_t prof = 0u;
	bool interlaced = false;
	if (!iris_hevc_skip_ptl(&b, out->sub_layers, &prof, &interlaced)) return IRIS_CFG_BAD_DATA;
	if ((prof != 1u && prof != 2u && prof != 3u) || interlaced) return IRIS_CFG_UNSUPPORTED;

	(void)iris_bits_ue(&b, 15u); /* sps_id */
	uint32_t chroma = iris_bits_ue(&b, 3u);
	if (!b.good) return IRIS_CFG_BAD_DATA;
	if (chroma != 1u) return IRIS_CFG_UNSUPPORTED; /* 4:2:0 only */

	out->coded_w = iris_bits_ue(&b, 8192u);
	out->coded_h = iris_bits_ue(&b, 8192u);
	if (!b.good || out->coded_w == 0u || out->coded_h == 0u) return IRIS_CFG_BAD_DATA;
	if (iris_bits_read(&b, 1u)) {
		out->crop_l = iris_bits_ue(&b, 8192u) * 2u;
		out->crop_r = iris_bits_ue(&b, 8192u) * 2u;
		out->crop_t = iris_bits_ue(&b, 8192u) * 2u;
		out->crop_b = iris_bits_ue(&b, 8192u) * 2u;
		if (!b.good || out->crop_l + out->crop_r >= out->coded_w ||
		    out->crop_t + out->crop_b >= out->coded_h) return IRIS_CFG_BAD_DATA;
	}
	uint32_t active_w = out->coded_w - out->crop_l - out->crop_r;
	uint32_t active_h = out->coded_h - out->crop_t - out->crop_b;

	uint32_t depth_l = iris_bits_ue(&b, 6u) + 8u;
	uint32_t depth_c = iris_bits_ue(&b, 6u) + 8u;
	if (!b.good) return IRIS_CFG_BAD_DATA;
	if ((depth_l != 8u && depth_l != 10u) || depth_c != depth_l) return IRIS_CFG_UNSUPPORTED;
	if (prof != 2u && depth_l != 8u) return IRIS_CFG_UNSUPPORTED; /* Main / Main Still = 8-bit only */
	out->bit_depth = (uint8_t)depth_l;

	uint32_t poc_bits = iris_bits_ue(&b, 12u) + 4u;
	uint32_t ord_all = iris_bits_read(&b, 1u);
	for (uint32_t i = ord_all ? 0u : out->sub_layers - 1u; i < out->sub_layers; i++) {
		(void)iris_bits_ue(&b, 15u);
		(void)iris_bits_ue(&b, 15u);
		(void)iris_bits_ue(&b, 0xfffffffeu);
	}
	(void)iris_bits_ue(&b, 3u); /* min_cb */
	(void)iris_bits_ue(&b, 3u); /* diff_cb */
	(void)iris_bits_ue(&b, 3u); /* min_tb */
	(void)iris_bits_ue(&b, 3u); /* diff_tb */
	(void)iris_bits_ue(&b, 6u); /* max_hier_inter */
	(void)iris_bits_ue(&b, 6u); /* max_hier_intra */
	if (iris_bits_read(&b, 1u) && iris_bits_read(&b, 1u) && !iris_hevc_skip_scaling(&b)) {
		return IRIS_CFG_BAD_DATA;
	}
	(void)iris_bits_read(&b, 2u); /* amp, sao */
	if (iris_bits_read(&b, 1u)) { /* pcm */
		(void)iris_bits_read(&b, 8u);
		(void)iris_bits_ue(&b, 3u);
		(void)iris_bits_ue(&b, 3u);
		(void)iris_bits_read(&b, 1u);
	}

	uint32_t num_rps = iris_bits_ue(&b, 64u);
	if (!b.good) return IRIS_CFG_BAD_DATA;
	uint8_t rps_cnt[64] = {0};
	for (uint32_t i = 0; i < num_rps; i++) {
		if (i != 0u && iris_bits_read(&b, 1u)) {
			uint32_t ref_cnt = rps_cnt[i - 1u];
			(void)iris_bits_read(&b, 1u);
			(void)iris_bits_ue(&b, 32766u);
			uint8_t kept = 0u;
			for (uint32_t j = 0; j <= ref_cnt; j++) {
				bool used = iris_bits_read(&b, 1u) != 0u;
				bool keep = used || (iris_bits_read(&b, 1u) != 0u);
				if (keep && kept < 32u) kept++;
			}
			rps_cnt[i] = kept;
		} else {
			uint32_t neg = iris_bits_ue(&b, 16u);
			uint32_t pos = iris_bits_ue(&b, 16u);
			if (!b.good || neg + pos > 32u) return IRIS_CFG_BAD_DATA;
			for (uint32_t j = 0; j < neg; j++) { (void)iris_bits_ue(&b, 32766u); (void)iris_bits_read(&b, 1u); }
			for (uint32_t j = 0; j < pos; j++) { (void)iris_bits_ue(&b, 32766u); (void)iris_bits_read(&b, 1u); }
			rps_cnt[i] = (uint8_t)(neg + pos);
		}
		if (!b.good) return IRIS_CFG_BAD_DATA;
	}
	if (iris_bits_read(&b, 1u)) { /* long_term_ref_pics_present_flag */
		uint32_t nlt = iris_bits_ue(&b, 32u);
		for (uint32_t i = 0; i < nlt; i++) {
			(void)iris_bits_read(&b, poc_bits);
			(void)iris_bits_read(&b, 1u);
		}
	}
	(void)iris_bits_read(&b, 2u); /* temporal_mvp, strong_intra_smoothing */
	if (iris_bits_read(&b, 1u)) { /* vui_parameters_present_flag */
		if (iris_bits_read(&b, 1u)) { /* aspect_ratio_info_present_flag */
			uint32_t aspect = iris_bits_read(&b, 8u);
			if (aspect == 255u) {
				uint32_t sw = iris_bits_read(&b, 16u), sh = iris_bits_read(&b, 16u);
				if (!b.good || sw == 0u || sh == 0u) return IRIS_CFG_BAD_DATA;
			} else if (aspect > 16u) {
				/* aspect_ratio_idc == 0 (SAR=0) is valid per H.265 Table E.1. */
				return IRIS_CFG_BAD_DATA;
			}
		}
		if (iris_bits_read(&b, 1u)) (void)iris_bits_read(&b, 1u);
		if (iris_bits_read(&b, 1u)) { /* video_signal_type_present_flag */
			uint32_t vfmt = iris_bits_read(&b, 3u);
			if (vfmt > 5u) return IRIS_CFG_BAD_DATA;
			out->full_range = iris_bits_read(&b, 1u) != 0u;
			if (iris_bits_read(&b, 1u)) (void)iris_bits_read(&b, 24u);
			if (b.good) out->has_color_signal = true;
		}
		if (iris_bits_read(&b, 1u)) { (void)iris_bits_ue(&b, 5u); (void)iris_bits_ue(&b, 5u); }
		(void)iris_bits_read(&b, 1u); /* neutral_chroma */
		if (iris_bits_read(&b, 1u)) return IRIS_CFG_UNSUPPORTED; /* field_seq_flag */
		(void)iris_bits_read(&b, 1u); /* frame_field_info */
		if (iris_bits_read(&b, 1u)) {
			/* H.265 E.3.1 default display window: bounded presentation metadata, accepted. */
			uint32_t l = iris_bits_ue(&b, 8192u), r = iris_bits_ue(&b, 8192u);
			uint32_t t = iris_bits_ue(&b, 8192u), d = iris_bits_ue(&b, 8192u);
			if (!b.good || (l + r) * 2u >= active_w || (t + d) * 2u >= active_h) {
				return IRIS_CFG_BAD_DATA;
			}
		}
	}
	return b.good ? IRIS_CFG_OK : IRIS_CFG_BAD_DATA;
}

static enum iris_cfg_status
iris_validate_hvcc(const uint8_t *data, size_t len, struct iris_parsed_format *fmt,
    uint8_t *out_annexb, size_t cap, size_t *out_annexb_len)
{
	if (data == NULL || len < 23u || data[0] != 1u) return IRIS_CFG_BAD_DATA;
	uint8_t nls = (uint8_t)((data[21] & 0x03u) + 1u);
	if (nls == 3u) return IRIS_CFG_BAD_DATA;

	uint8_t hdr_profile = data[1] & 0x1fu;
	uint8_t hdr_chroma = data[16] & 0x03u;
	uint8_t luma_m8 = data[17] & 0x07u;
	uint8_t chroma_m8 = data[18] & 0x07u;
	if ((hdr_profile != 0u && hdr_profile != 1u && hdr_profile != 2u && hdr_profile != 3u) ||
	    hdr_chroma != 1u) {
		return IRIS_CFG_UNSUPPORTED;
	}
	uint8_t depth = 8u;
	if (luma_m8 == 0u && chroma_m8 == 0u) {
		depth = 8u;
	} else if (luma_m8 == 2u && chroma_m8 == 2u && (hdr_profile == 0u || hdr_profile == 2u)) {
		depth = 10u;
	} else {
		return IRIS_CFG_UNSUPPORTED;
	}

	uint8_t num_arrays = data[22];
	size_t off = 23u;
	size_t arr_off[3] = {0, 0, 0};
	uint16_t arr_cnt[3] = {0, 0, 0};
	for (uint8_t a = 0; a < num_arrays; a++) {
		if (off + 3u > len) return IRIS_CFG_BAD_DATA;
		uint8_t ntype = data[off] & 63u;
		uint16_t ncnt = (uint16_t)(((uint16_t)data[off + 1u] << 8) | data[off + 2u]);
		off += 3u;
		if (ntype >= 32u && ntype <= 34u && arr_cnt[ntype - 32u] == 0u) {
			arr_off[ntype - 32u] = off;
			arr_cnt[ntype - 32u] = ncnt;
		}
		for (uint16_t i = 0; i < ncnt; i++) {
			if (off + 2u > len) return IRIS_CFG_BAD_DATA;
			uint16_t nlen = (uint16_t)(((uint16_t)data[off] << 8) | data[off + 1u]);
			off += 2u;
			if (nlen == 0u || off + nlen > len) return IRIS_CFG_BAD_DATA;
			off += nlen;
		}
	}

	/* Emit ALL VPS, then ALL SPS, then ALL PPS in Annex-B order. */
	size_t out_len = 0u;
	struct iris_hevc_sps_info first_sps;
	memset(&first_sps, 0, sizeof(first_sps));
	uint32_t max_sub_layers = 0u;
	bool all_nested = true, have_sps = false;
	for (unsigned k = 0; k < 3u; k++) {
		size_t cur_off = arr_off[k];
		for (uint16_t i = 0; i < arr_cnt[k]; i++) {
			uint16_t nlen = (uint16_t)(((uint16_t)data[cur_off] << 8) | data[cur_off + 1u]);
			cur_off += 2u;
			if (k == 1u) {
				struct iris_hevc_sps_info s;
				enum iris_cfg_status st = iris_hevc_inspect_sps(data + cur_off, nlen, &s);
				if (st != IRIS_CFG_OK) return st;
				if (s.bit_depth != depth) return IRIS_CFG_UNSUPPORTED;
				if (!have_sps) {
					first_sps = s;
					have_sps = true;
				} else if (s.coded_w != first_sps.coded_w || s.coded_h != first_sps.coded_h ||
				    s.crop_l != first_sps.crop_l || s.crop_r != first_sps.crop_r ||
				    s.crop_t != first_sps.crop_t || s.crop_b != first_sps.crop_b) {
					return IRIS_CFG_UNSUPPORTED;
				}
				if (s.sub_layers > max_sub_layers) max_sub_layers = s.sub_layers;
				all_nested = all_nested && s.nested;
			}
			if (!iris_append_annexb_nal(out_annexb, cap, &out_len, data + cur_off, nlen)) {
				return IRIS_CFG_BAD_DATA;
			}
			cur_off += nlen;
		}
	}

	/* ISO/IEC 14496-15 8.3.3.1.2: numTemporalLayers==0 means unknown; temporalIdNested<=sps.nested. */
	if (have_sps) {
		uint32_t hv_sub = (data[21] >> 3) & 7u;
		bool hv_nested = (data[21] & 4u) != 0u;
		if (hv_sub > max_sub_layers || (hv_nested && !all_nested)) {
			return IRIS_CFG_BAD_DATA;
		}
	}

	fmt->nal_len_size = nls;
	fmt->bit_depth = depth;
	fmt->full_range = first_sps.full_range;
	fmt->has_color_signal = first_sps.has_color_signal;
	fmt->coded_width = first_sps.coded_w;
	fmt->coded_height = first_sps.coded_h;
	*out_annexb_len = out_len;
	return IRIS_CFG_OK;
}

/* ---- VP9 vpcC & Frame Header / Superframe Inspection ----------------------------------------- */

static enum iris_cfg_status
iris_validate_vpcc(const uint8_t *data, size_t len, int32_t width, int32_t height,
    struct iris_parsed_format *fmt)
{
	if (!iris_vt_dims_supported(IRIS_CODEC_VP9, width, height)) return IRIS_CFG_UNSUPPORTED;
	if (data == NULL) {
		fmt->bit_depth = 8u;
		fmt->coded_width = ((uint32_t)width + 15u) & ~15u;
		fmt->coded_height = ((uint32_t)height + 15u) & ~15u;
		return IRIS_CFG_OK;
	}
	if (len != 12u || data[0] != 1u) return IRIS_CFG_BAD_DATA;
	uint8_t profile = data[4];
	uint8_t level = data[5];
	uint8_t bit_depth = data[6] >> 4;
	uint8_t chroma = (data[6] >> 1) & 7u;
	bool full_range = (data[6] & 1u) != 0u;
	uint16_t init_sz = (uint16_t)(((uint16_t)data[10] << 8) | data[11]);
	if ((profile != 0u && profile != 2u) || (profile == 0u && bit_depth != 8u) ||
	    (profile == 2u && bit_depth != 10u) || chroma > 1u) {
		return IRIS_CFG_UNSUPPORTED;
	}
	if (init_sz != 0u || (level != 0u && level > 52u && level != 60u)) return IRIS_CFG_UNSUPPORTED;
	fmt->bit_depth = bit_depth;
	fmt->full_range = full_range;
	fmt->has_color_signal = true;
	fmt->coded_width = ((uint32_t)width + 15u) & ~15u;
	fmt->coded_height = ((uint32_t)height + 15u) & ~15u;
	return IRIS_CFG_OK;
}

static bool
iris_vp9_parse_frame_hdr(const uint8_t *p, size_t n, bool *out_show)
{
	if (p == NULL || n == 0u) return false;
	uint8_t b0 = p[0];
	if ((b0 >> 6) != 2u) return false; /* frame_marker == 2 */
	uint8_t profile = (uint8_t)(((b0 >> 5) & 1u) | (((b0 >> 4) & 1u) << 1));
	unsigned bit_pos = (profile == 3u) ? 5u : 4u;
	if (bit_pos >= 8u) return false;
	bool show_existing = ((b0 >> (7u - bit_pos)) & 1u) != 0u;
	if (show_existing) {
		*out_show = true;
		return true;
	}
	if (n < 2u) return false;
	unsigned ft_pos = bit_pos + 1u;
	unsigned sf_pos = bit_pos + 2u;
	uint16_t w = (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
	bool keyframe = ((w >> (15u - ft_pos)) & 1u) == 0u;
	*out_show = ((w >> (15u - sf_pos)) & 1u) != 0u;
	if (keyframe && n >= 5u) {
		/* Sync code 0x498342 follows err_resilient bit (1 bit after show_frame). */
		unsigned sync_bit = sf_pos + 2u;
		uint32_t sync = 0u;
		for (unsigned i = 0; i < 24u; i++) {
			size_t bi = (sync_bit + i) >> 3;
			if (bi >= n) return false;
			sync = (sync << 1) | ((p[bi] >> (7u - ((sync_bit + i) & 7u))) & 1u);
		}
		if (sync != 0x498342u) return false;
	}
	return true;
}

static bool
iris_vp9_parse_au(const uint8_t *p, size_t n, bool *out_show)
{
	if (p == NULL || n == 0u) return false;
	uint8_t marker = p[n - 1u];
	if ((marker & 0xe0u) == 0xc0u) {
		uint32_t bps = ((marker >> 3) & 3u) + 1u;
		uint32_t cnt = (marker & 7u) + 1u;
		size_t idx_sz = 2u + (size_t)cnt * bps;
		if (n > idx_sz && p[n - idx_sz] == marker) {
			const uint8_t *idx = p + (n - idx_sz + 1u);
			uint32_t sizes[8] = {0};
			uint64_t sum = 0u;
			for (uint32_t i = 0; i < cnt; i++) {
				uint32_t sz = 0u;
				for (uint32_t b = 0; b < bps; b++) sz |= (uint32_t)idx[i * bps + b] << (8u * b);
				sizes[i] = sz;
				sum += sz;
			}
			if (sum == (uint64_t)(n - idx_sz)) {
				bool any_show = false;
				size_t off = 0u;
				for (uint32_t i = 0; i < cnt; i++) {
					bool sub_show = false;
					if (sizes[i] == 0u || !iris_vp9_parse_frame_hdr(p + off, sizes[i], &sub_show)) {
						return false;
					}
					any_show = any_show || sub_show;
					off += sizes[i];
				}
				*out_show = any_show;
				return true;
			}
		}
	}
	return iris_vp9_parse_frame_hdr(p, n, out_show);
}

/* ---- AV1 av1C & OBU Walker ------------------------------------------------------------------- */

struct iris_av1_walk {
	bool has_seq_hdr;
	bool has_frame;
	bool show_frame;
	bool reduced_still;
	const uint8_t *seq_hdr;
	size_t seq_hdr_len;
};

static bool
iris_av1_walk_obus(const uint8_t *p, size_t n, bool init_reduced_still, struct iris_av1_walk *out)
{
	if (p == NULL || n == 0u) return false;
	struct iris_av1_walk w;
	memset(&w, 0, sizeof(w));
	w.reduced_still = init_reduced_still;
	size_t at = 0u;
	while (at < n) {
		uint8_t hdr = p[at++];
		if ((hdr & 0x80u) != 0u) return false;
		uint8_t type = (hdr >> 3) & 0x0fu;
		bool ext = (hdr & 0x04u) != 0u;
		bool has_size = (hdr & 0x02u) != 0u;
		if (!has_size) return false;
		if (ext) {
			if (at >= n) return false;
			at++;
		}
		uint64_t obu_sz = 0u;
		unsigned shift = 0u;
		bool done = false;
		for (unsigned i = 0; i < 8u && at < n; i++) {
			uint8_t byte = p[at++];
			obu_sz |= (uint64_t)(byte & 0x7fu) << shift;
			if ((byte & 0x80u) == 0u) { done = true; break; }
			shift += 7u;
		}
		if (!done || obu_sz > n - at) return false;
		if (type == 1u) {
			w.has_seq_hdr = true;
			w.seq_hdr = p + at;
			w.seq_hdr_len = (size_t)obu_sz;
			if (obu_sz > 0u) w.reduced_still = (p[at] & 0x08u) != 0u;
		} else if (type == 3u || type == 6u) {
			/* OBU_FRAME_HEADER (3) or OBU_FRAME (6); OBU_TILE_GROUP (4) is not a frame header. */
			w.has_frame = true;
			if (w.reduced_still) {
				w.show_frame = true;
			} else if (obu_sz > 0u) {
				uint8_t b0 = p[at];
				if ((b0 & 0x80u) != 0u || (b0 & 0x10u) != 0u) w.show_frame = true;
			}
		}
		at += (size_t)obu_sz;
	}
	if (out != NULL) *out = w;
	return at == n;
}

static void
iris_av1_parse_seq_color(const uint8_t *p, size_t n, bool *out_full_range, bool *out_has_color)
{
	if (p == NULL || n < 4u) return;
	struct iris_bits b;
	iris_bits_init(&b, p, n);
	/* Raw bits without H.264 emulation-prevention skipping. */
	uint32_t bit_pos = 0u;
	bool ok = true;
#define AV1_READ(k) ({ \
	uint32_t _v = 0u; \
	for (unsigned _i = 0; _i < (k) && ok; _i++) { \
		size_t _bi = bit_pos >> 3; \
		if (_bi >= n) { ok = false; break; } \
		_v = (_v << 1) | ((p[_bi] >> (7u - (bit_pos & 7u))) & 1u); \
		bit_pos++; \
	} _v; })
	uint32_t seq_prof = AV1_READ(3u);
	(void)AV1_READ(1u);
	bool reduced = AV1_READ(1u) != 0u;
	if (reduced) {
		(void)AV1_READ(5u);
	} else {
		bool timing = AV1_READ(1u) != 0u;
		bool dec_model = false;
		uint32_t bdl = 0u;
		if (timing) {
			(void)AV1_READ(32u); (void)AV1_READ(32u);
			if (AV1_READ(1u)) {
				unsigned z = 0u;
				while (ok && !AV1_READ(1u)) { if (++z >= 32u) ok = false; }
				if (ok && z > 0u) (void)AV1_READ(z);
			}
			dec_model = AV1_READ(1u) != 0u;
			if (dec_model) { bdl = AV1_READ(5u) + 1u; (void)AV1_READ(32u); (void)AV1_READ(10u); }
		}
		bool init_delay = AV1_READ(1u) != 0u;
		uint32_t op_cnt = AV1_READ(5u);
		for (uint32_t i = 0; i <= op_cnt && ok; i++) {
			(void)AV1_READ(12u);
			uint32_t lvl = AV1_READ(5u);
			if (lvl > 7u) (void)AV1_READ(1u);
			if (dec_model && AV1_READ(1u)) { (void)AV1_READ(bdl); (void)AV1_READ(bdl); (void)AV1_READ(1u); }
			if (init_delay && AV1_READ(1u)) (void)AV1_READ(4u);
		}
	}
	uint32_t wb = AV1_READ(4u) + 1u, hb = AV1_READ(4u) + 1u;
	(void)AV1_READ(wb); (void)AV1_READ(hb);
	if (!reduced && AV1_READ(1u)) (void)AV1_READ(7u);
	(void)AV1_READ(3u);
	if (!reduced) {
		(void)AV1_READ(4u);
		bool oh = AV1_READ(1u) != 0u;
		if (oh) (void)AV1_READ(2u);
		uint32_t fs = 2u;
		if (!AV1_READ(1u)) fs = AV1_READ(1u);
		if (fs > 0u && !AV1_READ(1u)) (void)AV1_READ(1u);
		if (oh) (void)AV1_READ(3u);
	}
	(void)AV1_READ(3u);
	bool high_bd = AV1_READ(1u) != 0u;
	if (seq_prof == 2u && high_bd) (void)AV1_READ(1u);
	bool mono = (seq_prof != 1u) ? (AV1_READ(1u) != 0u) : false;
	bool cdesc = AV1_READ(1u) != 0u;
	uint32_t prim = 2u, xfer = 2u, mat = 2u;
	if (cdesc) { prim = AV1_READ(8u); xfer = AV1_READ(8u); mat = AV1_READ(8u); }
	if (!ok || mono || (prim == 1u && xfer == 13u && mat == 0u)) return;
	bool full_range = AV1_READ(1u) != 0u;
	if (ok) {
		*out_full_range = full_range;
		*out_has_color = true;
	}
#undef AV1_READ
	(void)b;
}

static enum iris_cfg_status
iris_validate_av1c(const uint8_t *data, size_t len, int32_t width, int32_t height,
    struct iris_parsed_format *fmt, uint8_t *out_obus, size_t cap, size_t *out_obus_len)
{
	if (!iris_vt_dims_supported(IRIS_CODEC_AV1, width, height)) return IRIS_CFG_UNSUPPORTED;
	if (data == NULL) {
		fmt->bit_depth = 8u;
		fmt->coded_width = ((uint32_t)width + 15u) & ~15u;
		fmt->coded_height = ((uint32_t)height + 15u) & ~15u;
		*out_obus_len = 0u;
		return IRIS_CFG_OK;
	}
	if (len < 4u || data[0] != 0x81u) return IRIS_CFG_BAD_DATA;
	uint8_t profile = (data[1] >> 5) & 7u;
	uint8_t level = data[1] & 31u;
	bool high_bd = (data[2] & 0x40u) != 0u;
	bool twelve_bit = (data[2] & 0x20u) != 0u;
	bool mono = (data[2] & 0x10u) != 0u;
	bool sub_x = (data[2] & 0x08u) != 0u;
	bool sub_y = (data[2] & 0x04u) != 0u;
	/* AV1 Spec 6.4.1: seq_level_idx == 31 means unconstrained; map within VPU max level 6.1 (17). */
	if (profile != 0u || (level > 17u && level != 31u) || twelve_bit || mono || !sub_x || !sub_y) {
		return IRIS_CFG_UNSUPPORTED;
	}
	size_t obu_len = len - 4u;
	if (obu_len > cap) return IRIS_CFG_BAD_DATA;
	struct iris_av1_walk cw;
	memset(&cw, 0, sizeof(cw));
	if (obu_len > 0u) {
		if (!iris_av1_walk_obus(data + 4u, obu_len, false, &cw)) return IRIS_CFG_BAD_DATA;
		if (out_obus != NULL) memcpy(out_obus, data + 4u, obu_len);
		if (cw.seq_hdr != NULL && cw.seq_hdr_len > 0u) {
			iris_av1_parse_seq_color(cw.seq_hdr, cw.seq_hdr_len,
			    &fmt->full_range, &fmt->has_color_signal);
		}
	}
	fmt->bit_depth = high_bd ? 10u : 8u;
	fmt->reduced_still = cw.reduced_still;
	fmt->coded_width = ((uint32_t)width + 15u) & ~15u;
	fmt->coded_height = ((uint32_t)height + 15u) & ~15u;
	*out_obus_len = obu_len;
	return IRIS_CFG_OK;
}

/* ---- VPU-Aligned IOSurface PixelBuffer Attributes -------------------------------------------- */

static struct iris_surface_attrs
iris_calc_surface_attrs(uint32_t width, uint32_t height, uint32_t coded_width,
    uint32_t coded_height, uint8_t bit_depth)
{
	struct iris_surface_attrs a;
	memset(&a, 0, sizeof(a));
	uint32_t sample_bytes = (bit_depth == 10u) ? 2u : 1u;
	uint32_t bpr_align = (bit_depth == 10u) ? 256u : 128u;
	uint32_t want_w = coded_width > width ? coded_width : width;
	uint32_t want_h = coded_height > height ? coded_height : height;
	uint32_t scanlines = (want_h + 31u) & ~31u;
	uint32_t active_stride = (width * sample_bytes + bpr_align - 1u) & ~(bpr_align - 1u);
	uint32_t coded_stride = (want_w * sample_bytes + bpr_align - 1u) & ~(bpr_align - 1u);
	uint64_t picture = (uint64_t)coded_stride * (scanlines + scanlines / 2u);
	uint64_t alloc_bytes = (picture + 4095ULL) & ~4095ULL;
	a.bytes_per_row_align = bpr_align;
	a.plane_align = 4096u;
	a.allocation_bytes = alloc_bytes <= UINT32_MAX ? (uint32_t)alloc_bytes : 0u;
	a.extended_bottom = scanlines > height ? (scanlines - height) : 0u;
	a.extended_right = coded_stride > active_stride ? (want_w - width) : 0u;
	return a;
}

#ifdef IRIS_VT_HOST_TEST
static bool
iris_parse_hvcc(const uint8_t *data, size_t len, uint8_t *out_nal_len_size,
    uint8_t *out_annexb, size_t cap, size_t *out_annexb_len)
{
	if (data == NULL || len < 23u) {
		return false;
	}
	*out_nal_len_size = (uint8_t)((data[21] & 0x03u) + 1u);
	if (*out_nal_len_size == 3u) {
		return false;
	}
	uint8_t num_arrays = data[22];
	size_t off = 23u;
	size_t out_len = 0;
	for (uint8_t a = 0; a < num_arrays; a++) {
		if (off + 3u > len) {
			return false;
		}
		uint16_t num_nalus = (uint16_t)(((uint16_t)data[off + 1u] << 8) | data[off + 2u]);
		off += 3u;
		for (uint16_t i = 0; i < num_nalus; i++) {
			if (off + 2u > len) {
				return false;
			}
			uint16_t nlen = (uint16_t)(((uint16_t)data[off] << 8) | data[off + 1u]);
			off += 2u;
			if (off + nlen > len || !iris_append_annexb_nal(out_annexb, cap, &out_len, data + off, nlen)) {
				return false;
			}
			off += nlen;
		}
	}
	*out_annexb_len = out_len;
	return true;
}
#endif
