/* 23G90 AVC encoder. VideoToolbox owns the session and frame tokens. */
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <math.h>
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#define AVC_PTRAUTH_FUNC(disc) __ptrauth(ptrauth_key_asia, 1, disc)
#define AVC_PTRAUTH_DATA(disc) __ptrauth(ptrauth_key_asda, 1, disc)
#else
#define AVC_PTRAUTH_FUNC(disc)
#define AVC_PTRAUTH_DATA(disc)
#endif
#ifdef ANNIBALE_OPENH264
#include <wels/codec_api.h>
#else
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "annibale_iris.h"
#endif

#ifndef ANNIBALE_AVC_HOST_TEST
#define avc_sys_open open
#define avc_sys_ioctl ioctl
#define avc_sys_close close
#endif

extern "C" {
CFTypeID VTVideoEncoderGetClassID(void);
OSStatus CMDerivedObjectCreate(CFAllocatorRef, const void *, CFTypeID, CFTypeRef *);
void *CMBaseObjectGetDerivedStorage(CFTypeRef);
OSStatus VTEncoderSessionSetPixelBufferAttributes(void *, CFDictionaryRef);
OSStatus VTEncoderSessionEmitEncodedFrame(void *, void *, OSStatus, VTEncodeInfoFlags, CMSampleBufferRef);
OSStatus VTRegisterVideoEncoderWithInfo(CMVideoCodecType, CFDictionaryRef,
    OSStatus (*)(CMVideoCodecType, CFAllocatorRef, CFTypeRef *));
extern const CFStringRef kVTVideoEncoder_EncoderNameKey, kVTVideoEncoder_Rating;
extern const CFStringRef kVTVideoEncoder_IsHardwareAccelerated, kVTVideoEncoder_AllowSandboxedEncode;
extern const CFStringRef kVTVideoEncoderInfo_SupportedProfileArray;
}

