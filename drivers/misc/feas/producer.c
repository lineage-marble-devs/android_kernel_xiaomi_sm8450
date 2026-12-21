// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 zclkkk
 */

#include "feas.h"

void feas_reset_producer_locked(u64 now_ns)
{
	/* Invalidate callbacks from the previous render stream. */
	feas_ctx.session_gen++;
	feas_ctx.primary_producer_id = 0;
	feas_ctx.idle_deadline_ns = 0;
	feas_ctx.has_prev_frame = false;
	feas_ctx.last_frame_ns = now_ns;

	feas_release_fps_locked();
	feas_ctx.last_locked_fps = 0;
	feas_clear_acq_window_locked();
	feas_ctx.last_load = 0;
	feas_ctx.avg_load = 0;
	feas_ctx.next_load = 0;

	feas_ctx.latest_fence_seq = 0;
	feas_ctx.last_done_fence_seq = 0;
	feas_ctx.latest_fence_pending = false;
	feas_ctx.last_gpu_done_ns = 0;
	feas_ctx.last_gpu_tail_ns = 0;
	feas_ctx.last_u_gpu_tail = 0;
	feas_ctx.gpu_bound_streak = 0;

	feas_ctx.touch_boost_until_ns = 0;
	feas_ctx.last_touch_poke_ns = 0;
	feas_ctx.touch_streak = 0;
}

void feas_reset_session_locked(u64 now_ns)
{
	memset(feas_ctx.producers, 0, sizeof(feas_ctx.producers));
	feas_run_set_uid(feas_ctx.enabled ? feas_ctx.active_uid : 0);
	feas_reset_producer_locked(now_ns);
}

static u64 feas_producer_score(const struct feas_producer *p, u64 now_ns)
{
	u64 silence_ns;
	u32 live_rate = p->rate_fps_x10;
	u32 api_w, area_w, fence_w;

	if (!p->id)
		return 0;

	silence_ns = (now_ns > p->last_ns) ? (now_ns - p->last_ns) : 0;
	if (silence_ns > FEAS_PRIMARY_SILENCE_NS)
		return 0;

	if (silence_ns > 20ULL * NSEC_PER_MSEC) {
		u64 max_rate = div64_u64(10ULL * NSEC_PER_SEC, silence_ns);

		if ((u64)live_rate > max_rate)
			live_rate = (u32)max_rate;
	}
	live_rate = clamp(live_rate, 20U, 1650U);

	if (p->api == NW_API_EGL)
		api_w = 100U;
	else if (p->api == NW_API_CPU)
		api_w = 55U;
	else
		api_w = 15U;

	/*
	 * Saturate base area score at 720p (921.6k px) so sub-native scaled 3D
	 * SurfaceViews (e.g. 1600x720 via SurfaceHolder.setFixedSize) compete
	 * fairly on frame cadence against 2400x1080 Activity DecorViews, while
	 * still preventing small floating overlays/widgets from taking over.
	 */
	if (p->area <= FEAS_MIN_AREA_PX) {
		area_w = 50U;
	} else if (p->area < FEAS_HD_AREA_PX) {
		u64 span = FEAS_HD_AREA_PX - FEAS_MIN_AREA_PX;
		u64 pos = p->area - FEAS_MIN_AREA_PX;

		area_w = 50U + (u32)div64_u64(pos * 50ULL, span);
	} else if (p->area < FEAS_FHD_AREA_PX) {
		u64 span = FEAS_FHD_AREA_PX - FEAS_HD_AREA_PX;
		u64 pos = p->area - FEAS_HD_AREA_PX;

		area_w = 100U + (u32)div64_u64(pos * 12ULL, span);
	} else {
		area_w = 112U;
	}

	fence_w = 100U + (p->fence_ema / 5U);

	return div64_u64((u64)live_rate * api_w * area_w * fence_w, 10000ULL);
}

bool feas_elect_primary_locked(const struct feas_frame_info *info,
			       u64 now_ns)
{
	u64 area = (u64)info->width * (u64)info->height;
	struct feas_producer *slot = NULL;
	struct feas_producer *primary = NULL;
	int oldest_idx = 0;
	u64 oldest_ns = U64_MAX;
	bool eligible_api = (info->api == NW_API_EGL || info->api == NW_API_CPU);
	u32 fence_sample = (info->fence_fd >= 0) ? 100U : 0U;
	int i;

	if (!info->producer_id ||
	    info->width < FEAS_MIN_DIM_PX || info->height < FEAS_MIN_DIM_PX ||
	    area < FEAS_MIN_AREA_PX)
		return false;

	if (!eligible_api && feas_ctx.primary_producer_id != 0)
		return false;

	for (i = 0; i < FEAS_PRODUCER_SLOTS; i++) {
		struct feas_producer *p = &feas_ctx.producers[i];

		if (p->id == info->producer_id)
			slot = p;
		if (p->id == feas_ctx.primary_producer_id && p->id != 0)
			primary = p;
		if ((!p->id || p->id != feas_ctx.primary_producer_id) &&
		    p->last_ns < oldest_ns) {
			oldest_ns = p->last_ns;
			oldest_idx = i;
		}
	}

	if (!slot) {
		slot = &feas_ctx.producers[oldest_idx];
		memset(slot, 0, sizeof(*slot));
		slot->id = info->producer_id;
		slot->rate_fps_x10 = 300U;
		slot->fence_ema = fence_sample;
	} else {
		u64 dt_ns;

		if (info->frame_number == slot->last_frame_num)
			return false;

		dt_ns = (now_ns > slot->last_ns) ? (now_ns - slot->last_ns) : 0;
		if (dt_ns >= FEAS_MIN_VALID_FRAME_NS) {
			u64 clamped_dt = min_t(u64, dt_ns,
					       500ULL * NSEC_PER_MSEC);
			u32 inst_rate = (u32)div64_u64(10ULL * NSEC_PER_SEC,
						       clamped_dt);

			slot->rate_fps_x10 =
				(slot->rate_fps_x10 * 3U + inst_rate) / 4U;
		}
		slot->fence_ema = (slot->fence_ema * 3U + fence_sample) / 4U;
	}

	slot->last_ns = now_ns;
	slot->last_frame_num = info->frame_number;
	slot->area = area;
	slot->api = info->api;
	if (slot->total_frames < 10000U)
		slot->total_frames++;

	if (feas_ctx.primary_producer_id == info->producer_id)
		return true;

	if (!eligible_api)
		return false;

	if (!primary ||
	    (now_ns - primary->last_ns) > FEAS_PRIMARY_SILENCE_NS) {
		feas_reset_producer_locked(now_ns);
		feas_ctx.primary_producer_id = info->producer_id;
		feas_apply_limits_locked(now_ns);
		return true;
	}

	/*
	 * Dynamic score takeover with 1.30x hysteresis and 8-frame warmup:
	 * allows a sustained 60/90/120 FPS Game SurfaceView (native or scaled)
	 * to cleanly take over from an identical-size 30 FPS Activity Window
	 * without surface ping-ponging.
	 */
	if (slot->total_frames >= 8U) {
		u64 cand_score = feas_producer_score(slot, now_ns);
		u64 prim_score = feas_producer_score(primary, now_ns);

		if (cand_score * 100ULL > prim_score * 130ULL) {
			feas_reset_producer_locked(now_ns);
			feas_ctx.primary_producer_id = info->producer_id;
			feas_apply_limits_locked(now_ns);
			return true;
		}
	}

	return false;
}
