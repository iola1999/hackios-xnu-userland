#!/usr/bin/env python3
"""Host unit tests for same-frame multi-output picture reuse in camera_device_stream.inc."""

from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SERVICES_DIR = ROOT / "userland/src/services"
TESTS_DIR = Path(__file__).resolve().parent

HARNESS = r"""
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include "annibale_camera.h"
#include "camera_isp.h"

static _Atomic unsigned g_nv12_calls;
static _Atomic unsigned g_still_calls;
static _Atomic unsigned g_bgra_calls;

static void counted_render_nv12(const struct isp *isp, const struct annibale_camera_frame *f, const uint8_t *raw,
    uint8_t *y, size_t ys, uint8_t *uv, size_t uvs, uint32_t w, uint32_t h, uint32_t first, uint32_t end, bool video_range) {
    (void)isp; (void)f; (void)raw; (void)h;
    atomic_fetch_add(&g_nv12_calls, 1);
    uint8_t bias = video_range ? 16 : 0;
    for (uint32_t r = first; r < end; r++) {
        for (uint32_t c = 0; c < w; c++) {
            y[(size_t)r * ys + c] = (uint8_t)((bias + r * 3 + c * 5) & 0xff);
        }
    }
    for (uint32_t r = first / 2; r < end / 2; r++) {
        for (uint32_t c = 0; c < w; c++) {
            uv[(size_t)r * uvs + c] = (uint8_t)((0x40 + bias + r * 7 + c * 11) & 0xff);
        }
    }
}

static void counted_render_still_nv12(const struct isp *isp, const struct annibale_camera_frame *f, const uint8_t *raw,
    uint8_t *y, size_t ys, uint8_t *uv, size_t uvs, uint32_t w, uint32_t h, uint32_t first, uint32_t end, bool video_range) {
    (void)isp; (void)f; (void)raw; (void)video_range; (void)h;
    atomic_fetch_add(&g_still_calls, 1);
    for (uint32_t r = first; r < end; r++) {
        memset(y + (size_t)r * ys, 0xaa, w);
    }
    for (uint32_t r = first / 2; r < end / 2; r++) {
        memset(uv + (size_t)r * uvs, 0x55, w);
    }
}

static void counted_render_bgra(const struct isp *isp, const struct annibale_camera_frame *f, const uint8_t *raw,
    uint8_t *bgra, size_t stride, uint32_t w, uint32_t h, uint32_t first, uint32_t end) {
    (void)isp; (void)f; (void)raw; (void)h;
    atomic_fetch_add(&g_bgra_calls, 1);
    for (uint32_t r = first; r < end; r++) {
        for (uint32_t c = 0; c < w * 4; c++) {
            bgra[(size_t)r * stride + c] = (uint8_t)((0x20 + r * 13 + c) & 0xff);
        }
    }
}

#define isp_render_nv12 counted_render_nv12
#define isp_render_still_nv12 counted_render_still_nv12
#define isp_render_bgra counted_render_bgra
#include "camera_device.c"
#undef isp_render_nv12
#undef isp_render_still_nv12
#undef isp_render_bgra

static CVPixelBufferPoolRef make_pool(uint32_t pf, uint32_t w, uint32_t h) {
    CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(NULL, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFNumberRef n_pf = CFNumberCreate(NULL, kCFNumberSInt32Type, &pf);
    CFNumberRef n_w = CFNumberCreate(NULL, kCFNumberSInt32Type, &w);
    CFNumberRef n_h = CFNumberCreate(NULL, kCFNumberSInt32Type, &h);
    CFDictionarySetValue(attrs, kCVPixelBufferPixelFormatTypeKey, n_pf);
    CFDictionarySetValue(attrs, kCVPixelBufferWidthKey, n_w);
    CFDictionarySetValue(attrs, kCVPixelBufferHeightKey, n_h);
    CFRelease(n_pf);
    CFRelease(n_w);
    CFRelease(n_h);
    CVPixelBufferPoolRef pool = NULL;
    assert(CVPixelBufferPoolCreate(NULL, NULL, attrs, &pool) == kCVReturnSuccess && pool != NULL);
    CFRelease(attrs);
    return pool;
}

static CFDictionaryRef make_output_config(CVPixelBufferPoolRef pool) {
    CFMutableDictionaryRef cfg = CFDictionaryCreateMutable(NULL, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(cfg, CFSTR("BufferPool"), pool);
    return cfg;
}

static void assert_nv12_equal(CVPixelBufferRef a, CVPixelBufferRef b, uint32_t w, uint32_t h) {
    assert(CVPixelBufferLockBaseAddress(a, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess);
    assert(CVPixelBufferLockBaseAddress(b, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess);
    const uint8_t *ay = CVPixelBufferGetBaseAddressOfPlane(a, 0);
    const uint8_t *by = CVPixelBufferGetBaseAddressOfPlane(b, 0);
    size_t ays = CVPixelBufferGetBytesPerRowOfPlane(a, 0);
    size_t bys = CVPixelBufferGetBytesPerRowOfPlane(b, 0);
    for (uint32_t r = 0; r < h; r++) {
        assert(memcmp(ay + (size_t)r * ays, by + (size_t)r * bys, w) == 0);
    }
    const uint8_t *au = CVPixelBufferGetBaseAddressOfPlane(a, 1);
    const uint8_t *bu = CVPixelBufferGetBaseAddressOfPlane(b, 1);
    size_t aus = CVPixelBufferGetBytesPerRowOfPlane(a, 1);
    size_t bus = CVPixelBufferGetBytesPerRowOfPlane(b, 1);
    for (uint32_t r = 0; r < h / 2; r++) {
        assert(memcmp(au + (size_t)r * aus, bu + (size_t)r * bus, w) == 0);
    }
    CVPixelBufferUnlockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
    CVPixelBufferUnlockBaseAddress(a, kCVPixelBufferLock_ReadOnly);
}

static void assert_bgra_equal(CVPixelBufferRef a, CVPixelBufferRef b, uint32_t w, uint32_t h) {
    assert(CVPixelBufferLockBaseAddress(a, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess);
    assert(CVPixelBufferLockBaseAddress(b, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess);
    const uint8_t *ab = CVPixelBufferGetBaseAddress(a);
    const uint8_t *bb = CVPixelBufferGetBaseAddress(b);
    size_t as = CVPixelBufferGetBytesPerRow(a);
    size_t bs = CVPixelBufferGetBytesPerRow(b);
    for (uint32_t r = 0; r < h; r++) {
        assert(memcmp(ab + (size_t)r * as, bb + (size_t)r * bs, (size_t)w * 4) == 0);
    }
    CVPixelBufferUnlockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
    CVPixelBufferUnlockBaseAddress(a, kCVPixelBufferLock_ReadOnly);
}

int main(void) {
    struct camera cam = { .sensor = 1 };
    struct stream s = { 0 };
    s.camera = &cam;
    s.torch = -1;
    struct isp isp;
    isp_init(&isp);
    struct annibale_camera_frame frame = { .width = 128, .height = 96, .time = 1000 };
    uint8_t raw[64] = { 0 };

    /* 1. Three moving outputs with identical (PF_420V, 128x96): only 1 demosaic pass runs */
    CVPixelBufferPoolRef p0 = make_pool(PF_420V, 128, 96);
    CVPixelBufferPoolRef p1 = make_pool(PF_420V, 128, 96);
    CVPixelBufferPoolRef p2 = make_pool(PF_420V, 128, 96);
    CVPixelBufferPoolRef p_full = make_pool(PF_420F, 128, 96);
    CVPixelBufferPoolRef p_small = make_pool(PF_420V, 64, 48);
    CVPixelBufferPoolRef p_bgra0 = make_pool(PF_BGRA, 64, 48);
    CVPixelBufferPoolRef p_bgra1 = make_pool(PF_BGRA, 64, 48);
    CVPixelBufferPoolRef p_still = make_pool(PF_420V, 128, 96);

    CVPixelBufferRef got[8] = { 0 };
    CVPixelBufferRef *got_ptr = got;
    struct output outs[8] = {
        { .name = "PrimaryScaler", .config = make_output_config(p0) },
        { .name = "SecondaryScaler", .config = make_output_config(p1) },
        { .name = "IntermediateTap", .config = make_output_config(p2) },
        { .name = "SecondaryScaler", .config = make_output_config(p_full) },
        { .name = "SecondaryScaler", .config = make_output_config(p_small) },
        { .name = "PrimaryScaler", .config = make_output_config(p_bgra0) },
        { .name = "SecondaryScaler", .config = make_output_config(p_bgra1) },
        { .name = "StillImage", .config = make_output_config(p_still) },
    };
    for (int i = 0; i < 8; i++) {
        int idx = i;
        pixel_buffer_handler h = ^(CVPixelBufferRef pb, CMTime pts) {
            (void)pts;
            got_ptr[idx] = CVPixelBufferRetain(pb);
        };
        outs[i].handler = Block_copy(h);
    }

    struct frame_picture rendered[OUTPUTS];
    unsigned rendered_count = 0;

    /* Same-frame identical 420v 128x96 across 3 outputs -> 24 slices (1 render), not 72 */
    atomic_store(&g_nv12_calls, 0);
    deliver(&s, &outs[0], &isp, &frame, raw, NULL, NULL, rendered, &rendered_count);
    unsigned single_render_slices = atomic_load(&g_nv12_calls);
    assert(single_render_slices == 24 && rendered_count == 1);

    deliver(&s, &outs[1], &isp, &frame, raw, NULL, NULL, rendered, &rendered_count);
    deliver(&s, &outs[2], &isp, &frame, raw, NULL, NULL, rendered, &rendered_count);
    assert(atomic_load(&g_nv12_calls) == single_render_slices);
    assert(rendered_count == 1);
    assert_nv12_equal(got[0], got[1], 128, 96);
    assert_nv12_equal(got[0], got[2], 128, 96);

    /* Different pixel format (420f vs 420v) must NOT alias cached 420v buffer */
    deliver(&s, &outs[3], &isp, &frame, raw, NULL, NULL, rendered, &rendered_count);
    assert(atomic_load(&g_nv12_calls) == 2 * single_render_slices && rendered_count == 2);
    CVPixelBufferLockBaseAddress(got[0], kCVPixelBufferLock_ReadOnly);
    CVPixelBufferLockBaseAddress(got[3], kCVPixelBufferLock_ReadOnly);
    assert(((const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(got[0], 0))[0] == 16);
    assert(((const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(got[3], 0))[0] == 0);
    CVPixelBufferUnlockBaseAddress(got[3], kCVPixelBufferLock_ReadOnly);
    CVPixelBufferUnlockBaseAddress(got[0], kCVPixelBufferLock_ReadOnly);

    /* Different size (64x48 420v) renders independently */
    deliver(&s, &outs[4], &isp, &frame, raw, NULL, NULL, rendered, &rendered_count);
    assert(atomic_load(&g_nv12_calls) == 3 * single_render_slices && rendered_count == 3);

    /* BGRA 64x48 renders once and reuses cleanly for the second BGRA 64x48 output */
    atomic_store(&g_bgra_calls, 0);
    deliver(&s, &outs[5], &isp, &frame, raw, NULL, NULL, rendered, &rendered_count);
    unsigned single_bgra_slices = atomic_load(&g_bgra_calls);
    assert(single_bgra_slices == 24 && rendered_count == 4);
    deliver(&s, &outs[6], &isp, &frame, raw, NULL, NULL, rendered, &rendered_count);
    assert(atomic_load(&g_bgra_calls) == single_bgra_slices && rendered_count == 4);
    assert_bgra_equal(got[5], got[6], 64, 48);

    /* StillImage never reuses moving-picture cache and never overwrites it */
    atomic_store(&g_still_calls, 0);
    deliver(&s, &outs[7], &isp, &frame, raw, NULL, NULL, rendered, &rendered_count);
    assert(atomic_load(&g_still_calls) > 0 && rendered_count == 4);
    CVPixelBufferLockBaseAddress(got[7], kCVPixelBufferLock_ReadOnly);
    assert(((const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(got[7], 0))[0] == 0xaa);
    CVPixelBufferUnlockBaseAddress(got[7], kCVPixelBufferLock_ReadOnly);

    for (unsigned k = 0; k < rendered_count; k++) {
        CVPixelBufferRelease(rendered[k].pb);
    }
    for (int i = 0; i < 8; i++) {
        let_go(&outs[i]);
        Block_release(outs[i].handler);
        CFRelease(outs[i].config);
        CVPixelBufferRelease(got[i]);
    }
    CFRelease(p0); CFRelease(p1); CFRelease(p2); CFRelease(p_full);
    CFRelease(p_small); CFRelease(p_bgra0); CFRelease(p_bgra1); CFRelease(p_still);
    isp_destroy(&isp);
    return 0;
}
"""


class CameraMultiOutputReuseTest(unittest.TestCase):
    def test_same_frame_multi_output_reuse(self):
        with tempfile.TemporaryDirectory(prefix="cam-multi-out-") as tmp:
            c_path = Path(tmp) / "harness.c"
            exe = Path(tmp) / "harness"
            c_path.write_text(HARNESS, encoding="utf-8")
            subprocess.run(
                [
                    "clang",
                    "-O1",
                    "-g",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-fblocks",
                    "-fsanitize=address,undefined",
                    f"-I{SERVICES_DIR}",
                    f"-I{TESTS_DIR}",
                    str(c_path),
                    str(SERVICES_DIR / "camera_isp.c"),
                    "-framework", "CoreFoundation",
                    "-framework", "CoreMedia",
                    "-framework", "CoreVideo",
                    "-framework", "IOSurface",
                    "-o", str(exe),
                ],
                check=True,
            )
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main(verbosity=2)