namespace {

#ifdef ANNIBALE_OPENH264
#define ANNIBALE_AVC_PROFILE_LEVEL kVTProfileLevel_H264_Baseline_AutoLevel
#define ANNIBALE_AVC_PROFILE_IDC 66
#else
#define ANNIBALE_AVC_PROFILE_LEVEL kVTProfileLevel_H264_High_AutoLevel
#define ANNIBALE_AVC_PROFILE_IDC 100
#endif

struct Encoder {
    void *session;
#ifdef ANNIBALE_OPENH264
    ISVCEncoder *codec;
    uint8_t *uv;
#else
    int fd;
    uint32_t sid;
    uint8_t *output;
#endif
    CMVideoDimensions size;
    CMVideoFormatDescriptionRef format;
    CFStringRef profile_level;
    double interval_duration;
    int bitrate, fps, interval;
    bool realtime;
};

int clamp_double_to_int(double d, int lo, int hi)
{
    if (d <= (double)lo) return lo;
    if (d >= (double)hi) return hi;
    return (int)llround(d);
}

int max_keyframe_interval(void)
{
#ifdef ANNIBALE_OPENH264
    return 10000;
#else
    return IRIS_AVC_MAX_INTERVAL;
#endif
}

int min_bitrate(void)
{
#ifdef ANNIBALE_OPENH264
    return 1;
#else
    return IRIS_AVC_MIN_BITRATE;
#endif
}

NSArray *supported_profile_levels(void)
{
#ifdef ANNIBALE_OPENH264
    return @[
        (id)kVTProfileLevel_H264_Baseline_1_3,
        (id)kVTProfileLevel_H264_Baseline_3_0,
        (id)kVTProfileLevel_H264_Baseline_3_1,
        (id)kVTProfileLevel_H264_Baseline_3_2,
        (id)kVTProfileLevel_H264_Baseline_4_0,
        (id)kVTProfileLevel_H264_Baseline_4_1,
        (id)kVTProfileLevel_H264_Baseline_4_2,
        (id)kVTProfileLevel_H264_Baseline_5_0,
        (id)kVTProfileLevel_H264_Baseline_5_1,
        (id)kVTProfileLevel_H264_Baseline_5_2,
        (id)kVTProfileLevel_H264_Baseline_AutoLevel,
        (id)kVTProfileLevel_H264_ConstrainedBaseline_AutoLevel,
    ];
#else
    return @[
        (id)kVTProfileLevel_H264_Baseline_1_3,
        (id)kVTProfileLevel_H264_Baseline_3_0,
        (id)kVTProfileLevel_H264_Baseline_3_1,
        (id)kVTProfileLevel_H264_Baseline_3_2,
        (id)kVTProfileLevel_H264_Baseline_4_0,
        (id)kVTProfileLevel_H264_Baseline_4_1,
        (id)kVTProfileLevel_H264_Baseline_4_2,
        (id)kVTProfileLevel_H264_Baseline_5_0,
        (id)kVTProfileLevel_H264_Baseline_5_1,
        (id)kVTProfileLevel_H264_Baseline_5_2,
        (id)kVTProfileLevel_H264_Baseline_AutoLevel,
        (id)kVTProfileLevel_H264_ConstrainedBaseline_AutoLevel,
        (id)kVTProfileLevel_H264_Main_3_0,
        (id)kVTProfileLevel_H264_Main_3_1,
        (id)kVTProfileLevel_H264_Main_3_2,
        (id)kVTProfileLevel_H264_Main_4_0,
        (id)kVTProfileLevel_H264_Main_4_1,
        (id)kVTProfileLevel_H264_Main_4_2,
        (id)kVTProfileLevel_H264_Main_5_0,
        (id)kVTProfileLevel_H264_Main_5_1,
        (id)kVTProfileLevel_H264_Main_5_2,
        (id)kVTProfileLevel_H264_Main_AutoLevel,
        (id)kVTProfileLevel_H264_Extended_5_0,
        (id)kVTProfileLevel_H264_Extended_AutoLevel,
        (id)kVTProfileLevel_H264_High_3_0,
        (id)kVTProfileLevel_H264_High_3_1,
        (id)kVTProfileLevel_H264_High_3_2,
        (id)kVTProfileLevel_H264_High_4_0,
        (id)kVTProfileLevel_H264_High_4_1,
        (id)kVTProfileLevel_H264_High_4_2,
        (id)kVTProfileLevel_H264_High_5_0,
        (id)kVTProfileLevel_H264_High_5_1,
        (id)kVTProfileLevel_H264_High_5_2,
        (id)kVTProfileLevel_H264_High_AutoLevel,
        (id)kVTProfileLevel_H264_ConstrainedHigh_AutoLevel,
    ];
#endif
}

bool accepted_profile_level(CFTypeRef value)
{
    if (!value || CFGetTypeID(value) != CFStringGetTypeID()) return false;
    CFStringRef s = (CFStringRef)value;
#ifdef ANNIBALE_OPENH264
    return (CFStringHasPrefix(s, CFSTR("H264_Baseline_")) && CFStringGetLength(s) > 14) ||
           (CFStringHasPrefix(s, CFSTR("H264_ConstrainedBaseline_")) && CFStringGetLength(s) > 25);
#else
    return CFStringHasPrefix(s, CFSTR("H264_")) && CFStringGetLength(s) > 5;
#endif
}

Encoder *storage(CFTypeRef object)
{
    return static_cast<Encoder *>(CMBaseObjectGetDerivedStorage(object));
}

void stop(Encoder *e)
{
#ifdef ANNIBALE_OPENH264
    if (e->codec) {
        e->codec->Uninitialize();
        WelsDestroySVCEncoder(e->codec);
        e->codec = nullptr;
    }
    free(e->uv);
    e->uv = nullptr;
#else
    if (e->fd >= 0) {
        if (e->sid) avc_sys_ioctl(e->fd, IRIS_IOC_CLOSE_SESSION, &e->sid);
        avc_sys_close(e->fd);
        e->fd = -1;
        e->sid = 0;
    }
    free(e->output);
    e->output = nullptr;
#endif
    if (e->format) CFRelease(e->format);
    e->format = nullptr;
}

OSStatus invalidate(CFTypeRef object)
{
    Encoder *e = storage(object);
    stop(e);
    e->session = nullptr;
    return noErr;
}

void finalize(CFTypeRef object)
{
    Encoder *e = storage(object);
    stop(e);
    if (e->profile_level) {
        CFRelease(e->profile_level);
        e->profile_level = nullptr;
    }
}

OSStatus start(CFTypeRef object, void *session, CMVideoDimensions size, CFDictionaryRef)
{
    if (size.width < 16 || size.height < 16 || size.width > 1920 || size.height > 1920 ||
        (size.width | size.height) & 1) return kVTParameterErr;
#ifndef ANNIBALE_OPENH264
    if (size.width < IRIS_MIN_DIM || size.height < IRIS_MIN_DIM ||
        size.width * size.height > IRIS_AVC_MAX_PIXELS) return kVTParameterErr;
#endif
    Encoder *e = storage(object);
    e->session = session;
    e->size = size;
    NSDictionary *attributes = @{
        (id)kCVPixelBufferWidthKey: @(size.width), (id)kCVPixelBufferHeightKey: @(size.height),
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (id)kCVPixelBufferBytesPerRowAlignmentKey: @(128),
        (id)kCVPixelBufferPlaneAlignmentKey: @(4096),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{}
    };
    return VTEncoderSessionSetPixelBufferAttributes(session, (CFDictionaryRef)attributes);
}

#ifdef ANNIBALE_OPENH264
OSStatus prepare(Encoder *e)
{
    SEncParamExt cfg = {};
    if (WelsCreateSVCEncoder(&e->codec) || !e->codec) return kVTVideoEncoderNotAvailableNowErr;
    int level = WELS_LOG_ERROR;
    e->codec->SetOption(ENCODER_OPTION_TRACE_LEVEL, &level);
    if (e->codec->GetDefaultParams(&cfg)) return kVTVideoEncoderMalfunctionErr;
    cfg.iUsageType = CAMERA_VIDEO_REAL_TIME;
    cfg.iComplexityMode = LOW_COMPLEXITY;
    cfg.iPicWidth = cfg.sSpatialLayers[0].iVideoWidth = e->size.width;
    cfg.iPicHeight = cfg.sSpatialLayers[0].iVideoHeight = e->size.height;
    cfg.iTargetBitrate = cfg.sSpatialLayers[0].iSpatialBitrate = e->bitrate;
    cfg.fMaxFrameRate = cfg.sSpatialLayers[0].fFrameRate = e->fps;
    cfg.iRCMode = RC_BITRATE_MODE;
    cfg.iTemporalLayerNum = cfg.iSpatialLayerNum = cfg.iMultipleThreadIdc = 1;
    cfg.sSpatialLayers[0].uiProfileIdc = PRO_BASELINE;
    // Keep avcC stable across IDRs within a fixed-resolution session.
    cfg.eSpsPpsIdStrategy = CONSTANT_ID;
    cfg.bEnableFrameSkip = false;
    cfg.uiIntraPeriod = e->interval;
    if (e->codec->InitializeExt(&cfg)) return kVTVideoEncoderMalfunctionErr;
    e->uv = static_cast<uint8_t *>(malloc(e->size.width * e->size.height / 2));
    return e->uv ? noErr : kVTAllocationFailedErr;
}

#else
OSStatus prepare(Encoder *e)
{
    e->fd = avc_sys_open("/dev/annibale-iris", O_RDWR | O_CLOEXEC);
    if (e->fd < 0) return kVTVideoEncoderNotAvailableNowErr;
    iris_encoder_params params = {{IRIS_CODEC_H264, (uint32_t)e->size.width, (uint32_t)e->size.height, 0},
        (uint32_t)e->bitrate, (uint32_t)e->fps, (uint32_t)e->interval};
    if (avc_sys_ioctl(e->fd, IRIS_IOC_OPEN_ENCODER, &params) || !params.session.session_id)
        return kVTVideoEncoderNotAvailableNowErr;
    e->sid = params.session.session_id;
    e->output = static_cast<uint8_t *>(malloc(IRIS_MAX_BITSTREAM_BYTES));
    return e->output ? noErr : kVTAllocationFailedErr;
}
#endif

// Put SPS/PPS in avcC and length-prefix the remaining Annex B NALs.
OSStatus sample(Encoder *e, const uint8_t *data, size_t bytes, CMTime pts, CMTime duration, CMSampleBufferRef *out)
{
    const uint8_t *sets[2] = {};
    size_t lengths[2] = {};
    NSMutableData *payload = [NSMutableData data];
    bool idr = false, picture = false;
    size_t pos = 0;
    while (pos < bytes) {
        size_t zeros = pos;
        while (pos < bytes && data[pos] == 0) ++pos;
        if (pos - zeros < 2 || pos == bytes || data[pos++] != 1) return kVTVideoEncoderMalfunctionErr;
        size_t begin = pos;
        while (pos + 2 < bytes && (data[pos] || data[pos + 1] || data[pos + 2] != 1)) ++pos;
        if (pos + 2 >= bytes) pos = bytes;
        size_t end = pos;
        while (end > begin && !data[end - 1]) --end;
        if (end == begin) return kVTVideoEncoderMalfunctionErr;
        int type = data[begin] & 31;
        if (type == 7 || type == 8) {
            sets[type - 7] = data + begin;
            lengths[type - 7] = end - begin;
        } else {
            picture |= type == 1 || type == 5;
            idr |= type == 5;
            uint32_t length = htonl((uint32_t)(end - begin));
            [payload appendBytes:&length length:4];
            [payload appendBytes:data + begin length:end - begin];
        }
    }
    if (!picture || !!sets[0] != !!sets[1]) return kVTVideoEncoderMalfunctionErr;
    if (sets[0] && sets[1]) {
        CMVideoFormatDescriptionRef format = nullptr;
        OSStatus err = CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, 2, sets, lengths, 4, &format);
        if (err) return err;
        if (e->format) CFRelease(e->format);
        e->format = format;
    }
    size_t size = payload.length;
    if (!e->format || !size) return kVTVideoEncoderMalfunctionErr;
    CMBlockBufferRef block = nullptr;
    OSStatus err = CMBlockBufferCreateWithMemoryBlock(NULL, NULL, size, NULL, NULL, 0, size, 0, &block);
    if (err) return err;
    err = CMBlockBufferReplaceDataBytes(payload.bytes, block, 0, size);
    CMSampleTimingInfo timing = {duration, pts, pts};
    if (!err) err = CMSampleBufferCreateReady(NULL, block, e->format, 1, 1, &timing, 1, &size, out);
    CFRelease(block);
    if (!err && !idr) {
        CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(*out, true);
        if (!attachments || !CFArrayGetCount(attachments)) return kVTAllocationFailedErr;
        CFDictionarySetValue((CFMutableDictionaryRef)CFArrayGetValueAtIndex(attachments, 0),
                             kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
    }
    return err;
}

OSStatus encode(CFTypeRef object, void *token, CVPixelBufferRef image, CMTime pts, CMTime duration,
                CFDictionaryRef properties)
{
    @autoreleasepool {
        Encoder *e = storage(object);
        int w = e->size.width, h = e->size.height;
        OSType pf = image ? CVPixelBufferGetPixelFormatType(image) : 0;
        if (!e->session || !image ||
            (pf != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
             pf != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) ||
            CVPixelBufferGetWidth(image) != (size_t)w || CVPixelBufferGetHeight(image) != (size_t)h ||
            CVPixelBufferGetPlaneCount(image) != 2) return kVTParameterErr;
        bool force = properties && CFDictionaryGetValue(properties, kVTEncodeFrameOptionKey_ForceKeyFrame) == kCFBooleanTrue;
#ifdef ANNIBALE_OPENH264
        bool ready = e->codec;
#else
        bool ready = e->sid;
#endif
        if (!ready) {
            OSStatus err = prepare(e);
            if (err) { stop(e); return err; }
        }
        OSStatus err = CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
        if (err) return err;
        CMSampleBufferRef buffer = nullptr;
#ifdef ANNIBALE_OPENH264
        SSourcePicture src = {};
        src.iColorFormat = videoFormatI420;
        src.iPicWidth = w;
        src.iPicHeight = h;
        src.iStride[0] = (int)CVPixelBufferGetBytesPerRowOfPlane(image, 0);
        src.iStride[1] = src.iStride[2] = w / 2;
        src.pData[0] = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(image, 0);
        src.pData[1] = e->uv;
        src.pData[2] = e->uv + w * h / 4;
        const auto *uv = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(image, 1);
        size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, 1);
        if (!src.pData[0] || !uv || stride < (size_t)w || src.iStride[0] < w ||
            CVPixelBufferGetHeightOfPlane(image, 1) < (size_t)h / 2) {
            CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
            return kVTParameterErr;
        }
        for (int y = 0; y < h / 2; ++y)
            for (int x = 0; x < w / 2; ++x) {
                src.pData[1][y * (w / 2) + x] = uv[y * stride + 2 * x];
                src.pData[2][y * (w / 2) + x] = uv[y * stride + 2 * x + 1];
            }
        src.uiTimeStamp = CMTimeConvertScale(pts, 1000, kCMTimeRoundingMethod_Default).value;
        SFrameBSInfo bs = {};
        int result = (force && e->codec->ForceIntraFrame(true)) || e->codec->EncodeFrame(&src, &bs);
        CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
        if (result || bs.iLayerNum < 1 || bs.iLayerNum > MAX_LAYER_NUM_OF_FRAME || bs.iFrameSizeInBytes <= 0)
            err = kVTVideoEncoderMalfunctionErr;
        else {
            NSMutableData *annex = [NSMutableData dataWithCapacity:bs.iFrameSizeInBytes];
            for (int i = 0; i < bs.iLayerNum; ++i) {
                const auto &layer = bs.sLayerInfo[i];
                const uint8_t *p = layer.pBsBuf;
                for (int j = 0; j < layer.iNalCount; ++j) {
                    int n = layer.pNalLengthInByte[j];
                    if (n < 5 || (size_t)n > (size_t)bs.iFrameSizeInBytes - annex.length) return kVTVideoEncoderMalfunctionErr;
                    [annex appendBytes:p length:n];
                    p += n;
                }
            }
            err = annex.length == (size_t)bs.iFrameSizeInBytes ?
                sample(e, (const uint8_t *)annex.bytes, annex.length, pts, duration, &buffer) : kVTVideoEncoderMalfunctionErr;
        }
#else
        void *y_base = CVPixelBufferGetBaseAddressOfPlane(image, 0);
        void *uv_base = CVPixelBufferGetBaseAddressOfPlane(image, 1);
        size_t y_stride = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
        size_t uv_stride = CVPixelBufferGetBytesPerRowOfPlane(image, 1);
        if (!y_base || !uv_base || y_stride < (size_t)w || uv_stride < (size_t)w ||
            CVPixelBufferGetHeightOfPlane(image, 0) < (size_t)h ||
            CVPixelBufferGetHeightOfPlane(image, 1) < (size_t)h / 2) {
            CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
            return kVTParameterErr;
        }
        iris_encode_frame frame = {e->sid, force ? IRIS_ENCODE_FORCE_IDR : 0u,
            (uintptr_t)y_base, (uintptr_t)uv_base,
            (uint32_t)y_stride, (uint32_t)uv_stride, (uintptr_t)e->output, IRIS_MAX_BITSTREAM_BYTES, 0};
        int result = avc_sys_ioctl(e->fd, IRIS_IOC_ENCODE_FRAME, &frame);
        CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
        err = result || frame.bytes > IRIS_MAX_BITSTREAM_BYTES ? kVTVideoEncoderMalfunctionErr :
            sample(e, e->output, frame.bytes, pts, duration, &buffer);
#endif
        OSStatus sent = VTEncoderSessionEmitEncodedFrame(e->session, token, err, 0, err ? nullptr : buffer);
        if (buffer) CFRelease(buffer);
        return sent;
    }
}

