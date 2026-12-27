/*
 * Host test of hosted 0080's runs (osfmk/arm64/hosted/hosted_protect_ranges.h, as kernel/tests/host.sh takes it out of
 * kernel/patches/oneios-hosted/0080-shared-region-protect.patch): pmap_protect adds the changed pages of its range in
 * increasing address order, and flushes the runs, or the span [lo, hi) when `wide` is set. 20,000 random cases
 * (a fixed seed: the same cases each run) check that
 *   - every changed page is flushed (by a run, or by the span when wide), and the span is exactly min..max;
 *   - while not wide, the runs are exactly the changed pages: sorted, disjoint, not adjacent, at most 8;
 *   - in increasing order, wide is set exactly when the changed pages make more than 8 runs;
 *   - out of order (a range below the last run), the span is used and still covers everything.
 * Build: cc -std=c11 -I DIR_WITH_HEADER kernel/tests/protect-ranges.c (kernel/tests/host.sh does it).
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "hosted_protect_ranges.h"

#define PAGES 512u
#define PAGE  0x4000ull         /* the iPhone's 16 KiB pages, at a user address */
#define BASE  0x100000000ull
#define CASES 20000u

static unsigned failures;
#define CHECK(cond, ...) do { \
	if (!(cond)) { \
	        if (failures++ < 20) { fprintf(stderr, "protect-ranges: case %u: ", c); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } \
	} \
} while (0)

static uint64_t seed = 0x8ee381257f4a7c15ull;
static uint32_t
rnd(void)
{
	seed ^= seed << 13;
	seed ^= seed >> 7;
	seed ^= seed << 17;
	return (uint32_t)(seed >> 16);
}

static uint64_t va(unsigned page) { return BASE + page * PAGE; }

static bool
flushed(const struct hosted_protect_ranges *r, unsigned page)
{
	const uint64_t a = va(page);
	if (r->n == 0) {
		return false;
	}
	if (r->wide) {
		return a >= r->lo && a < r->hi;
	}
	for (unsigned k = 0; k < r->n; k++) {
		if (a >= r->run[k].lo && a < r->run[k].hi) {
			return true;
		}
	}
	return false;
}

int
main(void)
{
	unsigned c = 0, wide_cases = 0, run_cases = 0;
	/* The fixed cases first: merge of adjacent pages, a gap, out of order, a ninth run, an empty range. */
	{
		struct hosted_protect_ranges r = { 0 };
		hosted_protect_add(&r, va(1), va(3));
		hosted_protect_add(&r, va(3), va(5));
		hosted_protect_add(&r, va(10), va(12));
		hosted_protect_add(&r, va(11), va(11));         /* empty: nothing */
		CHECK(r.n == 2 && !r.wide && r.run[0].lo == va(1) && r.run[0].hi == va(5), "adjacent ranges are one run");
		CHECK(flushed(&r, 4) && !flushed(&r, 5) && flushed(&r, 11) && !flushed(&r, 12), "the gap is kept");
		hosted_protect_add(&r, va(0), va(1));
		CHECK(r.wide && r.lo == va(0) && r.hi == va(12), "out of order: the span");
		struct hosted_protect_ranges s = { 0 };
		for (unsigned k = 0; k < HOSTED_PROTECT_MAX_RUNS; k++) {
			hosted_protect_add(&s, va(2 * k), va(2 * k + 1));
		}
		CHECK(s.n == HOSTED_PROTECT_MAX_RUNS && !s.wide, "eight runs fit");
		hosted_protect_add(&s, va(100), va(101));
		CHECK(s.wide && s.lo == va(0) && s.hi == va(101), "a ninth run: the span");
		struct hosted_protect_ranges e = { 0 };
		hosted_protect_add(&e, va(7), va(7));
		CHECK(e.n == 0, "an empty range adds nothing");
	}
	for (c = 1; c <= CASES; c++) {
		struct hosted_protect_ranges r = { 0 };
		bool changed[PAGES] = { 0 };
		const unsigned span = 1 + rnd() % PAGES;
		const unsigned first = rnd() % (PAGES - span + 1);
		const unsigned density = 1 + rnd() % 40;        /* from nearly every page to a few */
		const bool shuffled = rnd() % 8 == 0;           /* a caller out of order */
		bool out_of_order = false;
		uint64_t min = UINT64_MAX, max = 0;
		unsigned pages[PAGES], count = 0;
		for (unsigned p = first; p < first + span; p++) {
			if (rnd() % density == 0) {
				pages[count++] = p;
			}
		}
		if (shuffled) {
			for (unsigned i = count; i > 1; i--) {
				const unsigned j = rnd() % i, t = pages[i - 1];
				pages[i - 1] = pages[j];
				pages[j] = t;
			}
		}
		for (unsigned i = 0; i < count; i++) {
			/* mostly one page (pmap_protect's own call), sometimes a few pages at once */
			const unsigned p = pages[i], len = rnd() % 16 == 0 ? 1 + rnd() % 4 : 1;
			const unsigned end = p + len < PAGES ? p + len : PAGES;
			const bool below = r.n != 0 && !r.wide && va(p) < r.run[r.n - 1].lo;
			hosted_protect_add(&r, va(p), va(end));
			CHECK(!below || r.wide, "a range below the last run was not taken as the span");
			out_of_order |= below;
			for (unsigned q = p; q < end; q++) {
				changed[q] = true;
			}
			min = va(p) < min ? va(p) : min;
			max = va(end) > max ? va(end) : max;
		}
		unsigned truth_runs = 0;
		for (unsigned p = 0; p < PAGES; p++) {
			truth_runs += changed[p] && (p == 0 || !changed[p - 1]);
			CHECK(!changed[p] || flushed(&r, p), "changed page %u not flushed (wide %d, n %u)", p, r.wide, r.n);
			if (!r.wide) {
				CHECK(changed[p] == flushed(&r, p), "page %u: changed %d, flushed %d", p, changed[p], flushed(&r, p));
			}
		}
		CHECK((r.n == 0) == (truth_runs == 0), "n %u with %u runs", r.n, truth_runs);
		if (r.n != 0) {
			CHECK(r.lo == min && r.hi == max, "span %llx-%llx, expected %llx-%llx", (unsigned long long)r.lo,
			    (unsigned long long)r.hi, (unsigned long long)min, (unsigned long long)max);
		}
		CHECK(r.n <= HOSTED_PROTECT_MAX_RUNS, "n %u", r.n);
		if (!r.wide) {
			CHECK(r.n == truth_runs, "%u runs kept, %u made", r.n, truth_runs);
			for (unsigned k = 0; k < r.n; k++) {
				CHECK(r.run[k].lo < r.run[k].hi, "run %u empty", k);
				CHECK(k == 0 || r.run[k].lo > r.run[k - 1].hi, "runs %u and %u touch or overlap", k - 1, k);
			}
			CHECK(!out_of_order, "a range below the last run was taken as a run");
			run_cases++;
		} else {
			wide_cases++;
		}
		if (!shuffled) {
			CHECK(r.wide == (truth_runs > HOSTED_PROTECT_MAX_RUNS), "in order: wide %d with %u runs", r.wide, truth_runs);
		}
	}
	if (failures != 0) {
		fprintf(stderr, "protect-ranges: %u failures\n", failures);
		return 1;
	}
	printf("protect-ranges: %u random cases (%u as runs, %u as the span)\n", CASES, run_cases, wide_cases);
	return run_cases != 0 && wide_cases != 0 ? 0 : 1;
}
