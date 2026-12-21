// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 zclkkk
 *
 * Frame Energy-Aware Scheduler (FEAS) Reflex Driver
 *
 * Closed-loop CPU frequency ceilings for Android games:
 *  - Receives frame queue events via /dev/feas ioctl directly from
 *    BLASTBufferQueue::onFrameAvailable / onFrameReplaced before SF
 *    buffer-slot backpressure.
 *  - Elects the primary fullscreen EGL/Vulkan producer per foreground game UID
 *    using dynamic cadence, resolution, API, and fence-activity scoring.
 *  - Locks onto the game's frame rate (120/90/60/45/40/30 or the configured
 *    one) with VSync-pulldown pacing credit compensation, and lifts all limits
 *    as soon as frames stop matching it.
 *  - Measures how busy the threads that limit the frame rate were, and lowers
 *    the ceilings one level at a time while the frames are on time and the
 *    same work still fits the budget one level deeper.
 *  - Backs off on late frames unless the GPU caused them. An hrtimer lifts the
 *    ceiling and raises a floor when a frame is overdue; a watchdog releases
 *    everything when frames stop.
 *  - Clamps the WALT governor's final request instead of using freq_qos. That
 *    keeps policy->max to thermal, and cluster capacity and task placement
 *    unaffected by the ceilings.
 */

#include "feas.h"
#include <linux/tracepoint.h>
#define CREATE_TRACE_POINTS
#include <trace/events/feas.h>

struct feas_state feas_ctx;

static int feas_open(struct inode *inode, struct file *filp)
{
	u32 caller_uid = __kuid_val(current_uid());
	u32 active_uid = READ_ONCE(feas_ctx.active_uid);

	if (!READ_ONCE(feas_ctx.enabled) || !active_uid ||
	    caller_uid != active_uid)
		return -EPERM;

	return nonseekable_open(inode, filp);
}

static long feas_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct feas_frame_info info;
	unsigned long flags;
	u32 caller_uid, active_uid;
	u64 now_ns;
	u64 cur_gen = 0, cur_seq = 0;
	bool is_primary;

	if (cmd != FEAS_IOC_FRAME && cmd != FEAS_IOC_REPLACED)
		return -ENOTTY;

	if (!READ_ONCE(feas_ctx.enabled))
		return -EAGAIN;

	caller_uid = __kuid_val(current_uid());
	active_uid = READ_ONCE(feas_ctx.active_uid);
	if (!active_uid || caller_uid != active_uid)
		return -EPERM;

	if (!READ_ONCE(feas_ctx.clusters_ready))
		return 0;

	if (copy_from_user(&info, (const void __user *)arg, sizeof(info)))
		return -EFAULT;

	feas_reap_done_fences();

	spin_lock_irqsave(&feas_ctx.lock, flags);
	if (!feas_ctx.enabled || feas_ctx.active_uid != caller_uid) {
		spin_unlock_irqrestore(&feas_ctx.lock, flags);
		return -EAGAIN;
	}
	now_ns = ktime_get_ns();
	is_primary = feas_elect_primary_locked(&info, now_ns);
	if (is_primary) {
		bool prev_pending = feas_ctx.latest_fence_pending;

		if (cmd == FEAS_IOC_REPLACED)
			feas_ctx.stat_replaced++;
		cur_gen = feas_ctx.session_gen;
		cur_seq = ++feas_ctx.latest_fence_seq;
		feas_ctx.latest_fence_pending = (info.fence_fd >= 0);
		feas_evaluate_frame_locked(now_ns, prev_pending);
		if (info.fence_fd < 0 && cur_seq > feas_ctx.last_done_fence_seq) {
			feas_ctx.last_done_fence_seq = cur_seq;
			feas_ctx.last_gpu_tail_ns = 0;
		}
	}
	spin_unlock_irqrestore(&feas_ctx.lock, flags);

	if (is_primary && info.fence_fd >= 0)
		feas_track_fence(info.fence_fd, now_ns, cur_gen, cur_seq);

	return 0;
}

static const struct file_operations feas_fops = {
	.owner		= THIS_MODULE,
	.open		= feas_open,
	.unlocked_ioctl	= feas_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= compat_ptr_ioctl,
#endif
	.llseek		= no_llseek,
};

static struct miscdevice feas_miscdev = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "feas",
	.fops	= &feas_fops,
};

