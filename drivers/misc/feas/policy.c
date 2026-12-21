// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 zclkkk
 */

#include "feas.h"
#include <trace/events/feas.h>

/* Give a rate change this many frames to settle before letting go of it */
#define FEAS_MISMATCH_FRAMES	12U

/* A window is on time up to +2% and drifting from +5% */
#define FEAS_ON_TIME_PCT	102U
#define FEAS_DRIFT_PCT		105U

/* Step up once the load exceeds the budget by this much, or this in total */
#define FEAS_LOAD_MARGIN	50U
#define FEAS_LOAD_CEILING	980U

#define FEAS_RESCUE_STEP	3

/* Windows on time before a step on trial; doubles whenever one fails */
#define FEAS_TRIAL_WAIT_MIN	4U
#define FEAS_TRIAL_WAIT_MAX	128U

static const u32 feas_fps_buckets[] = { 120, 90, 60, 45, 40, 30 };

/*
 * Pacing-credit VSync pulldown compensator:
 * When a game renders e.g. 90 FPS on a 120 Hz display (8.33 / 8.33 / 16.67 ms),
 * the two 8.33 ms early frames bank up to 0.60 * T_target of pacing credit,
 * which precisely absorbs the expected 16.67 ms 2-VSync frame without masking
 * genuine unbanked frame drops.
 */
static u64 feas_step_pacing_credit(u64 dt_ns, u64 target_ns, u64 *credit_io)
{
	u64 credit = *credit_io;
	u64 max_credit = div64_u64(target_ns * 60ULL, 100ULL);
	u64 eff_dt_ns;

	if (dt_ns <= target_ns) {
		eff_dt_ns = dt_ns;
		if (dt_ns * 100ULL >= target_ns * 62ULL) {
			credit += (target_ns - dt_ns);
			if (credit > max_credit)
				credit = max_credit;
		}
	} else {
		u64 excess = dt_ns - target_ns;
		u64 used = min(excess, credit);

		eff_dt_ns = target_ns + (excess - used);
		credit = (credit - used) / 2ULL;
	}

	*credit_io = credit;
	return eff_dt_ns;
}

static bool feas_mean_is_fps(u64 mean_ns, u32 fps)
{
	u64 period = fps_to_period_ns(fps);
	u64 diff = (mean_ns > period) ? (mean_ns - period) : (period - mean_ns);

	return diff * 100ULL <= period * 8ULL;
}

static u64 feas_acq_mean_locked(void)
{
	u64 sum_ns = 0;
	u32 i;

	for (i = 0; i < FEAS_FPS_ACQ_WIN; i++)
		sum_ns += feas_ctx.acq_dt_ring[i];
	return div64_u64(sum_ns, FEAS_FPS_ACQ_WIN);
}

/*
 * Match the 6-frame (= lcm(2, 3)) chronological interval window against one
 * frame rate, supporting both uniform pacing and 2:1 / 3:2 VSync pulldown
 * cadences while rejecting chaotic stutter.
 */
static bool feas_window_is_fps_locked(u64 mean_ns, u32 fps, u64 *out_credit_ns)
{
	u64 period = fps_to_period_ns(fps);
	u64 half[2] = { 0, 0 };
	u64 credit = 0;
	u32 i;

	if (!feas_mean_is_fps(mean_ns, fps))
		return false;

	for (i = 0; i < FEAS_FPS_ACQ_WIN; i++) {
		u64 dt_ns = feas_ctx.acq_dt_ring[(feas_ctx.acq_dt_idx + i) %
						 FEAS_FPS_ACQ_WIN];

		if (dt_ns * 100ULL < period * 55ULL ||
		    dt_ns * 100ULL > period * 168ULL)
			return false;
		half[i / (FEAS_FPS_ACQ_WIN / 2)] += dt_ns;
		feas_step_pacing_credit(dt_ns, period, &credit);
	}

	for (i = 0; i < ARRAY_SIZE(half); i++) {
		if (half[i] * 100ULL < period * 255ULL ||
		    half[i] * 100ULL > period * 345ULL)
			return false;
	}

	*out_credit_ns = credit;
	return true;
}

