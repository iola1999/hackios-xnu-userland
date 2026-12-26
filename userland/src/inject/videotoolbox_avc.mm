/* 23G90 AVC/FTVC encoder. VideoToolbox owns the session and frame tokens. */
#import <Accelerate/Accelerate.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <math.h>
#include "annibale_avc_vui.h"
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
#define ANNIBALE_AVC_ENTROPY_MODE kVTH264EntropyMode_CAVLC
#else
#define ANNIBALE_AVC_PROFILE_LEVEL kVTProfileLevel_H264_High_AutoLevel
#define ANNIBALE_AVC_PROFILE_IDC 100
#define ANNIBALE_AVC_ENTROPY_MODE kVTH264EntropyMode_CABAC
#endif

/* Private 23G90 VideoToolbox keys populated by AVFCapture/BWVideoCompressorNode for avc1. */
static CFStringRef const kKeyPriority = CFSTR("Priority");
static CFStringRef const kKeyQuantizationScalingMatrixPreset = CFSTR("QuantizationScalingMatrixPreset");
static CFStringRef const kKeyFrameRateTargetForAverageBitrate = CFSTR("FrameRateTargetForAverageBitrate");
static CFStringRef const kKeyAverageNonDroppableFrameRate = CFSTR("AverageNonDroppableFrameRate");
static CFStringRef const kKeyBaseLayerFrameRate = CFSTR("BaseLayerFrameRate");
static CFStringRef const kKeyPerceptualQualityOptimization = CFSTR("PerceptualQualityOptimization");
static CFStringRef const kKeyMinimizeMemoryUsage = CFSTR("MinimizeMemoryUsage");
static CFStringRef const kKeyPrepareEncodedSampleBuffersForPaddedWrites =
    CFSTR("PrepareEncodedSampleBuffersForPaddedWrites");
static CFStringRef const kKeyRelaxAverageBitRateTarget = CFSTR("RelaxAverageBitRateTarget");
static CFStringRef const kKeyTemporalNoiseReduction = CFSTR("EnableMCTF");
static CFStringRef const kKeyMinAllowedFrameQP = CFSTR("MinAllowedFrameQP");
static CFStringRef const kKeyMaxAllowedFrameQP = CFSTR("MaxAllowedFrameQP");
static CFStringRef const kKeyFigThreadPriority = CFSTR("FigThreadPriority");
static CFStringRef const kKeyNegotiationDetails = CFSTR("NegotiationDetails");
static CFStringRef const kKeyEncoderFirstMbInRecvSlices = CFSTR("EncoderFirstMbInRecvSlices");
static CFStringRef const kKeyUserFrameType = CFSTR("UserFrameType");
static CFStringRef const kKeySetDPB = CFSTR("SetDPB");
static CFStringRef const kKeyPixelTransferProperties = CFSTR("PixelTransferProperties");
static CFStringRef const kKeyColorPrimaries = CFSTR("ColorPrimaries");
static CFStringRef const kKeyTransferFunction = CFSTR("TransferFunction");
static CFStringRef const kKeyYCbCrMatrix = CFSTR("YCbCrMatrix");
static constexpr CMVideoCodecType kCodecFTVC = 0x66747663u; /* 'ftvc' */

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
    uint8_t *nv12_video;
    size_t nv12_video_cap;
    CMVideoDimensions size;
    CMVideoFormatDescriptionRef format;
    CFStringRef profile_level;
    CFStringRef entropy_mode;
    CFStringRef negotiation_details;
    CFArrayRef data_rate_limits;
    double interval_duration;
    double fps_target_for_avg_bitrate;
    double avg_non_droppable_fps;
    double base_layer_fps;
    int bitrate, fps, interval;
    int priority;
    int qsm_preset;
    int max_frame_delay_count;
    int min_frame_qp;
    int max_frame_qp;
    int fig_thread_priority;
    bool is_ftvc;
    bool append_feature_flags;
    bool realtime;
    bool prioritize_speed;
    bool max_power_efficiency;
    bool allow_open_gop;
    bool perceptual_quality_opt;
    bool minimize_memory;
    bool padded_writes;
    bool relax_avg_bitrate;
    bool temporal_noise_reduction;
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

