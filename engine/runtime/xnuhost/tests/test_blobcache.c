// SPDX-License-Identifier: MIT
// The kept-object logic of drm2kgsl's blob cache (drm2kgsl/oneios_blobcache.h) with no KGSL: the key, the LRU, the budgets, the punch
// drops, the generation check of a blob that lived through a punch, the ring of freed keys, the owner's end, and two threads.
#include "../drm2kgsl/oneios_blobcache.h"
#include <stdio.h>

static unsigned checks, failed;
#define CHECK(x) do { checks++; if (!(x)) { failed++; printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

static unsigned released[4096];      // object ids freed through the callback, in order
static unsigned nreleased;
static int released_fd[4096];
static pthread_mutex_t released_lock = PTHREAD_MUTEX_INITIALIZER;
static void release(int fd, uint32_t id)
{
  pthread_mutex_lock(&released_lock);
  if (nreleased < 4096) { released[nreleased] = id; released_fd[nreleased++] = fd; }
  pthread_mutex_unlock(&released_lock);
}
static bool was_released(unsigned id) { for (unsigned i = 0; i < nreleased; i++) if (released[i] == id) return true; return false; }

#define PG 4096ull
static struct bc_run R(uint64_t page, uint64_t pages) { return (struct bc_run){ page * PG, pages * PG }; }

// A blob freed and kept: owner `o`, runs, id.
static bool keep(struct bc *b, uint64_t o, uint32_t flags, const struct bc_run *runs, uint32_t n, uint32_t id, uint64_t iova, uint64_t gen)
{
  struct bc_entry *doomed = NULL;
  bool k = bc_release(b, o, 7, flags, runs, n, id, iova, gen, true, &doomed);
  bc_reap(b, doomed, true, release);
  return k;
}
static bool take(struct bc *b, uint64_t o, uint32_t flags, const struct bc_run *runs, uint32_t n, uint64_t iova, uint32_t *id, bool *same)
{
  return bc_take(b, o, flags, runs, n, iova, id, same);
}

static void key_and_hits(void)
{
  struct bc b;
  bc_init(&b, 100, 0);
  struct bc_run a[3] = { R(10, 2), R(40, 1), R(7, 4) };
  uint32_t id = 0;
  bool same = false;
  CHECK(!take(&b, 1, 5, a, 3, 0x1000, &id, &same) && !same);          // nothing kept yet: a miss
  CHECK(keep(&b, 1, 5, a, 3, 21, 0x1000, bc_gen(&b)));
  struct bc_stats s = bc_stats_get(&b);
  CHECK(s.kept == 1 && s.gauge_entries == 1 && s.gauge_runs == 3 && s.gauge_bytes == 7 * PG);
  // every part of the key matters
  struct bc_run swapped[3] = { R(40, 1), R(10, 2), R(7, 4) }, longer[3] = { R(10, 2), R(40, 1), R(7, 5) }, shifted[3] = { R(10, 2), R(40, 1), R(8, 4) };
  struct bc_run split[4] = { R(10, 2), R(40, 1), R(7, 2), R(9, 2) };
  CHECK(!take(&b, 1, 5, swapped, 3, 0, &id, &same) && !take(&b, 1, 5, longer, 3, 0, &id, &same) && !take(&b, 1, 5, shifted, 3, 0, &id, &same));
  CHECK(!take(&b, 1, 5, split, 4, 0, &id, &same));
  CHECK(!take(&b, 2, 5, a, 3, 0, &id, &same));                          // another context: its fd owns the object
  CHECK(!take(&b, 1, 6, a, 3, 0, &id, &same));                          // other import flags
  CHECK(!take(&b, 1, 5, a, 2, 0, &id, &same));
  s = bc_stats_get(&b);
  CHECK(s.hits == 0 && s.gauge_entries == 1);
  // the exact key, at another GPU address
  CHECK(take(&b, 1, 5, a, 3, 0x9000, &id, &same) && id == 21 && same);
  s = bc_stats_get(&b);
  CHECK(s.hits == 1 && s.hit_runs == 3 && s.iova_moved == 1 && s.gauge_entries == 0 && s.gauge_runs == 0 && s.gauge_bytes == 0);
  CHECK(!take(&b, 1, 5, a, 3, 0x1000, &id, &same));                     // handed out once
  // the same iova is no move
  CHECK(keep(&b, 1, 5, a, 3, 22, 0x1000, bc_gen(&b)) && take(&b, 1, 5, a, 3, 0x1000, &id, &same) && id == 22 && bc_stats_get(&b).iova_moved == 1);
  // two blobs of one key: both come back (oldest first is no promise, both are)
  CHECK(keep(&b, 1, 5, a, 3, 31, 0, bc_gen(&b)) && keep(&b, 1, 5, a, 3, 32, 0, bc_gen(&b)));
  CHECK(take(&b, 1, 5, a, 3, 0, &id, &same) && take(&b, 1, 5, a, 3, 0, &id, &same) && !take(&b, 1, 5, a, 3, 0, &id, &same));
  CHECK(nreleased == 0);
  bc_destroy(&b);
}