static u32 feas_match_window_fps_locked(u64 *out_credit_ns)
{
	u64 mean_ns;
	size_t i;

	if (feas_ctx.acq_dt_count < FEAS_FPS_ACQ_WIN)
		return 0;
	mean_ns = feas_acq_mean_locked();

	/* A configured rate is taken as is, but still has to be observed */
	if (feas_ctx.target_fps_override) {
		u32 fps = min(feas_ctx.target_fps_override, feas_ctx.max_fps);

		return feas_window_is_fps_locked(mean_ns, fps, out_credit_ns) ?
		       fps : 0;
	}

	for (i = 0; i < ARRAY_SIZE(feas_fps_buckets); i++) {
		if (feas_fps_buckets[i] <= feas_ctx.max_fps &&
		    feas_window_is_fps_locked(mean_ns, feas_fps_buckets[i],
					      out_credit_ns))
			return feas_fps_buckets[i];
	}
	return 0;
}

/* Every window describes a single level: start over whenever it changes */
static void feas_set_level_locked(int level)
{
	level = clamp(level, 0, feas_ctx.deepest_level);
	if (level == feas_ctx.cur_level)
		return;

	if (level > feas_ctx.cur_level)
		feas_ctx.stat_step_downs++;
	else
		feas_ctx.stat_step_ups++;
	feas_ctx.cur_level = level;
	memset(&feas_ctx.win, 0, sizeof(feas_ctx.win));
}

static void feas_end_trial_locked(bool ok)
{
	if (!feas_ctx.trial_open)
		return;
	feas_ctx.trial_open = false;

	if (ok) {
		feas_ctx.trial_wait = max(feas_ctx.trial_wait / 2U,
					  FEAS_TRIAL_WAIT_MIN);
	} else {
		feas_ctx.trial_wait = min(feas_ctx.trial_wait * 2U,
					  FEAS_TRIAL_WAIT_MAX);
		feas_ctx.stat_trial_fails++;
	}
}

static void feas_reset_trial_locked(void)
{
	feas_ctx.trial_wait = FEAS_TRIAL_WAIT_MIN;
	feas_ctx.trial_count = 0;
	feas_ctx.trial_open = false;
}

/*
 * Forget the frame rate. Until a new one is acquired there is no deadline to
 * control against, so all limits are lifted and no rescue fires.
 */
void feas_release_fps_locked(void)
{
	feas_ctx.fps_state = FEAS_FPS_ACQUIRING;
	feas_ctx.locked_fps = 0;
	feas_ctx.target_frame_ns = 0;
	feas_ctx.pacing_credit_ns = 0;
	feas_ctx.mismatch_streak = 0;
	feas_ctx.rescue_deadline_ns = 0;
	feas_ctx.rescue_boost_until_ns = 0;
	feas_ctx.cur_level = 0;
	feas_ctx.frame_level = 0;
	memset(&feas_ctx.win, 0, sizeof(feas_ctx.win));
	feas_reset_trial_locked();
}

static void feas_lock_fps_locked(u32 fps, u64 credit_ns)
{
	/* The same work now has to fit into a shorter frame: start over */
	if (fps > feas_ctx.locked_fps)
		feas_set_level_locked(0);

	feas_ctx.fps_state = FEAS_FPS_LOCKED;
	feas_ctx.locked_fps = fps;
	feas_ctx.last_locked_fps = fps;
	feas_ctx.target_frame_ns = fps_to_period_ns(fps);
	feas_ctx.pacing_credit_ns = credit_ns;
	feas_ctx.mismatch_streak = 0;
	memset(&feas_ctx.win, 0, sizeof(feas_ctx.win));
	feas_reset_trial_locked();
}

/*
 * Advance the frame rate state machine. Returns true if this frame completed a
 * lock, in which case the pacing credit already accounts for it.
 */