bool accepted_entropy_mode(CFTypeRef value)
{
    if (!value || CFGetTypeID(value) != CFStringGetTypeID()) return false;
    CFStringRef s = (CFStringRef)value;
#ifdef ANNIBALE_OPENH264
    return CFEqual(s, kVTH264EntropyMode_CAVLC);
#else
    return CFEqual(s, kVTH264EntropyMode_CABAC) || CFEqual(s, kVTH264EntropyMode_CAVLC);
#endif
}

NSArray *supported_entropy_modes(void)
{
#ifdef ANNIBALE_OPENH264
    return @[(id)kVTH264EntropyMode_CAVLC];
#else
    return @[(id)kVTH264EntropyMode_CABAC, (id)kVTH264EntropyMode_CAVLC];
#endif
}

bool valid_data_rate_limits(CFTypeRef value)
{
    if (!value) return true;
    if (CFGetTypeID(value) != CFArrayGetTypeID()) return false;
    CFArrayRef arr = (CFArrayRef)value;
    CFIndex n = CFArrayGetCount(arr);
    if ((n & 1) != 0) return false;
    for (CFIndex i = 0; i < n; i++) {
        CFTypeRef item = CFArrayGetValueAtIndex(arr, i);
        double d = 0.0;
        if (!item || CFGetTypeID(item) != CFNumberGetTypeID() ||
            !CFNumberGetValue((CFNumberRef)item, kCFNumberDoubleType, &d) ||
            !isfinite(d) || d <= 0.0) {
            return false;
        }
    }
    return true;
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
    free(e->nv12_video);
    e->nv12_video = nullptr;
    e->nv12_video_cap = 0;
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
    if (e->entropy_mode) {
        CFRelease(e->entropy_mode);
        e->entropy_mode = nullptr;
    }
    if (e->negotiation_details) {
        CFRelease(e->negotiation_details);
        e->negotiation_details = nullptr;
    }
    if (e->data_rate_limits) {
        CFRelease(e->data_rate_limits);
        e->data_rate_limits = nullptr;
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
    id pfValue = e->is_ftvc ?
        @[@(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange),
          @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)] :
        @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    NSDictionary *attributes = @{
        (id)kCVPixelBufferWidthKey: @(size.width), (id)kCVPixelBufferHeightKey: @(size.height),
        (id)kCVPixelBufferPixelFormatTypeKey: pfValue,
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
    bool has_last_nal = false;
    size_t last_nal_len_off = 0;
    uint32_t last_nal_bytes = 0;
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
        } else if (e->is_ftvc && type == 9) {
            continue;
        } else {
            picture |= type == 1 || type == 5;
            idr |= type == 5;
            uint32_t nal_bytes = (uint32_t)(end - begin);
            uint32_t length = htonl(nal_bytes);
            last_nal_len_off = payload.length;
            last_nal_bytes = nal_bytes;
            has_last_nal = true;
            [payload appendBytes:&length length:4];
            [payload appendBytes:data + begin length:end - begin];
        }
    }
    if (!picture || !!sets[0] != !!sets[1]) return kVTVideoEncoderMalfunctionErr;
    if (sets[0] && sets[1]) {
        uint8_t timed_sps[384];
        const uint8_t *param_ptrs[2] = { sets[0], sets[1] };
        size_t param_lens[2] = { lengths[0], lengths[1] };
        if (e->is_ftvc) {
            size_t tn = annibale_avc_sps_inject_vui_timing(sets[0], lengths[0],
                (uint32_t)(e->fps > 0 ? e->fps : 30), timed_sps, sizeof(timed_sps));
            if (tn > 0) {
                param_ptrs[0] = timed_sps;
                param_lens[0] = tn;
            }
        }
        CMVideoFormatDescriptionRef format = nullptr;
        OSStatus err = CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, 2, param_ptrs, param_lens, 4, &format);
        if (err) return err;
        if (e->format) CFRelease(e->format);
        e->format = format;
    }
    if (e->append_feature_flags && has_last_nal) {
        uint32_t padded_len = htonl(last_nal_bytes + 1u);
        uint8_t zero = 0u;
        [payload replaceBytesInRange:NSMakeRange(last_nal_len_off, 4) withBytes:&padded_len];
        [payload appendBytes:&zero length:1];
    }
    size_t size = payload.length;
    if (!e->format || !size) return kVTVideoEncoderMalfunctionErr;
    CMBlockBufferRef block = nullptr;
    OSStatus err = CMBlockBufferCreateWithMemoryBlock(NULL, NULL, size, NULL, NULL, 0, size, 0, &block);
    if (err) return err;
    err = CMBlockBufferReplaceDataBytes(payload.bytes, block, 0, size);
    CMSampleTimingInfo timing = {duration, pts, e->is_ftvc ? kCMTimeInvalid : pts};
    if (!err) err = CMSampleBufferCreateReady(NULL, block, e->format, 1, 1, &timing, 1, &size, out);
    CFRelease(block);
    if (!err) {
        CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(*out, true);
        if (!attachments || !CFArrayGetCount(attachments)) return kVTAllocationFailedErr;
        CFMutableDictionaryRef info = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
        CFDictionarySetValue(info, kCMSampleAttachmentKey_DependsOnOthers,
                             idr ? kCFBooleanFalse : kCFBooleanTrue);
        if (!idr) {
            CFDictionarySetValue(info, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
        }
    }
    return err;
}