static void budget_and_lru(void)
{
  struct bc b;
  nreleased = 0;
  bc_init(&b, 10, 0);
  struct bc_run one[4][2] = { { R(1, 1), R(3, 1) }, { R(11, 1), R(13, 1) }, { R(21, 1), R(23, 1) }, { R(31, 1), R(33, 1) } };
  uint32_t id;
  bool same;
  for (unsigned i = 0; i < 4; i++) CHECK(keep(&b, 1, 0, one[i], 2, 100 + i, 0, 0));
  CHECK(bc_stats_get(&b).gauge_runs == 8 && nreleased == 0);
  // the fifth makes 10 runs: still inside; a hit refreshes nothing (it leaves), the next keep pushes the oldest out
  struct bc_run five[2] = { R(41, 1), R(43, 1) }, six[2] = { R(51, 1), R(53, 1) };
  CHECK(keep(&b, 1, 0, five, 2, 104, 0, 0) && nreleased == 0 && bc_stats_get(&b).gauge_runs == 10);
  CHECK(keep(&b, 1, 0, six, 2, 105, 0, 0));
  struct bc_stats s = bc_stats_get(&b);
  CHECK(nreleased == 1 && released[0] == 100 && released_fd[0] == 7 && s.evicted == 1 && s.gauge_runs == 10 && s.gauge_entries == 5);   // the oldest, through its fd
  CHECK(!take(&b, 1, 0, one[0], 2, 0, &id, &same) && take(&b, 1, 0, one[1], 2, 0, &id, &same) && id == 101);
  // a blob with more runs than the whole budget is not kept, and does not push anything out
  struct bc_run big[11];
  for (unsigned i = 0; i < 11; i++) big[i] = R(100 + 2 * i, 1);
  unsigned before = nreleased;
  CHECK(!keep(&b, 1, 0, big, 11, 200, 0, 0) && nreleased == before && bc_stats_get(&b).refused == 1 && bc_stats_get(&b).gauge_entries == 4);
  // a blob of 9 runs pushes out as many as it needs, oldest first
  struct bc_run nine[9];
  for (unsigned i = 0; i < 9; i++) nine[i] = R(300 + 2 * i, 1);
  CHECK(keep(&b, 1, 0, nine, 9, 209, 0, 0));
  s = bc_stats_get(&b);
  CHECK(s.gauge_runs == 9 && s.gauge_entries == 1 && was_released(102) && was_released(103) && was_released(104) && was_released(105) && s.evicted == 5);
  bc_destroy(&b);

  // the byte limit: 8 pages
  nreleased = 0;
  bc_init(&b, 1000, 8 * PG);
  struct bc_run p3a[1] = { R(1, 3) }, p3b[1] = { R(10, 3) }, p3c[1] = { R(20, 3) }, p9[1] = { R(40, 9) };
  CHECK(keep(&b, 1, 0, p3a, 1, 1, 0, 0) && keep(&b, 1, 0, p3b, 1, 2, 0, 0) && bc_stats_get(&b).gauge_bytes == 6 * PG);
  CHECK(keep(&b, 1, 0, p3c, 1, 3, 0, 0) && nreleased == 1 && released[0] == 1 && bc_stats_get(&b).gauge_bytes == 6 * PG);
  CHECK(!keep(&b, 1, 0, p9, 1, 4, 0, 0) && bc_stats_get(&b).refused == 1 && bc_stats_get(&b).gauge_entries == 2);
  bc_destroy(&b);
}

