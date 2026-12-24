/*
 * On-device SM8750 Iris VPU E1 verification probe (iOS 26.6.2 / arm64e).
 *
 * Exercises VideoToolbox hardware decode/encode via libannibale-vt.dylib and
 * direct /dev/annibale-iris multi-session budget, OPP scaling, and multi-encode.
 * Usage: video_iris_e1_probe <samples_dir> [--deadline SECONDS]
 * Exit: 0 all checks passed; 1 one or more checks failed; 2 usage; 124 deadline.
 */
#import <AVFoundation/AVFoundation.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "annibale_iris.h"

#define FOURCC_420F 0x34323066u
#define FOURCC_420V 0x34323076u
#define FOURCC_X420 0x78343230u
#define FOURCC_XF20 0x78663230u

static void
deadline_handler(int sig)
{
	static const char msg[] = "video_iris_e1_probe: deadline_expired exit=124\n";
	(void)sig;
	(void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
	_exit(124);
}

struct dec_stats {
	pthread_mutex_t lock;
	unsigned callbacks, frames, errors, dropped, empty, pixel_errors;
	uint32_t last_fmt;
	size_t last_w, last_h, last_bpr_y, last_bpr_uv;
	uint64_t hash;
	unsigned min_v, max_v;
};

static int
inspect_pixel_buffer(CVPixelBufferRef img, uint32_t *fmt_out, size_t *w_out, size_t *h_out,
    size_t *bpr_y, size_t *bpr_uv, uint64_t *hash_out, unsigned *min_out, unsigned *max_out)
{
	uint32_t fmt = (uint32_t)CVPixelBufferGetPixelFormatType(img);
	size_t planes = CVPixelBufferGetPlaneCount(img);
	if (planes != 2) return EINVAL;
	bool is_10bit = (fmt == FOURCC_X420 || fmt == FOURCC_XF20);
	bool is_8bit = (fmt == FOURCC_420V || fmt == FOURCC_420F);
	if (!is_8bit && !is_10bit) return EINVAL;

	CVReturn rc = CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
	if (rc != kCVReturnSuccess) return (int)rc;

	*fmt_out = fmt;
	*w_out = CVPixelBufferGetWidth(img);
	*h_out = CVPixelBufferGetHeight(img);
	*bpr_y = CVPixelBufferGetBytesPerRowOfPlane(img, 0);
	*bpr_uv = CVPixelBufferGetBytesPerRowOfPlane(img, 1);

	uint64_t h = UINT64_C(14695981039346656037);
	unsigned lo = 65535u, hi = 0u;
	int err = 0;
	const uint8_t *ybase = CVPixelBufferGetBaseAddressOfPlane(img, 0);
	size_t yw = CVPixelBufferGetWidthOfPlane(img, 0);
	size_t yh = CVPixelBufferGetHeightOfPlane(img, 0);
	size_t bpp = is_10bit ? 2u : 1u;
	if (!ybase || yw == 0 || yh == 0 || *bpr_y < yw * bpp) {
		err = EINVAL;
	} else {
		for (size_t r = 0; r < yh; r += (yh > 120 ? 4 : 1)) {
			const uint8_t *row = ybase + r * (*bpr_y);
			for (size_t c = 0; c < yw; c += (yw > 160 ? 4 : 1)) {
				unsigned v = is_10bit ? (unsigned)((uint16_t)row[c * 2] | ((uint16_t)row[c * 2 + 1] << 8))
				                      : (unsigned)row[c];
				h = (h ^ v) * UINT64_C(1099511628211);
				if (v < lo) lo = v;
				if (v > hi) hi = v;
			}
		}
	}
	CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
	*hash_out = h;
	*min_out = lo;
	*max_out = hi;
	return err;
}

static void
dec_callback(void *ctx, void *source, OSStatus status, VTDecodeInfoFlags flags,
    CVImageBufferRef img, CMTime pts, CMTime dur)
{
	(void)source; (void)pts; (void)dur;
	struct dec_stats *st = ctx;
	uint32_t fmt = 0;
	size_t w = 0, h = 0, by = 0, buv = 0;
	uint64_t hash = 0;
	unsigned lo = 0, hi = 0;
	int perr = 0;
	if (status == noErr && img != NULL) {
		perr = inspect_pixel_buffer(img, &fmt, &w, &h, &by, &buv, &hash, &lo, &hi);
	}
	pthread_mutex_lock(&st->lock);
	st->callbacks++;
	if (status != noErr) st->errors++;
	if ((flags & kVTDecodeInfo_FrameDropped) != 0) st->dropped++;
	if (img == NULL) st->empty++;
	if (perr != 0) st->pixel_errors++;
	if (status == noErr && img != NULL && perr == 0) {
		st->frames++;
		st->last_fmt = fmt;
		st->last_w = w;
		st->last_h = h;
		st->last_bpr_y = by;
		st->last_bpr_uv = buv;
		st->hash = hash;
		if (st->frames == 1 || lo < st->min_v) st->min_v = lo;
		if (st->frames == 1 || hi > st->max_v) st->max_v = hi;
	}
	pthread_mutex_unlock(&st->lock);
}

static int
query_hw_decoder(VTDecompressionSessionRef s)
{
	CFTypeRef v = NULL;
	OSStatus st = VTSessionCopyProperty(s,
	    kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &v);
	int hw = -1;
	if (st == noErr && v != NULL && CFGetTypeID(v) == CFBooleanGetTypeID()) {
		hw = CFBooleanGetValue(v) ? 1 : 0;
	}
	if (v) CFRelease(v);
	return hw;
}

static AVAssetReaderTrackOutput *
open_video_reader(NSString *path, AVAssetReader **reader_out)
{
	NSURL *url = [NSURL fileURLWithPath:path];
	AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	__block NSArray<AVAssetTrack *> *tracks = nil;
	[asset loadTracksWithMediaType:AVMediaTypeVideo completionHandler:^(NSArray<AVAssetTrack *> *t, NSError *e) {
		(void)e;
		tracks = t;
		dispatch_semaphore_signal(sem);
	}];
	dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
	if (tracks.count == 0) return nil;
	NSError *err = nil;
	AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:asset error:&err];
	AVAssetReaderTrackOutput *out = [[AVAssetReaderTrackOutput alloc] initWithTrack:tracks.firstObject outputSettings:nil];
	if (!reader || ![reader canAddOutput:out]) return nil;
	[reader addOutput:out];
	if (![reader startReading]) return nil;
	*reader_out = reader;
	return out;
}

