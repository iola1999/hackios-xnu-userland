#!/usr/bin/env python3
"""Host ASan+UBSan unit tests for videotoolbox_replaykit.mm capture & writer scaling hooks."""

from pathlib import Path
import subprocess
import tempfile
import unittest

USERLAND_ROOT = Path(__file__).resolve().parents[2]
INJECT_DIR = USERLAND_ROOT / "userland" / "src" / "inject"

HARNESS = r"""
#define ANNIBALE_REPLAYKIT_HOST_TEST 1
#import <Foundation/Foundation.h>
#include <assert.h>
#include <math.h>
#include <stdio.h>

static BOOL g_iris_available = YES;
static BOOL annibale_replaykit_test_h264_available(void) { return g_iris_available; }

#include "videotoolbox_replaykit.mm"

static CGSize g_last_writer_size;
static NSString *g_last_writer_codec;
static BOOL g_fail_next_writer_init = NO;
static int g_finish_calls = 0;
static int g_dealloc_calls = 0;
static CGSize g_last_capture_size;
static int g_last_capture_type = -1;
static BOOL g_last_system_capture = NO;

@interface RPMovieWriter : NSObject
- (instancetype)initWithWindowSize:(CGSize)size
                        outputPath:(NSString *)path
                    videoCodecType:(NSString *)codec
                    audioCodecType:(unsigned int)audioCodec
                assetWriterSetting:(long)setting;
- (void)finishWritingWithHandler:(id)handler;
@end

@implementation RPMovieWriter
- (instancetype)initWithWindowSize:(CGSize)size
                        outputPath:(NSString *)path
                    videoCodecType:(NSString *)codec
                    audioCodecType:(unsigned int)audioCodec
                assetWriterSetting:(long)setting {
    (void)path;
    (void)audioCodec;
    (void)setting;
    g_last_writer_size = size;
    [g_last_writer_codec release];
    g_last_writer_codec = [codec copy];
    if (g_fail_next_writer_init) {
        g_fail_next_writer_init = NO;
        [self release];
        return nil;
    }
    return [super init];
}
- (void)finishWritingWithHandler:(id)handler {
    (void)handler;
    g_finish_calls++;
}
- (void)dealloc {
    g_dealloc_calls++;
    [super dealloc];
}
@end

@interface RPScreenCaptureManagerIOS : NSObject
- (id)setupFigCaptureForIOSWithCaptureType:(int)captureType
                                windowSize:(CGSize)windowSize
                                contextIDs:(id)contextIDs
                             systemCapture:(BOOL)systemCapture;
@end

@implementation RPScreenCaptureManagerIOS
- (id)setupFigCaptureForIOSWithCaptureType:(int)captureType
                                windowSize:(CGSize)windowSize
                                contextIDs:(id)contextIDs
                             systemCapture:(BOOL)systemCapture {
    (void)contextIDs;
    g_last_capture_type = captureType;
    g_last_capture_size = windowSize;
    g_last_system_capture = systemCapture;
    return @{@"width": @(windowSize.width), @"height": @(windowSize.height)};
}
@end

static void assert_size(CGSize got, double w, double h) {
    assert(fabs(got.width - w) < 0.001 && fabs(got.height - h) < 0.001);
}

int main(void) {
    @autoreleasepool {
        install_hook();
        assert(original_init != nullptr);
        assert(original_finish != nullptr);
        assert(original_dealloc != nullptr);
        assert(original_setup_fig_capture != nullptr);

        RPScreenCaptureManagerIOS *mgr = [[RPScreenCaptureManagerIOS alloc] init];

        /* 1. Broadcast / capture before any scaled writer stays at native 1206x2622 */
        [mgr setupFigCaptureForIOSWithCaptureType:1 windowSize:CGSizeMake(1206, 2622) contextIDs:@[] systemCapture:YES];
        assert_size(g_last_capture_size, 1206, 2622);

        /* 2. SDR system recording scales BOTH writer AND FigScreenCapture to 882x1920 */
        RPMovieWriter *w = [[RPMovieWriter alloc] initWithWindowSize:CGSizeMake(1206, 2622)
                                                          outputPath:@"/tmp/out.mp4"
                                                      videoCodecType:@"hvc1"
                                                      audioCodecType:0
                                                  assetWriterSetting:0];
        assert(w != nil);
        assert_size(g_last_writer_size, 882, 1920);
        assert([g_last_writer_codec isEqualToString:@"avc1"]);
        assert(__atomic_load_n(&active_scaled_writers, __ATOMIC_ACQUIRE) == 1);

        /* Portrait and landscape system capture both scale to Iris bounds */
        [mgr setupFigCaptureForIOSWithCaptureType:1 windowSize:CGSizeMake(1206, 2622) contextIDs:@[] systemCapture:YES];
        assert_size(g_last_capture_size, 882, 1920);
        assert(g_last_capture_type == 1 && g_last_system_capture == YES);

        [mgr setupFigCaptureForIOSWithCaptureType:1 windowSize:CGSizeMake(2622, 1206) contextIDs:@[] systemCapture:YES];
        assert_size(g_last_capture_size, 1920, 882);

        /* Non-system capture stays unscaled */
        [mgr setupFigCaptureForIOSWithCaptureType:0 windowSize:CGSizeMake(1206, 2622) contextIDs:@[] systemCapture:NO];
        assert_size(g_last_capture_size, 1206, 2622);

        /* 3. finishWritingWithHandler releases tracking immediately; subsequent dealloc does not double-decrement */
        [w finishWritingWithHandler:nil];
        assert(g_finish_calls == 1);
        assert(__atomic_load_n(&active_scaled_writers, __ATOMIC_ACQUIRE) == 0);
        [mgr setupFigCaptureForIOSWithCaptureType:1 windowSize:CGSizeMake(1206, 2622) contextIDs:@[] systemCapture:YES];
        assert_size(g_last_capture_size, 1206, 2622);
        [w release];
        assert(g_dealloc_calls == 1);
        assert(__atomic_load_n(&active_scaled_writers, __ATOMIC_ACQUIRE) == 0);

        /* 4. Abandoned writer cleaned up via dealloc alone */
        RPMovieWriter *w2 = [[RPMovieWriter alloc] initWithWindowSize:CGSizeMake(1206, 2622)
                                                           outputPath:@"/tmp/out2.mp4"
                                                       videoCodecType:@"avc1"
                                                       audioCodecType:0
                                                   assetWriterSetting:0];
        assert(w2 != nil && __atomic_load_n(&active_scaled_writers, __ATOMIC_ACQUIRE) == 1);
        [w2 release];
        assert(__atomic_load_n(&active_scaled_writers, __ATOMIC_ACQUIRE) == 0);

        /* 5. Failed writer init returning nil does not leak count */
        g_fail_next_writer_init = YES;
        RPMovieWriter *wFail = [[RPMovieWriter alloc] initWithWindowSize:CGSizeMake(1206, 2622)
                                                              outputPath:@"/tmp/fail.mp4"
                                                          videoCodecType:@"hvc1"
                                                          audioCodecType:0
                                                      assetWriterSetting:0];
        assert(wFail == nil && __atomic_load_n(&active_scaled_writers, __ATOMIC_ACQUIRE) == 0);

        /* 6. HDR recording (setting != 0) leaves both writer and capture untouched */
        RPMovieWriter *wHdr = [[RPMovieWriter alloc] initWithWindowSize:CGSizeMake(1206, 2622)
                                                             outputPath:@"/tmp/hdr.mp4"
                                                         videoCodecType:@"hvc1"
                                                         audioCodecType:0
                                                     assetWriterSetting:2];
        assert(wHdr != nil);
        assert_size(g_last_writer_size, 1206, 2622);
        assert([g_last_writer_codec isEqualToString:@"hvc1"]);
        assert(__atomic_load_n(&active_scaled_writers, __ATOMIC_ACQUIRE) == 0);
        [mgr setupFigCaptureForIOSWithCaptureType:1 windowSize:CGSizeMake(1206, 2622) contextIDs:@[] systemCapture:YES];
        assert_size(g_last_capture_size, 1206, 2622);
        [wHdr release];

        /* 7. Already-fitting SDR size (1280x720) leaves codec & capture untouched */
        RPMovieWriter *wSmall = [[RPMovieWriter alloc] initWithWindowSize:CGSizeMake(1280, 720)
                                                               outputPath:@"/tmp/720.mp4"
                                                           videoCodecType:@"hvc1"
                                                           audioCodecType:0
                                                       assetWriterSetting:0];
        assert(wSmall != nil);
        assert_size(g_last_writer_size, 1280, 720);
        assert([g_last_writer_codec isEqualToString:@"hvc1"]);
        assert(__atomic_load_n(&active_scaled_writers, __ATOMIC_ACQUIRE) == 0);
        [wSmall release];

        /* 8. Iris encoder unavailable leaves both untouched */
        g_iris_available = NO;
        RPMovieWriter *wNoIris = [[RPMovieWriter alloc] initWithWindowSize:CGSizeMake(1206, 2622)
                                                                outputPath:@"/tmp/noiris.mp4"
                                                            videoCodecType:@"hvc1"
                                                            audioCodecType:0
                                                        assetWriterSetting:0];
        assert(wNoIris != nil);
        assert_size(g_last_writer_size, 1206, 2622);
        assert([g_last_writer_codec isEqualToString:@"hvc1"]);
        assert(__atomic_load_n(&active_scaled_writers, __ATOMIC_ACQUIRE) == 0);
        [wNoIris release];

        [g_last_writer_codec release];
        [mgr release];
        printf("PASS videotoolbox_replaykit (8 scenarios)\n");
    }
    return 0;
}
"""


class VideoToolboxReplayKitTest(unittest.TestCase):
    def test_replaykit_writer_and_capture_scaling_contract(self):
        with tempfile.TemporaryDirectory(prefix="vt-rk-test-") as tmp:
            mm = Path(tmp) / "harness.mm"
            exe = Path(tmp) / "harness"
            mm.write_text(HARNESS, encoding="utf-8")
            subprocess.run(
                [
                    "clang++",
                    "-std=c++17",
                    "-ObjC++",
                    "-fno-objc-arc",
                    "-O1",
                    "-g",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-fsanitize=address,undefined",
                    f"-I{INJECT_DIR}",
                    str(mm),
                    "-framework", "Foundation",
                    "-framework", "VideoToolbox",
                    "-o", str(exe),
                ],
                check=True,
            )
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main(verbosity=2)
