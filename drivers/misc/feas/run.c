// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 zclkkk
 *
 * Frame work accounting.
 *
 * Measures how much time the game's threads leave to run a frame slower, and at
 * which frequency the work was done. Recording cycles per cluster next to the
 * run time lets the policy ask how long it would take under another ceiling.
 *
 * What limits the frame rate depends on how the engine splits a frame:
 *  - Threads that wait for each other's results add up. The time with any
 *    thread running then bounds the frame.
 *  - Threads that work on successive frames at once each have a whole frame for
 *    their own stage. Only the busiest one matters, and the time with any
 *    thread running is close to 100% long before that one is short of time.
 * The second kind gives itself away: when a frame is queued, the busiest of the
 * other threads is already working on the next one. Until that has been seen
 * often enough, the first reading applies. It may well overstate the load: at a
 * high frequency even such threads can be done before the next frame starts.
 */
#include "feas.h"
#include <linux/sched/prio.h>
#include <trace/events/sched.h>

/* THREAD_PRIORITY_BACKGROUND and below never sits on the frame path */
#define FEAS_BACKGROUND_NICE	10

/* Average head start on the next frame, in permille of a frame, to count */
#define FEAS_AHEAD_MIN		30U
#define FEAS_AHEAD_FRAMES	64U

/* More threads than a game runs within one frame; the lightest one gives way */
#define FEAS_RUN_THREADS	64

static struct {
	raw_spinlock_t lock;		/* nests inside rq->lock and feas_ctx.lock */
	u32 uid;			/* 0 = accounting stopped */
	unsigned long cpus;		/* CPUs running a game thread right now */
	u8 cpu_thread[FEAS_MAX_CPUS];	/* which one, for the CPUs set in cpus */
	u64 cpu_since_ns[FEAS_MAX_CPUS];	/* and since when */
	u64 last_ns;			/* accounted up to here, never goes back */
	pid_t pid[FEAS_RUN_THREADS];	/* 0 = unused */
	struct feas_run_sample thread[FEAS_RUN_THREADS];
	struct feas_run_sample any;	/* time with at least one running */
	u64 frame_ns;			/* start of the current frame */
	u32 ahead_sum;			/* average times FEAS_AHEAD_FRAMES */
} run = {
	.lock = __RAW_SPIN_LOCK_UNLOCKED(run.lock),
};

static bool registered;			/* protected by feas_ctx.ctl_mutex */

static bool feas_is_frame_task(struct task_struct *p, u32 uid)
{
	return p->mm && p->static_prio < NICE_TO_PRIO(FEAS_BACKGROUND_NICE) &&
	       __kuid_val(task_uid(p)) == uid;
}

static u64 feas_run_total(const struct feas_run_sample *sample)
{
	u64 sum_ns = 0;
	int c;

	for (c = 0; c < FEAS_MAX_CLUSTERS; c++)
		sum_ns += sample->run_ns[c];
	return sum_ns;
}

/* Charge the time since the last call to every thread that is running */
static void feas_run_account_locked(u64 now_ns)
{
	u64 dt_ns, best_cap = 0;
	int cpu, best_c = -1;
	u32 best_khz = 0;

	if (now_ns <= run.last_ns)
		return;
	dt_ns = now_ns - run.last_ns;
	run.last_ns = now_ns;

	for_each_set_bit(cpu, &run.cpus, FEAS_MAX_CPUS) {
		int i = run.cpu_thread[cpu], c = feas_ctx.cpu_cluster[cpu];
		struct feas_cluster *cl = &feas_ctx.clusters[c];
		u32 khz = READ_ONCE(cl->policy->cur);
		u64 cap = (u64)khz * cl->cap_mult;

		run.thread[i].run_ns[c] += dt_ns;
		run.thread[i].work[c] += dt_ns * khz;
		if (best_c < 0 || cap > best_cap) {
			best_c = c;
			best_cap = cap;
			best_khz = khz;
		}
	}
	if (best_c < 0)
		return;

	/* Overlapping threads count once, at the fastest CPU in use */
	run.any.run_ns[best_c] += dt_ns;
	run.any.work[best_c] += dt_ns * best_khz;
}

static unsigned long feas_run_busy_threads_locked(int skip_cpu)
{
	unsigned long busy = 0;
	int cpu;

	BUILD_BUG_ON(FEAS_RUN_THREADS > BITS_PER_LONG);
	for_each_set_bit(cpu, &run.cpus, FEAS_MAX_CPUS) {
		if (cpu != skip_cpu)
			busy |= BIT(run.cpu_thread[cpu]);
	}
	return busy;
}

static void feas_run_set_thread_locked(int cpu, pid_t pid)
{
	u64 least_ns = U64_MAX;
	unsigned long busy;
	int i, slot = -1;

	for (i = 0; i < FEAS_RUN_THREADS; i++) {
		if (run.pid[i] == pid)
			goto found;
		if (!run.pid[i] && slot < 0)
			slot = i;
	}

	if (slot < 0) {
		busy = feas_run_busy_threads_locked(cpu);
		for (i = 0; i < FEAS_RUN_THREADS; i++) {
			u64 ns = feas_run_total(&run.thread[i]);

			if (!(busy & BIT(i)) && ns < least_ns) {
				least_ns = ns;
				slot = i;
			}
		}
		memset(&run.thread[slot], 0, sizeof(run.thread[slot]));
	}
	i = slot;
	run.pid[i] = pid;
found:
	run.cpu_thread[cpu] = i;
	run.cpu_since_ns[cpu] = run.last_ns;
	WRITE_ONCE(run.cpus, run.cpus | BIT(cpu));
}