OSStatus complete(CFTypeRef, CMTime) { return noErr; } // No frames are held across calls.

OSStatus supported(CFTypeRef, CFDictionaryRef *out)
{
    @autoreleasepool {
        NSDictionary *number = @{(id)kVTPropertyTypeKey:(id)kVTPropertyType_Number,
            (id)kVTPropertyReadWriteStatusKey:(id)kVTPropertyReadWriteStatus_ReadWrite};
        NSDictionary *boolean = @{(id)kVTPropertyTypeKey:(id)kVTPropertyType_Boolean,
            (id)kVTPropertyReadWriteStatusKey:(id)kVTPropertyReadWriteStatus_ReadWrite};
        NSDictionary *acceleration = @{(id)kVTPropertyTypeKey:(id)kVTPropertyType_Boolean,
            (id)kVTPropertyReadWriteStatusKey:(id)kVTPropertyReadWriteStatus_ReadOnly};
        NSDictionary *profile = @{(id)kVTPropertyTypeKey:(id)kVTPropertyType_Enumeration,
            (id)kVTPropertyReadWriteStatusKey:(id)kVTPropertyReadWriteStatus_ReadWrite,
            (id)kVTPropertySupportedValueListKey:supported_profile_levels()};
        *out = (CFDictionaryRef)[@{(id)kVTCompressionPropertyKey_AverageBitRate:number,
            (id)kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder:acceleration,
            (id)kVTCompressionPropertyKey_ExpectedFrameRate:number,
            (id)kVTCompressionPropertyKey_AllowFrameReordering:boolean,
            (id)kVTCompressionPropertyKey_MaxKeyFrameInterval:number,
            (id)kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration:number,
            (id)kVTCompressionPropertyKey_RealTime:boolean,
            (id)kVTCompressionPropertyKey_ProfileLevel:profile} copy];
        return noErr;
    }
}