static bool feas_update_fps_locked(u64 dt_ns, u32 u_gpu_tail,
				   bool prev_fence_pending)
{
	u64 credit_ns = 0;
	bool gpu_free;
	u32 fps;

	feas_ctx.acq_dt_ring[feas_ctx.acq_dt_idx] = dt_ns;
	feas_ctx.acq_dt_idx = (feas_ctx.acq_dt_idx + 1) % FEAS_FPS_ACQ_WIN;
	if (feas_ctx.acq_dt_count < FEAS_FPS_ACQ_WIN)
		feas_ctx.acq_dt_count++;

	/*
	 * A lower rate than before is only the game's choice if neither CPU nor
	 * GPU are busy. Otherwise thermal limits or plain overload are holding
	 * it back, and it must not be capped on top of that.
	 *
	 * A busy GPU only delays the switch while the old rate is still locked,
	 * to sit out short stalls. Once that has been released the lower rate is
	 * there to stay, and an idle CPU can be capped whatever the GPU does.
	 */
	gpu_free = feas_ctx.fps_state != FEAS_FPS_LOCKED ||
		   (u_gpu_tail < 750U && !prev_fence_pending);
	fps = feas_match_window_fps_locked(&credit_ns);
	if (fps && fps != feas_ctx.locked_fps &&
	    (fps >= feas_ctx.last_locked_fps ||
	     (feas_ctx.avg_load < feas_ctx.budget_permille && gpu_free))) {
		feas_lock_fps_locked(fps, credit_ns);
		return true;
	}

	if (feas_ctx.fps_state != FEAS_FPS_LOCKED)
		return false;

	if (feas_ctx.acq_dt_count < FEAS_FPS_ACQ_WIN ||
	    feas_mean_is_fps(feas_acq_mean_locked(), feas_ctx.locked_fps)) {
		feas_ctx.mismatch_streak = 0;
	} else if (++feas_ctx.mismatch_streak >= FEAS_MISMATCH_FRAMES) {
		feas_release_fps_locked();
		feas_ctx.stat_fps_releases++;
	}
	return false;
}

/*
 * Share of @dt_ns, in permille, that @run was busy. With @lvl, project it onto
 * that level: work done above a ceiling takes proportionally longer
 * below it, everything else stays as measured.
 */
static u32 feas_load(const struct feas_run_sample *run, u64 dt_ns,
		     const struct feas_level *lvl)
{
	u64 busy_ns = 0;
	int c;

	for (c = 0; c < feas_ctx.nr_clusters; c++) {
		u64 run_ns = run->run_ns[c];

		if (lvl)
			run_ns = max(run_ns, div64_u64(run->work[c],
						       lvl->max_khz[c]));
		busy_ns += run_ns;
	}
	return (u32)div64_u64(busy_ns * 1000ULL, max_t(u64, dt_ns, 1ULL));
}

/* Lateness from which on a frame has most likely missed its refresh */
static u64 feas_late_ns_locked(void)
{
	return div64_u64(fps_to_period_ns(feas_ctx.max_fps) * feas_ctx.late_pct,
			 100ULL);
}

/*
 * Decide on a complete window: one level deeper, one back, or stay.
 *
 * A load that may be overstated proves that a level is enough, but never that
 * it is not. Taken at face value it would keep a game whose threads overlap at
 * level 0, where their high speed hides the overlap. So while frames are on
 * time, it does not force a step back, and every few windows the next level is
 * tried out. If frames then come late, the wait for the next trial doubles.
 */
static void feas_judge_window_locked(bool gpu_bound)
{
	const struct feas_window win = feas_ctx.win;
	u64 target_ns = feas_ctx.target_frame_ns * win.frames;
	u32 budget = feas_ctx.budget_permille;
	u32 load = feas_load(&win.run, win.dt_ns, NULL);
	int next = min(feas_ctx.cur_level + 1, feas_ctx.deepest_level);
	bool on_time = win.eff_dt_ns * 100ULL <= target_ns * FEAS_ON_TIME_PCT;
	bool too_busy = !win.run_is_bound &&
			load > min(budget + FEAS_LOAD_MARGIN, FEAS_LOAD_CEILING);

	feas_ctx.next_load = feas_load(&win.run, win.dt_ns,
				       &feas_ctx.levels[next]);
	memset(&feas_ctx.win, 0, sizeof(feas_ctx.win));

	feas_end_trial_locked(on_time);
	if (!on_time)
		feas_ctx.trial_count = 0;

	if (too_busy ||
	    (!gpu_bound &&
	     win.eff_dt_ns * 100ULL > target_ns * FEAS_DRIFT_PCT)) {
		feas_set_level_locked(feas_ctx.cur_level - 1);
	} else if (on_time && feas_ctx.next_load < budget) {
		feas_set_level_locked(next);
	} else if (on_time && win.run_is_bound && next > feas_ctx.cur_level &&
		   ++feas_ctx.trial_count >= feas_ctx.trial_wait) {
		feas_ctx.trial_count = 0;
		feas_ctx.trial_open = true;
		feas_ctx.stat_trials++;
		feas_set_level_locked(next);
	}
}