/* Runs under rq->lock with interrupts disabled on every context switch */
static void feas_sched_switch(void *data, bool preempt,
			      struct task_struct *prev,
			      struct task_struct *next)
{
	u32 uid = READ_ONCE(run.uid);
	int cpu = raw_smp_processor_id();
	bool on;

	if (!uid || cpu >= FEAS_MAX_CPUS)
		return;

	on = feas_is_frame_task(next, uid);
	if (!on && !(READ_ONCE(run.cpus) & BIT(cpu)))
		return;

	raw_spin_lock(&run.lock);
	if (run.uid == uid) {
		feas_run_account_locked(ktime_get_mono_fast_ns());
		if (on)
			feas_run_set_thread_locked(cpu, next->pid);
		else
			WRITE_ONCE(run.cpus, run.cpus & ~BIT(cpu));
	}
	raw_spin_unlock(&run.lock);
}

/* For how much of this frame, in permille, has @thread been on the next one? */
static u32 feas_run_ahead_locked(int thread)
{
	u64 frame_ns = max_t(u64, run.last_ns - run.frame_ns, 1ULL);
	int cpu;

	for_each_set_bit(cpu, &run.cpus, FEAS_MAX_CPUS) {
		if (run.cpu_thread[cpu] == thread)
			return (u32)div64_u64(1000ULL *
				min(run.last_ns - run.cpu_since_ns[cpu], frame_ns),
				frame_ns);
	}
	return 0;
}

/*
 * End the current frame: report the run time that limits it and start over.
 * Returns true if that is the time of a single thread, which has to fit into a
 * frame, and false if it is only an upper bound.
 * Called by the frame producer, which is itself a running game thread.
 */
bool feas_run_end_frame(struct feas_run_sample *out)
{
	u64 most_ns = 0, other_ns = 0;
	int cpu, i, busiest = -1, other = -1;
	unsigned long flags, busy;
	bool single;

	raw_spin_lock_irqsave(&run.lock, flags);
	feas_run_account_locked(ktime_get_mono_fast_ns());

	for (i = 0; i < FEAS_RUN_THREADS; i++) {
		u64 ns = run.pid[i] ? feas_run_total(&run.thread[i]) : 0;

		if (ns > most_ns) {
			most_ns = ns;
			busiest = i;
		}
		if (ns > other_ns && run.pid[i] != current->pid) {
			other_ns = ns;
			other = i;
		}
	}

	run.ahead_sum -= run.ahead_sum / FEAS_AHEAD_FRAMES;
	if (other >= 0)
		run.ahead_sum += feas_run_ahead_locked(other);

	single = busiest >= 0 &&
		 run.ahead_sum >= FEAS_AHEAD_MIN * FEAS_AHEAD_FRAMES;
	*out = single ? run.thread[busiest] : run.any;

	run.frame_ns = run.last_ns;
	memset(&run.any, 0, sizeof(run.any));
	busy = feas_run_busy_threads_locked(-1);
	for (i = 0; i < FEAS_RUN_THREADS; i++) {
		if (!run.pid[i])
			continue;
		memset(&run.thread[i], 0, sizeof(run.thread[i]));
		if (!(busy & BIT(i)))
			run.pid[i] = 0;
	}

	/* The producer was already running if the accounting has just started */
	cpu = raw_smp_processor_id();
	if (run.uid && cpu < FEAS_MAX_CPUS && !(run.cpus & BIT(cpu)))
		feas_run_set_thread_locked(cpu, current->pid);
	raw_spin_unlock_irqrestore(&run.lock, flags);
	return single;
}

bool feas_run_active(void)
{
	return READ_ONCE(run.cpus) != 0;
}

void feas_run_set_uid(u32 uid)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&run.lock, flags);
	WRITE_ONCE(run.uid, uid);
	WRITE_ONCE(run.cpus, 0);
	memset(run.pid, 0, sizeof(run.pid));
	memset(run.thread, 0, sizeof(run.thread));
	memset(&run.any, 0, sizeof(run.any));
	run.ahead_sum = 0;
	run.last_ns = ktime_get_mono_fast_ns();
	run.frame_ns = run.last_ns;
	raw_spin_unlock_irqrestore(&run.lock, flags);
}

/* The probe is only attached while FEAS is enabled */
int feas_run_start(void)
{
	int ret;

	if (registered)
		return 0;
	ret = register_trace_sched_switch(feas_sched_switch, NULL);
	if (!ret)
		registered = true;
	return ret;
}

/*
 * Does not wait for running probes: the PowerHAL calls this while it switches
 * away from a game and must not stall for a grace period. Module exit does.
 */
void feas_run_stop(void)
{
	if (!registered)
		return;
	unregister_trace_sched_switch(feas_sched_switch, NULL);
	registered = false;
}
