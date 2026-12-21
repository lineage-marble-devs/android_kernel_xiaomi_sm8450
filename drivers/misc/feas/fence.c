// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 zclkkk
 */

#include "feas.h"

/* Must be called in process context outside feas_ctx.lock */
void feas_reap_done_fences(void)
{
	struct dma_fence *to_put[FEAS_FENCE_SLOTS];
	int n_put = 0;
	unsigned long flags;
	int i;

	spin_lock_irqsave(&feas_ctx.lock, flags);
	for (i = 0; i < FEAS_FENCE_SLOTS; i++) {
		struct feas_fence_slot *slot = &feas_ctx.fence_slots[i];

		if (slot->state == FEAS_SLOT_DONE) {
			to_put[n_put++] = slot->fence;
			slot->fence = NULL;
			slot->state = FEAS_SLOT_FREE;
		}
	}
	spin_unlock_irqrestore(&feas_ctx.lock, flags);

	for (i = 0; i < n_put; i++) {
		if (to_put[i])
			dma_fence_put(to_put[i]);
	}
}

bool feas_has_stale_fences_locked(void)
{
	int i;

	for (i = 0; i < FEAS_FENCE_SLOTS; i++) {
		const struct feas_fence_slot *slot = &feas_ctx.fence_slots[i];

		if ((slot->state == FEAS_SLOT_PENDING ||
		     slot->state == FEAS_SLOT_DONE) &&
		    slot->session_gen != feas_ctx.session_gen)
			return true;
	}
	return false;
}

static void feas_fence_cb(struct dma_fence *fence, struct dma_fence_cb *cb)
{
	struct feas_fence_slot *slot =
		container_of(cb, struct feas_fence_slot, cb);
	u64 done_ns = ktime_get_ns();
	unsigned long flags;

	spin_lock_irqsave(&feas_ctx.lock, flags);
	if (slot->session_gen == feas_ctx.session_gen) {
		if (slot->fence_seq > feas_ctx.last_done_fence_seq) {
			u64 start_ns = max(slot->queue_ns,
					   feas_ctx.last_gpu_done_ns);
			u64 tail_ns = (done_ns > start_ns) ?
				      (done_ns - start_ns) : 0;

			if (done_ns > feas_ctx.last_gpu_done_ns)
				feas_ctx.last_gpu_done_ns = done_ns;
			feas_ctx.last_gpu_tail_ns = tail_ns;
			feas_ctx.last_done_fence_seq = slot->fence_seq;
		}
		if (feas_ctx.latest_fence_seq == slot->fence_seq)
			feas_ctx.latest_fence_pending = false;
	}
	if (slot->state != FEAS_SLOT_CANCELING)
		slot->state = FEAS_SLOT_DONE;
	spin_unlock_irqrestore(&feas_ctx.lock, flags);
}

static void feas_clear_pending_seq(u64 session_gen, u64 fence_seq)
{
	unsigned long flags;

	spin_lock_irqsave(&feas_ctx.lock, flags);
	if (feas_ctx.session_gen == session_gen &&
	    feas_ctx.latest_fence_seq == fence_seq)
		feas_ctx.latest_fence_pending = false;
	spin_unlock_irqrestore(&feas_ctx.lock, flags);
}

void feas_track_fence(int fence_fd, u64 now_ns, u64 session_gen,
			     u64 fence_seq)
{
	struct dma_fence *fence;
	struct feas_fence_slot *chosen = NULL;
	unsigned long flags;
	int i, ret;

	if (fence_fd < 0)
		return;

	fence = sync_file_get_fence(fence_fd);
	if (!fence) {
		feas_clear_pending_seq(session_gen, fence_seq);
		return;
	}

	/* Safe outside feas_ctx.lock in process context */
	if (dma_fence_is_signaled(fence)) {
		spin_lock_irqsave(&feas_ctx.lock, flags);
		if (feas_ctx.session_gen == session_gen) {
			if (fence_seq > feas_ctx.last_done_fence_seq) {
				if (now_ns > feas_ctx.last_gpu_done_ns)
					feas_ctx.last_gpu_done_ns = now_ns;
				feas_ctx.last_gpu_tail_ns = 0;
				feas_ctx.last_done_fence_seq = fence_seq;
			}
			if (feas_ctx.latest_fence_seq == fence_seq)
				feas_ctx.latest_fence_pending = false;
		}
		spin_unlock_irqrestore(&feas_ctx.lock, flags);

		dma_fence_put(fence);
		return;
	}

	spin_lock_irqsave(&feas_ctx.lock, flags);
	if (feas_ctx.session_gen == session_gen) {
		for (i = 0; i < FEAS_FENCE_SLOTS; i++) {
			if (feas_ctx.fence_slots[i].state == FEAS_SLOT_FREE) {
				chosen = &feas_ctx.fence_slots[i];
				chosen->state = FEAS_SLOT_REGISTERING;
				chosen->queue_ns = now_ns;
				chosen->session_gen = session_gen;
				chosen->fence_seq = fence_seq;
				chosen->fence = dma_fence_get(fence);
				break;
			}
		}
		if (!chosen && feas_ctx.latest_fence_seq == fence_seq)
			feas_ctx.latest_fence_pending = false;
	}
	spin_unlock_irqrestore(&feas_ctx.lock, flags);

	if (!chosen) {
		dma_fence_put(fence);
		return;
	}

	ret = dma_fence_add_callback(fence, &chosen->cb, feas_fence_cb);
	if (ret) {
		/* Already signaled between the initial check and registration. */
		feas_fence_cb(fence, &chosen->cb);
	} else {
		spin_lock_irqsave(&feas_ctx.lock, flags);
		/* A synchronous completion may have freed and recycled the slot. */
		if (chosen->state == FEAS_SLOT_REGISTERING &&
		    chosen->session_gen == session_gen && chosen->fence_seq == fence_seq) {
			chosen->state = FEAS_SLOT_PENDING;
			if (session_gen != feas_ctx.session_gen)
				feas_apply_limits_locked(ktime_get_ns());
		}
		spin_unlock_irqrestore(&feas_ctx.lock, flags);
	}
	dma_fence_put(fence);
}

/*
 * Called from fence_work, or after it has stopped at unload. Reserve the slot
 * while dropping our lock to avoid fence lock inversion.
 */
void feas_cancel_fences(bool all)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&feas_ctx.lock, flags);
	for (i = 0; i < FEAS_FENCE_SLOTS; i++) {
		struct feas_fence_slot *slot = &feas_ctx.fence_slots[i];
		struct dma_fence *f;

		if (!all && slot->session_gen == feas_ctx.session_gen)
			continue;
		if (slot->state != FEAS_SLOT_PENDING && slot->state != FEAS_SLOT_DONE)
			continue;
		f = slot->fence;
		slot->state = FEAS_SLOT_CANCELING;
		spin_unlock_irqrestore(&feas_ctx.lock, flags);

		dma_fence_remove_callback(f, &slot->cb);
		dma_fence_put(f);

		spin_lock_irqsave(&feas_ctx.lock, flags);
		slot->fence = NULL;
		slot->state = FEAS_SLOT_FREE;
	}
	spin_unlock_irqrestore(&feas_ctx.lock, flags);
}
