// SPDX-License-Identifier: MIT
// The kept KGSL objects of drm2kgsl's stitched blobs (drm2kgsl/patches/0010), and the statistics behind them. No KGSL in here: the
// renderer hands in what a blob is made of and what to free, so the key, LRU, budget and punch logic run in a host unit test
// (tests/test_blobcache.c).
//
// A stitched blob is one KGSL object over a view of the RAM memfd's pages, built run by run (10-12 us a run on the phone). The home
// screen creates blobs over the same pages again and again, so when the guest frees a blob its object can be kept instead of freed,
// and handed back to the next blob made of the same runs. What makes a kept object the same as a fresh import is the key:
//   - the context (a KGSL object belongs to one fd),
//   - the import flags (cached or coherent, the size class), and
//   - the runs, in order, as (offset in the RAM memfd, length): the same memfd pages, so the same physical pages, as long as no hole was
//     punched in them. A punch (the guest gave the pages back) is told to bc_punch(), which drops every kept object over them.
// The GPU address is no part of the key: a kept object is unbound when it is kept, and bound again wherever the new blob lives.
//
// Statistics are kept whether the cache is on or not: every blob freed leaves its key in a ring of the last BC_SEEN_SLOTS, and a create
// that finds its key there counts as a blob a cache could have served (and the runs and microseconds it cost).
#ifndef ONEIOS_BLOBCACHE_H
#define ONEIOS_BLOBCACHE_H
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define BC_SEEN_SLOTS 512                 // keys of freed blobs remembered for the statistics
#define BC_SEEN_MAX_BYTES (16u << 20)     // and the memory their run lists may take together
#define BC_PUNCH_SLOTS 1024               // punches remembered, to tell whether one touched a blob's pages while it lived
#define BC_BUCKETS 1024

struct bc_run { uint64_t off, size; };    // a run of pages: where in the RAM memfd, how many bytes

struct bc_entry {
   struct bc_entry *prev, *next;          // the LRU list, oldest first (`next` also chains a doomed list)
   struct bc_entry *hnext;                // the hash chain
   uint64_t hash, owner, total, lo, hi;   // lo, hi: the lowest and highest byte of any run, a punch's first test
   uint64_t last_iova;
   int fd;                                // the owner's KGSL fd, which frees the object
   uint32_t id, flags, n;
   struct bc_run runs[];
};

struct bc_seen {
   uint64_t hash, owner, total;
   uint32_t flags, n;
   struct bc_run *runs;
};

// Totals (counters) and the numbers as of now (gauges), as the statistics line reads them.
struct bc_stats {
   uint64_t creates;             // stitched creates that asked
   uint64_t same_key;            // ... whose key equals a recently freed blob's
   uint64_t same_key_runs;       // the runs of those
   uint64_t same_key_view_ns;    // the time their views took (counted by the caller, bc_account)
   uint64_t same_key_import_ns;  // and their imports
   uint64_t hits, hit_runs;      // a kept object handed back, the runs it saved
   uint64_t misses;              // creates with the cache on that found nothing
   uint64_t iova_moved;          // hits whose blob has another GPU address than the one the object had (rebound there: no obstacle)
   uint64_t evicted;             // kept objects freed for the budget
   uint64_t punched;             // kept objects dropped because their pages were punched
   uint64_t refused;             // frees not kept: a punch touched the pages while the blob lived, or it is larger than the budget
   uint64_t kept;                // objects kept
   uint64_t gauge_entries, gauge_runs, gauge_bytes;
};

struct bc {
   pthread_mutex_t lock;
   pthread_cond_t idle;
   uint64_t budget_runs, budget_bytes;    // 0 runs = the cache is off; 0 bytes = no byte limit
   struct bc_entry **hash;
   struct bc_entry *head, *tail;
   unsigned inflight;                     // doomed entries another thread is about to free through their fd
   struct bc_seen seen[BC_SEEN_SLOTS];
   unsigned seen_next;
   uint64_t seen_bytes;
   uint64_t gen;                          // punches so far
   struct { uint64_t off, size; } punches[BC_PUNCH_SLOTS];
   struct bc_stats s;
};

static inline uint64_t
bc_mix(uint64_t h, uint64_t v)
{
   h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
   h *= 0xff51afd7ed558ccdull;
   return h ^ (h >> 32);
}

