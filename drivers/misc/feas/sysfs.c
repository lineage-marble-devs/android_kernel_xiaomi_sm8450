// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 zclkkk
 */

#include "feas.h"

static ssize_t enable_show(struct kobject *kobj, struct kobj_attribute *attr,
			   char *buf)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(feas_ctx.enabled) ? 1 : 0);
}

static ssize_t enable_store(struct kobject *kobj, struct kobj_attribute *attr,
			    const char *buf, size_t count)
{
	unsigned long flags;
	bool val;
	int ret;

	ret = kstrtobool(buf, &val);
	if (ret)
		return ret;

	mutex_lock(&feas_ctx.ctl_mutex);
	if (val) {
		ret = feas_init_clusters_locked();
		if (!ret)
			ret = feas_run_start();
		if (ret)
			goto out;
	}

	spin_lock_irqsave(&feas_ctx.lock, flags);
	if (feas_ctx.enabled != val) {
		u64 now_ns = ktime_get_ns();

		WRITE_ONCE(feas_ctx.enabled, val);
		feas_reset_session_locked(now_ns);
		feas_apply_limits_locked(now_ns);
	}
	spin_unlock_irqrestore(&feas_ctx.lock, flags);

	if (!val) {
		feas_cancel_timers();
		feas_run_stop();
	}
out:
	mutex_unlock(&feas_ctx.ctl_mutex);
	return ret ? ret : count;
}

static ssize_t active_uid_show(struct kobject *kobj,
			       struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(feas_ctx.active_uid));
}

static ssize_t active_uid_store(struct kobject *kobj,
				struct kobj_attribute *attr,
				const char *buf, size_t count)
{
	unsigned long flags;
	u32 uid;
	int ret;

	ret = kstrtou32(buf, 10, &uid);
	if (ret)
		return ret;

	spin_lock_irqsave(&feas_ctx.lock, flags);
	if (feas_ctx.active_uid != uid) {
		u64 now_ns = ktime_get_ns();

		WRITE_ONCE(feas_ctx.active_uid, uid);
		feas_reset_session_locked(now_ns);
		feas_apply_limits_locked(now_ns);
	}
	spin_unlock_irqrestore(&feas_ctx.lock, flags);

	return count;
}

static ssize_t mode_budget_pct_show(struct kobject *kobj,
				    struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(feas_ctx.budget_permille) / 10U);
}

static ssize_t mode_budget_pct_store(struct kobject *kobj,
				     struct kobj_attribute *attr,
				     const char *buf, size_t count)
{
	unsigned long flags;
	u32 pct;
	int ret;

	ret = kstrtou32(buf, 10, &pct);
	if (ret)
		return ret;
	pct = clamp(pct, 30U, 95U);

	spin_lock_irqsave(&feas_ctx.lock, flags);
	WRITE_ONCE(feas_ctx.budget_permille, pct * 10U);
	spin_unlock_irqrestore(&feas_ctx.lock, flags);
	return count;
}

/* The set of eligible frame rates changed: detect from scratch */
static void feas_restart_fps_locked(void)
{
	feas_release_fps_locked();
	feas_ctx.last_locked_fps = 0;
	feas_clear_acq_window_locked();
	feas_apply_limits_locked(ktime_get_ns());
}

static ssize_t max_fps_show(struct kobject *kobj, struct kobj_attribute *attr,
			    char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(feas_ctx.max_fps));
}

static ssize_t max_fps_store(struct kobject *kobj, struct kobj_attribute *attr,
			     const char *buf, size_t count)
{
	unsigned long flags;
	u32 fps;
	int ret;

	ret = kstrtou32(buf, 10, &fps);
	if (ret)
		return ret;
	fps = clamp(fps, 30U, 144U);

	spin_lock_irqsave(&feas_ctx.lock, flags);
	if (feas_ctx.max_fps != fps) {
		WRITE_ONCE(feas_ctx.max_fps, fps);
		feas_restart_fps_locked();
	}
	spin_unlock_irqrestore(&feas_ctx.lock, flags);
	return count;
}

static ssize_t target_fps_show(struct kobject *kobj,
			       struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(feas_ctx.target_fps_override));
}

static ssize_t target_fps_store(struct kobject *kobj,
				struct kobj_attribute *attr,
				const char *buf, size_t count)
{
	unsigned long flags;
	u32 fps;
	int ret;

	ret = kstrtou32(buf, 10, &fps);
	if (ret)
		return ret;
	if (fps != 0)
		fps = clamp(fps, 30U, 144U);

	spin_lock_irqsave(&feas_ctx.lock, flags);
	if (feas_ctx.target_fps_override != fps) {
		WRITE_ONCE(feas_ctx.target_fps_override, fps);
		feas_restart_fps_locked();
	}
	spin_unlock_irqrestore(&feas_ctx.lock, flags);
	return count;
}