static void feas_control_locked(u64 dt_ns, u64 eff_dt_ns,
				const struct feas_run_sample *run,
				bool run_is_bound, bool gpu_bound)
{
	struct feas_window *win = &feas_ctx.win;
	u64 deadline_ns = feas_ctx.target_frame_ns + feas_late_ns_locked();
	int c;

	win->frames++;
	win->dt_ns += dt_ns;
	win->eff_dt_ns += eff_dt_ns;
	win->run_is_bound |= run_is_bound;
	for (c = 0; c < FEAS_MAX_CLUSTERS; c++) {
		win->run.run_ns[c] += run->run_ns[c];
		win->run.work[c] += run->work[c];
	}

	if (eff_dt_ns > deadline_ns) {
		if (gpu_bound) {
			feas_ctx.stat_gpu_skips++;
		} else {
			u64 missed = 1ULL + div64_u64(eff_dt_ns - deadline_ns,
				fps_to_period_ns(feas_ctx.max_fps));
			int level = (missed < 3ULL) ?
				    feas_ctx.frame_level - 2 * (int)missed : 0;

			feas_end_trial_locked(false);
			feas_ctx.trial_count = 0;
			/* A rescue may have gone at least as far already */
			feas_set_level_locked(min(feas_ctx.cur_level, level));
		}
	}

	if (win->frames >= FEAS_WINDOW_FRAMES)
		feas_judge_window_locked(gpu_bound);
}

void feas_evaluate_frame_locked(u64 now_ns, bool prev_fence_pending)
{
	struct feas_run_sample frame;
	u64 dt_ns = 0, eff_dt_ns;
	bool just_locked, gpu_recent, run_is_bound;
	u32 u_gpu_tail = 0;

	feas_ctx.stat_frames++;

	if (!feas_ctx.has_prev_frame) {
		feas_ctx.has_prev_frame = true;
		feas_ctx.last_frame_ns = now_ns;
		feas_run_end_frame(&frame);
		goto out;
	}

	/* Merge back-to-back queues into the interval that follows them */
	dt_ns = (now_ns > feas_ctx.last_frame_ns) ?
		(now_ns - feas_ctx.last_frame_ns) : 0;
	if (dt_ns < FEAS_MIN_VALID_FRAME_NS)
		return;
	feas_ctx.last_frame_ns = now_ns;

	run_is_bound = !feas_run_end_frame(&frame);
	feas_ctx.last_load = feas_load(&frame, dt_ns, NULL);
	feas_ctx.avg_load = (feas_ctx.avg_load * 3U + feas_ctx.last_load) / 4U;

	/*
	 * Normalize GPU tail against max(target_ns, dt_ns) and verify that the
	 * GPU completion actually occurred near the end of this frame interval
	 * (or is still pending) rather than finishing early before a CPU stall.
	 */
	if (feas_ctx.last_gpu_tail_ns > 0) {
		u64 norm_ns = max(feas_ctx.target_frame_ns, dt_ns);

		u_gpu_tail = (u32)min_t(u64, 1200ULL,
			div64_u64(feas_ctx.last_gpu_tail_ns * 1000ULL, norm_ns));
	}
	feas_ctx.last_u_gpu_tail = u_gpu_tail;

	gpu_recent = prev_fence_pending ||
		     (feas_ctx.last_gpu_done_ns > 0 &&
		      now_ns >= feas_ctx.last_gpu_done_ns &&
		      (now_ns - feas_ctx.last_gpu_done_ns) * 4ULL <= dt_ns);

	if (gpu_recent && u_gpu_tail > 850U &&
	    feas_ctx.last_load + 150U < feas_ctx.budget_permille) {
		if (feas_ctx.gpu_bound_streak < 16U)
			feas_ctx.gpu_bound_streak++;
	} else {
		feas_ctx.gpu_bound_streak = 0;
	}

	just_locked = feas_update_fps_locked(dt_ns, u_gpu_tail,
					     prev_fence_pending);

	if (feas_ctx.fps_state == FEAS_FPS_LOCKED) {
		if (just_locked)
			eff_dt_ns = feas_ctx.target_frame_ns;
		else
			eff_dt_ns = feas_step_pacing_credit(dt_ns,
					feas_ctx.target_frame_ns,
					&feas_ctx.pacing_credit_ns);
		feas_control_locked(dt_ns, eff_dt_ns, &frame, run_is_bound,
				    feas_ctx.gpu_bound_streak >= 2U);
	}
	feas_ctx.frame_level = feas_ctx.cur_level;

out:
	feas_apply_limits_locked(now_ns);
	trace_feas_frame(feas_ctx.primary_producer_id, feas_ctx.locked_fps,
			 dt_ns, feas_ctx.last_load, feas_ctx.next_load,
			 u_gpu_tail, feas_ctx.cur_level);

	if (feas_ctx.fps_state == FEAS_FPS_LOCKED) {
		feas_ctx.rescue_deadline_ns = now_ns + feas_ctx.target_frame_ns +
					      feas_ctx.pacing_credit_ns +
					      feas_late_ns_locked();
		hrtimer_start(&feas_ctx.rescue_timer,
			      ns_to_ktime(feas_ctx.rescue_deadline_ns),
			      HRTIMER_MODE_ABS);
	}

	feas_ctx.idle_deadline_ns = now_ns + FEAS_IDLE_RELEASE_MS * NSEC_PER_MSEC;
	hrtimer_start(&feas_ctx.idle_timer, ns_to_ktime(feas_ctx.idle_deadline_ns),
		      HRTIMER_MODE_ABS);
}