static inline uint64_t
bc_hash(uint64_t owner, uint32_t flags, const struct bc_run *runs, uint32_t n, uint64_t *total)
{
   uint64_t h = bc_mix(bc_mix(0x243f6a8885a308d3ull, owner), ((uint64_t)flags << 32) | n);
   uint64_t sum = 0;
   for (uint32_t i = 0; i < n; i++) {
      h = bc_mix(bc_mix(h, runs[i].off), runs[i].size);
      sum += runs[i].size;
   }
   *total = sum;
   return h | 1;      // never 0: an empty ring slot has hash 0
}

static inline void
bc_init(struct bc *b, uint64_t budget_runs, uint64_t budget_bytes)
{
   memset(b, 0, sizeof(*b));
   pthread_mutex_init(&b->lock, NULL);
   pthread_cond_init(&b->idle, NULL);
   b->hash = budget_runs ? calloc(BC_BUCKETS, sizeof(*b->hash)) : NULL;
   b->budget_runs = b->hash ? budget_runs : 0;
   b->budget_bytes = budget_bytes;
}

static inline void
bc_destroy(struct bc *b)
{
   for (unsigned i = 0; i < BC_SEEN_SLOTS; i++)
      free(b->seen[i].runs);
   for (struct bc_entry *e = b->head, *nx; e; e = nx) {
      nx = e->next;
      free(e);
   }
   free(b->hash);
   pthread_cond_destroy(&b->idle);
   pthread_mutex_destroy(&b->lock);
}

static inline bool
bc_enabled(const struct bc *b)
{
   return __atomic_load_n(&b->budget_runs, __ATOMIC_RELAXED) != 0;
}

// How many holes were punched so far (see bc_release's `gen`). Read before the pages of a blob are looked at.
static inline uint64_t
bc_gen(struct bc *b)
{
   return __atomic_load_n(&b->gen, __ATOMIC_ACQUIRE);
}

static inline bool
bc_same_runs(const struct bc_run *a, const struct bc_run *b, uint32_t n)
{
   return !memcmp(a, b, n * sizeof(*a));
}

// With the lock held: `e` out of the hash chain and the LRU list, onto `*doomed`. `tracked`: the caller frees it with bc_reap(tracked)
// and the owner's end waits for that (bc_drop_owner).
static inline void
bc_doom(struct bc *b, struct bc_entry *e, struct bc_entry **doomed, bool tracked)
{
   struct bc_entry **at = &b->hash[e->hash % BC_BUCKETS];
   while (*at && *at != e)
      at = &(*at)->hnext;
   if (*at)
      *at = e->hnext;
   if (e->prev) e->prev->next = e->next; else b->head = e->next;
   if (e->next) e->next->prev = e->prev; else b->tail = e->prev;
   b->s.gauge_entries--;
   b->s.gauge_runs -= e->n;
   b->s.gauge_bytes -= e->total;
   if (tracked)
      b->inflight++;
   e->prev = NULL;
   e->next = *doomed;
   *doomed = e;
}

// A blob is about to be made of `runs` (`n` of them, whole pages in the RAM memfd, in the blob's order) with import flags `flags`, in
// the context `owner`. True when a kept object fits: `*id` is it (out of the cache, the caller's now, unbound). `*same_key` says
// whether the key equals a recently freed blob's (the statistics; true on every hit). `iova`: the blob's GPU address, 0 = unknown.
static inline bool
bc_take(struct bc *b, uint64_t owner, uint32_t flags, const struct bc_run *runs, uint32_t n, uint64_t iova,
        uint32_t *id, bool *same_key)
{
   uint64_t total;
   const uint64_t hash = bc_hash(owner, flags, runs, n, &total);
   struct bc_entry *hit = NULL;
   bool seen = false;
   pthread_mutex_lock(&b->lock);
   b->s.creates++;
   for (unsigned i = 0; i < BC_SEEN_SLOTS; i++) {
      struct bc_seen *s = &b->seen[i];
      if (s->hash != hash || s->n != n || s->owner != owner || s->flags != flags || s->total != total || !bc_same_runs(s->runs, runs, n))
         continue;
      seen = true;        // consumed: one freed blob serves one create
      b->seen_bytes -= (uint64_t)s->n * sizeof(*s->runs);
      free(s->runs);
      *s = (struct bc_seen){ 0 };
      break;
   }
   if (seen) {
      b->s.same_key++;
      b->s.same_key_runs += n;
   }
   if (b->budget_runs) {
      for (struct bc_entry *e = b->hash[hash % BC_BUCKETS]; e; e = e->hnext) {
         if (e->hash != hash || e->owner != owner || e->flags != flags || e->n != n || e->total != total || !bc_same_runs(e->runs, runs, n))
            continue;
         struct bc_entry *none = NULL;
         bc_doom(b, e, &none, false);
         hit = e;
         break;
      }
      if (hit) {
         b->s.hits++;
         b->s.hit_runs += n;
         if (iova && hit->last_iova && hit->last_iova != iova)
            b->s.iova_moved++;
      } else {
         b->s.misses++;
      }
   }
   pthread_mutex_unlock(&b->lock);
   *same_key = seen || hit;
   if (!hit)
      return false;
   *id = hit->id;
   free(hit);
   return true;
}

