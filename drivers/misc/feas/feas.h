// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 zclkkk
 */

#ifndef _FEAS_INTERNAL_H
#define _FEAS_INTERNAL_H
#define pr_fmt(fmt) "feas: " fmt

#include <linux/atomic.h>
#include <linux/compat.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/cred.h>
#include <linux/dma-fence.h>
#include <linux/fs.h>
#include <linux/hrtimer.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/spinlock.h>
#include <linux/sync_file.h>
#include <linux/sysfs.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <uapi/linux/feas.h>

#define FEAS_MAX_CLUSTERS		4
#define FEAS_MAX_CPUS			16
#define FEAS_MAX_LEVELS			32
#define FEAS_PRODUCER_SLOTS		6
#define FEAS_FENCE_SLOTS		8
#define FEAS_WINDOW_FRAMES		5
#define FEAS_FPS_ACQ_WIN		6

/* Producer filtering & election thresholds */
#define FEAS_MIN_DIM_PX			320U
#define FEAS_MIN_AREA_PX		250000ULL
#define FEAS_HD_AREA_PX			921600ULL
#define FEAS_FHD_AREA_PX		2592000ULL
#define FEAS_PRIMARY_SILENCE_NS		(150ULL * NSEC_PER_MSEC)
#define FEAS_IDLE_RELEASE_MS		80U
#define FEAS_MIN_VALID_FRAME_NS		(3ULL * NSEC_PER_MSEC)

/* Default policy & boost tunables */
#define FEAS_DEFAULT_BUDGET_PCT		77U
#define FEAS_DEFAULT_LATE_PCT		50U
#define FEAS_DEFAULT_RESCUE_HOLD_MS	4U
#define FEAS_DEFAULT_TOUCH_BOOST_MS	120U
#define FEAS_TOUCH_CONTINUATION_NS	(220ULL * NSEC_PER_MSEC)
#define FEAS_TOUCH_DECAY_STEP		3

/* Android NATIVE_WINDOW_API_* constants */
#define NW_API_EGL			1
#define NW_API_CPU			2

enum feas_fps_state {
	FEAS_FPS_ACQUIRING = 0,
	FEAS_FPS_LOCKED,
};

struct feas_cluster {
	struct cpufreq_policy *policy;
	cpumask_t cpus;
	int first_cpu;
	u32 *freqs;		/* ascending */
	int nr_freqs;
	u32 cap_mult;		/* capacity per kHz, << 20 */
	u32 rescue_min_khz;
	u32 applied_max_khz;	/* UINT_MAX = no ceiling */
	u32 applied_min_khz;
};

struct feas_level {
	u32 max_khz[FEAS_MAX_CLUSTERS];
};

/* Run time, split by the cluster it was spent on */
struct feas_run_sample {
	u64 run_ns[FEAS_MAX_CLUSTERS];
	u64 work[FEAS_MAX_CLUSTERS];	/* ns * kHz */
};

/* Frames accumulated at one level; judged as a whole */
struct feas_window {
	u32 frames;
	u64 dt_ns;		/* as measured */
	u64 eff_dt_ns;		/* after pacing credit */
	struct feas_run_sample run;
	bool run_is_bound;	/* run may overstate the load */
};

struct feas_producer {
	u64 id;
	u64 last_ns;
	u64 last_frame_num;
	u64 area;
	s32 api;
	u32 total_frames;
	u32 rate_fps_x10;
	u32 fence_ema;
};

enum feas_fence_state {
	FEAS_SLOT_FREE = 0,
	FEAS_SLOT_REGISTERING,
	FEAS_SLOT_PENDING,
	FEAS_SLOT_CANCELING,
	FEAS_SLOT_DONE,
};

struct feas_fence_slot {
	struct dma_fence_cb cb;
	struct dma_fence *fence;
	u64 queue_ns;
	u64 session_gen;
	u64 fence_seq;
	enum feas_fence_state state;
};

struct feas_state {
	/* Control plane parameters & tunables */
	bool enabled;
	u32 active_uid;
	u32 budget_permille;	/* share of a frame that may be busy */
	u32 max_fps;		/* display refresh rate */
	u32 target_fps_override;/* 0 = detect */
	u32 big_min_khz;	/* lowest ceiling allowed on Big */
	u32 late_pct;		/* lateness that counts as a missed refresh */
	u32 rescue_hold_ms;
	u32 touch_prime_min_khz;/* lowest ceiling on Prime after a touch */
	u32 touch_boost_ms;

	/* Cluster & level table; constant once clusters_ready is set */
	struct mutex ctl_mutex;	/* serializes setup and enable */
	struct feas_cluster clusters[FEAS_MAX_CLUSTERS];
	int nr_clusters;
	u8 cpu_cluster[FEAS_MAX_CPUS];
	struct feas_level levels[FEAS_MAX_LEVELS];
	int nr_levels;
	bool clusters_ready;
	int deepest_level;	/* big_min_khz as a level */
	int touch_level;	/* touch_prime_min_khz as a level */

