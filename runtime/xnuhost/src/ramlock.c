// SPDX-License-Identifier: MIT
// The guest's RAM kept out of the host's swap (2026-12-12), for a rooted session only: Android's framework is stopped and
// the phone belongs to iOS, yet the host's kernel goes on moving the RAM memfd to zram (Galaxy S22: 595 of 2048 MiB
// swapped out with 3.0 GiB available), and every touch of such a page is a fault that decompresses it in a vCPU or a task.
//
// The lock is mlock2(MLOCK_ONFAULT) on xnuhost's own window, then a read of every page the memfd holds. Not a plain
// mlock: that fills the memfd's holes too, the pages the guest never touched or gave back (discard.c), and would take
// back what free-page reporting saved. A page the guest touches later is locked when it comes into the window. One locked
// mapping keeps a page in RAM whoever else maps it. A hole punched in a locked mapping (fallocate, ram_discard) is allowed
// and frees the pages (it is MADV_REMOVE and MADV_DONTNEED that a locked mapping refuses, and xnuhost uses neither on the
// RAM); the mapping stays locked, so the page that comes there next is locked again. The lock ends with the process.
//
// It is taken when the host can bear it, and given up for good when the host runs short: from then on the host may swap
// as before. Only ASOFT_RAM_LOCK=1 (the rooted session's script sets it) in --mode takeover as root asks for it.
#define _GNU_SOURCE
#include "xnuhost.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define MIB(n) ((unsigned long long)(n) >> 20)
#define CHUNK (64ull << 20)              // locked and read in pieces: the address space is not held for long at a time
#define EVERY_S 30                       // waiting for enough memory: looked at this often (a mincore of the whole RAM)
#define GUARD_MS 2000                    // locked: MemAvailable is looked at this often

bool xh_ram_lock_wanted(const char *env, const char *mode, unsigned euid)
{
  return env && !strcmp(env, "1") && !strcmp(mode, "takeover") && euid == 0;
}

uint64_t xh_ram_lock_growth(uint64_t page_tables, uint64_t gpu)
{
  uint64_t more = XH_RAM_LOCK_SCREEN;
  if (page_tables < XH_RAM_LOCK_TABLES) more += XH_RAM_LOCK_TABLES - page_tables;
  if (gpu < XH_RAM_LOCK_GPU) more += XH_RAM_LOCK_GPU - gpu;
  return more;
}

uint64_t xh_ram_lock_need(uint64_t swapped, uint64_t untouched, uint64_t growth)
{
  return swapped + untouched + growth + XH_RAM_LOCK_SPARE;
}

static uint64_t held_of(int fd)
{
  struct stat st;
  return fstat(fd, &st) == 0 ? (uint64_t)st.st_blocks * 512 : 0;
}

static uint64_t swapped_of(int fd, const void *base, uint64_t size, uint64_t page)
{
  uint64_t held = held_of(fd), in_ram = xh_ram_resident(base, size, page);
  return held > in_ram ? held - in_ram : 0;
}