OSStatus get(CFTypeRef object, CFStringRef key, CFAllocatorRef, CFTypeRef *out)
{
    Encoder *e = storage(object);
    if (CFEqual(key, kVTCompressionPropertyKey_AllowFrameReordering)) *out = CFRetain(kCFBooleanFalse);
#ifdef ANNIBALE_OPENH264
    else if (CFEqual(key, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder)) *out = CFRetain(kCFBooleanFalse);
#else
    else if (CFEqual(key, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder)) *out = CFRetain(kCFBooleanTrue);
#endif
    else if (CFEqual(key, kVTCompressionPropertyKey_AverageBitRate)) *out = CFRetain(@(e->bitrate));
    else if (CFEqual(key, kVTCompressionPropertyKey_ExpectedFrameRate)) *out = CFRetain(@(e->fps));
    else if (CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameInterval)) *out = CFRetain(@(e->interval));
    else if (CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration)) *out = CFRetain(@(e->interval_duration));
    else if (CFEqual(key, kVTCompressionPropertyKey_RealTime)) *out = CFRetain(e->realtime ? kCFBooleanTrue : kCFBooleanFalse);
    else if (CFEqual(key, kVTCompressionPropertyKey_ProfileLevel))
        *out = CFRetain(e->profile_level ? e->profile_level : ANNIBALE_AVC_PROFILE_LEVEL);
    else return kVTPropertyNotSupportedErr;
    return noErr;
}

