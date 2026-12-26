#!/usr/bin/env python3
"""Host unit tests for annibale_avc_vui.h and camera_pool_policy.h (Wave 5 Track I3)."""

from pathlib import Path
import subprocess
import tempfile
import unittest

USERLAND_ROOT = Path(__file__).resolve().parents[2]
INJECT_DIR = USERLAND_ROOT / "userland" / "src" / "inject"
SERVICES_DIR = USERLAND_ROOT / "userland" / "src" / "services"

HARNESS = r"""
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "annibale_avc_vui.h"
#include "camera_pool_policy.h"

struct bit_writer {
	uint8_t buf[256];
	size_t bits;
};

static void
bw_put(struct bit_writer *w, uint32_t val, unsigned count)
{
	for (unsigned i = 0; i < count; i++) {
		unsigned bit = (val >> (count - 1u - i)) & 1u;
		size_t idx = w->bits++;
		if (bit) {
			w->buf[idx >> 3] |= (uint8_t)(1u << (7u - (idx & 7u)));
		}
	}
}

static void
bw_ue(struct bit_writer *w, uint32_t v)
{
	uint32_t code = v + 1u;
	unsigned bits = 0u;
	for (uint32_t t = code; t > 0u; t >>= 1) {
		bits++;
	}
	bw_put(w, 0u, bits - 1u);
	bw_put(w, code, bits);
}

static size_t
bw_finish_nal(struct bit_writer *w, uint8_t nal_hdr, uint8_t *nal_out, size_t cap)
{
	bw_put(w, 1u, 1u); /* rbsp_stop_one_bit */
	while ((w->bits & 7u) != 0u) {
		bw_put(w, 0u, 1u);
	}
	size_t rbsp_len = w->bits >> 3;
	nal_out[0] = nal_hdr;
	size_t out = 1u;
	unsigned zeros = 0u;
	for (size_t i = 0; i < rbsp_len; i++) {
		uint8_t b = w->buf[i];
		if (zeros == 2u && b <= 3u) {
			assert(out < cap);
			nal_out[out++] = 0x03u;
			zeros = 0u;
		}
		assert(out < cap);
		nal_out[out++] = b;
		zeros = (b == 0u) ? (zeros + 1u) : 0u;
	}
	return out;
}

static size_t
build_test_sps(uint8_t profile_idc, bool frame_mbs_only, bool with_vui, bool with_timing,
    bool with_hrd, bool with_color, bool with_restriction, uint8_t *out, size_t cap)
{
	struct bit_writer w;
	memset(&w, 0, sizeof(w));
	bw_put(&w, profile_idc, 8u);
	bw_put(&w, 0x00u, 8u); /* constraints */
	bw_put(&w, 41u, 8u);   /* level 4.1 */
	bw_ue(&w, 0u);         /* sps_id */
	if (profile_idc == 100u) {
		bw_ue(&w, 1u); /* chroma_format_idc = 4:2:0 */
		bw_ue(&w, 0u); /* bit_depth_luma_minus8 */
		bw_ue(&w, 0u); /* bit_depth_chroma_minus8 */
		bw_put(&w, 0u, 1u); /* qpprime_y_zero_transform_bypass */
		bw_put(&w, 0u, 1u); /* seq_scaling_matrix_present */
	}
	bw_ue(&w, 4u); /* log2_max_frame_num_minus4 */
	bw_ue(&w, 0u); /* poc_type = 0 */
	bw_ue(&w, 4u); /* log2_max_pic_order_cnt_lsb_minus4 */
	bw_ue(&w, 2u); /* max_num_ref_frames */
	bw_put(&w, 0u, 1u); /* gaps_in_frame_num */
	bw_ue(&w, 119u); /* 1920/16 - 1 */
	bw_ue(&w, 67u);  /* 1088/16 - 1 */
	bw_put(&w, frame_mbs_only ? 1u : 0u, 1u);
	if (!frame_mbs_only) {
		bw_put(&w, 0u, 1u); /* mb_adaptive_frame_field_flag */
	}
	bw_put(&w, 1u, 1u); /* direct_8x8_inference */
	bw_put(&w, 1u, 1u); /* frame_cropping_flag */
	bw_ue(&w, 0u);
	bw_ue(&w, 0u);
	bw_ue(&w, 0u);
	bw_ue(&w, 4u); /* crop 8 px bottom -> 1080 */
	bw_put(&w, with_vui ? 1u : 0u, 1u);
	if (with_vui) {
		bw_put(&w, 0u, 1u); /* aspect_ratio_info_present */
		bw_put(&w, 0u, 1u); /* overscan_info_present */
		bw_put(&w, with_color ? 1u : 0u, 1u);
		if (with_color) {
			bw_put(&w, 5u, 3u); /* video_format */
			bw_put(&w, 0u, 1u); /* video_full_range_flag = 0 */
			bw_put(&w, 1u, 1u); /* colour_description_present */
			bw_put(&w, 1u, 8u); /* BT.709 */
			bw_put(&w, 1u, 8u);
			bw_put(&w, 1u, 8u);
		}
		bw_put(&w, 0u, 1u); /* chroma_loc_info_present */
		bw_put(&w, with_timing ? 1u : 0u, 1u);
		if (with_timing) {
			bw_put(&w, 1u, 32u);
			bw_put(&w, 60u, 32u);
			bw_put(&w, 1u, 1u);
		}
		bw_put(&w, with_hrd ? 1u : 0u, 1u); /* nal_hrd */
		bw_put(&w, 0u, 1u); /* vcl_hrd */
		bw_put(&w, 0u, 1u); /* pic_struct_present */
		bw_put(&w, with_restriction ? 1u : 0u, 1u);
		if (with_restriction) {
			bw_put(&w, 1u, 1u);
			bw_ue(&w, 0u);
			bw_ue(&w, 0u);
			bw_ue(&w, 10u);
			bw_ue(&w, 10u);
			bw_ue(&w, 0u);
			bw_ue(&w, 2u);
		}
	}
	return bw_finish_nal(&w, 0x67u, out, cap);
}

static void
verify_timed_sps(const uint8_t *nal, size_t len, uint32_t expected_fps, bool expect_restriction)
{
	assert(len >= 12u && nal[0] == 0x67u);
	/* Ensure output NAL contains no unescaped 00 00 00..02 sequences. */
	uint8_t rbsp[256];
	size_t rlen = 0u;
	unsigned zeros = 0u;
	for (size_t i = 1u; i < len; i++) {
		if (zeros == 2u) {
			assert(nal[i] >= 3u);
			if (nal[i] == 3u) {
				assert(i + 1u < len && nal[i + 1u] <= 3u);
				zeros = 0u;
				continue;
			}
		}
		rbsp[rlen++] = nal[i];
		zeros = (nal[i] == 0u) ? (zeros + 1u) : 0u;
	}
	assert(rlen > 0u && rbsp[rlen - 1u] != 0u);
	size_t stop = rlen * 8u - 1u - (size_t)__builtin_ctz((unsigned)rbsp[rlen - 1u]);
	struct annibale_bit_reader br = { rbsp, 0u, stop, false };
	uint32_t prof = annibale_br_read_bits(&br, 8u);
	(void)annibale_br_read_bits(&br, 16u);
	(void)annibale_br_read_ue(&br);
	if (prof == 100u) {
		assert(annibale_br_read_ue(&br) == 1u);
		assert(annibale_br_read_ue(&br) == 0u);
		assert(annibale_br_read_ue(&br) == 0u);
		assert(annibale_br_read_bits(&br, 2u) == 0u);
	}
	(void)annibale_br_read_ue(&br);
	assert(annibale_br_read_ue(&br) == 0u);
	(void)annibale_br_read_ue(&br);
	(void)annibale_br_read_ue(&br);
	(void)annibale_br_read_bits(&br, 1u);
	assert(annibale_br_read_ue(&br) == 119u);
	assert(annibale_br_read_ue(&br) == 67u);
	assert(annibale_br_read_bits(&br, 1u) == 1u);
	assert(annibale_br_read_bits(&br, 1u) == 1u);
	assert(annibale_br_read_bits(&br, 1u) == 1u);
	for (int i = 0; i < 4; i++) (void)annibale_br_read_ue(&br);
	assert(annibale_br_read_bits(&br, 1u) == 1u); /* vui */
	assert(annibale_br_read_bits(&br, 1u) == 0u); /* aspect */
	assert(annibale_br_read_bits(&br, 1u) == 0u); /* overscan */
	if (annibale_br_read_bits(&br, 1u)) {
		(void)annibale_br_read_bits(&br, 4u);
		if (annibale_br_read_bits(&br, 1u)) (void)annibale_br_read_bits(&br, 24u);
	}
	assert(annibale_br_read_bits(&br, 1u) == 0u); /* chroma_loc */
	assert(annibale_br_read_bits(&br, 1u) == 1u); /* timing_info_present_flag */
	assert(annibale_br_read_bits(&br, 32u) == 1u);
	assert(annibale_br_read_bits(&br, 32u) == 2u * expected_fps);
	assert(annibale_br_read_bits(&br, 1u) == 0u); /* fixed_frame_rate_flag = 0 */
	assert(annibale_br_read_bits(&br, 2u) == 0u); /* hrd = 0 */
	assert(annibale_br_read_bits(&br, 1u) == 0u); /* pic_struct = 0 */
	uint32_t restr = annibale_br_read_bits(&br, 1u);
	assert(restr == (expect_restriction ? 1u : 0u));
	if (restr) {
		assert(annibale_br_read_bits(&br, 1u) == 1u);
		assert(annibale_br_read_ue(&br) == 0u);
		assert(annibale_br_read_ue(&br) == 0u);
		assert(annibale_br_read_ue(&br) == 10u);
		assert(annibale_br_read_ue(&br) == 10u);
		assert(annibale_br_read_ue(&br) == 0u);
		assert(annibale_br_read_ue(&br) == 2u);
	}
	assert(!br.overflow && br.bit_pos == stop);
}

static void
test_sps_vui_timing_injection(void)
{
	uint8_t sps[256], timed[256];
	uint8_t profiles[3] = { 66u, 77u, 100u };
	for (size_t p = 0; p < 3; p++) {
		size_t n = build_test_sps(profiles[p], true, true, false, false, true, true, sps, sizeof(sps));
		size_t out_n = annibale_avc_sps_inject_vui_timing(sps, n, 30u, timed, sizeof(timed));
		assert(out_n > n);
		verify_timed_sps(timed, out_n, 30u, true);

		/* Re-injecting on already-timed SPS must return 0 (existing clock wins). */
		uint8_t again[256];
		assert(annibale_avc_sps_inject_vui_timing(timed, out_n, 60u, again, sizeof(again)) == 0u);

		/* 60 fps clock check without restriction. */
		size_t n2 = build_test_sps(profiles[p], true, true, false, false, false, false, sps, sizeof(sps));
		size_t out2 = annibale_avc_sps_inject_vui_timing(sps, n2, 60u, timed, sizeof(timed));
		assert(out2 > n2);
		verify_timed_sps(timed, out2, 60u, false);
	}

	/* Fail-closed cases: no VUI, existing timing, HRD, interlaced, unsupported profile, bad fps, small cap. */
	size_t n_novui = build_test_sps(100u, true, false, false, false, false, false, sps, sizeof(sps));
	assert(annibale_avc_sps_inject_vui_timing(sps, n_novui, 30u, timed, sizeof(timed)) == 0u);

	size_t n_timed = build_test_sps(100u, true, true, true, false, false, false, sps, sizeof(sps));
	assert(annibale_avc_sps_inject_vui_timing(sps, n_timed, 30u, timed, sizeof(timed)) == 0u);

	size_t n_hrd = build_test_sps(100u, true, true, false, true, false, false, sps, sizeof(sps));
	assert(annibale_avc_sps_inject_vui_timing(sps, n_hrd, 30u, timed, sizeof(timed)) == 0u);

	size_t n_inter = build_test_sps(100u, false, true, false, false, false, false, sps, sizeof(sps));
	assert(annibale_avc_sps_inject_vui_timing(sps, n_inter, 30u, timed, sizeof(timed)) == 0u);

	size_t n_hi10 = build_test_sps(110u, true, true, false, false, false, false, sps, sizeof(sps));
	assert(annibale_avc_sps_inject_vui_timing(sps, n_hi10, 30u, timed, sizeof(timed)) == 0u);

	size_t n_ok = build_test_sps(100u, true, true, false, false, true, true, sps, sizeof(sps));
	assert(annibale_avc_sps_inject_vui_timing(sps, n_ok, 0u, timed, sizeof(timed)) == 0u);
	assert(annibale_avc_sps_inject_vui_timing(sps, n_ok, 241u, timed, sizeof(timed)) == 0u);
	assert(annibale_avc_sps_inject_vui_timing(sps, n_ok, 30u, timed, 10u) == 0u);
	assert(annibale_avc_sps_inject_vui_timing(sps, 4u, 30u, timed, sizeof(timed)) == 0u);
	sps[0] = 0x68u; /* PPS, not SPS */
	assert(annibale_avc_sps_inject_vui_timing(sps, n_ok, 30u, timed, sizeof(timed)) == 0u);
}

static void
test_nv12_full_to_video_lut(void)
{
	uint8_t y_lut[256], uv_lut[256];
	annibale_nv12_full_to_video_lut_init(y_lut, uv_lut);
	assert(y_lut[0] == 16u && y_lut[255] == 235u);
	assert(uv_lut[0] == 16u && uv_lut[128] == 128u && uv_lut[255] == 240u);

	/* Strided plane conversion preserves row padding sentinel. */
	uint8_t src[16] = { 0, 128, 255, 0xaa, 0xbb, 0xcc, 0xdd, 0xee,
	                    255, 0, 128, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
	uint8_t dst[12];
	memset(dst, 0x55, sizeof(dst));
	annibale_nv12_apply_lut_scalar(src, 8u, dst, 6u, 3u, 2u, y_lut);
	assert(dst[0] == 16u && dst[1] == y_lut[128] && dst[2] == 235u);
	assert(dst[3] == 0x55u && dst[4] == 0x55u && dst[5] == 0x55u);
	assert(dst[6] == 235u && dst[7] == 16u && dst[8] == y_lut[128]);
	assert(dst[9] == 0x55u);
}

static void
test_camera_pool_and_preview_skip(void)
{
	struct annibale_cam_pool_state pool;
	annibale_cam_pool_reset(&pool);
	/* Steady preview = 6 */
	assert(annibale_cam_pool_limit(&pool, false, 30.0) == 6u);
	assert(annibale_cam_pool_limit(&pool, false, 60.0) == 6u);

	/* 30 fps recording expands to 18 and holds for 3 drain frames after stop */
	assert(annibale_cam_pool_limit(&pool, true, 30.0) == 18u);
	assert(annibale_cam_pool_limit(&pool, false, 30.0) == 18u);
	assert(annibale_cam_pool_limit(&pool, false, 30.0) == 18u);
	assert(annibale_cam_pool_limit(&pool, false, 30.0) == 18u);
	assert(annibale_cam_pool_limit(&pool, false, 30.0) == 6u);

	/* 60 fps recording expands to 32 and holds 32 across 3 drain frames */
	assert(annibale_cam_pool_limit(&pool, true, 60.0) == 32u);
	assert(annibale_cam_pool_limit(&pool, false, 30.0) == 32u);
	assert(annibale_cam_pool_limit(&pool, false, 30.0) == 32u);
	assert(annibale_cam_pool_limit(&pool, false, 30.0) == 32u);
	assert(annibale_cam_pool_limit(&pool, false, 30.0) == 6u);

	/* Preview late-frame skip: 30 fps stream (cadence 60 ms) */
	struct annibale_preview_skip_state skip;
	annibale_preview_skip_reset(&skip);
	assert(!annibale_preview_should_skip(&skip, 10.000, 9.990));
	assert(!annibale_preview_should_skip(&skip, 10.033, 10.023));
	/* Backlog > 100 ms: first stale frame within 60 ms of 10.033 is skipped */
	assert(annibale_preview_should_skip(&skip, 10.060, 9.900));
	assert(annibale_preview_should_skip(&skip, 10.080, 9.933));
	/* Once >= 60 ms elapsed since last render (10.033 -> 10.100), catch-up frame renders */
	assert(!annibale_preview_should_skip(&skip, 10.100, 9.966));
	/* Next stale frame 20 ms later is skipped again */
	assert(annibale_preview_should_skip(&skip, 10.120, 10.000));

	/* 60 fps stream (dt=16.7 ms -> cadence 30 ms) */
	annibale_preview_skip_reset(&skip);
	assert(!annibale_preview_should_skip(&skip, 20.000, 19.990));
	assert(!annibale_preview_should_skip(&skip, 20.017, 20.007));
	assert(!annibale_preview_should_skip(&skip, 20.033, 20.023));
	/* Stale frame 15 ms after 20.033 skipped; 35 ms after 20.033 renders */
	assert(annibale_preview_should_skip(&skip, 20.048, 19.900));
	assert(!annibale_preview_should_skip(&skip, 20.068, 19.917));
	/* NaN / NULL fail-safe */
	assert(!annibale_preview_should_skip(NULL, 1.0, 0.0));
	assert(!annibale_preview_should_skip(&skip, NAN, 1.0));
}

int
main(void)
{
	test_sps_vui_timing_injection();
	test_nv12_full_to_video_lut();
	test_camera_pool_and_preview_skip();
	printf("test-avc-vui-and-pool: PASS\n");
	return 0;
}
"""


class AvcVuiAndPoolTest(unittest.TestCase):
    def test_avc_vui_and_camera_pool_host(self):
        with tempfile.TemporaryDirectory(prefix="avc-vui-pool-") as tmp:
            src = Path(tmp) / "harness.c"
            exe = Path(tmp) / "harness"
            src.write_text(HARNESS, encoding="utf-8")
            subprocess.run(
                [
                    "clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    f"-I{INJECT_DIR}", f"-I{SERVICES_DIR}",
                    str(src), "-lm", "-o", str(exe),
                ],
                check=True,
            )
            res = subprocess.run([str(exe)], capture_output=True, text=True, check=True)
            self.assertIn("PASS", res.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