static uint64_t now_ms(void)
{
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

int xh_ram_lock_range(int fd, void *base, uint64_t size, uint64_t page, bool (*go_on)(void *), void *opaque)
{
  volatile const uint8_t *ram = base;
  for (uint64_t at = 0; at < size; at += CHUNK) {
    uint64_t end = size - at < CHUNK ? size : at + CHUNK;
    if (go_on && !go_on(opaque)) return -ECANCELED;
    if (syscall(SYS_mlock2, (uint8_t *)base + at, (size_t)(end - at), 1u /* MLOCK_ONFAULT */)) return -errno;
    // the pages the memfd holds here: in RAM or in swap, both are data to SEEK_DATA; a hole is neither and stays one
    for (uint64_t p = at; p < end;) {
      off_t data = lseek(fd, (off_t)p, SEEK_DATA);
      if (data < 0 || (uint64_t)data >= end) break;              // ENXIO: only holes up to the end
      off_t hole = lseek(fd, data, SEEK_HOLE);
      uint64_t to = hole < 0 || (uint64_t)hole > end ? end : (uint64_t)hole;
      for (uint64_t q = (uint64_t)data & ~(page - 1); q < to; q += page) (void)ram[q];
      p = to;
    }
  }
  return 0;
}

void xh_ram_unlock_range(void *base, uint64_t size)
{
  // the system call itself: a sanitizer's munlock does nothing (the host tests)
  for (uint64_t at = 0; at < size; at += CHUNK) syscall(SYS_munlock, (uint8_t *)base + at, (size_t)(size - at < CHUNK ? size - at : CHUNK));
}

// ---- the session's lock -------------------------------------------------------------------------------
enum { L_OFF, L_WAIT, L_WORK, L_LOCKED, L_DONE };       // L_DONE: refused by the kernel or given up; never tried again
static struct {
  int state;                             // atomic: the thread that locks ends L_WORK
  const char *meminfo;
  uint64_t swapped, available, since;
  uint64_t need;                         // waiting: what the last look found it would take (0 = none yet)
  char why[64];                          // L_DONE: why; written before the state's release store
  bool said;
} R;

static bool enough_left(void *unused)
{
  (void)unused;
  uint64_t total, available;
  return xh_meminfo(R.meminfo, &total, &available) || available >= XH_RAM_LOCK_GIVE_UP;
}

static void *lock_thread(void *unused)
{
  (void)unused;
  const uint64_t page = (uint64_t)sysconf(_SC_PAGESIZE), t0 = now_ms();
  int r = xh_ram_lock_range(g_mem.fd, g_mem.host, g_mem.ram_size, page, enough_left, NULL);
  uint64_t total = 0, available = 0, ms = now_ms() - t0;
  if (r) {
    xh_ram_unlock_range(g_mem.host, g_mem.ram_size);
    (void)xh_meminfo(R.meminfo, &total, &available);
    LOGI("memory: asoft-ram-lock: the guest's RAM is not locked: %s after %llu ms (host MemAvailable %llu MiB); xnuhost goes on without it, the "
         "host may swap the guest's RAM", r == -ECANCELED ? "the host ran short of memory" : strerror(-r), (unsigned long long)ms, MIB(available));
    snprintf(R.why, sizeof R.why, "refused: %s", r == -ECANCELED ? "the host ran short of memory" : strerror(-r));
    __atomic_store_n(&R.state, L_DONE, __ATOMIC_RELEASE);
    return NULL;
  }
  uint64_t in_ram = xh_ram_resident(g_mem.host, g_mem.ram_size, page), left = swapped_of(g_mem.fd, g_mem.host, g_mem.ram_size, page);
  (void)xh_meminfo(R.meminfo, &total, &available);
  LOGI("memory: asoft-ram-lock: %llu MiB of the guest's RAM locked (of %llu; the rest as the guest touches it), %llu MiB came back from the "
       "host's swap (swapped out %llu -> %llu MiB), %llu ms; host MemAvailable %llu -> %llu MiB; given up under %llu MiB", MIB(in_ram), MIB(g_mem.ram_size),
       MIB(R.swapped > left ? R.swapped - left : 0), MIB(R.swapped), MIB(left), (unsigned long long)ms, MIB(R.available), MIB(available),
       MIB(XH_RAM_LOCK_GIVE_UP));
  __atomic_store_n(&R.state, L_LOCKED, __ATOMIC_RELEASE);
  return NULL;
}

void xh_ram_lock_init(const char *meminfo, bool wanted)
{
  R.meminfo = meminfo;
  R.since = 0;
  R.said = false;
  R.need = R.available = 0;
  R.why[0] = 0;
  R.state = wanted ? L_WAIT : L_OFF;
}

static uint64_t read_number(const char *path)
{
  FILE *f = fopen(path, "r");
  unsigned long long v = 0;
  if (f) { if (fscanf(f, "%llu", &v) != 1) v = 0; fclose(f); }
  return v;
}

void xh_ram_lock_tick(void)
{
  const int state = __atomic_load_n(&R.state, __ATOMIC_ACQUIRE);
  if (state != L_WAIT && state != L_LOCKED) return;
  const uint64_t t = now_ms();
  if (R.since && t - R.since < (state == L_WAIT ? EVERY_S * 1000u : GUARD_MS)) return;
  R.since = t;
  uint64_t total, available;
  if (xh_meminfo(R.meminfo, &total, &available)) return;
  if (state == L_LOCKED) {
    if (available >= XH_RAM_LOCK_GIVE_UP) return;
    xh_ram_unlock_range(g_mem.host, g_mem.ram_size);
    snprintf(R.why, sizeof R.why, "given up at MemAvailable %llu MiB", MIB(available));
    R.state = L_DONE;
    LOGI("memory: asoft-ram-lock: given up: host MemAvailable %llu MiB is under %llu MiB; the host may swap the guest's RAM again, it is "
         "not locked again in this run", MIB(available), MIB(XH_RAM_LOCK_GIVE_UP));
    return;
  }
  const uint64_t page = (uint64_t)sysconf(_SC_PAGESIZE), held = held_of(g_mem.fd);
  uint64_t tables = 0, gpu = read_number("/sys/class/kgsl/kgsl/page_alloc");
  (void)xh_meminfo_value(R.meminfo, "PageTables", &tables);
  R.swapped = swapped_of(g_mem.fd, g_mem.host, g_mem.ram_size, page);
  R.available = available;
  const uint64_t untouched = g_mem.ram_size > held ? g_mem.ram_size - held : 0, growth = xh_ram_lock_growth(tables, gpu);
  const uint64_t need = xh_ram_lock_need(R.swapped, untouched, growth);
  if (available < need) {
    R.need = need;
    if (!R.said) LOGI("memory: asoft-ram-lock: not locked: host MemAvailable %llu MiB is less than the %llu MiB it takes: %llu swapped out, %llu the "
                      "guest has not touched yet, %llu for page tables (%llu now), GPU buffers (%llu now) and the screen, %llu to spare; looked at again every %d s",
                      MIB(available), MIB(need), MIB(R.swapped), MIB(untouched), MIB(growth), MIB(tables), MIB(gpu), MIB(XH_RAM_LOCK_SPARE), EVERY_S);
    R.said = true;
    return;
  }
  R.state = L_WORK;
  R.since = 0;
  pthread_t th;
  if (pthread_create(&th, NULL, lock_thread, NULL)) { LOGI("memory: asoft-ram-lock: no thread (%s): not locked", strerror(errno)); snprintf(R.why, sizeof R.why, "no thread"); R.state = L_DONE; return; }
  pthread_setname_np(th, "asoft-ramlock");
  pthread_detach(th);
}

// The lock's state for the periodic "memory:" line: the line that decided it is written once, at the start, and a report's
// log keeps only its end. locked_kb is the process's VmLck: what the kernel holds locked now, whatever the state says.
void xh_ram_lock_state(char *out, size_t size, uint64_t locked_kb)
{
  const int state = __atomic_load_n(&R.state, __ATOMIC_ACQUIRE);
  const unsigned long long locked = locked_kb >> 10;
  if (state == L_OFF) snprintf(out, size, "off");
  else if (state == L_WAIT && R.need) snprintf(out, size, "waiting (takes %llu MiB, MemAvailable was %llu MiB)", MIB(R.need), MIB(R.available));
  else if (state == L_WAIT) snprintf(out, size, "waiting");
  else if (state == L_WORK) snprintf(out, size, "locking (%llu MiB locked so far)", locked);
  else if (state == L_LOCKED) snprintf(out, size, "locked (%llu MiB)", locked);
  else snprintf(out, size, "%s (%llu MiB locked)", R.why, locked);
}