struct decode_case_result {
	OSStatus create_status;
	int hw;
	unsigned submitted;
	struct dec_stats st;
};

static bool
run_decode_file(NSString *path, bool require_hw, unsigned max_frames, struct decode_case_result *res)
{
	memset(res, 0, sizeof(*res));
	res->hw = -1;
	pthread_mutex_init(&res->st.lock, NULL);

	AVAssetReader *reader = nil;
	AVAssetReaderTrackOutput *output = open_video_reader(path, &reader);
	if (!output) {
		res->create_status = -1;
		pthread_mutex_destroy(&res->st.lock);
		return false;
	}

	VTDecompressionSessionRef sess = NULL;
	VTDecompressionOutputCallbackRecord cb = { dec_callback, &res->st };
	NSDictionary *spec = require_hw
	    ? @{ (id)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: @YES }
	    : @{ (id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: @YES };

	while (res->submitted < max_frames) {
		CMSampleBufferRef sample = [output copyNextSampleBuffer];
		if (!sample) break;
		if (CMSampleBufferGetNumSamples(sample) == 0 || CMSampleBufferGetTotalSampleSize(sample) == 0) {
			CFRelease(sample);
			continue;
		}
		if (!sess) {
			CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sample);
			res->create_status = VTDecompressionSessionCreate(NULL, fmt,
			    (__bridge CFDictionaryRef)spec, NULL, &cb, &sess);
			if (res->create_status != noErr || !sess) {
				CFRelease(sample);
				break;
			}
			res->hw = query_hw_decoder(sess);
		}
		OSStatus dst = VTDecompressionSessionDecodeFrame(sess, sample, 0,
		    (void *)(uintptr_t)(res->submitted + 1u), NULL);
		CFRelease(sample);
		if (dst != noErr) {
			res->st.errors++;
			break;
		}
		res->submitted++;
	}
	if (sess) {
		VTDecompressionSessionWaitForAsynchronousFrames(sess);
		VTDecompressionSessionInvalidate(sess);
		CFRelease(sess);
	}
	[reader cancelReading];
	pthread_mutex_destroy(&res->st.lock);
	return res->create_status == noErr;
}

