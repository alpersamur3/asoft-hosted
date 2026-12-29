// SPDX-License-Identifier: MIT
// view-bench=SECONDS: a measuring probe for what one mmap of a piece of the guest's RAM memfd costs (viewbench.c).
#ifndef XNUHOST_VIEWBENCH_H
#define XNUHOST_VIEWBENCH_H
#include <stddef.h>
#include <stdint.h>

// One round (three variants of 4096 x 16 KiB mappings: the RAM memfd, a private memfd, anonymous memory) as the one log line, written to
// line (cap bytes). priv_fd is the private memfd (256 MiB, sparse); round picks which variant goes first. Returns the number of failed mmaps,
// or -1 when the span could not be reserved (line then holds the "no span" text). Nothing in any mapping is ever touched.
int xh_viewbench_round(int ram_fd, uint64_t ram_size, int priv_fd, unsigned round, char *line, size_t cap);
// The private memfd of the probe: 256 MiB, never written. -1 on failure.
int xh_viewbench_memfd(void);
// A detached thread "xnuhost-vbench": the first round after secs seconds, then one every secs. No-op for secs == 0.
void xh_viewbench_start(int ram_fd, uint64_t ram_size, unsigned secs);
#endif
