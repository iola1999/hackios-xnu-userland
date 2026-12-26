/*
 * Align CMCapture FigCaptureSourceBacking video HEVC advertisement with real hardware
 * VideoToolbox encoder capabilities (included by inject_media.c).
 *
 * In 23G90 CMCapture (0x1aeb877c8), FigCaptureSourceBackingsProvider sets both
 * kFigCaptureSourceAttributeKey_HEVC ("HEVC") and kFigCaptureSourceAttributeKey_HEIF
 * ("HEIF") to @YES whenever chipID >= 3, assuming AppleAVE2 hardware HEVC encoding.
 * AVFCapture's -[AVCaptureFigVideoDevice isHEVCSupported] (0x1aafad90c, used only by
 * +[AVCaptureOutput availableVideoCodecTypesForSourceDevice:...]) checks "HEVC", while
 * -[AVCaptureFigVideoDevice isHEIFSupported] (0x1aafb47fc, used by AVCapturePhotoOutput)
 * checks "HEIF".
 *
 * When VideoToolbox has no hardware-accelerated 'hvc1' encoder (only CPU VCPHEVC for
 * single-frame HEIC stills), clearing "HEVC" to kCFBooleanFalse while preserving "HEIF"
 * keeps video recording on hardware H.264 ('avc1') across Camera and third-party apps
 * without breaking HEIC still photo capture.
 */
#ifndef ANNIBALE_MEDIA_VIDEO_CAPS_INC
#define ANNIBALE_MEDIA_VIDEO_CAPS_INC

#include <CoreFoundation/CoreFoundation.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifndef ANNIBALE_MEDIA_VIDEO_CAPS_HOST_TEST
#include <CoreMedia/CoreMedia.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include "../services/camera_pool_policy.h"

static bool
annibale_vt_has_hw_hevc_encoder(void)
{
	typedef int32_t (*copy_list_fn)(CFDictionaryRef, CFArrayRef *);
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY | RTLD_NOLOAD);
	if (vt == NULL) {
		vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY | RTLD_LOCAL);
	}
	if (vt == NULL) {
		return false;
	}
	copy_list_fn copy_list = (copy_list_fn)dlsym(vt, "VTCopyVideoEncoderList");
	CFStringRef *codec_key_p = (CFStringRef *)dlsym(vt, "kVTVideoEncoderList_CodecType");
	CFStringRef *hw_key_p = (CFStringRef *)dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated");
	if (copy_list == NULL || codec_key_p == NULL || *codec_key_p == NULL ||
	    hw_key_p == NULL || *hw_key_p == NULL) {
		return false;
	}
	CFArrayRef list = NULL;
	if (copy_list(NULL, &list) != 0 || list == NULL) {
		return false;
	}
	bool found = false;
	CFIndex count = CFArrayGetCount(list);
	for (CFIndex i = 0; i < count; i++) {
		CFTypeRef item = CFArrayGetValueAtIndex(list, i);
		if (item == NULL || CFGetTypeID(item) != CFDictionaryGetTypeID()) {
			continue;
		}
		CFDictionaryRef info = (CFDictionaryRef)item;
		CFTypeRef codec = CFDictionaryGetValue(info, *codec_key_p);
		CFTypeRef hw = CFDictionaryGetValue(info, *hw_key_p);
		int32_t fourcc = 0;
		if (hw == kCFBooleanTrue && codec != NULL && CFGetTypeID(codec) == CFNumberGetTypeID() &&
		    CFNumberGetValue((CFNumberRef)codec, kCFNumberSInt32Type, &fourcc) &&
		    (uint32_t)fourcc == 0x68766331u /* 'hvc1' */) {
			found = true;
			break;
		}
	}
	CFRelease(list);
	return found;
}
#endif /* ANNIBALE_MEDIA_VIDEO_CAPS_HOST_TEST */

/*
 * Align a FigCaptureSourceBacking attributes dictionary: when has_hw_hevc is false and
 * "HEVC" is kCFBooleanTrue, replace "HEVC" with kCFBooleanFalse while leaving "HEIF"
 * untouched. Modifies mutable dictionaries in-place (returning NULL in *owned_copy_out)
 * or allocates a mutable copy for immutable dictionaries (*owned_copy_out must be
 * CFReleased by the caller after passing to the original initializer).
 */