/* Parse a VP9 superframe index at the tail of packet and return sub-frame count (0 if not superframe). */
static unsigned
vp9_split_superframe(const uint8_t *buf, size_t len, const uint8_t **sub_ptrs, size_t *sub_lens, unsigned max_subs)
{
	if (len < 3) return 0;
	uint8_t marker = buf[len - 1];
	if ((marker & 0xe0u) != 0xc0u) return 0;
	unsigned bytes_per_size = ((marker >> 3) & 3u) + 1u;
	unsigned count = (marker & 7u) + 1u;
	size_t idx_size = 2u + (size_t)count * bytes_per_size;
	if (count < 2 || count > max_subs || idx_size > len || buf[len - idx_size] != marker) return 0;
	size_t off = 0;
	const uint8_t *idx = buf + len - idx_size + 1u;
	for (unsigned i = 0; i < count; i++) {
		size_t sz = 0;
		for (unsigned b = 0; b < bytes_per_size; b++) sz |= (size_t)idx[i * bytes_per_size + b] << (8u * b);
		if (off + sz > len - idx_size) return 0;
		sub_ptrs[i] = buf + off;
		sub_lens[i] = sz;
		off += sz;
	}
	return count;
}

static bool
vp9_is_invisible(const uint8_t *frame, size_t len)
{
	if (len < 2 || (frame[0] >> 6) != 2u) return false;
	unsigned profile = (((frame[0] >> 5) & 1u) | (((frame[0] >> 4) & 1u) << 1));
	unsigned bit = (profile == 3u) ? 5u : 4u;
	unsigned show_existing = (frame[bit / 8u] >> (7u - (bit % 8u))) & 1u;
	if (show_existing) return false;
	bit += 2u; /* skip show_existing + frame_type */
	unsigned show_frame = (frame[bit / 8u] >> (7u - (bit % 8u))) & 1u;
	return show_frame == 0u;
}

static CMSampleBufferRef
make_sample_from_bytes(CMFormatDescriptionRef fmt, const uint8_t *bytes, size_t len, int64_t pts_val)
{
	CMBlockBufferRef bb = NULL;
	if (CMBlockBufferCreateWithMemoryBlock(NULL, NULL, len, NULL, NULL, 0, len, 0, &bb) != noErr || !bb)
		return NULL;
	if (CMBlockBufferReplaceDataBytes(bytes, bb, 0, len) != noErr) {
		CFRelease(bb);
		return NULL;
	}
	CMSampleTimingInfo timing = {
		.duration = CMTimeMake(1, 30),
		.presentationTimeStamp = CMTimeMake(pts_val, 30),
		.decodeTimeStamp = kCMTimeInvalid,
	};
	CMSampleBufferRef sb = NULL;
	OSStatus st = CMSampleBufferCreateReady(NULL, bb, fmt, 1, 1, &timing, 1, &len, &sb);
	CFRelease(bb);
	return st == noErr ? sb : NULL;
}

