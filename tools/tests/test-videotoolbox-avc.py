#!/usr/bin/env python3
"""Host unit tests for videotoolbox_avc.mm (Iris AVC VTVideoEncoder property & frame contract)."""

from pathlib import Path
import subprocess
import tempfile
import unittest

USERLAND_ROOT = Path(__file__).resolve().parents[2]
INJECT_DIR = USERLAND_ROOT / "userland" / "src" / "inject"
IRIS_SYS_DIR = USERLAND_ROOT.parent / "hackios-xnu-kernel" / "xnu" / "files" / "bsd" / "sys"

HARNESS = r"""
#define ANNIBALE_AVC_HOST_TEST 1
#include <assert.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include "annibale_iris.h"

static int g_open_calls, g_close_calls, g_open_enc_calls, g_encode_calls, g_close_sess_calls;
static iris_encoder_params g_last_params;
static iris_encode_frame g_last_frame;
static uint32_t g_next_sid = 7;

/* Minimal valid H.264 Baseline/High SPS (128x96), PPS, IDR slice, and P slice in Annex B. */
static const uint8_t kAnnexB_IDR[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x0c, 0xac, 0xd9, 0x41, 0x80, 0x3b, 0x01, 0x10, 0x00, 0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x03, 0x03, 0xc8, 0xf1, 0x42, 0x99, 0x60,
    0x00, 0x00, 0x00, 0x01, 0x68, 0xeb, 0xe3, 0xcb, 0x22, 0xc0,
    0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x00, 0x10, 0xff
};
/* Valid 11-byte High-profile 128x96 SPS with VUI (no timing info) + PPS + AUD + IDR for ftvc VUI timing & AUD strip tests. */
static const uint8_t kAnnexB_FTVC_IDR[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x1e, 0xac, 0x2c, 0xac, 0x20, 0xda, 0x00, 0x80,
    0x00, 0x00, 0x00, 0x01, 0x68, 0xeb, 0xe3, 0xcb, 0x22, 0xc0,
    0x00, 0x00, 0x00, 0x01, 0x09, 0x10,
    0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x00, 0x10, 0xff
};
static const uint8_t kAnnexB_P[] = {
    0x00, 0x00, 0x00, 0x01, 0x41, 0x9a, 0x24, 0x6c, 0x41
};
static bool g_use_ftvc_idr = false;
static uint8_t g_last_input_y0 = 0, g_last_input_y1 = 0, g_last_input_u0 = 0, g_last_input_v0 = 0;

static int avc_sys_open(const char *path, int flags, ...) {
    (void)flags;
    assert(strcmp(path, "/dev/annibale-iris") == 0);
    g_open_calls++;
    return 42;
}

static int avc_sys_close(int fd) {
    assert(fd == 42);
    g_close_calls++;
    return 0;
}

static int avc_sys_ioctl(int fd, unsigned long req, ...) {
    assert(fd == 42);
    va_list ap;
    va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    if (req == IRIS_IOC_OPEN_ENCODER) {
        auto *p = static_cast<iris_encoder_params *>(arg);
        p->session.session_id = g_next_sid++;
        g_last_params = *p;
        g_open_enc_calls++;
        return 0;
    }
    if (req == IRIS_IOC_ENCODE_FRAME) {
        auto *f = static_cast<iris_encode_frame *>(arg);
        g_last_frame = *f;
        const uint8_t *yp = (const uint8_t *)f->y;
        const uint8_t *uvp = (const uint8_t *)f->uv;
        g_last_input_y0 = yp[0];
        g_last_input_y1 = yp[1];
        g_last_input_u0 = uvp[0];
        g_last_input_v0 = uvp[1];
        g_encode_calls++;
        bool want_idr = (g_encode_calls == 1 || (f->flags & IRIS_ENCODE_FORCE_IDR));
        const uint8_t *src = want_idr ? (g_use_ftvc_idr ? kAnnexB_FTVC_IDR : kAnnexB_IDR) : kAnnexB_P;
        size_t len = want_idr ? (g_use_ftvc_idr ? sizeof(kAnnexB_FTVC_IDR) : sizeof(kAnnexB_IDR)) : sizeof(kAnnexB_P);
        memcpy((void *)f->output, src, len);
        f->bytes = (uint32_t)len;
        return 0;
    }
    if (req == IRIS_IOC_CLOSE_SESSION) {
        g_close_sess_calls++;
        return 0;
    }
    return -1;
}

/* Stubs for private CoreMedia / VideoToolbox registration symbols. */
extern "C" {
const CFStringRef kVTVideoEncoder_EncoderNameKey = CFSTR("EncoderName");
const CFStringRef kVTVideoEncoder_Rating = CFSTR("Rating");
const CFStringRef kVTVideoEncoder_IsHardwareAccelerated = CFSTR("IsHardwareAccelerated");
const CFStringRef kVTVideoEncoder_AllowSandboxedEncode = CFSTR("AllowSandboxedEncode");
const CFStringRef kVTVideoEncoderInfo_SupportedProfileArray = CFSTR("SupportedProfileArray");

struct FakeCMObject {
    const void *table;
    void *storage;
};

static CFDictionaryRef g_reg_info = nullptr;
static OSStatus (*g_reg_create)(CMVideoCodecType, CFAllocatorRef, CFTypeRef *) = nullptr;
static CMVideoCodecType g_reg_codec = 0;
static CFDictionaryRef g_pb_attrs = nullptr;
static OSStatus g_emit_status = -1;
static int g_emit_count = 0;
static bool g_last_emitted_not_sync = false;
static CFTypeRef g_last_depends_on_others = nullptr;
static uint8_t g_last_payload[256];
static size_t g_last_payload_len = 0;
static size_t g_last_sps_len = 0;
static CMTime g_last_duration = kCMTimeZero;

CFTypeID VTVideoEncoderGetClassID(void) { return 0x1234; }

OSStatus CMDerivedObjectCreate(CFAllocatorRef, const void *tbl, CFTypeID, CFTypeRef *out) {
    struct LocalBase { size_t version; size_t bytes; };
    struct LocalTable { uintptr_t reserved; const LocalBase *base; const void *derived; };
    auto *t = static_cast<const LocalTable *>(tbl);
    auto *obj = static_cast<FakeCMObject *>(calloc(1, sizeof(FakeCMObject)));
    obj->table = tbl;
    obj->storage = calloc(1, t->base->bytes);
    *out = (CFTypeRef)obj;
    return noErr;
}

void *CMBaseObjectGetDerivedStorage(CFTypeRef obj) {
    return ((FakeCMObject *)obj)->storage;
}

OSStatus VTEncoderSessionSetPixelBufferAttributes(void *, CFDictionaryRef attrs) {
    if (g_pb_attrs) CFRelease(g_pb_attrs);
    g_pb_attrs = (CFDictionaryRef)CFRetain(attrs);
    return noErr;
}

OSStatus VTEncoderSessionEmitEncodedFrame(void *, void *, OSStatus status, VTEncodeInfoFlags, CMSampleBufferRef sbuf) {
    g_emit_status = status;
    g_emit_count++;
    g_last_emitted_not_sync = false;
    g_last_depends_on_others = nullptr;
    g_last_payload_len = 0;
    g_last_sps_len = 0;
    g_last_duration = kCMTimeZero;
    if (status == noErr && sbuf) {
        g_last_duration = CMSampleBufferGetDuration(sbuf);
        CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sbuf, false);
        if (atts && CFArrayGetCount(atts) > 0) {
            CFDictionaryRef d = (CFDictionaryRef)CFArrayGetValueAtIndex(atts, 0);
            g_last_emitted_not_sync = CFDictionaryGetValue(d, kCMSampleAttachmentKey_NotSync) == kCFBooleanTrue;
            g_last_depends_on_others = CFDictionaryGetValue(d, kCMSampleAttachmentKey_DependsOnOthers);
        }
        CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sbuf);
        if (bb) {
            size_t len = CMBlockBufferGetDataLength(bb);
            if (len <= sizeof(g_last_payload)) {
                CMBlockBufferCopyDataBytes(bb, 0, len, g_last_payload);
                g_last_payload_len = len;
            }
        }
        CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sbuf);
        if (fmt) {
            const uint8_t *sps = nullptr;
            size_t sps_len = 0;
            if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, 0, &sps, &sps_len, nullptr, nullptr) == noErr) {
                g_last_sps_len = sps_len;
            }
        }
    }
    return noErr;
}

OSStatus VTRegisterVideoEncoderWithInfo(CMVideoCodecType codec, CFDictionaryRef info,
    OSStatus (*fn)(CMVideoCodecType, CFAllocatorRef, CFTypeRef *)) {
    g_reg_codec = codec;
    if (g_reg_info) CFRelease(g_reg_info);
    g_reg_info = (CFDictionaryRef)CFRetain(info);
    g_reg_create = fn;
    return noErr;
}
}

#include "videotoolbox_avc.mm"

static CVPixelBufferRef make_nv12(int w, int h, OSType pf) {
    CVPixelBufferRef pb = nullptr;
    CVReturn rc = CVPixelBufferCreate(kCFAllocatorDefault, w, h, pf, nullptr, &pb);
    assert(rc == kCVReturnSuccess && pb != nullptr);
    CVPixelBufferLockBaseAddress(pb, 0);
    memset(CVPixelBufferGetBaseAddressOfPlane(pb, 0), 0x80,
           CVPixelBufferGetBytesPerRowOfPlane(pb, 0) * CVPixelBufferGetHeightOfPlane(pb, 0));
    memset(CVPixelBufferGetBaseAddressOfPlane(pb, 1), 0x80,
           CVPixelBufferGetBytesPerRowOfPlane(pb, 1) * CVPixelBufferGetHeightOfPlane(pb, 1));
    CVPixelBufferUnlockBaseAddress(pb, 0);
    return pb;
}

static int get_int_prop(CFTypeRef obj, CFStringRef key) {
    CFTypeRef v = nullptr;
    assert(get(obj, key, kCFAllocatorDefault, &v) == noErr && v != nullptr);
    int out = [(NSNumber *)v intValue];
    CFRelease(v);
    return out;
}

static double get_double_prop(CFTypeRef obj, CFStringRef key) {
    CFTypeRef v = nullptr;
    assert(get(obj, key, kCFAllocatorDefault, &v) == noErr && v != nullptr);
    double out = [(NSNumber *)v doubleValue];
    CFRelease(v);
    return out;
}

int main(void) {
    @autoreleasepool {
        /* 1. Registration metadata and supported profiles */
        assert(annibale_register_avc(false) == noErr);
        assert(g_reg_codec == kCMVideoCodecType_H264);
        assert(g_reg_create != nullptr && g_reg_info != nullptr);
        NSDictionary *reg = (__bridge NSDictionary *)g_reg_info;
        assert([reg[@"CMClassImplementationID"] isEqualToString:@"org.hackios.avc.iris"]);
        assert([reg[(id)kVTVideoEncoder_IsHardwareAccelerated] isEqual:@YES]);
        NSArray *profileIdcs = reg[(id)kVTVideoEncoderInfo_SupportedProfileArray];
        NSArray *expectedProfiles = @[@66, @77, @100];
        assert([profileIdcs isEqualToArray:expectedProfiles]);

        /* 2. Creation checks */
        CFTypeRef obj = nullptr;
        assert(g_reg_create(kCMVideoCodecType_HEVC, kCFAllocatorDefault, &obj) == kVTCouldNotFindVideoEncoderErr);
        assert(g_reg_create(kCMVideoCodecType_H264, kCFAllocatorDefault, &obj) == noErr && obj != nullptr);

        /* 3. Supported property dictionary */
        CFDictionaryRef supCF = nullptr;
        assert(supported(obj, &supCF) == noErr && supCF != nullptr);
        NSDictionary *sup = (__bridge NSDictionary *)supCF;
        assert(sup[(id)kVTCompressionPropertyKey_AverageBitRate] != nil);
        assert(sup[(id)kVTCompressionPropertyKey_ExpectedFrameRate] != nil);
        assert(sup[(id)kVTCompressionPropertyKey_AllowFrameReordering] != nil);
        assert(sup[(id)kVTCompressionPropertyKey_MaxKeyFrameInterval] != nil);
        assert(sup[(id)kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration] != nil);
        assert(sup[(id)kVTCompressionPropertyKey_RealTime] != nil);
        assert(sup[(id)kVTCompressionPropertyKey_H264EntropyMode] != nil);
        assert(sup[(id)kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality] != nil);
        assert(sup[(id)kVTCompressionPropertyKey_MaximizePowerEfficiency] != nil);
        assert(sup[(id)kVTCompressionPropertyKey_AllowOpenGOP] != nil);
        assert(sup[(id)kVTCompressionPropertyKey_MaxFrameDelayCount] != nil);
        assert(sup[(id)kVTCompressionPropertyKey_DataRateLimits] != nil);
        assert(sup[@"Priority"] != nil);
        assert(sup[@"QuantizationScalingMatrixPreset"] != nil);
        assert(sup[@"FrameRateTargetForAverageBitrate"] != nil);
        assert(sup[@"AverageNonDroppableFrameRate"] != nil);
        assert(sup[@"BaseLayerFrameRate"] != nil);
        assert(sup[@"PerceptualQualityOptimization"] != nil);
        assert(sup[@"MinimizeMemoryUsage"] != nil);
        assert(sup[@"PrepareEncodedSampleBuffersForPaddedWrites"] != nil);
        assert(sup[@"RelaxAverageBitRateTarget"] != nil);
        assert(sup[@"EnableMCTF"] != nil);
        assert(sup[@"MinAllowedFrameQP"] != nil);
        assert(sup[@"MaxAllowedFrameQP"] != nil);
        assert(sup[@"FigThreadPriority"] != nil);
        NSDictionary *entropyDesc = sup[(id)kVTCompressionPropertyKey_H264EntropyMode];
        NSArray *entropyList = entropyDesc[(id)kVTPropertySupportedValueListKey];
        assert([entropyList containsObject:(id)kVTH264EntropyMode_CABAC]);
        assert([entropyList containsObject:(id)kVTH264EntropyMode_CAVLC]);
        NSDictionary *profDesc = sup[(id)kVTCompressionPropertyKey_ProfileLevel];
        NSArray *profList = profDesc[(id)kVTPropertySupportedValueListKey];
        assert([profList containsObject:(id)kVTProfileLevel_H264_Baseline_3_0]);
        assert([profList containsObject:(id)kVTProfileLevel_H264_Baseline_4_1]);
        assert([profList containsObject:(id)kVTProfileLevel_H264_Main_4_1]);
        assert([profList containsObject:(id)kVTProfileLevel_H264_High_4_1]);
        assert([profList containsObject:(id)kVTProfileLevel_H264_High_AutoLevel]);
        CFRelease(supCF);

        /* 4. ProfileLevel: CMCapture/V57 Baseline + Main + High acceptance & invalid rejection */
        CFStringRef profiles[] = {
            kVTProfileLevel_H264_Baseline_3_0,
            kVTProfileLevel_H264_Baseline_4_1,
            kVTProfileLevel_H264_Main_4_0,
            kVTProfileLevel_H264_High_4_1,
            kVTProfileLevel_H264_High_AutoLevel,
        };
        for (size_t i = 0; i < sizeof(profiles) / sizeof(profiles[0]); i++) {
            assert(set(obj, kVTCompressionPropertyKey_ProfileLevel, profiles[i]) == noErr);
            CFTypeRef got = nullptr;
            assert(get(obj, kVTCompressionPropertyKey_ProfileLevel, kCFAllocatorDefault, &got) == noErr);
            assert(CFEqual(got, profiles[i]));
            CFRelease(got);
        }
        assert(set(obj, kVTCompressionPropertyKey_ProfileLevel, CFSTR("HEVC_Main_AutoLevel")) == kVTParameterErr);
        assert(set(obj, kVTCompressionPropertyKey_ProfileLevel, CFSTR("H264_")) == kVTParameterErr);
        assert(set(obj, kVTCompressionPropertyKey_ProfileLevel, nullptr) == kVTParameterErr);
        assert(set(obj, kVTCompressionPropertyKey_ProfileLevel, (__bridge CFTypeRef)@123) == kVTParameterErr);

        /* 5. AllowFrameReordering and RealTime */
        assert(set(obj, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanTrue) == noErr);
        assert(set(obj, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse) == noErr);
        assert(set(obj, kVTCompressionPropertyKey_AllowFrameReordering, (__bridge CFTypeRef)@1) == kVTParameterErr);
        CFTypeRef reorder = nullptr;
        assert(get(obj, kVTCompressionPropertyKey_AllowFrameReordering, kCFAllocatorDefault, &reorder) == noErr);
        assert(reorder == kCFBooleanFalse);
        CFRelease(reorder);

        assert(set(obj, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue) == noErr);
        CFTypeRef rt = nullptr;
        assert(get(obj, kVTCompressionPropertyKey_RealTime, kCFAllocatorDefault, &rt) == noErr && rt == kCFBooleanTrue);
        CFRelease(rt);
        assert(set(obj, kVTCompressionPropertyKey_RealTime, nullptr) == noErr);
        assert(get(obj, kVTCompressionPropertyKey_RealTime, kCFAllocatorDefault, &rt) == noErr && rt == kCFBooleanFalse);
        CFRelease(rt);
        assert(set(obj, kVTCompressionPropertyKey_RealTime, (__bridge CFTypeRef)@1) == kVTParameterErr);

        /* 6. Bitrate, FPS, MaxKeyFrameInterval, MaxKeyFrameIntervalDuration clamping & interaction */
        assert(set(obj, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@1000) == noErr);
        assert(get_int_prop(obj, kVTCompressionPropertyKey_AverageBitRate) == IRIS_AVC_MIN_BITRATE);
        assert(set(obj, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@90000000) == noErr);
        assert(get_int_prop(obj, kVTCompressionPropertyKey_AverageBitRate) == 50000000);
        assert(set(obj, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@12000000) == noErr);
        assert(get_int_prop(obj, kVTCompressionPropertyKey_AverageBitRate) == 12000000);
        assert(set(obj, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@0) == kVTParameterErr);
        assert(set(obj, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@(-100)) == kVTParameterErr);
        assert(set(obj, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@(NAN)) == kVTParameterErr);

        assert(set(obj, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@(29.97)) == noErr);
        assert(get_int_prop(obj, kVTCompressionPropertyKey_ExpectedFrameRate) == 30);
        assert(set(obj, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@120) == noErr);
        assert(get_int_prop(obj, kVTCompressionPropertyKey_ExpectedFrameRate) == 60);
        assert(set(obj, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@30) == noErr);
        assert(set(obj, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@0) == kVTParameterErr);

        assert(set(obj, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)@0) == noErr);
        assert(get_int_prop(obj, kVTCompressionPropertyKey_MaxKeyFrameInterval) == 60);
        assert(set(obj, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)@1) == noErr);
        assert(get_int_prop(obj, kVTCompressionPropertyKey_MaxKeyFrameInterval) == 1);
        assert(set(obj, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)@9999) == noErr);
        assert(get_int_prop(obj, kVTCompressionPropertyKey_MaxKeyFrameInterval) == IRIS_AVC_MAX_INTERVAL);
        assert(set(obj, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)@(-1)) == kVTParameterErr);

        assert(set(obj, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, (__bridge CFTypeRef)@(1.0)) == noErr);
        assert(get_int_prop(obj, kVTCompressionPropertyKey_MaxKeyFrameInterval) == 30);
        assert(fabs(get_double_prop(obj, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration) - 1.0) < 1e-6);
        assert(set(obj, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@60) == noErr);
        assert(get_int_prop(obj, kVTCompressionPropertyKey_MaxKeyFrameInterval) == 60);
        assert(set(obj, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@30) == noErr);
        assert(get_int_prop(obj, kVTCompressionPropertyKey_MaxKeyFrameInterval) == 30);
        assert(set(obj, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, (__bridge CFTypeRef)@(0.0)) == noErr);
        assert(get_int_prop(obj, kVTCompressionPropertyKey_MaxKeyFrameInterval) == 60);
        assert(set(obj, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, (__bridge CFTypeRef)@(-0.5)) == kVTParameterErr);

        /* 6b. 23G90 AVFCapture / BWVideoCompressorNode avc1 recording property replay */
        assert(set(obj, kVTCompressionPropertyKey_H264EntropyMode, kVTH264EntropyMode_CABAC) == noErr);
        CFTypeRef ent = nullptr;
        assert(get(obj, kVTCompressionPropertyKey_H264EntropyMode, kCFAllocatorDefault, &ent) == noErr &&
               CFEqual(ent, kVTH264EntropyMode_CABAC));
        CFRelease(ent);
        assert(set(obj, kVTCompressionPropertyKey_H264EntropyMode, kVTH264EntropyMode_CAVLC) == noErr);
        assert(set(obj, kVTCompressionPropertyKey_H264EntropyMode, CFSTR("Bogus")) == kVTParameterErr);
        assert(set(obj, kVTCompressionPropertyKey_H264EntropyMode, nullptr) == kVTParameterErr);

        CFStringRef boolKeys[] = {
            kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality,
            kVTCompressionPropertyKey_MaximizePowerEfficiency,
            kVTCompressionPropertyKey_AllowOpenGOP,
            CFSTR("PerceptualQualityOptimization"),
            CFSTR("MinimizeMemoryUsage"),
            CFSTR("PrepareEncodedSampleBuffersForPaddedWrites"),
            CFSTR("RelaxAverageBitRateTarget"),
            CFSTR("EnableMCTF"),
        };
        for (size_t i = 0; i < sizeof(boolKeys) / sizeof(boolKeys[0]); i++) {
            assert(set(obj, boolKeys[i], kCFBooleanTrue) == noErr);
            CFTypeRef bv = nullptr;
            assert(get(obj, boolKeys[i], kCFAllocatorDefault, &bv) == noErr && bv == kCFBooleanTrue);
            CFRelease(bv);
            assert(set(obj, boolKeys[i], nullptr) == noErr);
            assert(get(obj, boolKeys[i], kCFAllocatorDefault, &bv) == noErr && bv == kCFBooleanFalse);
            CFRelease(bv);
            assert(set(obj, boolKeys[i], (__bridge CFTypeRef)@1) == kVTParameterErr);
        }

        assert(set(obj, kVTCompressionPropertyKey_MaxFrameDelayCount, (__bridge CFTypeRef)@(-1)) == noErr);
        assert(get_int_prop(obj, kVTCompressionPropertyKey_MaxFrameDelayCount) == -1);
        assert(set(obj, kVTCompressionPropertyKey_MaxFrameDelayCount, (__bridge CFTypeRef)@4) == noErr);
        assert(get_int_prop(obj, kVTCompressionPropertyKey_MaxFrameDelayCount) == 4);
        assert(set(obj, kVTCompressionPropertyKey_MaxFrameDelayCount, (__bridge CFTypeRef)@(-2)) == kVTParameterErr);

        assert(set(obj, CFSTR("Priority"), (__bridge CFTypeRef)@80) == noErr);
        assert(get_int_prop(obj, CFSTR("Priority")) == 80);
        assert(set(obj, CFSTR("Priority"), (__bridge CFTypeRef)@(-1)) == kVTParameterErr);
        assert(set(obj, CFSTR("QuantizationScalingMatrixPreset"), (__bridge CFTypeRef)@3) == noErr);
        assert(get_int_prop(obj, CFSTR("QuantizationScalingMatrixPreset")) == 3);
        assert(set(obj, CFSTR("QuantizationScalingMatrixPreset"), (__bridge CFTypeRef)@1001) == kVTParameterErr);
        assert(set(obj, CFSTR("FrameRateTargetForAverageBitrate"), (__bridge CFTypeRef)@(30.0)) == noErr);
        assert(fabs(get_double_prop(obj, CFSTR("FrameRateTargetForAverageBitrate")) - 30.0) < 1e-6);
        assert(set(obj, CFSTR("FrameRateTargetForAverageBitrate"), (__bridge CFTypeRef)@(0.0)) == kVTParameterErr);
        assert(set(obj, CFSTR("AverageNonDroppableFrameRate"), (__bridge CFTypeRef)@(15.0)) == noErr);
        assert(fabs(get_double_prop(obj, CFSTR("AverageNonDroppableFrameRate")) - 15.0) < 1e-6);
        assert(set(obj, CFSTR("AverageNonDroppableFrameRate"), (__bridge CFTypeRef)@(-1.0)) == kVTParameterErr);
        assert(set(obj, CFSTR("BaseLayerFrameRate"), (__bridge CFTypeRef)@(30.0)) == noErr);
        assert(fabs(get_double_prop(obj, CFSTR("BaseLayerFrameRate")) - 30.0) < 1e-6);
        assert(set(obj, CFSTR("BaseLayerFrameRate"), (__bridge CFTypeRef)@(-1.0)) == kVTParameterErr);
        assert(set(obj, CFSTR("MinAllowedFrameQP"), (__bridge CFTypeRef)@12) == noErr);
        assert(get_int_prop(obj, CFSTR("MinAllowedFrameQP")) == 12);
        assert(set(obj, CFSTR("MinAllowedFrameQP"), (__bridge CFTypeRef)@(-1)) == kVTParameterErr);
        assert(set(obj, CFSTR("MaxAllowedFrameQP"), (__bridge CFTypeRef)@42) == noErr);
        assert(get_int_prop(obj, CFSTR("MaxAllowedFrameQP")) == 42);
        assert(set(obj, CFSTR("MaxAllowedFrameQP"), (__bridge CFTypeRef)@101) == kVTParameterErr);
        assert(set(obj, CFSTR("FigThreadPriority"), (__bridge CFTypeRef)@14) == noErr);
        assert(get_int_prop(obj, CFSTR("FigThreadPriority")) == 14);
        assert(set(obj, CFSTR("FigThreadPriority"), (__bridge CFTypeRef)@(-1)) == kVTParameterErr);

        /* DataRateLimits: valid even-length positive pair, reject odd/zero/non-number, NULL reset */
        NSArray *drl = @[@1500000, @1];
        assert(set(obj, kVTCompressionPropertyKey_DataRateLimits, (__bridge CFTypeRef)drl) == noErr);
        CFTypeRef drlOut = nullptr;
        assert(get(obj, kVTCompressionPropertyKey_DataRateLimits, kCFAllocatorDefault, &drlOut) == noErr);
        assert(drlOut != nullptr && [(__bridge NSArray *)drlOut isEqualToArray:drl]);
        CFRelease(drlOut);
        assert(set(obj, kVTCompressionPropertyKey_DataRateLimits, (__bridge CFTypeRef)@[@1500000]) == kVTParameterErr);
        assert(set(obj, kVTCompressionPropertyKey_DataRateLimits, (__bridge CFTypeRef)@[@0, @1]) == kVTParameterErr);
        assert(set(obj, kVTCompressionPropertyKey_DataRateLimits, (__bridge CFTypeRef)@[@"bad", @1]) == kVTParameterErr);
        assert(set(obj, kVTCompressionPropertyKey_DataRateLimits, (__bridge CFTypeRef)@123) == kVTParameterErr);
        assert(set(obj, kVTCompressionPropertyKey_DataRateLimits, nullptr) == noErr);
        drlOut = (CFTypeRef)0x1;
        assert(get(obj, kVTCompressionPropertyKey_DataRateLimits, kCFAllocatorDefault, &drlOut) == noErr);
        assert(drlOut == nullptr);
        /* Leave a non-NULL DataRateLimits set before finalize() to verify ASan leak-free release. */
        assert(set(obj, kVTCompressionPropertyKey_DataRateLimits, (__bridge CFTypeRef)drl) == noErr);

        /* 7. Unknown property still returns kVTPropertyNotSupportedErr */
        assert(set(obj, CFSTR("BogusProperty"), (__bridge CFTypeRef)@1) == kVTPropertyNotSupportedErr);
        CFTypeRef bogus = nullptr;
        assert(get(obj, CFSTR("BogusProperty"), kCFAllocatorDefault, &bogus) == kVTPropertyNotSupportedErr);

        /* 8. Start + encode both '420v' and '420f', reject unsupported pixel formats */
        int dummy_session = 1;
        CMVideoDimensions dims = {128, 96};
        assert(start(obj, &dummy_session, dims, nullptr) == noErr);

        CVPixelBufferRef pb_v = make_nv12(128, 96, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        CVPixelBufferRef pb_f = make_nv12(128, 96, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
        CVPixelBufferRef pb_bgra = nullptr;
        assert(CVPixelBufferCreate(kCFAllocatorDefault, 128, 96, kCVPixelFormatType_32BGRA, nullptr, &pb_bgra) == kCVReturnSuccess);

        assert(encode(obj, (void *)1, pb_bgra, CMTimeMake(0, 30), CMTimeMake(1, 30), nullptr) == kVTParameterErr);
        assert(g_open_enc_calls == 0);

        assert(encode(obj, (void *)2, pb_v, CMTimeMake(0, 30), CMTimeMake(1, 30), nullptr) == noErr);
        assert(g_open_enc_calls == 1 && g_encode_calls == 1 && g_emit_count == 1 && g_emit_status == noErr);
        assert(!g_last_emitted_not_sync && g_last_depends_on_others == kCFBooleanFalse);
        assert(g_last_params.session.width == 128 && g_last_params.session.height == 96);
        assert(g_last_params.bitrate == 12000000 && g_last_params.fps == 30 && g_last_params.key_interval == 60);

        assert(encode(obj, (void *)3, pb_f, CMTimeMake(1, 30), CMTimeMake(1, 30), nullptr) == noErr);
        assert(g_open_enc_calls == 1 && g_encode_calls == 2 && g_emit_count == 2 && g_emit_status == noErr);
        assert(g_last_emitted_not_sync && g_last_depends_on_others == kCFBooleanTrue);

        /* 8b. AirPlay / AVConference contracts: EncoderFirstMbInRecvSlices, UserFrameType=3, SetDPB, NegotiationDetails */
        NSDictionary *sliceLoss = @{@"EncoderFirstMbInRecvSlices": @[@0]};
        assert(encode(obj, (void *)4, pb_v, CMTimeMake(2, 30), CMTimeMake(1, 30), (__bridge CFDictionaryRef)sliceLoss) == noErr);
        assert((g_last_frame.flags & IRIS_ENCODE_FORCE_IDR) != 0);
        assert(!g_last_emitted_not_sync && g_last_depends_on_others == kCFBooleanFalse);

        NSDictionary *userFt3 = @{@"UserFrameType": @3};
        assert(encode(obj, (void *)5, pb_v, CMTimeMake(3, 30), CMTimeMake(1, 30), (__bridge CFDictionaryRef)userFt3) == noErr);
        assert((g_last_frame.flags & IRIS_ENCODE_FORCE_IDR) != 0);

        NSDictionary *setDpb = @{@"SetDPB": @1};
        assert(encode(obj, (void *)6, pb_v, CMTimeMake(4, 30), CMTimeMake(1, 30), (__bridge CFDictionaryRef)setDpb) == noErr);
        assert((g_last_frame.flags & IRIS_ENCODE_FORCE_IDR) != 0);

        /* NegotiationDetails: "FLS" does not pad; non-FLS appends trailing 0x00 and increments AVCC length */
        assert(set(obj, CFSTR("NegotiationDetails"), CFSTR("FLS")) == noErr);
        assert(encode(obj, (void *)7, pb_v, CMTimeMake(5, 30), CMTimeMake(1, 30), nullptr) == noErr);
        assert(g_last_payload_len == 4 + 5 && ntohl(*(uint32_t *)g_last_payload) == 5u);

        assert(set(obj, CFSTR("NegotiationDetails"), CFSTR("FLS=1,V2")) == noErr);
        assert(encode(obj, (void *)8, pb_v, CMTimeMake(6, 30), CMTimeMake(1, 30), nullptr) == noErr);
        assert(g_last_payload_len == 4 + 5 + 1 && ntohl(*(uint32_t *)g_last_payload) == 6u && g_last_payload[9] == 0u);
        assert(set(obj, CFSTR("NegotiationDetails"), (__bridge CFTypeRef)@123) == kVTParameterErr);

        /* 8c. 60 fps AverageNonDroppableFrameRate + ExpectedFrameRate */
        assert(set(obj, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@60) == noErr);
        assert(set(obj, CFSTR("AverageNonDroppableFrameRate"), (__bridge CFTypeRef)@(60.0)) == noErr);
        assert(encode(obj, (void *)9, pb_v, CMTimeMake(7, 60), CMTimeMake(1, 60), nullptr) == noErr);
        assert(g_last_params.fps == 60);

        /* 9. FTVC encoder: registration, 420f->420v conversion, SPS VUI timing, AUD strip, kCMTimeInvalid duration */
        assert(annibale_register_ftvc() == noErr);
        assert(g_reg_codec == 0x66747663u);
        NSDictionary *ftvcReg = (__bridge NSDictionary *)g_reg_info;
        assert([ftvcReg[@"CMClassImplementationID"] isEqualToString:@"org.hackios.ftvc.iris"]);
        assert([ftvcReg[(id)kVTVideoEncoder_Rating] isEqual:@1000000]);

        CFTypeRef ftvc = nullptr;
        assert(g_reg_create(0x66747663u, kCFAllocatorDefault, &ftvc) == noErr && ftvc != nullptr);
        assert(start(ftvc, &dummy_session, dims, nullptr) == noErr);
        NSDictionary *ftvcAttrs = (__bridge NSDictionary *)g_pb_attrs;
        NSArray *ftvcPfs = ftvcAttrs[(id)kCVPixelBufferPixelFormatTypeKey];
        assert([ftvcPfs containsObject:@(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)]);
        assert([ftvcPfs containsObject:@(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)]);
        assert(set(ftvc, CFSTR("PixelTransferProperties"), (__bridge CFTypeRef)@{}) == noErr);
        assert(set(ftvc, CFSTR("ColorPrimaries"), CFSTR("ITU_R_709_2")) == noErr);

        /* Fill pb_f with full-range endpoints (Y=0,255; UV=0,255) and verify 420f->420v conversion (Y=16,235; UV=16,240). */
        CVPixelBufferLockBaseAddress(pb_f, 0);
        uint8_t *fy = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb_f, 0);
        uint8_t *fuv = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb_f, 1);
        fy[0] = 0; fy[1] = 255;
        fuv[0] = 0; fuv[1] = 255;
        CVPixelBufferUnlockBaseAddress(pb_f, 0);

        g_use_ftvc_idr = true;
        g_encode_calls = 0;
        assert(encode(ftvc, (void *)10, pb_f, CMTimeMake(100, 1000), kCMTimeInvalid, nullptr) == noErr);
        assert(g_last_input_y0 == 16 && g_last_input_y1 == 235);
        assert(g_last_input_u0 == 16 && g_last_input_v0 == 240);
        assert(CMTIME_IS_INVALID(g_last_duration));
        assert(!g_last_emitted_not_sync && g_last_depends_on_others == kCFBooleanFalse);
        /* AUD (0x09 0x10) must be stripped leaving only the 6-byte IDR slice (4-byte len + 6 bytes = 10 bytes). */
        assert(g_last_payload_len == 10u && ntohl(*(uint32_t *)g_last_payload) == 6u);
        /* SPS VUI timing injected: original untimed SPS was 11 bytes, timed SPS adds 65 VUI bits (>= 19 bytes). */
        assert(g_last_sps_len >= 19u);
        g_use_ftvc_idr = false;

        assert(invalidate(ftvc) == noErr);
        finalize(ftvc);
        auto *fftvc = (FakeCMObject *)ftvc;
        free(fftvc->storage);
        free(fftvc);

        CVPixelBufferRelease(pb_v);
        CVPixelBufferRelease(pb_f);
        CVPixelBufferRelease(pb_bgra);

        assert(invalidate(obj) == noErr);
        finalize(obj);
        auto *fobj = (FakeCMObject *)obj;
        free(fobj->storage);
        free(fobj);
        if (g_reg_info) CFRelease(g_reg_info);
        if (g_pb_attrs) CFRelease(g_pb_attrs);
        assert(g_close_sess_calls == 3 && g_close_calls == 3);
    }
    return 0;
}
"""


class VideoToolboxAVCTest(unittest.TestCase):
    def test_iris_avc_property_and_encode_contract(self):
        with tempfile.TemporaryDirectory(prefix="vt-avc-test-") as tmp:
            mm = Path(tmp) / "harness.mm"
            exe = Path(tmp) / "harness"
            mm.write_text(HARNESS, encoding="utf-8")
            subprocess.run(
                [
                    "clang++",
                    "-std=c++17",
                    "-ObjC++",
                    "-O1",
                    "-g",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-fsanitize=address,undefined",
                    f"-I{INJECT_DIR}",
                    f"-I{IRIS_SYS_DIR}",
                    str(mm),
                    "-framework", "Foundation",
                    "-framework", "Accelerate",
                    "-framework", "CoreFoundation",
                    "-framework", "CoreMedia",
                    "-framework", "CoreVideo",
                    "-framework", "VideoToolbox",
                    "-o", str(exe),
                ],
                check=True,
            )
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main(verbosity=2)