bool wants_idr_frame(CFDictionaryRef properties)
{
    if (!properties) return false;
    CFTypeRef fk = CFDictionaryGetValue(properties, kVTEncodeFrameOptionKey_ForceKeyFrame);
    if (fk == kCFBooleanTrue) return true;
    if (fk && CFGetTypeID(fk) == CFNumberGetTypeID()) {
        int v = 0;
        if (CFNumberGetValue((CFNumberRef)fk, kCFNumberIntType, &v) && v != 0) return true;
    }
    if (CFDictionaryGetValue(properties, kKeyEncoderFirstMbInRecvSlices) != nullptr) return true;
    if (CFDictionaryGetValue(properties, kKeySetDPB) != nullptr) return true;
    CFTypeRef uft = CFDictionaryGetValue(properties, kKeyUserFrameType);
    if (uft && CFGetTypeID(uft) == CFNumberGetTypeID()) {
        int ft = 0;
        if (CFNumberGetValue((CFNumberRef)uft, kCFNumberIntType, &ft) && ft == 3) return true;
    }
    return false;
}

bool convert_full_nv12_to_video(Encoder *e, const uint8_t *y_src, size_t y_stride,
    const uint8_t *uv_src, size_t uv_stride, int w, int h)
{
    static uint8_t y_lut[256], uv_lut[256];
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        annibale_nv12_full_to_video_lut_init(y_lut, uv_lut);
    });
    size_t y_bytes = (size_t)w * (size_t)h;
    size_t need = y_bytes + y_bytes / 2u;
    if (e->nv12_video_cap < need) {
        uint8_t *buf = static_cast<uint8_t *>(realloc(e->nv12_video, need));
        if (!buf) return false;
        e->nv12_video = buf;
        e->nv12_video_cap = need;
    }
    uint8_t *y_dst = e->nv12_video;
    uint8_t *uv_dst = e->nv12_video + y_bytes;
    vImage_Buffer yin = { (void *)y_src, (vImagePixelCount)h, (vImagePixelCount)w, y_stride };
    vImage_Buffer yout = { y_dst, (vImagePixelCount)h, (vImagePixelCount)w, (size_t)w };
    if (vImageTableLookUp_Planar8(&yin, &yout, y_lut, kvImageNoFlags) != kvImageNoError) {
        annibale_nv12_apply_lut_scalar(y_src, y_stride, y_dst, (size_t)w, (size_t)w, (size_t)h, y_lut);
    }
    vImage_Buffer uvin = { (void *)uv_src, (vImagePixelCount)(h / 2), (vImagePixelCount)w, uv_stride };
    vImage_Buffer uvout = { uv_dst, (vImagePixelCount)(h / 2), (vImagePixelCount)w, (size_t)w };
    if (vImageTableLookUp_Planar8(&uvin, &uvout, uv_lut, kvImageNoFlags) != kvImageNoError) {
        annibale_nv12_apply_lut_scalar(uv_src, uv_stride, uv_dst, (size_t)w, (size_t)w, (size_t)(h / 2), uv_lut);
    }
    return true;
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
        bool force = wants_idr_frame(properties);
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
        const uint8_t *y_src = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(image, 0);
        const uint8_t *uv = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(image, 1);
        size_t y_stride = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
        size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, 1);
        if (!y_src || !uv || stride < (size_t)w || y_stride < (size_t)w ||
            CVPixelBufferGetHeightOfPlane(image, 0) < (size_t)h ||
            CVPixelBufferGetHeightOfPlane(image, 1) < (size_t)h / 2) {
            CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
            return kVTParameterErr;
        }
        if (e->is_ftvc && pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
            if (!convert_full_nv12_to_video(e, y_src, y_stride, uv, stride, w, h)) {
                CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
                return kVTAllocationFailedErr;
            }
            y_src = e->nv12_video;
            uv = e->nv12_video + (size_t)w * (size_t)h;
            y_stride = (size_t)w;
            stride = (size_t)w;
        }
        SSourcePicture src = {};
        src.iColorFormat = videoFormatI420;
        src.iPicWidth = w;
        src.iPicHeight = h;
        src.iStride[0] = (int)y_stride;
        src.iStride[1] = src.iStride[2] = w / 2;
        src.pData[0] = const_cast<uint8_t *>(y_src);
        src.pData[1] = e->uv;
        src.pData[2] = e->uv + w * h / 4;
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
        const void *enc_y = y_base;
        const void *enc_uv = uv_base;
        size_t enc_ys = y_stride;
        size_t enc_uvs = uv_stride;
        if (e->is_ftvc && pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
            if (!convert_full_nv12_to_video(e, (const uint8_t *)y_base, y_stride,
                (const uint8_t *)uv_base, uv_stride, w, h)) {
                CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
                return kVTAllocationFailedErr;
            }
            enc_y = e->nv12_video;
            enc_uv = e->nv12_video + (size_t)w * (size_t)h;
            enc_ys = (size_t)w;
            enc_uvs = (size_t)w;
        }
        iris_encode_frame frame = {e->sid, force ? IRIS_ENCODE_FORCE_IDR : 0u,
            (uintptr_t)enc_y, (uintptr_t)enc_uv,
            (uint32_t)enc_ys, (uint32_t)enc_uvs, (uintptr_t)e->output, IRIS_MAX_BITSTREAM_BYTES, 0};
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
        NSDictionary *entropy = @{(id)kVTPropertyTypeKey:(id)kVTPropertyType_Enumeration,
            (id)kVTPropertyReadWriteStatusKey:(id)kVTPropertyReadWriteStatus_ReadWrite,
            (id)kVTPropertySupportedValueListKey:supported_entropy_modes()};
        NSDictionary *array = @{(id)kVTPropertyReadWriteStatusKey:(id)kVTPropertyReadWriteStatus_ReadWrite};
        *out = (CFDictionaryRef)[@{(id)kVTCompressionPropertyKey_AverageBitRate:number,
            (id)kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder:acceleration,
            (id)kVTCompressionPropertyKey_ExpectedFrameRate:number,
            (id)kVTCompressionPropertyKey_AllowFrameReordering:boolean,
            (id)kVTCompressionPropertyKey_MaxKeyFrameInterval:number,
            (id)kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration:number,
            (id)kVTCompressionPropertyKey_RealTime:boolean,
            (id)kVTCompressionPropertyKey_ProfileLevel:profile,
            (id)kVTCompressionPropertyKey_H264EntropyMode:entropy,
            (id)kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality:boolean,
            (id)kVTCompressionPropertyKey_MaximizePowerEfficiency:boolean,
            (id)kVTCompressionPropertyKey_AllowOpenGOP:boolean,
            (id)kVTCompressionPropertyKey_MaxFrameDelayCount:number,
            (id)kVTCompressionPropertyKey_DataRateLimits:array,
            (id)kKeyPriority:number,
            (id)kKeyQuantizationScalingMatrixPreset:number,
            (id)kKeyFrameRateTargetForAverageBitrate:number,
            (id)kKeyAverageNonDroppableFrameRate:number,
            (id)kKeyBaseLayerFrameRate:number,
            (id)kKeyPerceptualQualityOptimization:boolean,
            (id)kKeyMinimizeMemoryUsage:boolean,
            (id)kKeyPrepareEncodedSampleBuffersForPaddedWrites:boolean,
            (id)kKeyRelaxAverageBitRateTarget:boolean,
            (id)kKeyTemporalNoiseReduction:boolean,
            (id)kKeyMinAllowedFrameQP:number,
            (id)kKeyMaxAllowedFrameQP:number,
            (id)kKeyFigThreadPriority:number,
            (id)kKeyNegotiationDetails:array,
            (id)kKeyPixelTransferProperties:array,
            (id)kKeyColorPrimaries:array,
            (id)kKeyTransferFunction:array,
            (id)kKeyYCbCrMatrix:array} copy];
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
    else if (CFEqual(key, kVTCompressionPropertyKey_H264EntropyMode))
        *out = CFRetain(e->entropy_mode ? e->entropy_mode : ANNIBALE_AVC_ENTROPY_MODE);
    else if (CFEqual(key, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality))
        *out = CFRetain(e->prioritize_speed ? kCFBooleanTrue : kCFBooleanFalse);
    else if (CFEqual(key, kVTCompressionPropertyKey_MaximizePowerEfficiency))
        *out = CFRetain(e->max_power_efficiency ? kCFBooleanTrue : kCFBooleanFalse);
    else if (CFEqual(key, kVTCompressionPropertyKey_AllowOpenGOP))
        *out = CFRetain(e->allow_open_gop ? kCFBooleanTrue : kCFBooleanFalse);
    else if (CFEqual(key, kVTCompressionPropertyKey_MaxFrameDelayCount))
        *out = CFRetain(@(e->max_frame_delay_count));
    else if (CFEqual(key, kVTCompressionPropertyKey_DataRateLimits))
        *out = e->data_rate_limits ? CFRetain(e->data_rate_limits) : nullptr;
    else if (CFEqual(key, kKeyPriority)) *out = CFRetain(@(e->priority));
    else if (CFEqual(key, kKeyQuantizationScalingMatrixPreset)) *out = CFRetain(@(e->qsm_preset));
    else if (CFEqual(key, kKeyFrameRateTargetForAverageBitrate)) *out = CFRetain(@(e->fps_target_for_avg_bitrate));
    else if (CFEqual(key, kKeyAverageNonDroppableFrameRate)) *out = CFRetain(@(e->avg_non_droppable_fps));
    else if (CFEqual(key, kKeyBaseLayerFrameRate)) *out = CFRetain(@(e->base_layer_fps));
    else if (CFEqual(key, kKeyPerceptualQualityOptimization))
        *out = CFRetain(e->perceptual_quality_opt ? kCFBooleanTrue : kCFBooleanFalse);
    else if (CFEqual(key, kKeyMinimizeMemoryUsage))
        *out = CFRetain(e->minimize_memory ? kCFBooleanTrue : kCFBooleanFalse);
    else if (CFEqual(key, kKeyPrepareEncodedSampleBuffersForPaddedWrites))
        *out = CFRetain(e->padded_writes ? kCFBooleanTrue : kCFBooleanFalse);
    else if (CFEqual(key, kKeyRelaxAverageBitRateTarget))
        *out = CFRetain(e->relax_avg_bitrate ? kCFBooleanTrue : kCFBooleanFalse);
    else if (CFEqual(key, kKeyTemporalNoiseReduction))
        *out = CFRetain(e->temporal_noise_reduction ? kCFBooleanTrue : kCFBooleanFalse);
    else if (CFEqual(key, kKeyMinAllowedFrameQP)) *out = CFRetain(@(e->min_frame_qp));
    else if (CFEqual(key, kKeyMaxAllowedFrameQP)) *out = CFRetain(@(e->max_frame_qp));
    else if (CFEqual(key, kKeyFigThreadPriority)) *out = CFRetain(@(e->fig_thread_priority));
    else if (CFEqual(key, kKeyNegotiationDetails))
        *out = e->negotiation_details ? CFRetain(e->negotiation_details) : nullptr;
    else return kVTPropertyNotSupportedErr;
    return noErr;
}