OSStatus set(CFTypeRef object, CFStringRef key, CFTypeRef value)
{
    Encoder *e = storage(object);
    if (CFEqual(key, kVTCompressionPropertyKey_AllowFrameReordering))
        return (value == kCFBooleanFalse || value == kCFBooleanTrue) ? noErr : kVTParameterErr;
    if (CFEqual(key, kVTCompressionPropertyKey_RealTime)) {
        if (!value || value == kCFBooleanFalse) { e->realtime = false; return noErr; }
        if (value == kCFBooleanTrue) { e->realtime = true; return noErr; }
        return kVTParameterErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_ProfileLevel)) {
        if (!accepted_profile_level(value)) return kVTParameterErr;
        CFStringRef next = (CFStringRef)CFRetain(value);
        if (e->profile_level) CFRelease(e->profile_level);
        e->profile_level = next;
        return noErr;
    }
    bool is_bitrate = CFEqual(key, kVTCompressionPropertyKey_AverageBitRate);
    bool is_fps = CFEqual(key, kVTCompressionPropertyKey_ExpectedFrameRate);
    bool is_interval = CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameInterval);
    bool is_duration = CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration);
    if (!is_bitrate && !is_fps && !is_interval && !is_duration) return kVTPropertyNotSupportedErr;
    if (!value || CFGetTypeID(value) != CFNumberGetTypeID()) return kVTParameterErr;
    double d = 0.0;
    if (!CFNumberGetValue((CFNumberRef)value, kCFNumberDoubleType, &d) || !isfinite(d)) return kVTParameterErr;
    if (is_bitrate) {
        if (d <= 0.0) return kVTParameterErr;
        int next = clamp_double_to_int(d, min_bitrate(), 50000000);
        if (next != e->bitrate) { e->bitrate = next; stop(e); }
        return noErr;
    }
    if (is_fps) {
        if (d <= 0.0) return kVTParameterErr;
        int next_fps = clamp_double_to_int(d, 1, 60);
        int next_interval = e->interval_duration > 0.0 ?
            clamp_double_to_int(e->interval_duration * next_fps, 1, max_keyframe_interval()) : e->interval;
        if (next_fps != e->fps || next_interval != e->interval) {
            e->fps = next_fps;
            e->interval = next_interval;
            stop(e);
        }
        return noErr;
    }
    if (is_interval) {
        if (d < 0.0) return kVTParameterErr;
        int next = d == 0.0 ? 60 : clamp_double_to_int(d, 1, max_keyframe_interval());
        e->interval_duration = 0.0;
        if (next != e->interval) { e->interval = next; stop(e); }
        return noErr;
    }
    if (d < 0.0) return kVTParameterErr;
    e->interval_duration = d;
    int next = d == 0.0 ? 60 : clamp_double_to_int(d * e->fps, 1, max_keyframe_interval());
    if (next != e->interval) { e->interval = next; stop(e); }
    return noErr;
}