static bool
run_vp9_no_output_case(NSString *vp9_path)
{
	AVAssetReader *reader = nil;
	AVAssetReaderTrackOutput *output = open_video_reader(vp9_path, &reader);
	if (!output) {
		printf("video_iris_e1_probe: case=vp9_no_output result=FAIL reason=open_reader\n");
		return false;
	}
	CMFormatDescriptionRef fmt = NULL;
	NSMutableArray<NSData *> *prefix = [NSMutableArray array];
	NSData *invis_data = nil;
	NSData *vis_data = nil;

	for (unsigned idx = 0; idx < 30; idx++) {
		CMSampleBufferRef s = [output copyNextSampleBuffer];
		if (!s) break;
		if (!fmt) {
			fmt = CMSampleBufferGetFormatDescription(s);
			if (fmt) CFRetain(fmt);
		}
		CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(s);
		size_t len = bb ? CMBlockBufferGetDataLength(bb) : 0;
		if (len > 0) {
			NSMutableData *d = [NSMutableData dataWithLength:len];
			if (CMBlockBufferCopyDataBytes(bb, 0, len, d.mutableBytes) == noErr) {
				const uint8_t *subs[8];
				size_t slens[8];
				unsigned n = vp9_split_superframe(d.bytes, d.length, subs, slens, 8);
				if (n >= 2 && vp9_is_invisible(subs[0], slens[0])) {
					invis_data = [NSData dataWithBytes:subs[0] length:slens[0]];
					vis_data = [NSData dataWithBytes:subs[1] length:slens[1]];
					CFRelease(s);
					break;
				}
				[prefix addObject:d];
			}
		}
		CFRelease(s);
	}
	[reader cancelReading];

	if (!fmt || !invis_data || !vis_data) {
		printf("video_iris_e1_probe: case=vp9_no_output result=FAIL reason=no_superframe_altref\n");
		if (fmt) CFRelease(fmt);
		return false;
	}

	struct dec_stats st = { .lock = PTHREAD_MUTEX_INITIALIZER };
	VTDecompressionOutputCallbackRecord cb = { dec_callback, &st };
	NSDictionary *spec = @{ (id)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: @YES };
	VTDecompressionSessionRef sess = NULL;
	OSStatus cr = VTDecompressionSessionCreate(NULL, fmt, (__bridge CFDictionaryRef)spec, NULL, &cb, &sess);
	int hw = sess ? query_hw_decoder(sess) : -1;
	unsigned pts = 0;
	bool ok = (cr == noErr && sess != NULL && hw == 1);

	for (NSData *d in prefix) {
		if (!ok) break;
		CMSampleBufferRef sb = make_sample_from_bytes(fmt, d.bytes, d.length, pts++);
		ok = sb && VTDecompressionSessionDecodeFrame(sess, sb, 0, (void *)(uintptr_t)pts, NULL) == noErr;
		if (sb) CFRelease(sb);
	}
	/* Submit standalone invisible alt-ref frame then visible frame without mid-stream drain
	 * so the VPU keeps the alt-ref DPB intact across the two access units. */
	if (ok) {
		CMSampleBufferRef sb = make_sample_from_bytes(fmt, invis_data.bytes, invis_data.length, pts++);
		ok = sb && VTDecompressionSessionDecodeFrame(sess, sb, 0, (void *)(uintptr_t)pts, NULL) == noErr;
		if (sb) CFRelease(sb);
	}
	if (ok) {
		CMSampleBufferRef sb = make_sample_from_bytes(fmt, vis_data.bytes, vis_data.length, pts++);
		ok = sb && VTDecompressionSessionDecodeFrame(sess, sb, 0, (void *)(uintptr_t)pts, NULL) == noErr;
		if (sb) CFRelease(sb);
	}
	if (ok) VTDecompressionSessionWaitForAsynchronousFrames(sess);
	if (sess) {
		VTDecompressionSessionInvalidate(sess);
		CFRelease(sess);
	}
	CFRelease(fmt);
	pthread_mutex_destroy(&st.lock);

	unsigned exp_visible = (unsigned)prefix.count + 1u;
	bool pass = ok && st.errors == 0 && st.dropped >= 1u && st.empty >= 1u &&
	    st.frames == exp_visible && st.callbacks == exp_visible + 1u;
	printf("video_iris_e1_probe: case=vp9_no_output result=%s create=%d hw=%d callbacks=%u frames=%u/%u dropped=%u empty=%u errors=%u\n",
	    pass ? "PASS" : "FAIL", (int)cr, hw, st.callbacks, st.frames, exp_visible,
	    st.dropped, st.empty, st.errors);
	return pass;
}