	/*
	 * Fast reflex plane (protected by lock). rq->lock nests inside, so
	 * nothing that runs under a runqueue lock may take this one.
	 */
	spinlock_t lock;
	u64 session_gen;
	struct feas_producer producers[FEAS_PRODUCER_SLOTS];
	u64 primary_producer_id;

	/* Frame rate detection & VSync pulldown pacing credit */
	bool has_prev_frame;
	u64 last_frame_ns;
	enum feas_fps_state fps_state;
	u32 locked_fps;		/* 0 while acquiring */
	u32 last_locked_fps;
	u64 target_frame_ns;
	u64 pacing_credit_ns;
	u32 mismatch_streak;

	u64 acq_dt_ring[FEAS_FPS_ACQ_WIN];
	u32 acq_dt_count;
	u32 acq_dt_idx;

	/* Control window & run time accounting */
	struct feas_window win;
	u32 last_load;		/* previous frame, permille */
	u32 avg_load;
	u32 next_load;		/* last window, projected one level deeper */

	/* Steps on trial, for when the load cannot tell if a level is enough */
	u32 trial_wait;		/* windows on time before the next trial */
	u32 trial_count;	/* of these, so far */
	bool trial_open;	/* the last step was a trial, outcome unknown */

	/* Post-queue GPU fence tail tracking (lock-free from dma_fence ops) */
	struct feas_fence_slot fence_slots[FEAS_FENCE_SLOTS];
	u64 latest_fence_seq;
	u64 last_done_fence_seq;
	bool latest_fence_pending;
	u64 last_gpu_done_ns;
	u64 last_gpu_tail_ns;
	u32 last_u_gpu_tail;
	u32 gpu_bound_streak;

	/* Control law level & decoupled boost timers */
	int cur_level;
	int frame_level;	/* level the current frame started with */
	u64 rescue_boost_until_ns;
	u64 touch_boost_until_ns;
	u64 last_touch_poke_ns;
	u32 touch_streak;

	struct hrtimer rescue_timer;
	struct hrtimer rescue_clear_timer;
	struct hrtimer touch_timer;
	u64 rescue_deadline_ns;
	u64 idle_deadline_ns;
	struct hrtimer idle_timer;

	struct work_struct fence_work;

	/* Sysfs kobject */
	struct kobject *kobj;

	/* Telemetry counters */
	u64 stat_frames;
	u64 stat_replaced;
	u64 stat_step_ups;
	u64 stat_step_downs;
	u64 stat_trials;
	u64 stat_trial_fails;
	u64 stat_gpu_skips;
	u64 stat_rescues;
	u64 stat_fps_releases;
	u64 stat_idle_releases;
	u64 stat_updates;
};

extern struct feas_state feas_ctx;

static inline u64 fps_to_period_ns(u32 fps)
{
	return fps ? div64_u64(NSEC_PER_SEC, fps) : 8333333ULL;
}

static inline void feas_clear_acq_window_locked(void)
{
	feas_ctx.acq_dt_count = 0;
	feas_ctx.acq_dt_idx = 0;
}

static inline int feas_eff_touch_ceiling_locked(void)
{
	u64 decayed = (u64)feas_ctx.touch_level +
		      (u64)feas_ctx.touch_streak * FEAS_TOUCH_DECAY_STEP;

	return (int)min_t(u64, decayed, (u64)feas_ctx.deepest_level);
}

/* Limits are only ever applied while the frame rate is known */
static inline bool feas_is_tracking_locked(void)
{
	return feas_ctx.enabled && feas_ctx.active_uid != 0 &&
	       feas_ctx.primary_producer_id != 0 &&
	       feas_ctx.fps_state == FEAS_FPS_LOCKED;
}

extern const struct attribute_group feas_attr_group;
void feas_cancel_timers(void);
int feas_init_clusters_locked(void);
void feas_destroy_clusters_locked(void);
void feas_update_bounds_locked(void);
void feas_calc_eff_limits_locked(u64 now_ns, int *out_cap_level,
				 bool *out_rescue_on, bool *out_touch_on,
				 bool *out_released);
void feas_apply_limits_locked(u64 now_ns);

int feas_run_start(void);
void feas_run_stop(void);
void feas_run_set_uid(u32 uid);
bool feas_run_end_frame(struct feas_run_sample *out);
bool feas_run_active(void);

void feas_reset_producer_locked(u64 now_ns);
void feas_reset_session_locked(u64 now_ns);
bool feas_elect_primary_locked(const struct feas_frame_info *info,
			       u64 now_ns);

void feas_release_fps_locked(void);
void feas_evaluate_frame_locked(u64 now_ns, bool prev_fence_pending);
enum hrtimer_restart feas_rescue_timer_fn(struct hrtimer *timer);
enum hrtimer_restart feas_idle_timer_fn(struct hrtimer *timer);
enum hrtimer_restart feas_boost_expired(struct hrtimer *timer);

bool feas_has_stale_fences_locked(void);
void feas_cancel_fences(bool all);
void feas_track_fence(int fence_fd, u64 now_ns, u64 session_gen,
		      u64 fence_seq);
void feas_reap_done_fences(void);
#endif