static ssize_t big_min_khz_show(struct kobject *kobj,
				struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(feas_ctx.big_min_khz));
}

static ssize_t big_min_khz_store(struct kobject *kobj,
				 struct kobj_attribute *attr,
				 const char *buf, size_t count)
{
	unsigned long flags;
	u32 khz;
	int ret;

	ret = kstrtou32(buf, 10, &khz);
	if (ret)
		return ret;

	spin_lock_irqsave(&feas_ctx.lock, flags);
	WRITE_ONCE(feas_ctx.big_min_khz, khz);
	feas_update_bounds_locked();
	feas_apply_limits_locked(ktime_get_ns());
	spin_unlock_irqrestore(&feas_ctx.lock, flags);
	return count;
}

static ssize_t late_pct_show(struct kobject *kobj, struct kobj_attribute *attr,
			     char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(feas_ctx.late_pct));
}

static ssize_t late_pct_store(struct kobject *kobj,
			      struct kobj_attribute *attr,
			      const char *buf, size_t count)
{
	unsigned long flags;
	u32 val;
	int ret;

	ret = kstrtou32(buf, 10, &val);
	if (ret)
		return ret;
	val = clamp(val, 25U, 150U);

	spin_lock_irqsave(&feas_ctx.lock, flags);
	WRITE_ONCE(feas_ctx.late_pct, val);
	spin_unlock_irqrestore(&feas_ctx.lock, flags);
	return count;
}

static ssize_t rescue_hold_ms_show(struct kobject *kobj,
				   struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(feas_ctx.rescue_hold_ms));
}

static ssize_t rescue_hold_ms_store(struct kobject *kobj,
				    struct kobj_attribute *attr,
				    const char *buf, size_t count)
{
	unsigned long flags;
	u32 val;
	int ret;

	ret = kstrtou32(buf, 10, &val);
	if (ret)
		return ret;
	val = clamp(val, 1U, 20U);

	spin_lock_irqsave(&feas_ctx.lock, flags);
	WRITE_ONCE(feas_ctx.rescue_hold_ms, val);
	spin_unlock_irqrestore(&feas_ctx.lock, flags);
	return count;
}

static ssize_t touch_prime_min_khz_show(struct kobject *kobj,
					struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n",
			  READ_ONCE(feas_ctx.touch_prime_min_khz));
}

static ssize_t touch_prime_min_khz_store(struct kobject *kobj,
					 struct kobj_attribute *attr,
					 const char *buf, size_t count)
{
	unsigned long flags;
	u32 khz;
	int ret;

	ret = kstrtou32(buf, 10, &khz);
	if (ret)
		return ret;

	spin_lock_irqsave(&feas_ctx.lock, flags);
	WRITE_ONCE(feas_ctx.touch_prime_min_khz, khz);
	feas_update_bounds_locked();
	feas_apply_limits_locked(ktime_get_ns());
	spin_unlock_irqrestore(&feas_ctx.lock, flags);
	return count;
}

static ssize_t touch_boost_ms_show(struct kobject *kobj,
				   struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(feas_ctx.touch_boost_ms));
}

static ssize_t touch_boost_ms_store(struct kobject *kobj,
				    struct kobj_attribute *attr,
				    const char *buf, size_t count)
{
	unsigned long flags;
	u32 val;
	int ret;

	ret = kstrtou32(buf, 10, &val);
	if (ret)
		return ret;
	val = clamp(val, 0U, 500U);

	spin_lock_irqsave(&feas_ctx.lock, flags);
	WRITE_ONCE(feas_ctx.touch_boost_ms, val);
	spin_unlock_irqrestore(&feas_ctx.lock, flags);
	return count;
}

static ssize_t tracking_show(struct kobject *kobj, struct kobj_attribute *attr,
			     char *buf)
{
	unsigned long flags;
	bool tracking;

	spin_lock_irqsave(&feas_ctx.lock, flags);
	tracking = feas_is_tracking_locked();
	spin_unlock_irqrestore(&feas_ctx.lock, flags);

	return sysfs_emit(buf, "%d\n", tracking ? 1 : 0);
}

