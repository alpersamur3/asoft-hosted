// SPDX-License-Identifier: MIT
// One fault, one host map of up to one VM page (asoft-fill-16k). The hosted pmap keeps XNU's page tables with 4 KiB entries; when XNU's
// memory manager uses 16 KiB pages, a VM page is four entries in a row whose frames are in a row too. A fault on any of the four may then
// map all of them with one task_map. This is the rule for how far it may go. Freestanding: the hosted kernel (hosted_pmap.h) and the
// test kernel (tests/testkernel_p16k.h) compile the same text.
//
// The run is the longest stretch of entries around the fault, inside the `span`-aligned window, where every entry
//   - allows access right now (the walk returns prot 0 for an invalid entry and for one that waits for its reference fault),
//   - has exactly the faulting entry's protection, and
//   - names the frame that follows its neighbour's.
// So an entry with another protection, a frame of its own (a copied part) or no right at all ends the run and is left to its own
// fault. A TLB may hold any entry the tables allow, so mapping more than the page that faulted needs no new flush rule, as long as the
// caller holds what a flush of any of these entries waits for (the pmap's TLB word), and the flush covers every entry that changed.
#ifndef XH_FILL_RUN_H
#define XH_FILL_RUN_H
#include <stdint.h>

#define XH_FILL_PAGE 4096ull

typedef struct { uint64_t pa; uint32_t prot; } xh_fill_entry;
typedef struct { uint64_t va, pa, size; uint32_t prot; } xh_fill_range;

// `walk(ctx, va)` gives the entry of one 4 KiB page. `end`: nothing at or above it may be mapped (the stub's region). Returns the range to
// map, size 0 when the faulting entry does not allow `access`. span 4096 (or less, or not a power of two) = the faulting page alone.
static inline __attribute__((always_inline)) xh_fill_range
xh_fill_run(xh_fill_entry (*walk)(void *ctx, uint64_t va), void *ctx, uint64_t va, uint32_t access, uint64_t span, uint64_t end)
{
	xh_fill_range r = { 0, 0, 0, 0 };

	va &= ~(XH_FILL_PAGE - 1);
	if (va >= end) {
		return r;
	}
	const xh_fill_entry at = walk(ctx, va);
	if (at.prot == 0 || (access & ~at.prot)) {
		return r;
	}
	r.va = va;
	r.pa = at.pa;
	r.size = XH_FILL_PAGE;
	r.prot = at.prot;
	if (span <= XH_FILL_PAGE || (span & (span - 1)) != 0) {
		return r;
	}
	const uint64_t base = va & ~(span - 1);
	while (r.va > base) {
		const xh_fill_entry e = walk(ctx, r.va - XH_FILL_PAGE);
		if (e.prot != at.prot || e.pa + XH_FILL_PAGE != r.pa) {
			break;
		}
		r.va -= XH_FILL_PAGE;
		r.pa -= XH_FILL_PAGE;
		r.size += XH_FILL_PAGE;
	}
	while (r.va + r.size < base + span && r.va + r.size < end) {
		const xh_fill_entry e = walk(ctx, r.va + r.size);
		if (e.prot != at.prot || e.pa != r.pa + r.size) {
			break;
		}
		r.size += XH_FILL_PAGE;
	}
	return r;
}
#endif