// CMBaseObject and VTVideoEncoder v3 layout used by 23G90 VCPHEVC.
struct Base {
    size_t version, bytes;
    void *initialize;
    decltype(invalidate) *AVC_PTRAUTH_FUNC(0x3af8) close;
    decltype(finalize) *AVC_PTRAUTH_FUNC(0x5680) destroy;
    void *description;
    decltype(get) *AVC_PTRAUTH_FUNC(0x9725) copy;
    decltype(set) *AVC_PTRAUTH_FUNC(0x2724) property;
    void *equal, *hash;
};
struct ClassMethods {
    size_t version;
    decltype(start) *AVC_PTRAUTH_FUNC(0x6411) begin;
    decltype(encode) *AVC_PTRAUTH_FUNC(0x89f7) frame;
    decltype(complete) *AVC_PTRAUTH_FUNC(0x434e) drain;
    decltype(supported) *AVC_PTRAUTH_FUNC(0x78fe) props;
    void *optional[17];
};
struct Table {
    uintptr_t reserved;
    const Base *AVC_PTRAUTH_DATA(0xb911) base;
    const ClassMethods *AVC_PTRAUTH_DATA(0x076b) derived;
};
const Base base = {1, sizeof(Encoder), nullptr, invalidate, finalize, nullptr, get, set, nullptr, nullptr};
const ClassMethods methods = {3, start, encode, complete, supported, {}};
const Table table = {0, &base, &methods};

