/*
 * Pure-C camera capture-pool dynamic threshold and viewfinder late-frame skip policies.
 *
 * 1. Capture pool threshold (camera_device_stream.inc):
 *    Bounds steady-state continuous preview buffers at 6 to prevent unbounded IOSurface
 *    growth if a downstream consumer stalls. During video recording (and for 3 drain
 *    frames after recording stops), expands headroom to 18 buffers at <= 30 fps or 32
 *    buffers at 60 fps (~400-500 ms buffer budget during hardware encoder initialization
 *    and active pipeline queuing).
 *
 * 2. Preview late-frame skip (downstream of recording fan-out at BWImageQueueSinkNode):
 *    If the viewfinder queue falls > 100 ms behind host time, drops closely-spaced stale
 *    preview renders while still passing periodic catch-up frames (60 ms cadence at 30 fps,
 *    30 ms cadence at 60 fps). Never affects recorded video frames.
 */
#ifndef ANNIBALE_CAMERA_POOL_POLICY_H
#define ANNIBALE_CAMERA_POOL_POLICY_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#define ANNIBALE_CAM_POOL_STEADY_CAP        6u
#define ANNIBALE_CAM_POOL_RECORD_30_CAP    18u
#define ANNIBALE_CAM_POOL_RECORD_60_CAP    32u
#define ANNIBALE_CAM_POOL_DRAIN_FRAMES      3u

#define ANNIBALE_PREVIEW_LATE_THRESHOLD_S   0.100
#define ANNIBALE_PREVIEW_CADENCE_30_S       0.060
#define ANNIBALE_PREVIEW_CADENCE_60_S       0.030

struct annibale_cam_pool_state {
	uint32_t drain_frames;
	bool     last_high_fps;
};

static inline void
annibale_cam_pool_reset(struct annibale_cam_pool_state *st)
{
	if (st == NULL) {
		return;
	}
	st->drain_frames = 0u;
	st->last_high_fps = false;
}

static inline uint32_t
annibale_cam_pool_limit(struct annibale_cam_pool_state *st, bool recording_active, double target_fps)
{
	bool high_fps = isfinite(target_fps) && target_fps >= 55.0;
	if (recording_active) {
		if (st != NULL) {
			st->drain_frames = ANNIBALE_CAM_POOL_DRAIN_FRAMES;
			st->last_high_fps = high_fps;
		}
		return high_fps ? ANNIBALE_CAM_POOL_RECORD_60_CAP : ANNIBALE_CAM_POOL_RECORD_30_CAP;
	}
	if (st != NULL && st->drain_frames > 0u) {
		st->drain_frames--;
		bool use_high = high_fps || st->last_high_fps;
		return use_high ? ANNIBALE_CAM_POOL_RECORD_60_CAP : ANNIBALE_CAM_POOL_RECORD_30_CAP;
	}
	return ANNIBALE_CAM_POOL_STEADY_CAP;
}

struct annibale_preview_skip_state {
	double last_rendered_s;
	double last_pts_s;
	double frame_interval_s;
	bool   has_rendered;
	bool   has_pts;
};

static inline void
annibale_preview_skip_reset(struct annibale_preview_skip_state *st)
{
	if (st == NULL) {
		return;
	}
	st->last_rendered_s = 0.0;
	st->last_pts_s = 0.0;
	st->frame_interval_s = 0.0;
	st->has_rendered = false;
	st->has_pts = false;
}

static inline bool
annibale_preview_should_skip(struct annibale_preview_skip_state *st, double now_s, double pts_s)
{
	if (st == NULL || !isfinite(now_s) || !isfinite(pts_s)) {
		return false;
	}
	if (st->has_pts && pts_s > st->last_pts_s) {
		double dt = pts_s - st->last_pts_s;
		if (dt < 0.2) {
			st->frame_interval_s = st->frame_interval_s > 0.0 ?
			    (st->frame_interval_s * 0.75 + dt * 0.25) : dt;
		}
	}
	st->last_pts_s = pts_s;
	st->has_pts = true;

	double cadence = (st->frame_interval_s > 0.010 && st->frame_interval_s < 0.025) ?
	    ANNIBALE_PREVIEW_CADENCE_60_S : ANNIBALE_PREVIEW_CADENCE_30_S;
	if (st->has_rendered && (now_s - pts_s) > ANNIBALE_PREVIEW_LATE_THRESHOLD_S &&
	    (now_s - st->last_rendered_s) < cadence) {
		return true;
	}
	st->last_rendered_s = now_s;
	st->has_rendered = true;
	return false;
}

#endif /* ANNIBALE_CAMERA_POOL_POLICY_H */