static ssize_t touch_boost_store(struct kobject *kobj,
				 struct kobj_attribute *attr,
				 const char *buf, size_t count)
{
	unsigned long flags;
	s32 req_ms;
	u32 dur_ms;
	u64 now_ns;
	int ret;

	ret = kstrtos32(buf, 10, &req_ms);
	if (ret)
		return ret;

	spin_lock_irqsave(&feas_ctx.lock, flags);
	/*
	 * Reject with -EAGAIN unless FEAS is actively tracking frames right
	 * now; PowerHAL automatically falls back to libperfmgr INTERACTION
	 * when Armed (frame rate not known yet) or Idle-Released (static menu).
	 */
	if (!feas_is_tracking_locked()) {
		spin_unlock_irqrestore(&feas_ctx.lock, flags);
		return -EAGAIN;
	}

	now_ns = ktime_get_ns();

	/* Explicit cancel (durationMs < 0 mapped to 0 by PowerHAL) */
	if (req_ms <= 0) {
		feas_ctx.touch_boost_until_ns = 0;
		feas_ctx.touch_streak = 0;
		feas_ctx.last_touch_poke_ns = 0;
		feas_apply_limits_locked(now_ns);
		spin_unlock_irqrestore(&feas_ctx.lock, flags);
		return count;
	}

	dur_ms = (req_ms == 1) ? feas_ctx.touch_boost_ms :
				 min_t(u32, (u32)req_ms, 500U);
	if (dur_ms == 0) {
		spin_unlock_irqrestore(&feas_ctx.lock, flags);
		return count;
	}

	/*
	 * Decoupled onset-decay touch boost:
	 * Never overwrite cur_level or the control window.
	 * Fresh taps apply the full touch_prime_min_khz; continuous 100 ms input
	 * pokes (virtual joystick hold) progressively relax the touch ceiling
	 * back to the closed-loop per-frame controller.
	 */
	if (feas_ctx.last_touch_poke_ns != 0 &&
	    now_ns > feas_ctx.last_touch_poke_ns &&
	    (now_ns - feas_ctx.last_touch_poke_ns) < FEAS_TOUCH_CONTINUATION_NS) {
		if (feas_ctx.touch_streak < 16U)
			feas_ctx.touch_streak++;
	} else {
		feas_ctx.touch_streak = 0;
	}
	feas_ctx.last_touch_poke_ns = now_ns;
	feas_ctx.touch_boost_until_ns = now_ns + (u64)dur_ms * NSEC_PER_MSEC;
	hrtimer_start(&feas_ctx.touch_timer,
		      ns_to_ktime(feas_ctx.touch_boost_until_ns),
		      HRTIMER_MODE_ABS);
	feas_apply_limits_locked(now_ns);
	spin_unlock_irqrestore(&feas_ctx.lock, flags);
	return count;
}

static const char *feas_fps_state_name(enum feas_fps_state st)
{
	switch (st) {
	case FEAS_FPS_LOCKED:
		return "locked";
	case FEAS_FPS_ACQUIRING:
	default:
		return "acquiring";
	}
}