OSStatus set_bool_prop(CFTypeRef value, bool *dst)
{
    if (!value || value == kCFBooleanFalse) { *dst = false; return noErr; }
    if (value == kCFBooleanTrue) { *dst = true; return noErr; }
    return kVTParameterErr;
}

OSStatus set(CFTypeRef object, CFStringRef key, CFTypeRef value)
{
    Encoder *e = storage(object);
    if (CFEqual(key, kVTCompressionPropertyKey_AllowFrameReordering))
        return (value == kCFBooleanFalse || value == kCFBooleanTrue) ? noErr : kVTParameterErr;
    if (CFEqual(key, kVTCompressionPropertyKey_RealTime)) return set_bool_prop(value, &e->realtime);
    if (CFEqual(key, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality))
        return set_bool_prop(value, &e->prioritize_speed);
    if (CFEqual(key, kVTCompressionPropertyKey_MaximizePowerEfficiency))
        return set_bool_prop(value, &e->max_power_efficiency);
    if (CFEqual(key, kVTCompressionPropertyKey_AllowOpenGOP))
        return set_bool_prop(value, &e->allow_open_gop);
    if (CFEqual(key, kKeyPerceptualQualityOptimization))
        return set_bool_prop(value, &e->perceptual_quality_opt);
    if (CFEqual(key, kKeyMinimizeMemoryUsage))
        return set_bool_prop(value, &e->minimize_memory);
    if (CFEqual(key, kKeyPrepareEncodedSampleBuffersForPaddedWrites))
        return set_bool_prop(value, &e->padded_writes);
    if (CFEqual(key, kKeyRelaxAverageBitRateTarget))
        return set_bool_prop(value, &e->relax_avg_bitrate);
    if (CFEqual(key, kKeyTemporalNoiseReduction))
        return set_bool_prop(value, &e->temporal_noise_reduction);
    if (CFEqual(key, kVTCompressionPropertyKey_ProfileLevel)) {
        if (!accepted_profile_level(value)) return kVTParameterErr;
        CFStringRef next = (CFStringRef)CFRetain(value);
        if (e->profile_level) CFRelease(e->profile_level);
        e->profile_level = next;
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_H264EntropyMode)) {
        if (!accepted_entropy_mode(value)) return kVTParameterErr;
        CFStringRef next = (CFStringRef)CFRetain(value);
        if (e->entropy_mode) CFRelease(e->entropy_mode);
        e->entropy_mode = next;
        return noErr;
    }
    if (CFEqual(key, kKeyNegotiationDetails)) {
        if (value && CFGetTypeID(value) != CFStringGetTypeID()) return kVTParameterErr;
        CFStringRef next = value ? (CFStringRef)CFRetain(value) : nullptr;
        if (e->negotiation_details) CFRelease(e->negotiation_details);
        e->negotiation_details = next;
        e->append_feature_flags = next != nullptr && CFStringGetLength(next) > 0 &&
            !CFEqual(next, CFSTR("FLS"));
        return noErr;
    }
    if (CFEqual(key, kKeyPixelTransferProperties) || CFEqual(key, kKeyColorPrimaries) ||
        CFEqual(key, kKeyTransferFunction) || CFEqual(key, kKeyYCbCrMatrix)) {
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_DataRateLimits)) {
        if (!valid_data_rate_limits(value)) return kVTParameterErr;
        CFArrayRef next = value ? CFArrayCreateCopy(kCFAllocatorDefault, (CFArrayRef)value) : nullptr;
        if (value && !next) return kVTAllocationFailedErr;
        if (e->data_rate_limits) CFRelease(e->data_rate_limits);
        e->data_rate_limits = next;
        return noErr;
    }
    bool is_bitrate = CFEqual(key, kVTCompressionPropertyKey_AverageBitRate);
    bool is_fps = CFEqual(key, kVTCompressionPropertyKey_ExpectedFrameRate);
    bool is_interval = CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameInterval);
    bool is_duration = CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration);
    bool is_delay = CFEqual(key, kVTCompressionPropertyKey_MaxFrameDelayCount);
    bool is_priority = CFEqual(key, kKeyPriority);
    bool is_qsm = CFEqual(key, kKeyQuantizationScalingMatrixPreset);
    bool is_fps_target = CFEqual(key, kKeyFrameRateTargetForAverageBitrate);
    bool is_non_drop_fps = CFEqual(key, kKeyAverageNonDroppableFrameRate);
    bool is_base_fps = CFEqual(key, kKeyBaseLayerFrameRate);
    bool is_min_qp = CFEqual(key, kKeyMinAllowedFrameQP);
    bool is_max_qp = CFEqual(key, kKeyMaxAllowedFrameQP);
    bool is_thread_prio = CFEqual(key, kKeyFigThreadPriority);
    if (!is_bitrate && !is_fps && !is_interval && !is_duration && !is_delay &&
        !is_priority && !is_qsm && !is_fps_target && !is_non_drop_fps && !is_base_fps &&
        !is_min_qp && !is_max_qp && !is_thread_prio)
        return kVTPropertyNotSupportedErr;
    if (!value || CFGetTypeID(value) != CFNumberGetTypeID()) return kVTParameterErr;
    double d = 0.0;
    if (!CFNumberGetValue((CFNumberRef)value, kCFNumberDoubleType, &d) || !isfinite(d)) return kVTParameterErr;
    if (is_min_qp) {
        if (d < 0.0 || d > 100.0) return kVTParameterErr;
        e->min_frame_qp = (int)llround(d);
        return noErr;
    }
    if (is_max_qp) {
        if (d < 0.0 || d > 100.0) return kVTParameterErr;
        e->max_frame_qp = (int)llround(d);
        return noErr;
    }
    if (is_thread_prio) {
        if (d < 0.0 || d > 100.0) return kVTParameterErr;
        e->fig_thread_priority = (int)llround(d);
        return noErr;
    }
    if (is_delay) {
        if (d < -1.0 || d > 1000.0) return kVTParameterErr;
        e->max_frame_delay_count = (int)llround(d);
        return noErr;
    }
    if (is_priority) {
        if (d < 0.0 || d > 1000.0) return kVTParameterErr;
        e->priority = (int)llround(d);
        return noErr;
    }
    if (is_qsm) {
        if (d < 0.0 || d > 1000.0) return kVTParameterErr;
        e->qsm_preset = (int)llround(d);
        return noErr;
    }
    if (is_fps_target) {
        if (d <= 0.0) return kVTParameterErr;
        e->fps_target_for_avg_bitrate = d;
        return noErr;
    }
    if (is_non_drop_fps) {
        if (d < 0.0) return kVTParameterErr;
        e->avg_non_droppable_fps = d;
        return noErr;
    }
    if (is_base_fps) {
        if (d < 0.0) return kVTParameterErr;
        e->base_layer_fps = d;
        return noErr;
    }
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
    if (type != kCMVideoCodecType_H264 && type != kCodecFTVC) return kVTCouldNotFindVideoEncoderErr;
    OSStatus err = CMDerivedObjectCreate(allocator, &table, VTVideoEncoderGetClassID(), out);
    if (!err) {
        Encoder *e = storage(*out);
#ifndef ANNIBALE_OPENH264
        e->fd = -1;
#endif
        e->nv12_video = nullptr;
        e->nv12_video_cap = 0;
        e->profile_level = (CFStringRef)CFRetain(ANNIBALE_AVC_PROFILE_LEVEL);
        e->entropy_mode = (CFStringRef)CFRetain(ANNIBALE_AVC_ENTROPY_MODE);
        e->negotiation_details = nullptr;
        e->data_rate_limits = nullptr;
        e->interval_duration = 0.0;
        e->fps_target_for_avg_bitrate = 0.0;
        e->avg_non_droppable_fps = 0.0;
        e->base_layer_fps = 0.0;
        e->bitrate = 4000000;
        e->interval = 60;
        e->fps = 30;
        e->priority = 0;
        e->qsm_preset = 0;
        e->max_frame_delay_count = 0;
        e->min_frame_qp = 0;
        e->max_frame_qp = 0;
        e->fig_thread_priority = 0;
        e->is_ftvc = (type == kCodecFTVC);
        e->append_feature_flags = false;
        e->realtime = false;
        e->prioritize_speed = false;
        e->max_power_efficiency = false;
        e->allow_open_gop = false;
        e->perceptual_quality_opt = false;
        e->minimize_memory = false;
        e->padded_writes = false;
        e->relax_avg_bitrate = false;
        e->temporal_noise_reduction = false;
    }
    return err;
}
}