static void punches(void)
{
  struct bc b;
  nreleased = 0;
  bc_init(&b, 1000, 0);
  struct bc_run x[2] = { R(10, 2), R(50, 2) }, y[2] = { R(100, 1), R(200, 1) }, z[1] = { R(300, 1) };
  CHECK(keep(&b, 1, 0, x, 2, 1, 0, 0) && keep(&b, 1, 0, y, 2, 2, 0, 0) && keep(&b, 2, 0, z, 1, 3, 0, 0));
  struct bc_entry *doomed = NULL;
  // between the runs of x, inside its span: no page of x, so it stays
  bc_punch(&b, 20 * PG, 10 * PG, &doomed);
  CHECK(!doomed && bc_stats_get(&b).gauge_entries == 3);
  // the last page of a run, one page
  bc_punch(&b, 51 * PG, PG, &doomed);
  CHECK(doomed && !doomed->next && doomed->id == 1);
  bc_reap(&b, doomed, true, release);
  CHECK(nreleased == 1 && released[0] == 1 && b.inflight == 0);
  struct bc_stats s = bc_stats_get(&b);
  CHECK(s.punched == 1 && s.gauge_entries == 2 && s.gauge_runs == 3);
  // a large punch over everything of two contexts
  doomed = NULL;
  bc_punch(&b, 0, 1000 * PG, &doomed);
  bc_reap(&b, doomed, true, release);
  CHECK(nreleased == 3 && was_released(2) && was_released(3) && bc_stats_get(&b).gauge_entries == 0 && bc_stats_get(&b).punched == 3);
  // a punch of size 0, and one at the end of the address space
  doomed = NULL;
  bc_punch(&b, 5, 0, &doomed);
  bc_punch(&b, UINT64_MAX - 10, 100, &doomed);
  CHECK(!doomed);
  bc_destroy(&b);
}

static void punch_during_life(void)
{
  struct bc b;
  nreleased = 0;
  bc_init(&b, 1000, 0);
  struct bc_run x[2] = { R(10, 2), R(50, 2) };
  struct bc_entry *doomed = NULL;
  // a blob over x is made, a punch over it follows while it lives (the guest gave the pages back before the host saw the unref): not kept
  const uint64_t gen = bc_gen(&b);
  bc_punch(&b, 11 * PG, PG, &doomed);               // nothing kept, so nothing doomed, but the punch is recorded
  CHECK(!doomed && bc_gen(&b) == gen + 1);
  CHECK(!keep(&b, 1, 0, x, 2, 1, 0, gen) && bc_stats_get(&b).refused == 1);
  // a punch somewhere else does not matter
  const uint64_t gen2 = bc_gen(&b);
  bc_punch(&b, 900 * PG, PG, &doomed);
  CHECK(keep(&b, 1, 0, x, 2, 2, 0, gen2));
  // many punches while it lived: not told apart, not kept
  struct bc_run y[1] = { R(700, 1) };
  const uint64_t gen3 = bc_gen(&b);
  for (unsigned i = 0; i < BC_PUNCH_SLOTS + 5; i++) bc_punch(&b, (2000 + i) * PG, PG, &doomed);
  CHECK(!keep(&b, 1, 0, y, 1, 3, 0, gen3) && bc_stats_get(&b).refused == 2);
  // fewer than that, none over it
  const uint64_t gen4 = bc_gen(&b);
  for (unsigned i = 0; i < BC_PUNCH_SLOTS - 1; i++) bc_punch(&b, (5000 + i) * PG, PG, &doomed);
  CHECK(keep(&b, 1, 0, y, 1, 4, 0, gen4));
  // with the cache off a punch costs nothing and records nothing
  struct bc off;
  bc_init(&off, 0, 0);
  bc_punch(&off, 0, PG, &doomed);
  CHECK(off.gen == 0 && !bc_enabled(&off));
  struct bc_stats s0;
  uint32_t id; bool same;
  CHECK(!bc_take(&off, 1, 0, y, 1, 0, &id, &same));
  CHECK(!keep(&off, 1, 0, y, 1, 9, 0, 0));
  CHECK(bc_take(&off, 1, 0, y, 1, 0, &id, &same) == false && same);   // but the key was noted: a cache could have served it
  s0 = bc_stats_get(&off);
  CHECK(s0.creates == 2 && s0.same_key == 1 && s0.same_key_runs == 1 && s0.hits == 0 && s0.misses == 0 && s0.refused == 0);
  bc_destroy(&off);
  bc_destroy(&b);
}

