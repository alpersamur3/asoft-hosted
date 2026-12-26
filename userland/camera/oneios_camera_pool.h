/*
 * SPDX-License-Identifier: MIT
 *
 * Frame buffer pool lifecycle and monotonic timestamp helpers for OneiOSCaptureDevice (plain C, host-testable).
 */
#ifndef ONEIOS_CAMERA_POOL_H
#define ONEIOS_CAMERA_POOL_H

#include <stdbool.h>
#include <stdint.h>

#define OCP_HELD      3
#define OCP_MAX_TRIES 8

struct ocp_ops {
	void *(*create)(void *ctx);
	bool (*is_in_use)(void *ctx, void *buf);
	void (*release)(void *ctx, void *buf);
};

struct ocp_held {
	void *slots[OCP_HELD];
	unsigned next;
};

/*
 * Acquires a buffer from the pool that is not currently in use by a consumer (e.g. IOSurfaceIsInUse).
 * Any in-use buffers returned by create() are kept aside during retries so the pool does not hand the
 * same buffer straight back, and released before returning. When create() returns NULL, at most idle
 * (not-in-use) held slots are released to free a pool buffer; in-use held buffers are never evicted.
 * Returns NULL if no idle buffer is available.
 */
void *ocp_acquire(struct ocp_held *held, const struct ocp_ops *ops, void *ctx, unsigned max_tries, unsigned *skipped_in_use);

/* Retains `buf` in `held`, displacing an empty or idle slot first (falling back to the oldest slot). */
void ocp_hold(struct ocp_held *held, const struct ocp_ops *ops, void *ctx, void *buf);

/* Releases all held buffers and resets the ring cursor. */
void ocp_release_all(struct ocp_held *held, const struct ocp_ops *ops, void *ctx);

/* Returns a strictly increasing host-time timestamp (falls back to `now_time` when `raw_time` is 0). */
uint64_t ocp_next_pts(uint64_t raw_time, uint64_t now_time, uint64_t *last_pts);

#endif