static bool
run_direct_iris_budget_opp_cases(void)
{
	int fd = open("/dev/annibale-iris", O_RDWR);
	if (fd < 0) {
		printf("video_iris_e1_probe: case=iris_direct result=FAIL errno=%d\n", errno);
		return false;
	}

	/* Case 0: info */
	struct iris_device_info info = {0};
	int rc = ioctl(fd, IRIS_IOC_GET_INFO, &info);
	uint32_t need_mask = IRIS_CODEC_MASK_H264 | IRIS_CODEC_MASK_HEVC |
	    IRIS_CODEC_MASK_VP9 | IRIS_CODEC_MASK_AV1;
	bool info_ok = (rc == 0 && info.version == IRIS_ABI_VERSION &&
	    (info.flags & IRIS_INFO_FW_PRESENT) != 0 &&
	    (info.codecs_mask & need_mask) == need_mask);
	printf("video_iris_e1_probe: case=iris_info result=%s ver=%u flags=0x%x mask=0x%x fw_size=%u max_dim=%ux%u\n",
	    info_ok ? "PASS" : "FAIL", info.version, info.flags, info.codecs_mask,
	    info.fw_size, info.max_width, info.max_height);

	/* Case 7a: 16 concurrent 320x240 H.264 decode sessions -> 17th returns EBUSY */
	uint32_t sids[16] = {0};
	unsigned opened_dec = 0;
	for (unsigned i = 0; i < 16u; i++) {
		struct iris_session_params p = { .codec_type = IRIS_CODEC_H264, .width = 320, .height = 240 };
		if (ioctl(fd, IRIS_IOC_OPEN_SESSION, &p) == 0) {
			sids[opened_dec++] = p.session_id;
		} else {
			break;
		}
	}
	struct iris_session_params extra = { .codec_type = IRIS_CODEC_H264, .width = 320, .height = 240 };
	int extra_rc = ioctl(fd, IRIS_IOC_OPEN_SESSION, &extra);
	int extra_err = extra_rc < 0 ? errno : 0;
	for (unsigned i = 0; i < opened_dec; i++) (void)ioctl(fd, IRIS_IOC_CLOSE_SESSION, &sids[i]);
	bool dec16_ok = (opened_dec == 16u && extra_rc < 0 && extra_err == EBUSY);
	printf("video_iris_e1_probe: case=multi_decode_16 result=%s opened=%u extra_rc=%d extra_errno=%d\n",
	    dec16_ok ? "PASS" : "FAIL", opened_dec, extra_rc, extra_err);

	/* Case 7b: 6 concurrent 320x240 VP9 decode sessions -> 7th returns EBUSY */
	unsigned opened_vp9 = 0;
	for (unsigned i = 0; i < 6u; i++) {
		struct iris_session_params p = { .codec_type = IRIS_CODEC_VP9, .width = 320, .height = 240 };
		if (ioctl(fd, IRIS_IOC_OPEN_SESSION, &p) == 0) sids[opened_vp9++] = p.session_id;
		else break;
	}
	struct iris_session_params vp9_7 = { .codec_type = IRIS_CODEC_VP9, .width = 320, .height = 240 };
	int vp9_rc = ioctl(fd, IRIS_IOC_OPEN_SESSION, &vp9_7);
	int vp9_err = vp9_rc < 0 ? errno : 0;
	for (unsigned i = 0; i < opened_vp9; i++) (void)ioctl(fd, IRIS_IOC_CLOSE_SESSION, &sids[i]);
	bool vp9_6_ok = (opened_vp9 == 6u && vp9_rc < 0 && vp9_err == EBUSY);
	printf("video_iris_e1_probe: case=vp9_limit_6 result=%s opened=%u extra_rc=%d extra_errno=%d\n",
	    vp9_6_ok ? "PASS" : "FAIL", opened_vp9, vp9_rc, vp9_err);

	/* Case 8: 15 concurrent 1920x1080@60fps encoder sessions on one fd -> triggers OPP 0->1->2->3; 16th hits MBPS EBUSY */
	unsigned opened_enc = 0;
	for (unsigned i = 0; i < 15u; i++) {
		struct iris_encoder_params ep = {
			.session = { .codec_type = IRIS_CODEC_H264, .width = 1920, .height = 1080 },
			.fps = 60, .bitrate = 8000000, .key_interval = 60,
		};
		if (ioctl(fd, IRIS_IOC_OPEN_ENCODER, &ep) == 0) sids[opened_enc++] = ep.session.session_id;
		else break;
	}
	struct iris_encoder_params enc16 = {
		.session = { .codec_type = IRIS_CODEC_H264, .width = 1920, .height = 1080 },
		.fps = 60, .bitrate = 8000000, .key_interval = 60,
	};
	int mbps_rc = ioctl(fd, IRIS_IOC_OPEN_ENCODER, &enc16);
	int mbps_err = mbps_rc < 0 ? errno : 0;
	for (unsigned i = 0; i < opened_enc; i++) (void)ioctl(fd, IRIS_IOC_CLOSE_SESSION, &sids[i]);
	close(fd);
	bool mbps_ok = (opened_enc == 15u && mbps_rc < 0 && mbps_err == EBUSY);
	printf("video_iris_e1_probe: case=mbps_budget_opp result=%s opened_1080p60=%u extra_rc=%d extra_errno=%d\n",
	    mbps_ok ? "PASS" : "FAIL", opened_enc, mbps_rc, mbps_err);

	return info_ok && dec16_ok && vp9_6_ok && mbps_ok;
}

