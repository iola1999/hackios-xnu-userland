/* Scale ReplayKit SDR recordings and capture dimensions that exceed the Iris encoder limits. */
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#import <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

namespace {

constexpr double kMaxIrisEncoderDimension = 1920.0;
constexpr double kMaxIrisEncoderPixels = 1920.0 * 1080.0;
IMP original_init;
IMP original_finish;
IMP original_dealloc;
IMP original_setup_fig_capture;
pthread_mutex_t scaled_writer_lock = PTHREAD_MUTEX_INITIALIZER;
int active_scaled_writers;
char scaled_writer_tag;

BOOL h264_encoder_available(void)
{
#ifdef ANNIBALE_REPLAYKIT_HOST_TEST
    return annibale_replaykit_test_h264_available();
#else
    BOOL available = NO;
    CFArrayRef encoders = nullptr;
    OSStatus status = VTCopyVideoEncoderList(nullptr, &encoders);
    if (status == noErr && encoders) {
        CFIndex count = CFArrayGetCount(encoders);
        for (CFIndex i = 0; i < count; i++) {
            CFDictionaryRef info = (CFDictionaryRef)CFArrayGetValueAtIndex(encoders, i);
            CFNumberRef codec = (CFNumberRef)CFDictionaryGetValue(info, kVTVideoEncoderList_CodecType);
            int32_t type = 0;
            CFStringRef encoder_id = (CFStringRef)CFDictionaryGetValue(info, kVTVideoEncoderList_EncoderID);
            if (codec && CFNumberGetValue(codec, kCFNumberSInt32Type, &type) &&
                (CMVideoCodecType)type == kCMVideoCodecType_H264 && encoder_id &&
                CFEqual(encoder_id, CFSTR("org.hackios.avc.iris"))) {
                available = YES;
                break;
            }
        }
    }
    if (encoders) CFRelease(encoders);
    return available;
#endif
}

BOOL fits_iris_encoder(CGSize size)
{
    return fmax(size.width, size.height) <= kMaxIrisEncoderDimension &&
        size.width * size.height <= kMaxIrisEncoderPixels;
}

CGSize scaled_size(CGSize size)
{
    if (fits_iris_encoder(size)) return size;
    double dimension_scale = kMaxIrisEncoderDimension / fmax(size.width, size.height);
    double pixel_scale = sqrt(kMaxIrisEncoderPixels / (size.width * size.height));
    double scale = fmin(1.0, fmin(dimension_scale, pixel_scale));
    double width = floor((size.width * scale + 0.00001) / 2.0) * 2.0;
    double height = floor((size.height * scale + 0.00001) / 2.0) * 2.0;
    return CGSizeMake(fmax(width, 2.0), fmax(height, 2.0));
}

BOOL adjust_writer_format(CGSize *size, id *codec, long setting)
{
    if (setting != 0 || fits_iris_encoder(*size) || !h264_encoder_available()) return NO;
    id input_codec = *codec;
    if (![input_codec isEqualToString:@"hvc1"] &&
        ![input_codec isEqualToString:@"avc1"]) return NO;
    *codec = @"avc1";
    *size = scaled_size(*size);
    return YES;
}

void track_scaled_writer(id writer)
{
    if (!writer) return;
    pthread_mutex_lock(&scaled_writer_lock);
    if (!objc_getAssociatedObject(writer, &scaled_writer_tag)) {
        objc_setAssociatedObject(writer, &scaled_writer_tag, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        __atomic_fetch_add(&active_scaled_writers, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&scaled_writer_lock);
}

void release_scaled_writer(id writer)
{
    if (!writer) return;
    pthread_mutex_lock(&scaled_writer_lock);
    if (objc_getAssociatedObject(writer, &scaled_writer_tag)) {
        objc_setAssociatedObject(writer, &scaled_writer_tag, nil, OBJC_ASSOCIATION_ASSIGN);
        __atomic_fetch_sub(&active_scaled_writers, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&scaled_writer_lock);
}

id replaced_init(id self, SEL _cmd, CGSize size, id output_path, id codec,
    unsigned int audio_codec, long setting)
{
    BOOL scaled = adjust_writer_format(&size, &codec, setting);
    id writer = ((id (*)(id, SEL, CGSize, id, id, unsigned int, long))original_init)(
        self, _cmd, size, output_path, codec, audio_codec, setting);
    if (scaled && writer) {
        track_scaled_writer(writer);
    }
    return writer;
}

void replaced_finish(id self, SEL _cmd, id handler)
{
    release_scaled_writer(self);
    ((void (*)(id, SEL, id))original_finish)(self, _cmd, handler);
}

void replaced_dealloc(id self, SEL _cmd)
{
    release_scaled_writer(self);
    ((void (*)(id, SEL))original_dealloc)(self, _cmd);
}

/*
 * Match FigScreenCaptureController's VirtualDisplay capture size to the scaled SDR
 * RPMovieWriter size so backboardd scales 1206x2622 -> 882x1920 directly in pass 1 and
 * mediaplaybackd only performs a same-size 420f -> 420v range remap.
 */
id replaced_setup_fig_capture(id self, SEL _cmd, int capture_type, CGSize window_size,
    id context_ids, BOOL system_capture)
{
    if (system_capture &&
        __atomic_load_n(&active_scaled_writers, __ATOMIC_ACQUIRE) > 0 &&
        !fits_iris_encoder(window_size) &&
        h264_encoder_available()) {
        window_size = scaled_size(window_size);
    }
    return ((id (*)(id, SEL, int, CGSize, id, BOOL))original_setup_fig_capture)(
        self, _cmd, capture_type, window_size, context_ids, system_capture);
}

BOOL hook_method(Class cls, SEL selector, IMP replacement, IMP *orig_slot)
{
    if (*orig_slot) return YES;
    Method method = cls ? class_getInstanceMethod(cls, selector) : nullptr;
    if (!method) return NO;
    *orig_slot = method_getImplementation(method);
    method_setImplementation(method, replacement);
    return YES;
}

void install_hook(void)
{
    static int attempts;
    Class writer_cls = objc_getClass("RPMovieWriter");
    Class capture_cls = objc_getClass("RPScreenCaptureManagerIOS");
    BOOL ok = YES;
    ok &= hook_method(writer_cls,
        sel_registerName("initWithWindowSize:outputPath:videoCodecType:audioCodecType:assetWriterSetting:"),
        (IMP)replaced_init, &original_init);
    ok &= hook_method(writer_cls,
        sel_registerName("finishWritingWithHandler:"),
        (IMP)replaced_finish, &original_finish);
    ok &= hook_method(writer_cls,
        sel_registerName("dealloc"),
        (IMP)replaced_dealloc, &original_dealloc);
    ok &= hook_method(capture_cls,
        sel_registerName("setupFigCaptureForIOSWithCaptureType:windowSize:contextIDs:systemCapture:"),
        (IMP)replaced_setup_fig_capture, &original_setup_fig_capture);
    if (ok) return;
    if (++attempts >= 50) return;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100LL * NSEC_PER_MSEC),
        dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            install_hook();
        });
}

#ifndef ANNIBALE_REPLAYKIT_HOST_TEST
__attribute__((constructor)) void replaykit_encoder_init(void)
{
    if (strcmp(getprogname(), "replayd") != 0) return;
    install_hook();
}
#endif

}