OSStatus create(CMVideoCodecType type, CFAllocatorRef allocator, CFTypeRef *out)
{
    if (type != kCMVideoCodecType_H264) return kVTCouldNotFindVideoEncoderErr;
    OSStatus err = CMDerivedObjectCreate(allocator, &table, VTVideoEncoderGetClassID(), out);
    if (!err) {
        Encoder *e = storage(*out);
#ifndef ANNIBALE_OPENH264
        e->fd = -1;
#endif
        e->profile_level = (CFStringRef)CFRetain(ANNIBALE_AVC_PROFILE_LEVEL);
        e->interval_duration = 0.0;
        e->bitrate = 4000000;
        e->interval = 60;
        e->fps = 30;
        e->realtime = false;
    }
    return err;
}
}

extern "C" OSStatus annibale_register_avc(bool mirroring)
{
    @autoreleasepool {
#ifdef ANNIBALE_OPENH264
        NSDictionary *info = @{@"CMClassImplementationID":@"org.hackios.avc.openh264",
            (id)kVTVideoEncoder_EncoderNameKey:@"OpenH264", (id)kVTVideoEncoder_Rating:@90,
            (id)kVTVideoEncoder_IsHardwareAccelerated:@NO, (id)kVTVideoEncoder_AllowSandboxedEncode:@YES,
            (id)kVTVideoEncoderInfo_SupportedProfileArray:@[@(66)]};
#else
        NSDictionary *info = @{@"CMClassImplementationID":@"org.hackios.avc.iris",
            (id)kVTVideoEncoder_EncoderNameKey:@"Qualcomm Iris AVC", (id)kVTVideoEncoder_Rating:@90,
            (id)kVTVideoEncoder_IsHardwareAccelerated:@YES, (id)kVTVideoEncoder_AllowSandboxedEncode:@YES,
            (id)kVTVideoEncoderInfo_SupportedProfileArray:@[@(66), @(77), @(100)]};
#endif
        OSStatus status = VTRegisterVideoEncoderWithInfo(kCMVideoCodecType_H264, (CFDictionaryRef)info, create);
        if (!status && mirroring) {
            // The 23G90 ftvc passthrough selects the legacy H.264 encoder for AirPlay.
            // Select AVC only in this process, without changing the persistent domain.
            NSUserDefaults *defaults = [[NSUserDefaults alloc] initWithSuiteName:@"com.apple.coremedia"];
            [defaults registerDefaults:@{@"wirelessdisplay_encoder_codec_type":@"avc1"}];
            [defaults release];
            // AVConference sends through avconferenced, outside this encoder's process.
            // Use AirPlaySender's TCP screen stream so VideoToolbox sees the AVC encoder.
            NSUserDefaults *airplay = [[NSUserDefaults alloc] initWithSuiteName:@"com.apple.airplay"];
            [airplay registerDefaults:@{@"AVConferenceBasedScreenMirroring":@NO}];
            [airplay release];
        }
        return status;
    }
}
