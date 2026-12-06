/* Register Apple's VCPHEVC software encoder with VideoToolbox using its 23G90 registry keys. */
#ifndef VCPHEVC_REGISTER_INC
#define VCPHEVC_REGISTER_INC

#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <stdint.h>

static int
annibale_register_vcphevc_encoder(const char **missing_reason)
{
	void *codec = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	void *create = codec != NULL ? dlsym(codec, "HEVCVideoEncoder_CreateInstance") : NULL;
	int (*register_encoder)(uint32_t, CFDictionaryRef, void *) =
	    vt != NULL ? dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;

	if (create == NULL || register_encoder == NULL) {
		if (missing_reason != NULL) {
			*missing_reason = codec == NULL ? "no VCPHEVC.videocodec" :
			    create == NULL ? "no HEVCVideoEncoder_CreateInstance" :
			    "VideoToolbox without VTRegisterVideoEncoderWithInfo";
		}
		return -1;
	}

	CFStringRef *name_key = dlsym(vt, "kVTVideoEncoder_EncoderNameKey");
	CFStringRef *hw_key = dlsym(vt, "kVTVideoEncoder_IsHardwareAccelerated");
	CFStringRef *sandbox_key = dlsym(vt, "kVTVideoEncoder_AllowSandboxedEncode");
	CFStringRef *profiles_key = dlsym(vt, "kVTVideoEncoderInfo_SupportedProfileArray");
	CFStringRef *rating_key = dlsym(vt, "kVTVideoEncoder_Rating");

	CFMutableDictionaryRef info = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (info == NULL) {
		if (missing_reason != NULL) {
			*missing_reason = "no memory for encoder info";
		}
		return -1;
	}
	CFDictionarySetValue(info, CFSTR("CMClassImplementationID"), CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp"));
	if (name_key && *name_key) {
		CFDictionarySetValue(info, *name_key, CFSTR("HEVC (VCPHEVC, software)"));
	}
	if (hw_key && *hw_key) {
		CFDictionarySetValue(info, *hw_key, kCFBooleanFalse);
	}
	if (sandbox_key && *sandbox_key) {
		CFDictionarySetValue(info, *sandbox_key, kCFBooleanTrue);
	}
	if (rating_key && *rating_key) {
		int32_t rating = 100;
		CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &rating);
		if (n != NULL) {
			CFDictionarySetValue(info, *rating_key, n);
			CFRelease(n);
		}
	}
	/* 23G90 VTSelectAndCreateVideoEncoderInstance matches SupportedProfileArray against SInt32 HEVC profile_idc (1=Main, 2=Main10, 3=MainStill). */
	if (profiles_key && *profiles_key) {
		static const int32_t idcs[3] = { 1, 2, 3 };
		CFNumberRef nums[3] = { NULL, NULL, NULL };
		bool ok = true;
		for (int i = 0; i < 3; i++) {
			nums[i] = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &idcs[i]);
			if (nums[i] == NULL) ok = false;
		}
		if (ok) {
			CFArrayRef arr = CFArrayCreate(kCFAllocatorDefault, (const void **)nums, 3, &kCFTypeArrayCallBacks);
			if (arr != NULL) {
				CFDictionarySetValue(info, *profiles_key, arr);
				CFRelease(arr);
			}
		}
		for (int i = 0; i < 3; i++) {
			if (nums[i] != NULL) CFRelease(nums[i]);
		}
	}

	int status = register_encoder('hvc1', info, create);
	CFRelease(info);
	if (missing_reason != NULL) {
		*missing_reason = NULL;
	}
	return status;
}

#endif /* VCPHEVC_REGISTER_INC */