static void ring_of_keys(void)
{
  struct bc b;
  bc_init(&b, 0, 0);               // off: only the ring
  uint32_t id;
  bool same;
  struct bc_run k[1];
  for (unsigned i = 0; i < BC_SEEN_SLOTS + 10; i++) {
    k[0] = R(i * 2, 1);
    CHECK(!keep(&b, 1, 0, k, 1, i + 1, 0, 0));
  }
  k[0] = R(0, 1);
  CHECK(!bc_take(&b, 1, 0, k, 1, 0, &id, &same) && !same);          // the oldest ten are gone
  k[0] = R(9 * 2, 1);
  CHECK(!bc_take(&b, 1, 0, k, 1, 0, &id, &same) && !same);
  k[0] = R(10 * 2, 1);
  CHECK(!bc_take(&b, 1, 0, k, 1, 0, &id, &same) && same);           // the oldest left
  CHECK(!bc_take(&b, 1, 0, k, 1, 0, &id, &same) && !same);          // consumed: one freed blob stands for one create
  k[0] = R((BC_SEEN_SLOTS + 9) * 2, 1);
  CHECK(!bc_take(&b, 1, 0, k, 1, 0, &id, &same) && same);
  bc_account(&b, 1500, 2500);
  struct bc_stats s = bc_stats_get(&b);
  CHECK(s.same_key == 2 && s.same_key_runs == 2 && s.same_key_view_ns == 1500 && s.same_key_import_ns == 2500 && s.creates == 5);
  bc_destroy(&b);

  // the memory the ring may use: a few blobs of a million runs would take more than the cap
  bc_init(&b, 0, 0);
  struct bc_run *huge = calloc(1000000, sizeof *huge);
  for (uint32_t i = 0; i < 1000000; i++) huge[i] = R(i * 2, 1);
  for (unsigned i = 0; i < 4; i++) { huge[0] = R(5000000 + i, 1); CHECK(!keep(&b, 1, 0, huge, 1000000, 1, 0, 0)); }
  CHECK(b.seen_bytes <= BC_SEEN_MAX_BYTES && b.seen_bytes > 0);
  free(huge);
  bc_destroy(&b);
}

static void owner_end(void)
{
  struct bc b;
  nreleased = 0;
  bc_init(&b, 1000, 0);
  struct bc_run x[1] = { R(1, 1) }, y[1] = { R(3, 1) }, z[1] = { R(5, 1) };
  CHECK(keep(&b, 1, 0, x, 1, 1, 0, 0) && keep(&b, 2, 0, y, 1, 2, 0, 0) && keep(&b, 1, 0, z, 1, 3, 0, 0));
  struct bc_entry *doomed = NULL;
  bc_drop_owner(&b, 1, &doomed);
  bc_reap(&b, doomed, false, release);
  CHECK(nreleased == 2 && was_released(1) && was_released(3) && !was_released(2) && bc_stats_get(&b).gauge_entries == 1);
  doomed = NULL;
  bc_drop_owner(&b, 1, &doomed);
  CHECK(!doomed);
  bc_destroy(&b);
}

// Threads: keepers, takers and punchers at once on a few keys; at the end every object id handed in was handed out once, freed once, or is still held.
static struct bc tb;
static unsigned made[8];
static void *worker(void *arg)
{
  const unsigned t = (unsigned)(uintptr_t)arg;
  unsigned seed = t * 7919u + 1;
  for (unsigned i = 0; i < 20000; i++) {
    seed = seed * 1103515245u + 12345u;
    struct bc_run runs[2] = { R((seed >> 8) % 16 * 4, 1), R(100 + (seed >> 12) % 4 * 4, 2) };
    const unsigned op = (seed >> 4) % 4;
    if (op == 0) {
      uint32_t id; bool same;
      if (bc_take(&tb, 1, 0, runs, 2, 0, &id, &same)) { __atomic_fetch_add(&made[0], 1, __ATOMIC_RELAXED); release(7, id | 0x10000000u); }
    } else if (op == 1) {
      struct bc_entry *doomed = NULL;
      bc_punch(&tb, (uint64_t)((seed >> 10) % 80) * PG, PG, &doomed);
      bc_reap(&tb, doomed, true, release);
    } else {
      struct bc_entry *doomed = NULL;
      uint32_t id = t * 100000 + i + 1;
      const bool k = bc_release(&tb, 1, 7, 0, runs, 2, id, 0, bc_gen(&tb), true, &doomed);
      bc_reap(&tb, doomed, true, release);
      if (!k) release(7, id);
    }
  }
  return NULL;
}

static void threads(void)
{
  nreleased = 0;
  bc_init(&tb, 6, 0);
  pthread_t th[4];
  for (unsigned i = 0; i < 4; i++) pthread_create(&th[i], NULL, worker, (void *)(uintptr_t)(i + 1));
  for (unsigned i = 0; i < 4; i++) pthread_join(th[i], NULL);
  struct bc_stats s = bc_stats_get(&tb);
  CHECK(tb.inflight == 0 && s.gauge_runs <= 6 && s.gauge_entries == s.gauge_runs / 2);
  CHECK(s.kept == s.hits + s.evicted + s.punched + s.gauge_entries);       // every kept object left one way, or is still here
  bc_destroy(&tb);
}

int main(void)
{
  key_and_hits();
  budget_and_lru();
  punches();
  punch_during_life();
  ring_of_keys();
  owner_end();
  threads();
  printf("blob cache: %u checks, %u failed\n", checks, failed);
  return failed ? 1 : 0;
}