/* The running frame is late: lift the ceiling and raise a floor under it */
enum hrtimer_restart feas_rescue_timer_fn(struct hrtimer *timer)
{
	unsigned long flags;
	u64 now_ns = ktime_get_ns();
	u64 hold_ns;

	spin_lock_irqsave(&feas_ctx.lock, flags);
	if (!feas_is_tracking_locked() || !feas_ctx.rescue_deadline_ns ||
	    now_ns < feas_ctx.rescue_deadline_ns)
		goto out;

	/*
	 * Frequency only helps if the frame is waiting for the CPU.
	 *
	 * latest_fence_pending is a plain flag updated by feas_track_fence /
	 * feas_fence_cb: never call dma_fence_is_signaled() while holding
	 * feas_ctx.lock, because ops->signaled() can synchronously invoke
	 * dma_fence_signal() and re-enter feas_fence_cb() on the same CPU.
	 */
	if (feas_ctx.latest_fence_pending || !feas_run_active())
		goto out;

	hold_ns = (u64)feas_ctx.rescue_hold_ms * NSEC_PER_MSEC;
	feas_set_level_locked(feas_ctx.cur_level - FEAS_RESCUE_STEP);
	feas_ctx.rescue_boost_until_ns = now_ns + hold_ns;
	feas_ctx.stat_rescues++;

	hrtimer_start(&feas_ctx.rescue_clear_timer, ns_to_ktime(hold_ns),
		      HRTIMER_MODE_REL);
	feas_apply_limits_locked(now_ns);
out:
	spin_unlock_irqrestore(&feas_ctx.lock, flags);
	return HRTIMER_NORESTART;
}

enum hrtimer_restart feas_boost_expired(struct hrtimer *timer)
{
	unsigned long flags;

	spin_lock_irqsave(&feas_ctx.lock, flags);
	feas_apply_limits_locked(ktime_get_ns());
	spin_unlock_irqrestore(&feas_ctx.lock, flags);
	return HRTIMER_NORESTART;
}

enum hrtimer_restart feas_idle_timer_fn(struct hrtimer *timer)
{
	unsigned long flags;
	u64 now_ns = ktime_get_ns();

	spin_lock_irqsave(&feas_ctx.lock, flags);
	if (feas_ctx.idle_deadline_ns && now_ns >= feas_ctx.idle_deadline_ns) {
		feas_reset_producer_locked(now_ns);
		feas_ctx.stat_idle_releases++;
		feas_apply_limits_locked(now_ns);
	}
	spin_unlock_irqrestore(&feas_ctx.lock, flags);

	return HRTIMER_NORESTART;
}
