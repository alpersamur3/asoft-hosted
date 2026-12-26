/*
 * SPDX-License-Identifier: MIT
 *
 * Frame buffer pool lifecycle and monotonic timestamp helpers for OneiOSCaptureDevice (plain C, host-testable).
 */
#include "oneios_camera_pool.h"
#include <stddef.h>

static bool
release_one_idle(struct ocp_held *held, const struct ocp_ops *ops, void *ctx)
{
	if (held == NULL) {
		return false;
	}
	for (unsigned i = 0; i < OCP_HELD; i++) {
		unsigned idx = (held->next + i) % OCP_HELD;
		void *slot = held->slots[idx];

		if (slot != NULL && !ops->is_in_use(ctx, slot)) {
			held->slots[idx] = NULL;
			ops->release(ctx, slot);
			return true;
		}
	}
	return false;
}

void *
ocp_acquire(struct ocp_held *held, const struct ocp_ops *ops, void *ctx, unsigned max_tries, unsigned *skipped_in_use)
{
	void *busy[OCP_MAX_TRIES];
	unsigned nbusy = 0, tries;
	void *got = NULL;

	if (ops == NULL || ops->create == NULL || ops->is_in_use == NULL || ops->release == NULL) {
		return NULL;
	}
	tries = max_tries == 0 ? 1 : max_tries > OCP_MAX_TRIES ? OCP_MAX_TRIES : max_tries;
	for (unsigned attempt = 0; attempt < tries; attempt++) {
		void *buf = ops->create(ctx);

		while (buf == NULL && release_one_idle(held, ops, ctx)) {
			buf = ops->create(ctx);
		}
		if (buf == NULL) {
			break;
		}
		if (!ops->is_in_use(ctx, buf)) {
			got = buf;
			break;
		}
		if (skipped_in_use != NULL) {
			(*skipped_in_use)++;
		}
		busy[nbusy++] = buf;
	}
	for (unsigned i = 0; i < nbusy; i++) {
		ops->release(ctx, busy[i]);
	}
	return got;
}

void
ocp_hold(struct ocp_held *held, const struct ocp_ops *ops, void *ctx, void *buf)
{
	unsigned target;

	if (buf == NULL) {
		return;
	}
	if (held == NULL || ops == NULL || ops->release == NULL) {
		if (ops != NULL && ops->release != NULL) {
			ops->release(ctx, buf);
		}
		return;
	}
	/* Prefer an empty slot, then an idle (not-in-use) slot, else the oldest slot. */
	for (unsigned i = 0; i < OCP_HELD; i++) {
		unsigned idx = (held->next + i) % OCP_HELD;

		if (held->slots[idx] == NULL) {
			held->slots[idx] = buf;
			held->next = (idx + 1) % OCP_HELD;
			return;
		}
	}
	target = held->next % OCP_HELD;
	if (ops->is_in_use != NULL) {
		for (unsigned i = 0; i < OCP_HELD; i++) {
			unsigned idx = (held->next + i) % OCP_HELD;

			if (!ops->is_in_use(ctx, held->slots[idx])) {
				target = idx;
				break;
			}
		}
	}
	ops->release(ctx, held->slots[target]);
	held->slots[target] = buf;
	held->next = (target + 1) % OCP_HELD;
}

void
ocp_release_all(struct ocp_held *held, const struct ocp_ops *ops, void *ctx)
{
	if (held == NULL) {
		return;
	}
	for (unsigned i = 0; i < OCP_HELD; i++) {
		if (held->slots[i] != NULL) {
			if (ops != NULL && ops->release != NULL) {
				ops->release(ctx, held->slots[i]);
			}
			held->slots[i] = NULL;
		}
	}
	held->next = 0;
}

uint64_t
ocp_next_pts(uint64_t raw_time, uint64_t now_time, uint64_t *last_pts)
{
	uint64_t t = raw_time != 0 ? raw_time : now_time;

	if (last_pts != NULL) {
		if (*last_pts != 0 && t <= *last_pts) {
			t = *last_pts + 1;
		}
		*last_pts = t;
	}
	return t;
}
