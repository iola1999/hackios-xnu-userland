/*
 * Align AVFCapture AVGestalt static V57 video capabilities with SM8750 K90 hardware
 * encoder limits (included by videotoolbox_iris.c).
 *
 * 23G90 AVFCapture's AVGestalt populates its static integer capability dictionary from a
 * compile-time table keyed by "V57" (iPhone18,3), claiming 60 fps 10-bit HDR video
 * (AVGQCameraHDR10BitVideoCaptureMaxFPS=60) and 60 fps 4K video regardless of the
 * active camera pipeline or VideoToolbox encoders. Because K90's camera pipeline outputs
 * 8-bit SDR only (V57 10-bit 'x420' Variants are stripped) and Iris H.264 encodes up to
 * 1920x1080 SDR, CameraUI requests colorSpace=2 ('x420'), matches 0 formats, and leaves
 * AVCaptureDevice.activeFormat stuck on Photo mode's 4032x3024 (12MP).
 *
 * When AVFCapture is loaded in-process and no hardware HEVC video encoder is registered,
 * trigger AVGestalt's dispatch_once cleanly, locate its mutable integer dictionary slot
 * by strictly validating AVGestaltGetIntegerAnswer's ARM64 instruction sequence (failing
 * closed on any mismatch), and zero unsupported HDR10Bit (and 4K when limited to 1080p
 * Iris AVC) capability entries.
 */
#ifndef ANNIBALE_AVFCAPTURE_CAPS_INC
#define ANNIBALE_AVFCAPTURE_CAPS_INC

#include <CoreFoundation/CoreFoundation.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#define ANN_AVF_STRIP_FN(p) ((uintptr_t)ptrauth_strip((void *)(p), ptrauth_key_asia))
#else
#define ANN_AVF_STRIP_FN(p) ((uintptr_t)(p))
#endif

/*
 * Decode the BSS/DATA global pointer slot for AVGestalt's mutable integer dictionary from
 * AVGestaltGetIntegerAnswer (23G90 0x1aaf81c70):
 *   cmn  x8, #1            (0xb100051f)
 *   b.ne <init>            ((insn & 0xff00001f) == 0x54000001)
 *   adrp x8, <page>        ((insn & 0x9f00001f) == 0x90000008)
 *   ldr  x0, [x8, #imm*8]  ((insn & 0xffc003ff) == 0xf9400100)
 * Returns 0 on any opcode mismatch (fail closed).
 */
static uintptr_t
annibale_avf_decode_int_dict_slot(const uint32_t *insns, size_t count, uintptr_t base_pc)
{
	if (insns == NULL || count < 4u) {
		return 0u;
	}
	for (size_t i = 0; i + 3u < count; i++) {
		uint32_t i_cmn = insns[i];
		uint32_t i_bne = insns[i + 1u];
		uint32_t i_adrp = insns[i + 2u];
		uint32_t i_ldr = insns[i + 3u];
		if (i_cmn != 0xb100051fu ||
		    (i_bne & 0xff00001fu) != 0x54000001u ||
		    (i_adrp & 0x9f00001fu) != 0x90000008u ||
		    (i_ldr & 0xffc003ffu) != 0xf9400100u) {
			continue;
		}
		uint64_t u21 = ((((uint64_t)(i_adrp >> 5) & 0x7ffffu) << 2) |
		    (((uint64_t)i_adrp >> 29) & 0x3u));
		if ((u21 & ((uint64_t)1u << 20)) != 0u) {
			u21 |= ~(uint64_t)0x1fffffu;
		}
		uintptr_t adrp_pc = base_pc + (i + 2u) * 4u;
		uintptr_t page = (adrp_pc & ~(uintptr_t)0xfffu) + (uintptr_t)(u21 << 12);
		uintptr_t off = (uintptr_t)(((i_ldr >> 10) & 0xfffu) * 8u);
		return page + off;
	}
	return 0u;
}

static bool
annibale_avf_dict_is_mutable_class_name(const char *cls_name)
{
	if (cls_name == NULL || strstr(cls_name, "Frozen") != NULL) {
		return false;
	}
	return strstr(cls_name, "DictionaryM") != NULL || strstr(cls_name, "Mutable") != NULL;
}

/*
 * Zero unsupported V57 integer capabilities in AVGestalt's mutable integer dictionary.
 * Returns the number of keys updated, or -1 if the dictionary failed validation.
 */
static int
annibale_avf_align_int_dict(CFTypeRef dict_obj, bool is_mutable, bool has_hw_hevc,
    bool iris_avc_1080p_only)
{
	if (has_hw_hevc) {
		return 0;
	}
	if (dict_obj == NULL || !is_mutable || CFGetTypeID(dict_obj) != CFDictionaryGetTypeID()) {
		return -1;
	}
	CFMutableDictionaryRef dict = (CFMutableDictionaryRef)dict_obj;
	CFStringRef const hdr10_key = CFSTR("AVGQCameraHDR10BitVideoCaptureMaxFPS");
	if (CFDictionaryGetValue(dict, hdr10_key) == NULL) {
		return -1;
	}
	int64_t zero_val = 0;
	CFNumberRef zero = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &zero_val);
	if (zero == NULL) {
		return -1;
	}
	int updated = 0;
	CFDictionarySetValue(dict, hdr10_key, zero);
	updated++;
	if (iris_avc_1080p_only) {
		const CFStringRef k4kKeys[] = {
			CFSTR("AVGQRearFacingCameraVideoCapture4kMaxFPS"),
			CFSTR("AVGQFrontFacingCameraVideoCapture4kMaxFPS"),
			CFSTR("AVGQWideBravoCameraVideoCapture4kMaxFPS"),
		};
		for (size_t i = 0; i < sizeof(k4kKeys) / sizeof(k4kKeys[0]); i++) {
			if (CFDictionaryGetValue(dict, k4kKeys[i]) != NULL) {
				CFDictionarySetValue(dict, k4kKeys[i], zero);
				updated++;
			}
		}
	}
	CFRelease(zero);
	return updated;
}