extern "C" OSStatus annibale_register_ftvc(void)
{
    @autoreleasepool {
#ifdef ANNIBALE_OPENH264
        NSDictionary *info = @{@"CMClassImplementationID":@"org.hackios.ftvc.openh264",
            (id)kVTVideoEncoder_EncoderNameKey:@"OpenH264 FTVC", (id)kVTVideoEncoder_Rating:@1000000,
            (id)kVTVideoEncoder_IsHardwareAccelerated:@NO, (id)kVTVideoEncoder_AllowSandboxedEncode:@YES,
            (id)kVTVideoEncoderInfo_SupportedProfileArray:@[@(66)]};
#else
        NSDictionary *info = @{@"CMClassImplementationID":@"org.hackios.ftvc.iris",
            (id)kVTVideoEncoder_EncoderNameKey:@"Qualcomm Iris FTVC", (id)kVTVideoEncoder_Rating:@1000000,
            (id)kVTVideoEncoder_IsHardwareAccelerated:@YES, (id)kVTVideoEncoder_AllowSandboxedEncode:@YES,
            (id)kVTVideoEncoderInfo_SupportedProfileArray:@[@(66), @(77), @(100)]};
#endif
        return VTRegisterVideoEncoderWithInfo(kCodecFTVC, (CFDictionaryRef)info, create);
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