// What the views and imports of a create whose key equalled a freed blob's cost: the work a hit would have saved.
static inline void
bc_account(struct bc *b, uint64_t view_ns, uint64_t import_ns)
{
   pthread_mutex_lock(&b->lock);
   b->s.same_key_view_ns += view_ns;
   b->s.same_key_import_ns += import_ns;
   pthread_mutex_unlock(&b->lock);
}

// With the lock held: whether a hole was punched over any of `runs` since `gen` punches had been made (true when that cannot be told).
static inline bool
bc_punched_since(const struct bc *b, uint64_t gen, const struct bc_run *runs, uint32_t n)
{
   if (b->gen == gen)
      return false;
   if (b->gen - gen > BC_PUNCH_SLOTS)
      return true;
   for (uint64_t g = gen + 1; g <= b->gen; g++) {
      const uint64_t lo = b->punches[g % BC_PUNCH_SLOTS].off, hi = lo + b->punches[g % BC_PUNCH_SLOTS].size;
      for (uint32_t i = 0; i < n; i++)
         if (runs[i].off < hi && runs[i].off + runs[i].size > lo)
            return true;
   }
   return false;
}

static inline bool
bc_overlaps(const struct bc_entry *e, uint64_t lo, uint64_t hi)
{
   if (e->hi <= lo || e->lo >= hi)
      return false;
   for (uint32_t i = 0; i < e->n; i++)
      if (e->runs[i].off < hi && e->runs[i].off + e->runs[i].size > lo)
         return true;
   return false;
}

// With the lock held: the oldest entries go until the budget holds.
static inline void
bc_trim(struct bc *b, struct bc_entry **doomed)
{
   while (b->head && (b->s.gauge_runs > b->budget_runs || (b->budget_bytes && b->s.gauge_bytes > b->budget_bytes))) {
      bc_doom(b, b->head, doomed, true);
      b->s.evicted++;
   }
}