struct enc_ctx {
	atomic_uint frames;
	atomic_uint errors;
	atomic_int first_err;
};

static void
enc_callback(void *ctx, void *src, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample)
{
	(void)src;
	struct enc_ctx *ec = ctx;
	if (status != noErr || (flags & kVTEncodeInfo_FrameDropped) != 0 || !sample ||
	    !CMSampleBufferDataIsReady(sample) || CMSampleBufferGetTotalSampleSize(sample) == 0) {
		atomic_fetch_add(&ec->errors, 1);
		if (status) {
			int z = 0;
			atomic_compare_exchange_strong(&ec->first_err, &z, (int)status);
		}
	} else {
		atomic_fetch_add(&ec->frames, 1);
	}
}

static bool
run_vt_multi_encode_case(void)
{
	enum { N = 3, FRAMES = 6 };
	VTCompressionSessionRef sessions[N] = {0};
	struct enc_ctx ctxs[N] = {0};
	size_t bpr[N] = {0};
	int hw[N] = { -1, -1, -1 };
	bool ok = true;

	NSDictionary *attrs = @{
		(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
		(id)kCVPixelBufferIOSurfacePropertiesKey: @{},
	};
	for (int i = 0; i < N; i++) {
		OSStatus st = VTCompressionSessionCreate(NULL, 640, 480, kCMVideoCodecType_H264, NULL,
		    (__bridge CFDictionaryRef)attrs, NULL, enc_callback, &ctxs[i], &sessions[i]);
		if (st != noErr || !sessions[i]) { ok = false; break; }
		CFTypeRef v = NULL;
		if (VTSessionCopyProperty(sessions[i], kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &v) == noErr && v) {
			hw[i] = CFEqual(v, kCFBooleanTrue) ? 1 : 0;
			CFRelease(v);
		}
		if (VTCompressionSessionPrepareToEncodeFrames(sessions[i]) != noErr) { ok = false; break; }
	}
	for (int f = 0; ok && f < FRAMES; f++) {
		for (int i = 0; ok && i < N; i++) {
			CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(sessions[i]);
			CVPixelBufferRef pb = NULL;
			if (!pool || CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pb) != kCVReturnSuccess || !pb) {
				ok = false; break;
			}
			if (CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess) {
				bpr[i] = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
				memset(CVPixelBufferGetBaseAddressOfPlane(pb, 0), 32 + f * 20 + i * 10,
				    bpr[i] * CVPixelBufferGetHeightOfPlane(pb, 0));
				memset(CVPixelBufferGetBaseAddressOfPlane(pb, 1), 128,
				    CVPixelBufferGetBytesPerRowOfPlane(pb, 1) * CVPixelBufferGetHeightOfPlane(pb, 1));
				CVPixelBufferUnlockBaseAddress(pb, 0);
			}
			OSStatus est = VTCompressionSessionEncodeFrame(sessions[i], pb,
			    CMTimeMake(f, 30), CMTimeMake(1, 30), NULL, (void *)(uintptr_t)f, NULL);
			CVPixelBufferRelease(pb);
			if (est != noErr) ok = false;
		}
	}
	for (int i = 0; i < N; i++) {
		if (!sessions[i]) continue;
		if (VTCompressionSessionCompleteFrames(sessions[i], kCMTimeInvalid) != noErr) ok = false;
		VTCompressionSessionInvalidate(sessions[i]);
		CFRelease(sessions[i]);
	}
	bool pass = ok;
	for (int i = 0; i < N; i++) {
		if (hw[i] != 1 || atomic_load(&ctxs[i].frames) != FRAMES ||
		    atomic_load(&ctxs[i].errors) != 0 || bpr[i] == 0 || (bpr[i] % 128u) != 0) {
			pass = false;
		}
	}
	printf("video_iris_e1_probe: case=vt_multi_encode result=%s hw=%d/%d/%d frames=%u/%u/%u errs=%u/%u/%u bpr=%zu/%zu/%zu\n",
	    pass ? "PASS" : "FAIL", hw[0], hw[1], hw[2],
	    atomic_load(&ctxs[0].frames), atomic_load(&ctxs[1].frames), atomic_load(&ctxs[2].frames),
	    atomic_load(&ctxs[0].errors), atomic_load(&ctxs[1].errors), atomic_load(&ctxs[2].errors),
	    bpr[0], bpr[1], bpr[2]);
	return pass;
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		if (argc < 2 || argc > 4) {
			fprintf(stderr, "usage: %s <samples_dir> [--deadline SECONDS]\n", argv[0]);
			return 2;
		}
		unsigned deadline = 60;
		if (argc == 4 && strcmp(argv[2], "--deadline") == 0) {
			deadline = (unsigned)atoi(argv[3]);
			if (deadline < 5 || deadline > 300) return 2;
		}
		signal(SIGALRM, deadline_handler);
		alarm(deadline);
		setvbuf(stdout, NULL, _IONBF, 0);

		void *vt_lib = dlopen("/annibale/lib/libannibale-vt.dylib", RTLD_NOW);
		printf("video_iris_e1_probe: stage=init vt_plugin_loaded=%d\n", vt_lib != NULL ? 1 : 0);

		NSString *dir = [NSString stringWithUTF8String:argv[1]];
		unsigned passed = 0, failed = 0;
		struct decode_case_result r;

		/* 1. H.264 POC type 1 */
		bool ok = run_decode_file([dir stringByAppendingPathComponent:@"h264_poc1.mp4"], true, 12, &r) &&
		    r.hw == 1 && r.st.frames >= 6 && r.st.errors == 0 && r.st.min_v < r.st.max_v;
		printf("video_iris_e1_probe: case=h264_poc1 result=%s create=%d hw=%d frames=%u/%u errors=%u fmt=0x%08x dim=%zux%zu bpr=%zu hash=%016" PRIx64 "\n",
		    ok ? "PASS" : "FAIL", (int)r.create_status, r.hw, r.st.frames, r.submitted, r.st.errors,
		    r.st.last_fmt, r.st.last_w, r.st.last_h, r.st.last_bpr_y, r.st.hash);
		ok ? passed++ : failed++;

		/* 2. HEVC 10-bit */
		ok = run_decode_file([dir stringByAppendingPathComponent:@"hevc_10bit.mp4"], true, 12, &r) &&
		    r.hw == 1 && r.st.frames >= 6 && r.st.errors == 0 &&
		    (r.st.last_fmt == FOURCC_X420 || r.st.last_fmt == FOURCC_XF20) && r.st.min_v < r.st.max_v;
		printf("video_iris_e1_probe: case=hevc_10bit result=%s create=%d hw=%d frames=%u/%u errors=%u fmt=0x%08x dim=%zux%zu bpr=%zu hash=%016" PRIx64 "\n",
		    ok ? "PASS" : "FAIL", (int)r.create_status, r.hw, r.st.frames, r.submitted, r.st.errors,
		    r.st.last_fmt, r.st.last_w, r.st.last_h, r.st.last_bpr_y, r.st.hash);
		ok ? passed++ : failed++;

		/* 3. H.264 854x480 non-aligned + full-range 420f */
		ok = run_decode_file([dir stringByAppendingPathComponent:@"h264_854x480_full.mp4"], true, 12, &r) &&
		    r.hw == 1 && r.st.frames >= 6 && r.st.errors == 0 &&
		    r.st.last_fmt == FOURCC_420F && r.st.last_w == 854 && r.st.last_h == 480 &&
		    r.st.last_bpr_y == 896 && r.st.min_v < r.st.max_v;
		printf("video_iris_e1_probe: case=h264_854x480_full result=%s create=%d hw=%d frames=%u/%u errors=%u fmt=0x%08x dim=%zux%zu bpr=%zu hash=%016" PRIx64 "\n",
		    ok ? "PASS" : "FAIL", (int)r.create_status, r.hw, r.st.frames, r.submitted, r.st.errors,
		    r.st.last_fmt, r.st.last_w, r.st.last_h, r.st.last_bpr_y, r.st.hash);
		ok ? passed++ : failed++;

		/* 4a. VP9 with alt-ref superframes */
		ok = run_decode_file([dir stringByAppendingPathComponent:@"vp9_altref.mp4"], true, 18, &r) &&
		    r.hw == 1 && r.st.frames >= 8 && r.st.errors == 0 && r.st.min_v < r.st.max_v;
		printf("video_iris_e1_probe: case=vp9_altref result=%s create=%d hw=%d frames=%u/%u errors=%u fmt=0x%08x dim=%zux%zu bpr=%zu hash=%016" PRIx64 "\n",
		    ok ? "PASS" : "FAIL", (int)r.create_status, r.hw, r.st.frames, r.submitted, r.st.errors,
		    r.st.last_fmt, r.st.last_w, r.st.last_h, r.st.last_bpr_y, r.st.hash);
		ok ? passed++ : failed++;

		/* 4b. VP9 standalone invisible frame -> IRIS_FRAME_NO_OUTPUT */
		run_vp9_no_output_case([dir stringByAppendingPathComponent:@"vp9_altref.mp4"]) ? passed++ : failed++;

		/* 5. AV1 Main */
		ok = run_decode_file([dir stringByAppendingPathComponent:@"av1_main.mp4"], true, 12, &r) &&
		    r.hw == 1 && r.st.frames >= 6 && r.st.errors == 0 && r.st.min_v < r.st.max_v;
		printf("video_iris_e1_probe: case=av1_main result=%s create=%d hw=%d frames=%u/%u errors=%u fmt=0x%08x dim=%zux%zu bpr=%zu hash=%016" PRIx64 "\n",
		    ok ? "PASS" : "FAIL", (int)r.create_status, r.hw, r.st.frames, r.submitted, r.st.errors,
		    r.st.last_fmt, r.st.last_w, r.st.last_h, r.st.last_bpr_y, r.st.hash);
		ok ? passed++ : failed++;

		/* 6. H.264 4:2:2 refusal (-12910/-12906) with zero HW open + never uses HW when SW allowed */
		printf("video_iris_e1_probe: case=h264_422_reject_begin\n");
		(void)run_decode_file([dir stringByAppendingPathComponent:@"h264_422.mp4"], true, 6, &r);
		OSStatus hw_reject_status = r.create_status;
		struct decode_case_result sw;
		(void)run_decode_file([dir stringByAppendingPathComponent:@"h264_422.mp4"], false, 6, &sw);
		ok = (hw_reject_status == kVTVideoDecoderUnsupportedDataFormatErr ||
		    hw_reject_status == kVTCouldNotFindVideoDecoderErr) && sw.hw != 1;
		printf("video_iris_e1_probe: case=h264_422_reject result=%s hw_create=%d sw_create=%d sw_hw=%d sw_frames=%u\n",
		    ok ? "PASS" : "FAIL", (int)hw_reject_status, (int)sw.create_status, sw.hw, sw.st.frames);
		ok ? passed++ : failed++;

		/* 7 & 8. Direct /dev/annibale-iris info, 16-decode, VP9-6, 15x 1080p60 MBPS budget & OPP scaling */
		run_direct_iris_budget_opp_cases() ? passed++ : failed++;

		/* 9. Single-client multi-encoder concurrency via VideoToolbox */
		run_vt_multi_encode_case() ? passed++ : failed++;

		printf("video_iris_e1_probe: summary passed=%u failed=%u\n", passed, failed);
		return failed == 0 ? 0 : 1;
	}
}
