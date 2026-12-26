#!/usr/bin/env python3
"""Host unit tests for avfcapture_caps.inc and media_video_caps.inc (GH #34 camera video caps)."""

from pathlib import Path
import subprocess
import tempfile
import unittest

USERLAND_ROOT = Path(__file__).resolve().parents[2]
INJECT_DIR = USERLAND_ROOT / "userland" / "src" / "inject"

HARNESS = r"""
#define ANNIBALE_AVFCAPTURE_CAPS_HOST_TEST 1
#define ANNIBALE_MEDIA_VIDEO_CAPS_HOST_TEST 1
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <CoreFoundation/CoreFoundation.h>

#include "avfcapture_caps.inc"
#include "media_video_caps.inc"

static int64_t
get_i64(CFDictionaryRef d, CFStringRef key)
{
	CFTypeRef v = CFDictionaryGetValue(d, key);
	assert(v != NULL && CFGetTypeID(v) == CFNumberGetTypeID());
	int64_t out = -1;
	assert(CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &out));
	return out;
}

static void
put_i64(CFMutableDictionaryRef d, CFStringRef key, int64_t val)
{
	CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &val);
	assert(n != NULL);
	CFDictionarySetValue(d, key, n);
	CFRelease(n);
}

static void
test_decode_23g90_avgestalt_opcodes(void)
{
	/* Exact 23G90 AVFCapture _AVGestaltGetIntegerAnswer (0x1aaf81c70) 14-word prologue. */
	static const uint32_t k23G90[14] = {
		0xd503237fu, /* pacibsp */
		0xa9be4ff4u, /* stp x20, x19, [sp, #-0x20]! */
		0xa9017bfdu, /* stp x29, x30, [sp, #0x10] */
		0x910043fdu, /* add x29, sp, #0x10 */
		0xaa0003f3u, /* mov x19, x0 */
		0xd0210988u, /* adrp x8, #0x1ed0b3000 */
		0xf9427108u, /* ldr x8, [x8, #0x4e0] */
		0xb100051fu, /* cmn x8, #1 */
		0x54000221u, /* b.ne #0x1aaf81cd4 */
		0xd0210988u, /* adrp x8, #0x1ed0b3000 */
		0xf9426900u, /* ldr x0, [x8, #0x4d0] */
		0xaa1303e2u, /* mov x2, x19 */
		0x94065ff8u, /* bl objectForKey: */
		0xb4000100u, /* cbz x0, ... */
	};
	const uintptr_t base = 0x1aaf81c70ull;
	uintptr_t slot = annibale_avf_decode_int_dict_slot(k23G90, 14u, base);
	assert(slot == 0x1ed0b34d0ull);

	/* Fail closed on NULL, short slice, or any mutated opcode. */
	assert(annibale_avf_decode_int_dict_slot(NULL, 14u, base) == 0u);
	assert(annibale_avf_decode_int_dict_slot(k23G90, 3u, base) == 0u);
	assert(annibale_avf_decode_int_dict_slot(k23G90, 10u, base) == 0u);

	uint32_t mutated[14];
	/* 1. Mutate cmn x8, #1 */
	memcpy(mutated, k23G90, sizeof(mutated));
	mutated[7] = 0xb100091fu;
	assert(annibale_avf_decode_int_dict_slot(mutated, 14u, base) == 0u);

	/* 2. Mutate b.ne -> b.eq */
	memcpy(mutated, k23G90, sizeof(mutated));
	mutated[8] = 0x54000220u;
	assert(annibale_avf_decode_int_dict_slot(mutated, 14u, base) == 0u);

	/* 3. Mutate adrp x8 -> adrp x9 */
	memcpy(mutated, k23G90, sizeof(mutated));
	mutated[9] = 0xd0210989u;
	assert(annibale_avf_decode_int_dict_slot(mutated, 14u, base) == 0u);

	/* 4. Mutate ldr x0, [x8, #off] -> ldr x1, [x8, #off] */
	memcpy(mutated, k23G90, sizeof(mutated));
	mutated[10] = 0xf9426901u;
	assert(annibale_avf_decode_int_dict_slot(mutated, 14u, base) == 0u);

	/* 5. Negative PC-relative adrp offset works cleanly too. */
	uint32_t neg_seq[4] = {
		0xb100051fu,
		0x54000041u,
		0xf0ffffe8u, /* adrp x8, #-0x1000 (immlo=3, immhi=0x7ffff -> imm21=-1 -> -4096) */
		0xf9401100u, /* ldr x0, [x8, #0x20] */
	};
	assert(annibale_avf_decode_int_dict_slot(neg_seq, 4u, 0x200004000ull) == 0x200003020ull);
}

static void
test_avgestalt_align_dict(void)
{
	assert(annibale_avf_dict_is_mutable_class_name("__NSDictionaryM"));
	assert(annibale_avf_dict_is_mutable_class_name("NSMutableDictionary"));
	assert(!annibale_avf_dict_is_mutable_class_name("__NSDictionaryI"));
	assert(!annibale_avf_dict_is_mutable_class_name("__NSFrozenDictionaryM"));
	assert(!annibale_avf_dict_is_mutable_class_name(NULL));

	CFMutableDictionaryRef d = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	put_i64(d, CFSTR("AVGQCameraHDR10BitVideoCaptureMaxFPS"), 60);
	put_i64(d, CFSTR("AVGQRearFacingCameraVideoCapture4kMaxFPS"), 60);
	put_i64(d, CFSTR("AVGQFrontFacingCameraVideoCapture4kMaxFPS"), 60);
	put_i64(d, CFSTR("AVGQWideBravoCameraVideoCapture4kMaxFPS"), 60);
	put_i64(d, CFSTR("AVGQRearFacingCameraVideoCapture1080pMaxFPS"), 60);
	put_i64(d, CFSTR("AVGQRearFacingCameraVideoCapture720pMaxFPS"), 60);

	/* If hardware HEVC exists, leave everything untouched. */
	assert(annibale_avf_align_int_dict(d, true, true, true) == 0);
	assert(get_i64(d, CFSTR("AVGQCameraHDR10BitVideoCaptureMaxFPS")) == 60);
	assert(get_i64(d, CFSTR("AVGQRearFacingCameraVideoCapture4kMaxFPS")) == 60);

	/* Fail closed on immutable or NULL or missing HDR10 key. */
	assert(annibale_avf_align_int_dict(d, false, false, true) == -1);
	assert(annibale_avf_align_int_dict(NULL, true, false, true) == -1);
	assert(annibale_avf_align_int_dict(CFSTR("not-a-dict"), true, false, true) == -1);

	CFMutableDictionaryRef empty = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	assert(annibale_avf_align_int_dict(empty, true, false, true) == -1);
	CFRelease(empty);

	/* Without Iris 1080p-only cap, only HDR10Bit is zeroed. */
	assert(annibale_avf_align_int_dict(d, true, false, false) == 1);
	assert(get_i64(d, CFSTR("AVGQCameraHDR10BitVideoCaptureMaxFPS")) == 0);
	assert(get_i64(d, CFSTR("AVGQRearFacingCameraVideoCapture4kMaxFPS")) == 60);
	assert(get_i64(d, CFSTR("AVGQRearFacingCameraVideoCapture1080pMaxFPS")) == 60);

	/* With Iris 1080p-only AVC cap, HDR10Bit + all 3 4K keys are zeroed; 1080p/720p preserved. */
	put_i64(d, CFSTR("AVGQCameraHDR10BitVideoCaptureMaxFPS"), 60);
	assert(annibale_avf_align_int_dict(d, true, false, true) == 4);
	assert(get_i64(d, CFSTR("AVGQCameraHDR10BitVideoCaptureMaxFPS")) == 0);
	assert(get_i64(d, CFSTR("AVGQRearFacingCameraVideoCapture4kMaxFPS")) == 0);
	assert(get_i64(d, CFSTR("AVGQFrontFacingCameraVideoCapture4kMaxFPS")) == 0);
	assert(get_i64(d, CFSTR("AVGQWideBravoCameraVideoCapture4kMaxFPS")) == 0);
	assert(get_i64(d, CFSTR("AVGQRearFacingCameraVideoCapture1080pMaxFPS")) == 60);
	assert(get_i64(d, CFSTR("AVGQRearFacingCameraVideoCapture720pMaxFPS")) == 60);
	CFRelease(d);
}

static void
test_source_hevc_attr_align(void)
{
	/* Mutable attributes dict: clears HEVC to False, preserves HEIF True. */
	CFMutableDictionaryRef mut = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDictionarySetValue(mut, CFSTR("HEVC"), kCFBooleanTrue);
	CFDictionarySetValue(mut, CFSTR("HEIF"), kCFBooleanTrue);
	CFDictionarySetValue(mut, CFSTR("PrefersHEVC"), kCFBooleanFalse);

	CFMutableDictionaryRef owned = NULL;
	bool changed = false;

	/* With hardware HEVC, untouched. */
	CFDictionaryRef out = annibale_align_source_hevc_attr(mut, true, true, &owned, &changed);
	assert(out == mut && owned == NULL && !changed);
	assert(CFDictionaryGetValue(mut, CFSTR("HEVC")) == kCFBooleanTrue);
	assert(CFDictionaryGetValue(mut, CFSTR("HEIF")) == kCFBooleanTrue);

	/* Without hardware HEVC, mutated in-place, HEIF preserved. */
	out = annibale_align_source_hevc_attr(mut, true, false, &owned, &changed);
	assert(out == mut && owned == NULL && changed);
	assert(CFDictionaryGetValue(mut, CFSTR("HEVC")) == kCFBooleanFalse);
	assert(CFDictionaryGetValue(mut, CFSTR("HEIF")) == kCFBooleanTrue);

	/* Idempotent when already False. */
	out = annibale_align_source_hevc_attr(mut, true, false, &owned, &changed);
	assert(out == mut && owned == NULL && !changed);
	CFRelease(mut);

	/* Immutable dictionary: allocates owned mutable copy, preserves HEIF. */
	const void *keys[2] = { CFSTR("HEVC"), CFSTR("HEIF") };
	const void *vals[2] = { kCFBooleanTrue, kCFBooleanTrue };
	CFDictionaryRef imm = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 2,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	out = annibale_align_source_hevc_attr(imm, false, false, &owned, &changed);
	assert(out != imm && owned != NULL && out == owned && changed);
	assert(CFDictionaryGetValue(out, CFSTR("HEVC")) == kCFBooleanFalse);
	assert(CFDictionaryGetValue(out, CFSTR("HEIF")) == kCFBooleanTrue);
	assert(CFDictionaryGetValue(imm, CFSTR("HEVC")) == kCFBooleanTrue);
	CFRelease(owned);
	CFRelease(imm);

	/* NULL and non-dict inputs are safe no-ops. */
	assert(annibale_align_source_hevc_attr(NULL, true, false, &owned, &changed) == NULL);
	assert(owned == NULL && !changed);
	CFTypeRef str = CFSTR("abc");
	assert(annibale_align_source_hevc_attr(str, false, false, &owned, &changed) == (CFDictionaryRef)str);
	assert(owned == NULL && !changed);
}

int
main(void)
{
	test_decode_23g90_avgestalt_opcodes();
	test_avgestalt_align_dict();
	test_source_hevc_attr_align();
	printf("test-camera-video-caps: PASS\n");
	return 0;
}
"""


class CameraVideoCapsTest(unittest.TestCase):
    def test_camera_video_caps_host(self):
        with tempfile.TemporaryDirectory(prefix="cam-video-caps-") as tmp:
            src = Path(tmp) / "harness.c"
            exe = Path(tmp) / "harness"
            src.write_text(HARNESS)
            cmd = [
                "clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", str(INJECT_DIR),
                str(src), "-framework", "CoreFoundation", "-o", str(exe),
            ]
            subprocess.run(cmd, check=True)
            res = subprocess.run([str(exe)], capture_output=True, text=True, check=True)
            self.assertIn("PASS", res.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