// A blob freed: its key goes into the ring of the statistics, and with `want_keep` (the object is unbound and nothing is wrong with it)
// the object `id` of the context `owner`, whose KGSL fd is `fd`, is kept for the next blob of the same key. `gen` is bc_gen() as it was before
// the blob's pages were looked at: if a hole was punched over them since, the object pins old pages and is not kept. True when kept; if
// not, the object is the caller's to free. Entries pushed out by the budget come back on `*doomed` (free them with bc_reap(tracked) after this).
static inline bool
bc_release(struct bc *b, uint64_t owner, int fd, uint32_t flags, const struct bc_run *runs, uint32_t n, uint32_t id,
           uint64_t last_iova, uint64_t gen, bool want_keep, struct bc_entry **doomed)
{
   uint64_t total;
   const uint64_t hash = bc_hash(owner, flags, runs, n, &total);
   struct bc_run *copy = malloc((size_t)n * sizeof(*copy));
   if (copy)
      memcpy(copy, runs, (size_t)n * sizeof(*copy));
   struct bc_entry *e = NULL;
   if (want_keep && b->budget_runs && n <= b->budget_runs && (!b->budget_bytes || total <= b->budget_bytes))
      e = malloc(sizeof(*e) + (size_t)n * sizeof(*runs));
   bool kept = false;
   pthread_mutex_lock(&b->lock);
   if (copy) {
      struct bc_seen *s = &b->seen[b->seen_next++ % BC_SEEN_SLOTS];
      b->seen_bytes -= (uint64_t)s->n * sizeof(*s->runs);
      free(s->runs);
      *s = (struct bc_seen){ .hash = hash, .owner = owner, .total = total, .flags = flags, .n = n, .runs = copy };
      b->seen_bytes += (uint64_t)n * sizeof(*copy);
      for (unsigned i = 0; b->seen_bytes > BC_SEEN_MAX_BYTES && i < BC_SEEN_SLOTS; i++) {   // the oldest (the slot after the newest) first
         struct bc_seen *old = &b->seen[(b->seen_next + i) % BC_SEEN_SLOTS];
         if (old == s || !old->runs)
            continue;
         b->seen_bytes -= (uint64_t)old->n * sizeof(*old->runs);
         free(old->runs);
         *old = (struct bc_seen){ 0 };
      }
   }
   if (want_keep && b->budget_runs) {
      if (!e || bc_punched_since(b, gen, runs, n)) {
         b->s.refused++;
         free(e);
      } else {
         e->hash = hash; e->owner = owner; e->total = total; e->last_iova = last_iova;
         e->fd = fd; e->id = id; e->flags = flags; e->n = n;
         memcpy(e->runs, runs, (size_t)n * sizeof(*runs));
         e->lo = UINT64_MAX; e->hi = 0;
         for (uint32_t i = 0; i < n; i++) {
            if (runs[i].off < e->lo) e->lo = runs[i].off;
            if (runs[i].off + runs[i].size > e->hi) e->hi = runs[i].off + runs[i].size;
         }
         e->hnext = b->hash[hash % BC_BUCKETS];
         b->hash[hash % BC_BUCKETS] = e;
         e->next = NULL;
         e->prev = b->tail;
         if (b->tail) b->tail->next = e; else b->head = e;
         b->tail = e;
         b->s.gauge_entries++;
         b->s.gauge_runs += n;
         b->s.gauge_bytes += total;
         b->s.kept++;
         kept = true;
         bc_trim(b, doomed);
      }
   } else {
      free(e);
   }
   pthread_mutex_unlock(&b->lock);
   return kept;
}

// The guest's pages [off, off + size) of the RAM memfd were given back (a hole was just punched): every kept object over them is out of
// use for good. They come back on `*doomed`, to free with bc_reap(tracked). A cache that is off keeps nothing to drop and records nothing:
// the punch costs it one flag test.
static inline void
bc_punch(struct bc *b, uint64_t off, uint64_t size, struct bc_entry **doomed)
{
   if (!size || !bc_enabled(b))
      return;
   const uint64_t hi = off + size < off ? UINT64_MAX : off + size;
   pthread_mutex_lock(&b->lock);
   b->punches[(b->gen + 1) % BC_PUNCH_SLOTS].off = off;
   b->punches[(b->gen + 1) % BC_PUNCH_SLOTS].size = hi - off;
   __atomic_store_n(&b->gen, b->gen + 1, __ATOMIC_RELEASE);
   for (struct bc_entry *e = b->head, *nx; e; e = nx) {
      nx = e->next;
      if (bc_overlaps(e, off, hi)) {
         bc_doom(b, e, doomed, true);
         b->s.punched++;
      }
   }
   pthread_mutex_unlock(&b->lock);
}

// The context `owner` ends: its kept objects come back on `*doomed` (to free with bc_reap(untracked), its fd still open), after the
// objects other threads have doomed are freed (they may go through the same fd).
static inline void
bc_drop_owner(struct bc *b, uint64_t owner, struct bc_entry **doomed)
{
   if (!b->hash)
      return;
   pthread_mutex_lock(&b->lock);
   for (struct bc_entry *e = b->head, *nx; e; e = nx) {
      nx = e->next;
      if (e->owner == owner)
         bc_doom(b, e, doomed, false);
   }
   while (b->inflight)
      pthread_cond_wait(&b->idle, &b->lock);
   pthread_mutex_unlock(&b->lock);
}

// With the lock OFF: free the objects of a doomed list through `release(fd, id)`.
static inline void
bc_reap(struct bc *b, struct bc_entry *list, bool tracked, void (*release)(int fd, uint32_t id))
{
   while (list) {
      struct bc_entry *e = list;
      list = e->next;
      release(e->fd, e->id);
      free(e);
      if (tracked) {
         pthread_mutex_lock(&b->lock);
         b->inflight--;
         pthread_cond_broadcast(&b->idle);
         pthread_mutex_unlock(&b->lock);
      }
   }
}

static inline struct bc_stats
bc_stats_get(struct bc *b)
{
   pthread_mutex_lock(&b->lock);
   struct bc_stats s = b->s;
   pthread_mutex_unlock(&b->lock);
   return s;
}
#endif