#ifndef ANNIBALE_AVFCAPTURE_CAPS_HOST_TEST
#include <dlfcn.h>

static void
annibale_avf_probe_vt_encoders(bool *has_hw_hevc_out, bool *has_iris_avc_out)
{
	*has_hw_hevc_out = false;
	*has_iris_avc_out = false;
	CFArrayRef list = NULL;
	if (VTCopyVideoEncoderList(NULL, &list) != noErr || list == NULL) {
		return;
	}
	CFIndex count = CFArrayGetCount(list);
	for (CFIndex i = 0; i < count; i++) {
		CFTypeRef item = CFArrayGetValueAtIndex(list, i);
		if (item == NULL || CFGetTypeID(item) != CFDictionaryGetTypeID()) {
			continue;
		}
		CFDictionaryRef info = (CFDictionaryRef)item;
		CFTypeRef codec = CFDictionaryGetValue(info, kVTVideoEncoderList_CodecType);
		CFTypeRef hw = CFDictionaryGetValue(info, kVTVideoEncoderList_IsHardwareAccelerated);
		CFTypeRef enc_id = CFDictionaryGetValue(info, kVTVideoEncoderList_EncoderID);
		int32_t fourcc = 0;
		if (codec == NULL || CFGetTypeID(codec) != CFNumberGetTypeID() ||
		    !CFNumberGetValue((CFNumberRef)codec, kCFNumberSInt32Type, &fourcc)) {
			continue;
		}
		if ((uint32_t)fourcc == 0x68766331u /* 'hvc1' */ && hw == kCFBooleanTrue) {
			*has_hw_hevc_out = true;
		}
		if ((uint32_t)fourcc == 0x61766331u /* 'avc1' */ && hw == kCFBooleanTrue &&
		    enc_id != NULL && CFGetTypeID(enc_id) == CFStringGetTypeID() &&
		    CFEqual((CFStringRef)enc_id, CFSTR("org.hackios.avc.iris"))) {
			*has_iris_avc_out = true;
		}
	}
	CFRelease(list);
}

static void
annibale_align_avfcapture_caps(void)
{
	void *avf = dlopen("/System/Library/PrivateFrameworks/AVFCapture.framework/AVFCapture",
	    RTLD_LAZY | RTLD_NOLOAD);
	if (avf == NULL) {
		return;
	}
	bool has_hw_hevc = false;
	bool has_iris_avc = false;
	annibale_avf_probe_vt_encoders(&has_hw_hevc, &has_iris_avc);
	if (has_hw_hevc) {
		return;
	}
	typedef int64_t (*get_int_fn)(CFStringRef);
	typedef const char *(*cls_name_fn)(const void *);
	void *raw_get_int = dlsym(avf, "AVGestaltGetIntegerAnswer");
	cls_name_fn get_cls_name = (cls_name_fn)dlsym(RTLD_DEFAULT, "object_getClassName");
	if (raw_get_int == NULL || get_cls_name == NULL) {
		return;
	}
	get_int_fn get_int = (get_int_fn)raw_get_int;
	/* Trigger AVGestalt's dispatch_once so gAVGQIntDict is populated cleanly. */
	int64_t before_hdr10 = get_int(CFSTR("AVGQCameraHDR10BitVideoCaptureMaxFPS"));
	uintptr_t pc = ANN_AVF_STRIP_FN(raw_get_int);
	uintptr_t slot = annibale_avf_decode_int_dict_slot((const uint32_t *)pc, 16u, pc);
	if (slot == 0u) {
		iris_plugin_log("iris_vt: AVGestaltGetIntegerAnswer layout mismatch; leaving AVGestalt unchanged\n");
		return;
	}
	CFTypeRef dict_obj = *(CFTypeRef *)slot;
	bool is_mut = dict_obj != NULL && annibale_avf_dict_is_mutable_class_name(get_cls_name(dict_obj));
	int updated = annibale_avf_align_int_dict(dict_obj, is_mut, has_hw_hevc, has_iris_avc);
	int64_t after_hdr10 = get_int(CFSTR("AVGQCameraHDR10BitVideoCaptureMaxFPS"));
	iris_plugin_log("iris_vt: aligned AVGestalt video caps (updated=%d hdr10=%lld->%lld iris_avc=%d)\n",
	    updated, (long long)before_hdr10, (long long)after_hdr10, (int)has_iris_avc);
}
#endif /* ANNIBALE_AVFCAPTURE_CAPS_INC_HOST_TEST */

#endif /* ANNIBALE_AVFCAPTURE_CAPS_INC */
