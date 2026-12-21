// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 zclkkk
 */

#include "feas.h"
#include <linux/arch_topology.h>
#include <linux/sched/walt.h>
#include <trace/events/feas.h>

/* Accept an OPP as equally fast if it is at most 2% short */
#define FEAS_PARITY_PCT		98U

static int cmp_u32_asc(const void *a, const void *b)
{
	u32 va = *(const u32 *)a;
	u32 vb = *(const u32 *)b;

	if (va < vb)
		return -1;
	if (va > vb)
		return 1;
	return 0;
}

/* Lowest OPP of @cl that keeps up with @ref running at @ref_khz */
static u32 feas_parity_khz(const struct feas_cluster *cl,
			   const struct feas_cluster *ref, u32 ref_khz)
{
	u64 want = (u64)ref_khz * ref->cap_mult * FEAS_PARITY_PCT;
	int i;

	for (i = 0; i < cl->nr_freqs - 1; i++) {
		if ((u64)cl->freqs[i] * cl->cap_mult * 100U >= want)
			break;
	}
	return cl->freqs[i];
}

static struct feas_level *feas_add_level_locked(void)
{
	struct feas_level *lvl = &feas_ctx.levels[feas_ctx.nr_levels++];
	int c;

	for (c = 0; c < FEAS_MAX_CLUSTERS; c++)
		lvl->max_khz[c] = UINT_MAX;
	return lvl;
}

/* Little comes first. Without a separate Prime, Big is the fastest cluster */
static int feas_big_idx(void)
{
	return min(1, feas_ctx.nr_clusters - 1);
}

/*
 * Level 0 is uncapped. The next levels take the steep top off Prime alone, in
 * steps of two OPPs, until it is no faster than an uncapped Big. From there
 * Big steps down one OPP at a time and Prime follows at equal capacity, so
 * neither cluster is ever the slower place for the heaviest thread. Little is
 * never capped: its cost per unit of work is nearly flat. The table covers all
 * OPPs of Big; feas_update_bounds_locked() decides how much of it is used.
 */
static void feas_build_levels_locked(void)
{
	int n = feas_ctx.nr_clusters;
	int big_idx = feas_big_idx();
	struct feas_cluster *big = &feas_ctx.clusters[big_idx];
	u32 big_top = big->freqs[big->nr_freqs - 1];
	int c, i;

	feas_ctx.nr_levels = 0;
	feas_add_level_locked();

	if (big_idx + 1 < n) {
		struct feas_cluster *prm = &feas_ctx.clusters[n - 1];
		u32 parity = feas_parity_khz(prm, big, big_top);

		for (i = prm->nr_freqs - 3;
		     i >= 0 && prm->freqs[i] >= parity &&
		     feas_ctx.nr_levels < FEAS_MAX_LEVELS; i -= 2)
			feas_add_level_locked()->max_khz[n - 1] = prm->freqs[i];
	}

	for (i = big->nr_freqs - 2;
	     i >= 0 && feas_ctx.nr_levels < FEAS_MAX_LEVELS; i--) {
		struct feas_level *lvl = feas_add_level_locked();

		lvl->max_khz[big_idx] = big->freqs[i];
		for (c = big_idx + 1; c < n; c++)
			lvl->max_khz[c] = feas_parity_khz(&feas_ctx.clusters[c],
							  big, big->freqs[i]);
	}

	/* A rescue lifts Big to 3/4 of its OPPs and Prime to the same speed */
	big->rescue_min_khz = big->freqs[(big->nr_freqs * 3) / 4];
	for (c = big_idx + 1; c < n; c++)
		feas_ctx.clusters[c].rescue_min_khz =
			feas_parity_khz(&feas_ctx.clusters[c], big,
					big->rescue_min_khz);
}

/* Ceilings never rise from one level to the next */
static int feas_deepest_level_locked(int cluster, u32 min_khz)
{
	int i;

	for (i = 1; i < feas_ctx.nr_levels; i++) {
		if (feas_ctx.levels[i].max_khz[cluster] < min_khz)
			break;
	}
	return i - 1;
}

/*
 * The bounds are frequencies, as level numbers mean something else on every
 * SoC. Look up the levels they stand for whenever they or the table change.
 */
void feas_update_bounds_locked(void)
{
	if (!feas_ctx.clusters_ready)
		return;

	feas_ctx.deepest_level =
		feas_deepest_level_locked(feas_big_idx(), feas_ctx.big_min_khz);
	feas_ctx.touch_level =
		min(feas_deepest_level_locked(feas_ctx.nr_clusters - 1,
					      feas_ctx.touch_prime_min_khz),
		    feas_ctx.deepest_level);
}

void feas_destroy_clusters_locked(void)
{
	int i;

	for (i = 0; i < feas_ctx.nr_clusters; i++) {
		struct feas_cluster *cl = &feas_ctx.clusters[i];

		walt_set_frame_freq_limits(&cl->cpus, 0, UINT_MAX);
		kfree(cl->freqs);
		cl->freqs = NULL;
		cpufreq_cpu_put(cl->policy);
		cl->policy = NULL;
	}
	feas_ctx.nr_clusters = 0;
	feas_ctx.clusters_ready = false;
}