static ssize_t status_show(struct kobject *kobj, struct kobj_attribute *attr,
			   char *buf)
{
	unsigned long flags;
	ssize_t len = 0;
	bool enabled, tracking, rescue_on, touch_on, released;
	const char *state_str;
	enum feas_fps_state fps_st;
	u32 uid, locked_fps, max_fps, ov_fps, budget;
	u32 last_load, avg_load, next_load, u_gpu_tail;
	int cur_lvl, eff_lvl, max_lvl, nr_lvls, t_ceil, c;
	u64 gen, primary, frames, replaced, ups, downs, skips, rescues, fps_rel;
	u64 idles, updates, trials, trial_fails;

	mutex_lock(&feas_ctx.ctl_mutex);
	spin_lock_irqsave(&feas_ctx.lock, flags);
	enabled = feas_ctx.enabled;
	tracking = feas_is_tracking_locked();
	fps_st = feas_ctx.fps_state;
	gen = feas_ctx.session_gen;
	uid = feas_ctx.active_uid;
	primary = feas_ctx.primary_producer_id;
	locked_fps = feas_ctx.locked_fps;
	max_fps = feas_ctx.max_fps;
	ov_fps = feas_ctx.target_fps_override;
	budget = feas_ctx.budget_permille;
	last_load = feas_ctx.last_load;
	avg_load = feas_ctx.avg_load;
	next_load = feas_ctx.next_load;
	u_gpu_tail = feas_ctx.last_u_gpu_tail;
	cur_lvl = feas_ctx.cur_level;
	max_lvl = feas_ctx.deepest_level;
	nr_lvls = feas_ctx.nr_levels;
	t_ceil = feas_eff_touch_ceiling_locked();
	feas_calc_eff_limits_locked(ktime_get_ns(), &eff_lvl, &rescue_on,
				    &touch_on, &released);
	frames = feas_ctx.stat_frames;
	replaced = feas_ctx.stat_replaced;
	ups = feas_ctx.stat_step_ups;
	downs = feas_ctx.stat_step_downs;
	trials = feas_ctx.stat_trials;
	trial_fails = feas_ctx.stat_trial_fails;
	skips = feas_ctx.stat_gpu_skips;
	rescues = feas_ctx.stat_rescues;
	fps_rel = feas_ctx.stat_fps_releases;
	idles = feas_ctx.stat_idle_releases;
	updates = feas_ctx.stat_updates;
	spin_unlock_irqrestore(&feas_ctx.lock, flags);

	if (!enabled || uid == 0)
		state_str = "disabled";
	else if (tracking)
		state_str = "tracking";
	else
		state_str = "armed";

	len += sysfs_emit_at(buf, len,
		"state: %s (enabled=%d gen=%llu)\n"
		"active_uid: %u\n"
		"primary_producer: 0x%llx\n"
		"fps_state: %s (locked=%u max=%u override=%u)\n"
		"level: policy=%d effective=%d max_cap=%d total=%d (touch=%d ceil=%d rescue=%d)\n"
		"load_permille: %u (avg=%u next_level=%u budget=%u)\n"
		"u_gpu_tail_permille: %u\n",
		state_str, enabled ? 1 : 0, gen,
		uid, primary,
		feas_fps_state_name(fps_st), locked_fps, max_fps, ov_fps,
		cur_lvl, eff_lvl, max_lvl, nr_lvls,
		touch_on ? 1 : 0, t_ceil, rescue_on ? 1 : 0,
		last_load, avg_load, next_load, budget,
		u_gpu_tail);

	for (c = 0; c < feas_ctx.nr_clusters; c++) {
		struct feas_cluster *cl = &feas_ctx.clusters[c];

		len += sysfs_emit_at(buf, len,
			"cluster%d (cpu%d): min=%u max=%u kHz\n",
			c, cl->first_cpu, cl->applied_min_khz,
			min(cl->applied_max_khz, cl->freqs[cl->nr_freqs - 1]));
	}

	len += sysfs_emit_at(buf, len,
		"stats: frames=%llu replaced=%llu ups=%llu downs=%llu gpu_skips=%llu rescues=%llu fps_releases=%llu idle_releases=%llu updates=%llu trials=%llu trial_fails=%llu\n",
		frames, replaced, ups, downs, skips, rescues, fps_rel, idles,
		updates, trials, trial_fails);
	mutex_unlock(&feas_ctx.ctl_mutex);

	return len;
}

static struct kobj_attribute attr_enable =
	__ATTR(enable, 0660, enable_show, enable_store);
static struct kobj_attribute attr_active_uid =
	__ATTR(active_uid, 0660, active_uid_show, active_uid_store);
static struct kobj_attribute attr_mode_budget_pct =
	__ATTR(mode_budget_pct, 0660, mode_budget_pct_show, mode_budget_pct_store);
static struct kobj_attribute attr_max_fps =
	__ATTR(max_fps, 0660, max_fps_show, max_fps_store);
static struct kobj_attribute attr_target_fps =
	__ATTR(target_fps, 0660, target_fps_show, target_fps_store);
static struct kobj_attribute attr_big_min_khz =
	__ATTR(big_min_khz, 0660, big_min_khz_show, big_min_khz_store);
static struct kobj_attribute attr_late_pct =
	__ATTR(late_pct, 0660, late_pct_show, late_pct_store);
static struct kobj_attribute attr_rescue_hold_ms =
	__ATTR(rescue_hold_ms, 0660, rescue_hold_ms_show, rescue_hold_ms_store);
static struct kobj_attribute attr_touch_prime_min_khz =
	__ATTR(touch_prime_min_khz, 0660, touch_prime_min_khz_show,
	       touch_prime_min_khz_store);
static struct kobj_attribute attr_touch_boost_ms =
	__ATTR(touch_boost_ms, 0660, touch_boost_ms_show, touch_boost_ms_store);
static struct kobj_attribute attr_tracking =
	__ATTR(tracking, 0440, tracking_show, NULL);
static struct kobj_attribute attr_touch_boost =
	__ATTR(touch_boost, 0220, NULL, touch_boost_store);
static struct kobj_attribute attr_status =
	__ATTR(status, 0440, status_show, NULL);

static struct attribute *feas_attrs[] = {
	&attr_enable.attr,
	&attr_active_uid.attr,
	&attr_mode_budget_pct.attr,
	&attr_max_fps.attr,
	&attr_target_fps.attr,
	&attr_big_min_khz.attr,
	&attr_late_pct.attr,
	&attr_rescue_hold_ms.attr,
	&attr_touch_prime_min_khz.attr,
	&attr_touch_boost_ms.attr,
	&attr_tracking.attr,
	&attr_touch_boost.attr,
	&attr_status.attr,
	NULL,
};

const struct attribute_group feas_attr_group = {
	.attrs = feas_attrs,
};