void feas_cancel_timers(void)
{
	hrtimer_cancel(&feas_ctx.rescue_timer);
	hrtimer_cancel(&feas_ctx.rescue_clear_timer);
	hrtimer_cancel(&feas_ctx.touch_timer);
	hrtimer_cancel(&feas_ctx.idle_timer);
}

static void feas_fence_work_fn(struct work_struct *work)
{
	feas_cancel_fences(false);
}

/* Nothing can reach the driver from userspace any more */
static void feas_teardown(void)
{
	unsigned long flags;

	mutex_lock(&feas_ctx.ctl_mutex);
	feas_run_stop();
	tracepoint_synchronize_unregister();

	spin_lock_irqsave(&feas_ctx.lock, flags);
	WRITE_ONCE(feas_ctx.enabled, false);
	feas_reset_session_locked(ktime_get_ns());
	spin_unlock_irqrestore(&feas_ctx.lock, flags);
	feas_cancel_timers();

	cancel_work_sync(&feas_ctx.fence_work);
	feas_cancel_fences(true);
	feas_destroy_clusters_locked();
	mutex_unlock(&feas_ctx.ctl_mutex);
}

static int __init feas_init(void)
{
	int ret;

	memset(&feas_ctx, 0, sizeof(feas_ctx));
	mutex_init(&feas_ctx.ctl_mutex);
	spin_lock_init(&feas_ctx.lock);
	INIT_WORK(&feas_ctx.fence_work, feas_fence_work_fn);

	feas_ctx.session_gen = 1;
	feas_ctx.budget_permille = FEAS_DEFAULT_BUDGET_PCT * 10U;
	feas_ctx.max_fps = 120U;
	/* Until told how low this SoC should go, leave Big alone */
	feas_ctx.big_min_khz = UINT_MAX;
	feas_ctx.late_pct = FEAS_DEFAULT_LATE_PCT;
	feas_ctx.rescue_hold_ms = FEAS_DEFAULT_RESCUE_HOLD_MS;
	feas_ctx.touch_prime_min_khz = UINT_MAX;
	feas_ctx.touch_boost_ms = FEAS_DEFAULT_TOUCH_BOOST_MS;
	feas_ctx.fps_state = FEAS_FPS_ACQUIRING;

	hrtimer_init(&feas_ctx.rescue_timer, CLOCK_MONOTONIC, HRTIMER_MODE_ABS);
	feas_ctx.rescue_timer.function = feas_rescue_timer_fn;

	hrtimer_init(&feas_ctx.rescue_clear_timer, CLOCK_MONOTONIC,
		     HRTIMER_MODE_REL);
	feas_ctx.rescue_clear_timer.function = feas_boost_expired;
	hrtimer_init(&feas_ctx.touch_timer, CLOCK_MONOTONIC, HRTIMER_MODE_ABS);
	feas_ctx.touch_timer.function = feas_boost_expired;

	hrtimer_init(&feas_ctx.idle_timer, CLOCK_MONOTONIC, HRTIMER_MODE_ABS);
	feas_ctx.idle_timer.function = feas_idle_timer_fn;

	mutex_lock(&feas_ctx.ctl_mutex);
	/* Best-effort early init; retries lazily on enable=1 if cpufreq not ready */
	feas_init_clusters_locked();
	mutex_unlock(&feas_ctx.ctl_mutex);

	feas_ctx.kobj = kobject_create_and_add("feas", kernel_kobj);
	if (!feas_ctx.kobj) {
		ret = -ENOMEM;
		goto err_clusters;
	}

	ret = sysfs_create_group(feas_ctx.kobj, &feas_attr_group);
	if (ret)
		goto err_kobj;

	ret = misc_register(&feas_miscdev);
	if (ret)
		goto err_sysfs;

	pr_info("FEAS reflex driver registered (/dev/feas)\n");
	return 0;

err_sysfs:
	sysfs_remove_group(feas_ctx.kobj, &feas_attr_group);
err_kobj:
	kobject_put(feas_ctx.kobj);
	feas_ctx.kobj = NULL;
err_clusters:
	feas_teardown();
	return ret;
}

static void __exit feas_exit(void)
{
	misc_deregister(&feas_miscdev);
	if (feas_ctx.kobj) {
		sysfs_remove_group(feas_ctx.kobj, &feas_attr_group);
		kobject_put(feas_ctx.kobj);
		feas_ctx.kobj = NULL;
	}

	feas_teardown();
}

module_init(feas_init);
module_exit(feas_exit);

MODULE_DESCRIPTION("Frame Energy-Aware Scheduler (FEAS) Reflex Driver");
MODULE_LICENSE("GPL v2");
