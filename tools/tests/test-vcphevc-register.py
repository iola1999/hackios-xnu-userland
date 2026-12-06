#!/usr/bin/env python3
"""Verify VCPHEVC software encoder registration supplies the 23G90 VideoToolbox registry keys."""
from pathlib import Path
import subprocess
import sys
import tempfile

if sys.platform != "darwin":
    print("SKIP: requires Darwin CoreFoundation")
    sys.exit(77)

INJECT = Path(__file__).resolve().parents[2] / "userland/src/inject"
CHECK = r'''
#include <CoreFoundation/CoreFoundation.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void *stub_dlopen(const char *path, int mode);
static void *stub_dlsym(void *handle, const char *sym);
#define dlopen stub_dlopen
#define dlsym stub_dlsym
#include "vcphevc_register.inc"
#undef dlopen
#undef dlsym

static int codec_handle = 1, vt_handle = 2;
static int fail_codec, fail_create;
static uint32_t registered_codec;
static void *registered_create;
static CFDictionaryRef registered_info;
static unsigned register_calls;

static const CFStringRef kName = CFSTR("EncoderName");
static const CFStringRef kHw = CFSTR("IsHardwareAccelerated");
static const CFStringRef kSandbox = CFSTR("AllowSandboxedEncode");
static const CFStringRef kProfiles = CFSTR("SupportedProfileArray");
static const CFStringRef kRating = CFSTR("Rating");
static const CFStringRef kMain = CFSTR("HEVC_Main_AutoLevel");
static const CFStringRef kMain10 = CFSTR("HEVC_Main10_AutoLevel");
static const CFStringRef kStill = CFSTR("HEVC_MainStill_AutoLevel");

static int fake_create_instance(void) { return 0; }

static int
fake_register_encoder(uint32_t codec_type, CFDictionaryRef info, void *create)
{
    registered_codec = codec_type;
    registered_create = create;
    if (registered_info) CFRelease(registered_info);
    registered_info = info ? CFRetain(info) : NULL;
    register_calls++;
    return 0;
}

static void *
stub_dlopen(const char *path, int mode)
{
    (void)mode;
    if (strstr(path, "VCPHEVC.videocodec")) {
        return fail_codec ? NULL : &codec_handle;
    }
    if (strstr(path, "VideoToolbox")) {
        return &vt_handle;
    }
    return NULL;
}

static void *
stub_dlsym(void *handle, const char *sym)
{
    if (handle == &codec_handle && strcmp(sym, "HEVCVideoEncoder_CreateInstance") == 0) {
        return fail_create ? NULL : (void *)fake_create_instance;
    }
    if (handle != &vt_handle) return NULL;
    if (strcmp(sym, "VTRegisterVideoEncoderWithInfo") == 0) return (void *)fake_register_encoder;
    if (strcmp(sym, "kVTVideoEncoder_EncoderNameKey") == 0) return (void *)&kName;
    if (strcmp(sym, "kVTVideoEncoder_IsHardwareAccelerated") == 0) return (void *)&kHw;
    if (strcmp(sym, "kVTVideoEncoder_AllowSandboxedEncode") == 0) return (void *)&kSandbox;
    if (strcmp(sym, "kVTVideoEncoderInfo_SupportedProfileArray") == 0) return (void *)&kProfiles;
    if (strcmp(sym, "kVTVideoEncoder_Rating") == 0) return (void *)&kRating;
    if (strcmp(sym, "kVTProfileLevel_HEVC_Main_AutoLevel") == 0) return (void *)&kMain;
    if (strcmp(sym, "kVTProfileLevel_HEVC_Main10_AutoLevel") == 0) return (void *)&kMain10;
    if (strcmp(sym, "kVTProfileLevel_HEVC_MainStill_AutoLevel") == 0) return (void *)&kStill;
    return NULL;
}

int
main(void)
{
    const char *missing = NULL;
    assert(annibale_register_vcphevc_encoder(&missing) == 0);
    assert(missing == NULL);
    assert(register_calls == 1);
    assert(registered_codec == 'hvc1');
    assert(registered_create == (void *)fake_create_instance);
    assert(registered_info != NULL);
    assert(CFEqual(CFDictionaryGetValue(registered_info, CFSTR("CMClassImplementationID")),
        CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp")));
    assert(CFDictionaryGetValue(registered_info, kHw) == kCFBooleanFalse);
    assert(CFDictionaryGetValue(registered_info, kSandbox) == kCFBooleanTrue);
    CFNumberRef r = CFDictionaryGetValue(registered_info, kRating);
    int32_t rating = 0;
    assert(r && CFNumberGetValue(r, kCFNumberSInt32Type, &rating) && rating == 100);
    CFArrayRef profs = CFDictionaryGetValue(registered_info, kProfiles);
    assert(profs && CFArrayGetCount(profs) == 3);
    for (int i = 0; i < 3; i++) {
        CFNumberRef pn = CFArrayGetValueAtIndex(profs, i);
        int32_t idc = 0;
        assert(pn && CFGetTypeID(pn) == CFNumberGetTypeID() && CFNumberGetValue(pn, kCFNumberSInt32Type, &idc));
        assert(idc == i + 1);
    }

    fail_codec = 1;
    assert(annibale_register_vcphevc_encoder(&missing) == -1);
    assert(missing && strcmp(missing, "no VCPHEVC.videocodec") == 0);
    fail_codec = 0;
    fail_create = 1;
    assert(annibale_register_vcphevc_encoder(&missing) == -1);
    assert(missing && strcmp(missing, "no HEVCVideoEncoder_CreateInstance") == 0);
    assert(register_calls == 1);
    CFRelease(registered_info);
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="vcphevc-register-") as tmp:
    src = Path(tmp) / "check.c"
    exe = src.with_suffix("")
    src.write_text(CHECK)
    subprocess.run(["cc", "-Os", "-Wall", "-Wextra", "-Werror", "-Wno-four-char-constants",
                    "-I", str(INJECT), "-framework", "CoreFoundation", str(src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=10)
print("PASS: VCPHEVC registration dictionary keys, profiles and missing-codec handling verified")