static CFDictionaryRef
annibale_align_source_hevc_attr(CFTypeRef attributes, bool is_mutable, bool has_hw_hevc,
    CFMutableDictionaryRef *owned_copy_out, bool *changed_out)
{
	if (owned_copy_out != NULL) {
		*owned_copy_out = NULL;
	}
	if (changed_out != NULL) {
		*changed_out = false;
	}
	if (has_hw_hevc || attributes == NULL || CFGetTypeID(attributes) != CFDictionaryGetTypeID()) {
		return (CFDictionaryRef)attributes;
	}
	CFDictionaryRef dict = (CFDictionaryRef)attributes;
	if (CFDictionaryGetValue(dict, CFSTR("HEVC")) != kCFBooleanTrue) {
		return dict;
	}
	if (is_mutable) {
		CFDictionarySetValue((CFMutableDictionaryRef)dict, CFSTR("HEVC"), kCFBooleanFalse);
		if (changed_out != NULL) {
			*changed_out = true;
		}
		return dict;
	}
	CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, dict);
	if (copy == NULL) {
		return dict;
	}
	CFDictionarySetValue(copy, CFSTR("HEVC"), kCFBooleanFalse);
	if (owned_copy_out != NULL) {
		*owned_copy_out = copy;
	}
	if (changed_out != NULL) {
		*changed_out = true;
	}
	return copy;
}

#ifndef ANNIBALE_MEDIA_VIDEO_CAPS_HOST_TEST
static IMP original_source_backing_init;

static id
source_backing_init(id self, SEL cmd, uint32_t media_type, id attributes, id cached_properties,
    id formats, id missing_format_names, id sync_ids, id unsync_ids)
{
	typedef id (*init_fn)(id, SEL, uint32_t, id, id, id, id, id, id);
	bool has_hw_hevc = annibale_vt_has_hw_hevc_encoder();
	bool is_mutable = false;
	if (attributes != nil) {
		const char *cls_name = object_getClassName(attributes);
		if (cls_name != NULL && strcmp(cls_name, "__NSDictionaryM") == 0) {
			is_mutable = true;
		}
	}
	CFMutableDictionaryRef owned_copy = NULL;
	bool changed = false;
	CFDictionaryRef aligned = annibale_align_source_hevc_attr(
	    (CFTypeRef)attributes, is_mutable, has_hw_hevc, &owned_copy, &changed);
	if (changed) {
		static int logged;
		if (logged < 4) {
			logged++;
			say("annibale: media: aligned FigCaptureSourceBacking HEVC=0 (no HW HEVC encoder; HEIF preserved)\n");
		}
	}
	id result = ((init_fn)original_source_backing_init)(self, cmd, media_type, (id)aligned,
	    cached_properties, formats, missing_format_names, sync_ids, unsync_ids);
	if (owned_copy != NULL) {
		CFRelease(owned_copy);
	}
	return result;
}

/*
 * Viewfinder late-frame skip strictly at BWImageQueueSinkNode (downstream of recording
 * fan-out): when preview presentation lags > 100 ms behind host time, drops closely-spaced
 * stale preview frames while preserving periodic catch-up updates and leaving recorded
 * video frames untouched.
 */
#define ANNIBALE_PREVIEW_SINKS_MAX 8u
struct annibale_preview_sink_slot {
	uintptr_t sink_key;
	struct annibale_preview_skip_state state;
};
static struct annibale_preview_sink_slot g_preview_sinks[ANNIBALE_PREVIEW_SINKS_MAX];
static unsigned g_preview_sink_next;
static pthread_mutex_t g_preview_sink_lock = PTHREAD_MUTEX_INITIALIZER;
static IMP original_preview_sink_render;

static bool
annibale_preview_sink_should_skip(uintptr_t sink_key, CMSampleBufferRef sample)
{
	if (sample == NULL || CMSampleBufferGetImageBuffer(sample) == NULL) {
		return false;
	}
	CMTime now_t = CMClockGetTime(CMClockGetHostTimeClock());
	CMTime pts_t = CMSampleBufferGetPresentationTimeStamp(sample);
	if (!CMTIME_IS_NUMERIC(now_t) || !CMTIME_IS_NUMERIC(pts_t)) {
		return false;
	}
	double now_s = CMTimeGetSeconds(now_t);
	double pts_s = CMTimeGetSeconds(pts_t);
	pthread_mutex_lock(&g_preview_sink_lock);
	struct annibale_preview_sink_slot *slot = NULL;
	for (unsigned i = 0; i < ANNIBALE_PREVIEW_SINKS_MAX; i++) {
		if (g_preview_sinks[i].sink_key == sink_key) {
			slot = &g_preview_sinks[i];
			break;
		}
	}
	if (slot == NULL) {
		slot = &g_preview_sinks[g_preview_sink_next++ % ANNIBALE_PREVIEW_SINKS_MAX];
		slot->sink_key = sink_key;
		annibale_preview_skip_reset(&slot->state);
	}
	bool skip = annibale_preview_should_skip(&slot->state, now_s, pts_s);
	pthread_mutex_unlock(&g_preview_sink_lock);
	return skip;
}

static void
preview_sink_render_sample(id self, SEL cmd, CMSampleBufferRef sample, id input)
{
	if (annibale_preview_sink_should_skip((uintptr_t)self, sample)) {
		return;
	}
	((void (*)(id, SEL, CMSampleBufferRef, id))original_preview_sink_render)(self, cmd, sample, input);
}
#endif /* ANNIBALE_MEDIA_VIDEO_CAPS_HOST_TEST */

#endif /* ANNIBALE_MEDIA_VIDEO_CAPS_INC */