int feas_init_clusters_locked(void)
{
	cpumask_t visited;
	unsigned long flags;
	int cpu, i, ret = -ENOMEM;

	if (feas_ctx.clusters_ready)
		return 0;

	cpumask_clear(&visited);
	feas_ctx.nr_clusters = 0;

	for_each_possible_cpu(cpu) {
		struct cpufreq_policy *policy;
		struct cpufreq_frequency_table *pos;
		struct feas_cluster *cl;
		u32 *freqs;
		int count = 0, unique = 0;

		if (cpumask_test_cpu(cpu, &visited))
			continue;
		if (cpu >= FEAS_MAX_CPUS ||
		    feas_ctx.nr_clusters >= FEAS_MAX_CLUSTERS)
			break;

		policy = cpufreq_cpu_get(cpu);
		if (!policy) {
			ret = -EAGAIN;
			goto err_cleanup;
		}

		cpumask_or(&visited, &visited, policy->related_cpus);

		if (policy->freq_table) {
			cpufreq_for_each_valid_entry(pos, policy->freq_table)
				count++;
		}
		if (!count) {
			cpufreq_cpu_put(policy);
			ret = -ENODEV;
			goto err_cleanup;
		}

		freqs = kcalloc(count, sizeof(u32), GFP_KERNEL);
		if (!freqs) {
			ret = -ENOMEM;
			cpufreq_cpu_put(policy);
			goto err_cleanup;
		}

		i = 0;
		cpufreq_for_each_valid_entry(pos, policy->freq_table)
			freqs[i++] = pos->frequency;

		sort(freqs, count, sizeof(u32), cmp_u32_asc, NULL);
		for (i = 0; i < count; i++) {
			if (unique == 0 || freqs[i] != freqs[unique - 1])
				freqs[unique++] = freqs[i];
		}

		cl = &feas_ctx.clusters[feas_ctx.nr_clusters];
		memset(cl, 0, sizeof(*cl));
		cl->policy = policy;
		cpumask_copy(&cl->cpus, policy->related_cpus);
		cl->first_cpu = cpumask_first(&cl->cpus);
		cl->freqs = freqs;
		cl->nr_freqs = unique;
		cl->cap_mult = (u32)div_u64((u64)arch_scale_cpu_capacity(cpu) << 20,
					    freqs[unique - 1]);
		cl->applied_max_khz = UINT_MAX;

		for_each_cpu(i, &cl->cpus) {
			if (i < FEAS_MAX_CPUS)
				feas_ctx.cpu_cluster[i] = feas_ctx.nr_clusters;
		}
		feas_ctx.nr_clusters++;
	}

	if (feas_ctx.nr_clusters == 0)
		return -ENODEV;

	feas_build_levels_locked();
	spin_lock_irqsave(&feas_ctx.lock, flags);
	feas_ctx.clusters_ready = true;
	feas_update_bounds_locked();
	spin_unlock_irqrestore(&feas_ctx.lock, flags);

	pr_info("initialized %d clusters, %d levels\n",
		feas_ctx.nr_clusters, feas_ctx.nr_levels);
	return 0;

err_cleanup:
	feas_destroy_clusters_locked();
	return ret;
}

void feas_calc_eff_limits_locked(u64 now_ns, int *out_cap_level,
				 bool *out_rescue_on, bool *out_touch_on,
				 bool *out_released)
{
	bool released = !feas_is_tracking_locked();
	int level = clamp(feas_ctx.cur_level, 0, feas_ctx.deepest_level);
	bool rescue_on = !released && now_ns < feas_ctx.rescue_boost_until_ns;
	bool touch_on = !released && now_ns < feas_ctx.touch_boost_until_ns;

	if (rescue_on) {
		level = 0;
	} else if (touch_on) {
		int t_ceil = feas_eff_touch_ceiling_locked();

		if (level > t_ceil)
			level = t_ceil;
	}

	*out_cap_level = released ? 0 : level;
	*out_rescue_on = rescue_on;
	*out_touch_on = touch_on;
	*out_released = released;
}

/*
 * Push the current decision into the governor. This is synchronous: the new
 * frequency has been requested by the time it returns, from the queueing
 * thread as well as from hrtimer context.
 */
void feas_apply_limits_locked(u64 now_ns)
{
	bool rescue_on, touch_on, released, changed = false;
	int level, c;

	if (feas_has_stale_fences_locked())
		schedule_work(&feas_ctx.fence_work);

	feas_calc_eff_limits_locked(now_ns, &level, &rescue_on, &touch_on,
				    &released);

	for (c = 0; c < feas_ctx.nr_clusters; c++) {
		struct feas_cluster *cl = &feas_ctx.clusters[c];
		u32 max_khz = feas_ctx.levels[level].max_khz[c];
		u32 min_khz = rescue_on ? cl->rescue_min_khz : 0;

		if (cl->applied_max_khz == max_khz &&
		    cl->applied_min_khz == min_khz)
			continue;
		walt_set_frame_freq_limits(&cl->cpus, min_khz, max_khz);
		cl->applied_max_khz = max_khz;
		cl->applied_min_khz = min_khz;
		changed = true;
	}

	if (changed) {
		feas_ctx.stat_updates++;
		trace_feas_limits(released ? -1 : level, rescue_on, touch_on);
	}
}
