// SPDX-License-Identifier: MIT
// iOS tasks as Linux processes (docs/booter.md, "Tasks"). Linux and AArch64 only.
//   factory   forked from xnuhost before it has threads or the RAM mapped. It never execs, so it
//             and every task it forks hold xnuhost's pointer-authentication keys: one key set for
//             the kernel and all iOS tasks, which is what arm64e's shared cache needs.
//   task      a fork of the factory that runs only the stub (stub/stub.c): empty address space, a
//             service thread that carries out map/unmap/protect/clone orders, and one Linux thread
//             per iOS thread whose system calls and faults arrive as signals.
// Darling (https://github.com/darlinghq/darling) serves the same calls another way: its own
// libsystem_kernel calls darlingserver over a socket. iOS's libsystem_kernel is Apple's and issues
// `svc #0x80` itself, so here the call is trapped (seccomp, SIGSYS) and the transport is a shared
// page and two futex words.
#define _GNU_SOURCE
#include "xnuhost.h"
#include "../stub/stub_abi.h"
#include "lifeline.h"
#include "mapbits.h"
#include "cachefile.h"
#include "x1.h"
#include "x1_table.h"
#include <errno.h>
#include <dirent.h>
#include <stdio.h>
#include <stddef.h>
#include <string.h>

// ---- the seccomp filter (portable: unit-tested on the build host) -------------------------------
#define BPF_LD_W_ABS 0x20
#define BPF_JEQ_K 0x15
#define BPF_JGE_K 0x35
#define BPF_RET_K 0x06
#define SECCOMP_RET_TRAP_ 0x00030000u
#define SECCOMP_RET_ALLOW_ 0x7fff0000u
#define SECCOMP_RET_KILL_PROCESS_ 0x80000000u
#define AUDIT_ARCH_AARCH64_ 0xc00000b7u

// Every system call traps (SIGSYS), except the stub's own: those whose instruction pointer is
// inside the stub's text and whose number the stub uses. mmap from the stub must name one of the
// memfds (RAM, traps and, when there are any, the CSSC islands: islands_fd, else -1), the system image (asoft-cache-file; image_fd -1: none, and no
// instruction for it) or no file. iOS code issues `svc #0x80` with XNU's number in x16; Linux would read x8
// and run something else, so nothing issued from outside the stub may reach Linux.
unsigned xh_task_filter(struct xs_filter_insn *f, uint64_t text_lo, uint64_t text_hi, int ram_fd, int trap_fd, int image_fd, int islands_fd)
{
  static const uint32_t allowed[] = { 98 /* futex */, 93 /* exit */, 94 /* exit_group */, 132 /* sigaltstack */,
                                      139 /* rt_sigreturn */, 167 /* prctl */, 172 /* getpid */, 178 /* gettid */,
                                      215 /* munmap */, 220 /* clone */, 226 /* mprotect */ };
  enum { N = sizeof allowed / sizeof *allowed, NEXT = 0, TRAP, ALLOW, KILL, LIST, LABELS };
  uint8_t jt[XS_FILTER_MAX] = { 0 }, jf[XS_FILTER_MAX] = { 0 };
  unsigned where[LABELS] = { 0 }, n = 0;
  if ((text_lo >> 32) != ((text_hi - 1) >> 32)) return 0;      // the text must not cross a 4 GiB line
#define INSN(c, t, fl, kk) do { f[n] = (struct xs_filter_insn){ (uint16_t)(c), 0, 0, (uint32_t)(kk) }; jt[n] = (t); jf[n] = (fl); n++; } while (0)
  INSN(BPF_LD_W_ABS, NEXT, NEXT, 4);                           // architecture
  INSN(BPF_JEQ_K, NEXT, KILL, AUDIT_ARCH_AARCH64_);
  INSN(BPF_LD_W_ABS, NEXT, NEXT, 12);                          // instruction pointer, high word
  INSN(BPF_JEQ_K, NEXT, TRAP, text_lo >> 32);
  INSN(BPF_LD_W_ABS, NEXT, NEXT, 8);                           // instruction pointer, low word
  INSN(BPF_JGE_K, NEXT, TRAP, text_lo);
  INSN(BPF_JGE_K, TRAP, NEXT, text_hi);
  INSN(BPF_LD_W_ABS, NEXT, NEXT, 0);                           // system call number
  INSN(BPF_JEQ_K, NEXT, LIST, 222);                            // mmap: its file descriptor is argument 4
  INSN(BPF_LD_W_ABS, NEXT, NEXT, 16 + 4 * 8);
  INSN(BPF_JEQ_K, ALLOW, NEXT, ram_fd);
  INSN(BPF_JEQ_K, ALLOW, NEXT, trap_fd);
  if (image_fd >= 0) INSN(BPF_JEQ_K, ALLOW, NEXT, image_fd);   // opened read-only: no shared writable mapping of it can be made
  if (islands_fd >= 0) INSN(BPF_JEQ_K, ALLOW, NEXT, islands_fd);
  INSN(BPF_JEQ_K, ALLOW, TRAP, 0xffffffffu);                   // or anonymous memory
  where[LIST] = n;
  INSN(BPF_LD_W_ABS, NEXT, NEXT, 0);
  for (unsigned i = 0; i < N; i++) INSN(BPF_JEQ_K, ALLOW, NEXT, allowed[i]);
  where[TRAP] = n;
  INSN(BPF_RET_K, NEXT, NEXT, SECCOMP_RET_TRAP_);
  where[ALLOW] = n;
  INSN(BPF_RET_K, NEXT, NEXT, SECCOMP_RET_ALLOW_);
  where[KILL] = n;
  INSN(BPF_RET_K, NEXT, NEXT, SECCOMP_RET_KILL_PROCESS_);
#undef INSN
  for (unsigned i = 0; i < n; i++) {
    f[i].jt = jt[i] ? (uint8_t)(where[jt[i]] - (i + 1)) : 0;
    f[i].jf = jf[i] ? (uint8_t)(where[jf[i]] - (i + 1)) : 0;
  }
  return n;
}

// XH_HOST_TEST: the host unit tests (tests/test_xnuhost.c) take the filter alone, also on an arm64 Linux host.
#if defined(__aarch64__) && defined(__linux__) && !defined(XH_HOST_TEST)
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <linux/futex.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern const uint8_t xh_stub_blob[], xh_stub_blob_end[];

#define MAX_TASKS 1024
#define XH_TRIM_PER_SCAN 8                   // map-trim: tasks trimmed a second at most
#define XH_TRIM_MIN_MAPS 256                 // map-trim: maps given a task since its last trim before it is worth one
#define MACOS_TASK_TOP 0x8000000000ull          // task-va=macos: tasks end at 512 GiB (all of a 39-bit host)
#define MAX_SLOTS 8192                       // trap memfd slots: threads and service pages
#define KICK_SIGNAL (SIGRTMIN + 3)
#define XS_PENDING_MAX 256                   // deferred maps and unmaps a task holds before they are ordered

typedef struct {
  bool used, dead;
  bool zombie;                               // destroyed by the kernel, its process not yet reported dead
  bool killing;                              // xnuhost asked for its death (destroy, shutdown): not news
  int pid;
  uint32_t exit_status;
  uint32_t service_slot;
  pthread_mutex_t lock;                      // one order batch or one release's maps at a time
  uint8_t areas[XS_MAX_THREADS / 8 + 1];     // thread areas in use
  // map-defer: task_map orders not sent yet. They go with the next release of one of the task's threads (carried out
  // by that thread in the stub's handler before it runs) or at the head of the task's next order, whichever is first,
  // so they keep their place before any later unmap or protect. Under `qlock`, which is held only to add to or take
  // the queue: a task_map does not wait for a release whose thread is carrying out earlier maps (`lock`, about 100 us
  // on the phone, while the kernel's caller holds the task's TLB lock with interrupts masked). A taker holds both.
  pthread_mutex_t qlock;
  unsigned npending;
  // Threads of the task released and not yet back (in user code, or on their way to or from it). While it is 0 nothing
  // of the task can touch its memory, so an unmap waits in the queue for the next release (which carries it out before
  // the thread runs) or the next order: the kernel's flush of a page of a task that is not running costs a queue add,
  // not a round trip. No lock on the release's side (it would cost every trip two lock pairs): a release adds 1, then
  // reads npending and unmaps_out; an unmap adds itself to the queue (under qlock), then reads running, and takes
  // itself back and is ordered if a thread is counted. All four are sequentially consistent, so at least one side sees
  // the other: either the release finds the unmap and carries it, or the unmap finds the thread and is ordered.
  unsigned running;
  // Unmaps in the queue (nunmaps, under qlock), and whether a taker (a release that carries the queue, or an order) has
  // taken some and not yet seen them done (unmaps_out, atomic). unmaps_out is set (under qlock, before npending goes to
  // 0) and cleared only by a taker that holds `lock` the whole time. While it is set no other thread of the task may be released (it waits for `lock`), and
  // task_read/task_write wait too: the kernel's flush has returned, so nothing may use the old mapping meanwhile.
  // A taker whose batch has only maps sets nothing: a map that comes late costs a fault, not a stale page.
  unsigned nunmaps;
  bool unmaps_out;
  struct xs_op pending[XS_PENDING_MAX];
  // unmap-skip: the pages of the task's user range the engine may have asked its process to map (mapbits.h), set by xh_task_map
  // before it queues or orders the map and cleared by an unmap that is delivered; both under qlock. unmaps_flight: unmaps
  // delivered by an order that is not done yet (counted under qlock, released atomically): while one is, no unmap is skipped,
  // so a skipped unmap never returns before an earlier unmap of the same pages has taken effect.
  xh_mapbits mb;
  unsigned unmaps_flight;
  // map-trim (xh_tasks_trim_tick): the counter at the last release of one of its threads, the maps given since its host
  // mappings were last dropped (a count to decide by, relaxed), whether it was trimmed and has not run since, and the
  // trim's hold on the entry (under T.lock: a new task does not take an entry a trim still uses).
  uint64_t last_release;
  uint32_t maps_since_trim;
  bool trimmed, trim_hold;
  // x1: whether one of its maps said where its shared cache is (x1_learn), the first stack pointer of its first thread (its name is there,
  // x1_name), and what the last "x1:" line counted.
  bool x1_known, x1_named;
  uint64_t first_sp, x1_told;
  char x1_name[32];
  uint8_t service_placed; uint32_t service_epoch;   // the vCPU + 1 its service thread was last put with (xh_cpu_place)
} task;

typedef struct {
  bool used; uint16_t task; uint16_t area; uint8_t placed; /* vCPU + 1 it was last put with */ uint32_t epoch;
  uint64_t released_at;                      // counter: its last release (perf.c, "down")
} thread;
// The epoch is kept whole (upstream 06ce786f): stored as 8 bits, 256 changes aliased and a thread that had not run in between kept its old host CPUs.
// Changed by main.c's thermal step when the vCPUs' host CPUs change: each thread is placed again at its next run.
unsigned xh_cpu_place_epoch;

static struct {
  bool available, seccomp;
  bool map_defer;                            // map-defer (default on)
  bool map_join;                             // map-join (default off): the queue joins an op to the entry before it
  bool unmap_skip;                           // unmap-skip (default on): an unmap of pages never mapped in the task is not delivered
  uint64_t trim_ticks;                       // map-trim in counter ticks; 0 = off
  unsigned trim_next;                        // where the next scan starts
  struct timespec trim_scan, trim_logged;
  uint64_t trims, trim_maps, trim_ticks_spent, trim_max_ticks, trim_reruns, trim_failed;   // since the last line
  uint64_t spin_host, spin_task;             // counter ticks: spin-host, spin-task
  uint64_t base;                             // of the stub region (XS_REGION_SIZE)
  // What tasks may use; the kernel gets `top` as xh_info.user_va_limit. iOS layout (task-va=ios): [0, base), the stub
  // region at the top. macOS layout (task-va=macos): [0, top) less the stub region (`hole`), which sits in the GPU
  // carveout every 64-bit XNU map reserves (64-448 GiB, vm_map_exec: never mapped for a task), and top is 512 GiB:
  // macOS 27's libmalloc (xzone) reserves its ranges with VM_FLAGS_FIXED at 455-512 GiB and stops the process with
  // brk when it cannot (measured on 26B131 with tasks ending at 504 GiB).
  uint64_t top;
  bool hole;
  uint64_t x1_slide;                         // the last slide learned | 1 (x1_learn), 0: none yet
  uint64_t x1_gone, x1_gone_maps, x1_conflicts;   // counts of tasks that ended since the last "x1:" line; maps of a cache page at a second slide
  struct timespec x1_tick;
  int trap_fd, sock;
  uint8_t *trap;                             // the whole trap memfd, mapped
  pid_t factory;
  pthread_mutex_t lock;                      // tables and the factory conversation
  pthread_cond_t reply;
  int reply_pid; bool reply_ready;
  task tasks[MAX_TASKS];
  thread threads[MAX_SLOTS];
  uint8_t slots[MAX_SLOTS / 8];
  pthread_t reader;
  // asoft-cache-file: what tasks that are gone had counted (task_release, under lock), the tasks told of their region, and what was given back.
  struct xs_cache_task cache_gone;
  uint64_t cache_tasks, cache_back_blocks, cache_back_calls, cache_back_ends, cache_back_wait_max;   // ends: the flush of the whole region when a task goes
  uint32_t cache_test_enomem;                // tests (XNUHOST_TEST_CACHE_ENOMEM=N): each task's first N maps fail as at vm.max_map_count
} T = { .lock = PTHREAD_MUTEX_INITIALIZER, .reply = PTHREAD_COND_INITIALIZER, .trap_fd = -1, .sock = -1 };

struct message { uint32_t kind; int32_t pid; uint32_t slot, status; };
enum { M_SPAWN = 1, M_SPAWNED, M_EXITED, M_KILL };

bool xh_tasks_available(void) { return T.available; }
bool xh_tasks_seccomp(void) { return T.seccomp; }
uint64_t xh_tasks_va_limit(void) { return T.top; }

static long futex(uint32_t *word, int op, uint32_t value, const struct timespec *timeout)
{
  return syscall(SYS_futex, word, op, value, timeout, NULL, 0);
}

// The test hook (XNUHOST_TEST_RUN_WINDOW=1; NULL in production): called once, between thread_run's last look at the line and its futex.
static void (*xh_test_run_window)(xh_vcpu *v);
static void test_run_window_once(xh_vcpu *v)
{
  static uint32_t done;
  if (!__atomic_exchange_n(&done, 1, __ATOMIC_RELAXED)) xh_cpu_test_kick_self(v);
}

// The test hook (XNUHOST_TEST_LOST_KICKS=N; 0 in production): the first N kicks are not sent.
static uint32_t xh_test_lost_kicks;

static void send_kick(int pid, uint32_t tid)
{
  if (__builtin_expect(__atomic_load_n(&xh_test_lost_kicks, __ATOMIC_RELAXED) != 0, 0)) { __atomic_sub_fetch(&xh_test_lost_kicks, 1, __ATOMIC_RELAXED); return; }
  syscall(SYS_tgkill, pid, tid, KICK_SIGNAL);
}

// The kick of the iOS thread the vCPU released, once per release. Called from thread_run's loop and from the vCPU's own signal
// handler (cpu.c, SIG_KICK and SIG_TIMER), so: no locks, no allocation, errno kept, the one tgkill behind an exchange. The record is
// the vCPU's own (xh_vcpu.run): the handler and the loop run on one thread, one interrupting the other.
// tid 0 (not known: the loop reads it from the trap page each time it comes here) sends nothing and marks nothing, so the loop's
// next pass tries again; a thread that is gone is caught by t->dead or to_host.
bool xh_run_kick(xh_vcpu *v)
{
  int saved_errno = errno;
  bool sent = false;
  uint32_t tid = v->run.tid;
  if (v->run.armed && tid && !__atomic_exchange_n(&v->run.kicked, 1, __ATOMIC_SEQ_CST)) {
    v->run.kicked_at = xh_counter();
    send_kick(v->run.pid, tid);
    sent = true;
  }
  errno = saved_errno;
  return sent;
}

static void *slot_page(uint32_t slot) { return T.trap + (uint64_t)slot * XS_SLOT_SIZE; }
static struct xs_cache_task *cache_of(const task *t) { return &((struct xs_service_page *)slot_page(t->service_slot))->cache; }

static int slot_alloc(void)
{
  for (unsigned i = 1; i < MAX_SLOTS; i++)
    if (!(T.slots[i / 8] & (1 << (i % 8)))) { T.slots[i / 8] |= (uint8_t)(1 << (i % 8)); memset(slot_page(i), 0, XS_SLOT_SIZE); return (int)i; }
  return -1;
}
static void slot_free(uint32_t slot) { T.slots[slot / 8] &= (uint8_t)~(1 << (slot % 8)); }

// ---- the factory process ------------------------------------------------------------------------
static __attribute__((noreturn)) void factory_child(uint32_t slot)
{
  struct xs_config *config = (struct xs_config *)(uintptr_t)(T.base + XS_CONFIG_OFF);
  prctl(PR_SET_PDEATHSIG, SIGKILL);
  close(T.sock);
  config->service_slot = slot;
  ((void (*)(void))(uintptr_t)T.base)();
  _exit(72);
}

static __attribute__((noreturn)) void factory_main(int sock)
{
  // Single-threaded, a copy of xnuhost as it was before it mapped the RAM. Requests in, results and
  // exits of tasks out. When xnuhost goes away the socket closes and the factory and its tasks die.
  prctl(PR_SET_PDEATHSIG, SIGKILL);
  prctl(PR_SET_NAME, "xnuhost-tasks");
  xh_life_close_in_child();         // the app's life line is the engine's alone
  T.sock = sock;
  // A task's exit wakes the loop at once (SIGCHLD through a signalfd). With the 100 ms step alone, the vCPU that
  // destroys a task (xh_task_destroy, interrupts masked) waited up to 100 ms for the report: every timer due on it
  // was that late, and the sound's 5 ms engine with it (phone 2026-11-17: stalls of 50 and 100 ms, never longer).
  sigset_t chld;
  sigemptyset(&chld);
  sigaddset(&chld, SIGCHLD);
  sigprocmask(SIG_BLOCK, &chld, NULL);
  int chld_fd = signalfd(-1, &chld, SFD_NONBLOCK | SFD_CLOEXEC);
  for (;;) {
    struct pollfd fds[2] = { { .fd = sock, .events = POLLIN }, { .fd = chld_fd, .events = POLLIN } };
    int n = poll(fds, chld_fd >= 0 ? 2 : 1, 100);
    struct pollfd p = fds[0];
    if (n > 0 && chld_fd >= 0 && (fds[1].revents & POLLIN)) {
      struct signalfd_siginfo si[8];
      while (read(chld_fd, si, sizeof si) > 0) { }
    }
    if (n > 0 && (p.revents & (POLLHUP | POLLERR))) break;
    if (n > 0 && (p.revents & POLLIN)) {
      struct message m;
      ssize_t got = recv(sock, &m, sizeof m, 0);
      if (got == 0) break;
      if (got == (ssize_t)sizeof m && m.kind == M_SPAWN) {
        pid_t pid = fork();
        if (pid == 0) { sigprocmask(SIG_UNBLOCK, &chld, NULL); if (chld_fd >= 0) close(chld_fd); factory_child(m.slot); }
        struct message r = { .kind = M_SPAWNED, .pid = pid < 0 ? -errno : pid, .slot = m.slot };
        send(sock, &r, sizeof r, MSG_NOSIGNAL);
      } else if (got == (ssize_t)sizeof m && m.kind == M_KILL) {
        kill(m.pid, SIGKILL);
      }
    }
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
      struct message r = { .kind = M_EXITED, .pid = pid, .status = (uint32_t)status };
      send(sock, &r, sizeof r, MSG_NOSIGNAL);
    }
  }
  kill(0, SIGKILL);            // the factory's process group: itself and every task
  _exit(0);
}

static void mark_dead(task *t, uint32_t status)
{
  t->dead = true;
  t->exit_status = status;
  // Whoever waits on one of its pages must look again.
  struct xs_service_page *sp = slot_page(t->service_slot);
  futex(&sp->done, FUTEX_WAKE, INT32_MAX, NULL);
  futex(&sp->ready, FUTEX_WAKE, INT32_MAX, NULL);
  for (unsigned s = 0; s < MAX_SLOTS; s++)
    if (T.threads[s].used && &T.tasks[T.threads[s].task] == t) {
      struct xs_trap_page *tp = slot_page(s);
      futex(&tp->to_host, FUTEX_WAKE, INT32_MAX, NULL);
      futex(&tp->tid, FUTEX_WAKE, INT32_MAX, NULL);
    }
}

static void task_release(task *t);

// A task process that ended by itself: nothing else records how. The kernel panics at the next new thread of such a task
// ("no task process or thread"), and its own line has the status only when a thread of the task runs again. One line, and one for
// each thread that was inside the stub's handler and had not handed its trap over. At most 8, then one every 10 s. T.lock held.
static void report_death(const task *t, unsigned index, uint32_t status)
{
  static unsigned told, skipped;
  static struct timespec last;
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  if (told >= 8 && now.tv_sec - last.tv_sec < 10) { skipped++; return; }
  told++;
  last = now;
  const unsigned sig = status & 0x7f, code = status >> 8 & 0xff;
  unsigned threads = 0, inside = 0;
  for (unsigned s = 0; s < MAX_SLOTS; s++)
    if (T.threads[s].used && T.threads[s].task == index) {
      threads++;
      inside += ((const struct xs_trap_page *)slot_page(s))->in_handler != 0;
    }
  LOGE("tasks: the process of task %u (pid %d) died unasked: %s %u%s (wait status 0x%x); %u threads, %u released, %u in the stub's handler%s",
       index, t->pid, sig ? "signal" : "exit code", sig ? sig : code, !sig && code == XS_EXIT_STUB_FAULT ? " = a fault in the stub" : !sig && code == XS_EXIT_ISLANDS ? " = its CSSC islands could not be mapped" : "",
       status, threads, __atomic_load_n(&t->running, __ATOMIC_RELAXED), inside, skipped ? " (earlier deaths not shown)" : "");
  skipped = 0;
  for (unsigned s = 0, shown = 0; s < MAX_SLOTS && shown < 4; s++) {
    if (!T.threads[s].used || T.threads[s].task != index) continue;
    const struct xs_trap_page *tp = slot_page(s);
    if (!tp->in_handler) continue;
    shown++;
    LOGE("tasks: pid %d: thread %u was in the handler for signal %u, pc 0x%llx x16 0x%llx", t->pid, tp->tid, tp->in_handler,
         (unsigned long long)tp->state.pc, (unsigned long long)tp->state.x[16]);
  }
}

static void *reader_main(void *arg)
{
  (void)arg;
  struct message m;
  while (recv(T.sock, &m, sizeof m, 0) == (ssize_t)sizeof m) {
    pthread_mutex_lock(&T.lock);
    if (m.kind == M_SPAWNED) {
      T.reply_pid = m.pid;
      T.reply_ready = true;
      pthread_cond_broadcast(&T.reply);
    } else if (m.kind == M_EXITED) {
      for (unsigned i = 0; i < MAX_TASKS; i++)
        if (T.tasks[i].used && T.tasks[i].pid == m.pid && !T.tasks[i].dead) {
          if (!__atomic_load_n(&T.tasks[i].killing, __ATOMIC_ACQUIRE) && !xh_stopping()) report_death(&T.tasks[i], i, m.status);
          mark_dead(&T.tasks[i], m.status);
          if (T.tasks[i].zombie) task_release(&T.tasks[i]);
        }
    }
    pthread_mutex_unlock(&T.lock);
  }
  if (!xh_stopping()) xh_stop(XH_HALT_PANIC, 0, "the task factory is gone");
  return NULL;
}

int xh_tasks_init(const xh_config *c)
{
  { const char *w = getenv("XNUHOST_TEST_RUN_WINDOW"); if (w && *w == '1') xh_test_run_window = test_run_window_once; }
  { const char *n = getenv("XNUHOST_TEST_LOST_KICKS"); if (n) xh_test_lost_kicks = (uint32_t)strtoul(n, NULL, 0); }
  { const char *n = getenv("XNUHOST_TEST_CACHE_ENOMEM"); if (n) T.cache_test_enomem = (uint32_t)strtoul(n, NULL, 0); }
  size_t text = (size_t)(xh_stub_blob_end - xh_stub_blob);
  if (text == 0 || text > XS_TEXT_MAX) { LOGE("tasks: bad stub blob (%zu bytes)", text); return -1; }
  T.trap_fd = (int)syscall(SYS_memfd_create, "xnuhost-traps", 1u /* MFD_CLOEXEC: the factory is forked, never exec'd; a helper xnuhost starts must not hold it */);
  if (T.trap_fd < 0 || ftruncate(T.trap_fd, (off_t)MAX_SLOTS * XS_SLOT_SIZE)) { LOGE("tasks: trap memfd: %s", strerror(errno)); return -1; }
  T.trap = mmap(NULL, (size_t)MAX_SLOTS * XS_SLOT_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, T.trap_fd, 0);
  if (T.trap == MAP_FAILED) { LOGE("tasks: map traps: %s", strerror(errno)); return -1; }

  // The stub region: high in the address space, below the host's own mappings where it can be (iOS layout). macOS
  // layout: in the GPU carveout (64-448 GiB), clear of the kernel's range (128-240 GiB, VM_MIN/MAX_KERNEL_ADDRESS).
  static const uint64_t ios[] = { 0x7e00000000ull, 0x7d00000000ull, 0x7c00000000ull, 0x7000000000ull, 0x6000000000ull };
  static const uint64_t macos[] = { 0x6000000000ull, 0x5000000000ull, 0x4000000000ull, 0x6c00000000ull };
  const bool macos_layout = c->task_va == 1;
  const uint64_t *candidates = macos_layout ? macos : ios;
  const unsigned ncandidates = macos_layout ? sizeof macos / sizeof *macos : sizeof ios / sizeof *ios;
  void *region = MAP_FAILED;
  for (unsigned i = 0; i < ncandidates && region == MAP_FAILED; i++) {
    region = mmap((void *)(uintptr_t)candidates[i], XS_REGION_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (region != MAP_FAILED && (uint64_t)(uintptr_t)region != candidates[i]) { munmap(region, XS_REGION_SIZE); region = MAP_FAILED; }
  }
  if (region == MAP_FAILED) { LOGE("tasks: no room for the stub region: %s", strerror(errno)); return -1; }
  T.base = (uint64_t)(uintptr_t)region;
  T.hole = macos_layout;
  T.top = macos_layout ? MACOS_TASK_TOP : T.base;
  uint8_t *b = region;
  if (mprotect(b, XS_TEXT_MAX, PROT_READ | PROT_WRITE) || mprotect(b + XS_CONFIG_OFF, 0x1000, PROT_READ | PROT_WRITE) ||
      mprotect(b + XS_BOOTSTACK_OFF, XS_BOOTSTACK_SIZE, PROT_READ | PROT_WRITE)) { LOGE("tasks: stub region: %s", strerror(errno)); return -1; }
  memcpy(b, xh_stub_blob, text);
  if (mprotect(b, XS_TEXT_MAX, PROT_READ | PROT_EXEC)) { LOGE("tasks: stub text not executable: %s", strerror(errno)); return -1; }
  __builtin___clear_cache((char *)b, (char *)b + text);

  struct xs_config *config = (struct xs_config *)(b + XS_CONFIG_OFF);
  config->base = T.base;
  config->ram_fd = g_mem.fd;
  config->trap_fd = T.trap_fd;
  config->kick_signal = (uint32_t)KICK_SIGNAL;
  config->depac = xh_depac;
  config->x1 = xh_x1;
#if defined(__aarch64__)
  config->pac = (getauxval(AT_HWCAP) & (1ul << 30)) != 0;          // HWCAP_PACA
#endif
  // asoft-cache-file: the table of clean pieces, read-only in every task (shared memory the factory's children inherit), and the image.
  config->cache_fd = xh_cache_fd();
  if (config->cache_fd >= 0 && mmap(b + XS_CACHE_OFF, XS_CACHE_BYTES, PROT_READ, MAP_SHARED | MAP_FIXED, xh_cache_table_fd(), 0) == MAP_FAILED) {
    LOGE("tasks: the cache table in the stub region: %s", strerror(errno));
    return -1;
  }
  config->islands_fd = -1;
  if (xh_x1_islands_fd >= 0) {
    unsigned n;
    uint64_t offset = 0;
    const x1_table_region *r = x1_table_regions(&n);
    for (unsigned i = 0; i < n && i < XS_ISLAND_REGIONS; i++) { config->regions[i] = (struct xs_island_region){ r[i].va, r[i].size, (uint32_t)offset }; offset += r[i].size; }
    config->nregions = n;
    config->islands_fd = xh_x1_islands_fd;
  }
  config->uid = c->task_uid;
  // The hand-off (stub_abi.h): how long each side spins before it sleeps. Measured with `make bench-arm64`
  // (docs/booter.md 2.6a): the defaults are what that measurement chose.
  uint64_t hz = xh_counter_hz();
  T.spin_host = (uint64_t)(c->spin_host < 0 ? XH_SPIN_HOST_US : c->spin_host) * hz / 1000000;
  T.spin_task = (uint64_t)(c->spin_task < 0 ? XH_SPIN_TASK_US : c->spin_task) * hz / 1000000;
  T.map_defer = c->map_defer != 0;
  T.map_join = c->map_join > 0;
  T.unmap_skip = c->unmap_skip != 0;
  T.trim_ticks = c->map_trim > 0 ? (uint64_t)c->map_trim * hz : 0;
  // Is the filter usable here? (qemu-user and some kernels have no seccomp.) Asked in a child so
  // that xnuhost itself never carries a filter.
  bool seccomp = false;
  pid_t probe = fork();
  if (probe == 0) {
    struct xs_filter_insn allow = { BPF_RET_K, 0, 0, SECCOMP_RET_ALLOW_ };
    struct { uint16_t length; struct xs_filter_insn *filter; } program = { 1, &allow };
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    _exit(syscall(SYS_seccomp, 1, 0, &program) == 0 ? 0 : 1);
  }
  int status = 0;
  if (probe > 0 && waitpid(probe, &status, 0) == probe) seccomp = WIFEXITED(status) && WEXITSTATUS(status) == 0;
  config->filter_length = seccomp ? xh_task_filter(config->filter, T.base, T.base + text, g_mem.fd, T.trap_fd, config->cache_fd, config->islands_fd) : 0;
  if (seccomp && !config->filter_length) { LOGE("tasks: filter construction failed"); return -1; }
  if (!seccomp) {
    LOGI("tasks: no seccomp filter on this host: `svc #0x80` is rewritten in text the kernel maps (text_fixup) and trapped as an undefined instruction; a svc in other code would reach the host");
    xh_text_fixup_svc = true;
  }

  int pair[2];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair)) { LOGE("tasks: socketpair: %s", strerror(errno)); return -1; }
  T.factory = fork();
  if (T.factory < 0) { LOGE("tasks: fork: %s", strerror(errno)); return -1; }
  if (T.factory == 0) {
    close(pair[0]);
    setpgid(0, 0);
    factory_main(pair[1]);
  }
  close(pair[1]);
  T.sock = pair[0];
  fcntl(T.sock, F_SETFD, FD_CLOEXEC);
  // xnuhost keeps the region reserved but needs none of it; leave it mapped so nothing else lands there.
  if (pthread_create(&T.reader, NULL, reader_main, NULL)) return -1;
  T.available = true;
  T.seccomp = seccomp;
  LOGI("tasks: factory pid %d, stub region 0x%llx, stub %zu bytes, filter %u instructions; hand-off spins %u us (vCPU) and %u us "
       "(iOS thread), maps %s%s", T.factory, (unsigned long long)T.base, text, config->filter_length,
       (unsigned)(T.spin_host * 1000000 / hz), (unsigned)(T.spin_task * 1000000 / hz),
       T.map_defer ? "carried by the next release (map-defer=1)" : "ordered one by one (map-defer=0)",
       T.map_defer && T.map_join ? ", each joined to the one before where one host call does both (map-join=1)" : "");
  LOGI("tasks: unmap-skip=%d: %s", T.unmap_skip ? 1 : 0, T.unmap_skip
       ? "a task_unmap of pages the engine never mapped in that task (since its last delivered unmap) is counted and not queued or ordered"
       : "every task_unmap is queued or ordered (the old behaviour)");
  if (T.trim_ticks)
    LOGI("tasks: map-trim=%d: a task none of whose threads ran for %d s, given %u or more maps since, has its host mappings dropped "
         "(up to %u tasks a second); the kernel fills again what it touches", c->map_trim, c->map_trim, XH_TRIM_MIN_MAPS, XH_TRIM_PER_SCAN);
  if (T.hole)
    LOGI("tasks: macOS layout (task-va=macos): tasks use [0, 0x%llx) less the stub region [0x%llx, 0x%llx) in the GPU carveout",
         (unsigned long long)T.top, (unsigned long long)T.base, (unsigned long long)(T.base + XS_REGION_SIZE));
  return 0;
}

void xh_tasks_shutdown(void)
{
  if (T.sock < 0) return;
  for (unsigned i = 0; i < MAX_TASKS; i++)
    if (T.tasks[i].used && !T.tasks[i].dead) { __atomic_store_n(&T.tasks[i].killing, true, __ATOMIC_RELEASE); struct message m = { .kind = M_KILL, .pid = T.tasks[i].pid }; send(T.sock, &m, sizeof m, MSG_NOSIGNAL); }
  shutdown(T.sock, SHUT_RDWR);       // the factory sees the hang-up and kills its group
  close(T.sock);
  T.sock = -1;
  if (T.factory > 0) { int status; for (int i = 0; i < 50 && waitpid(T.factory, &status, WNOHANG) == 0; i++) usleep(20000); kill(T.factory, SIGKILL); }
}

// ---- orders to a task's service thread ----------------------------------------------------------
static task *task_of(uint64_t handle)
{
  if (handle == 0 || handle > MAX_TASKS || !T.tasks[handle - 1].used) return NULL;
  return &T.tasks[handle - 1];
}

// Waits until *word is not 0, the task is dead, or the time is up. Returns 0, -ESRCH, -ETIMEDOUT.
static int wait_word(task *t, uint32_t *word, int seconds)
{
  // By the clock, not by the number of waits: a futex wait that a signal interrupts (the vCPU threads get
  // them all the time: kicks, timers) returns at once, and a hundred of those are not ten seconds.
  struct timespec now, until;
  clock_gettime(CLOCK_MONOTONIC, &until);
  until.tv_sec += seconds;
  for (;;) {
    if (__atomic_load_n(word, __ATOMIC_ACQUIRE)) return 0;
    if (t->dead) return -ESRCH;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (now.tv_sec > until.tv_sec || (now.tv_sec == until.tv_sec && now.tv_nsec >= until.tv_nsec)) return -ETIMEDOUT;
    struct timespec step = { 0, 100 * 1000 * 1000 };
    futex(word, FUTEX_WAIT, 0, &step);
  }
}

static void log_task_threads(int pid);

static void log_map_failure(task *t, const struct xs_op *op, const char *how)
{
  static unsigned told;
  if (op->result < 0 && __atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) < 16)
    LOGE("tasks: pid %d: a deferred %s (va 0x%llx, size 0x%llx, prot %u) failed %s: %lld", t->pid, op->op == XS_OP_UNMAP ? "unmap" : "map",
         (unsigned long long)op->va, (unsigned long long)op->size, op->prot, how, (long long)op->result);
}

// A taker's queued unmaps are done (or its task is gone): other releases of the task may go again. `lock` held.
static void unmaps_done(task *t)
{
  if (__atomic_load_n(&t->unmaps_out, __ATOMIC_RELAXED)) __atomic_store_n(&t->unmaps_out, false, __ATOMIC_SEQ_CST);
}

static int64_t order_hist(task *t, const struct xs_op *ops, unsigned count, bool hist);
static int64_t order(task *t, const struct xs_op *ops, unsigned count) { return order_hist(t, ops, count, true); }

// hist false: not in the order histograms (a map-trim's whole-range unmap is not one of the kernel's flushes).
static int64_t order_hist(task *t, const struct xs_op *ops, unsigned count, bool hist)
{
  struct xs_service_page *sp = slot_page(t->service_slot);
  int64_t result = 0;
  if (count > XS_OPS_MAX - XS_PENDING_MAX) return -EINVAL;
  pthread_mutex_lock(&t->lock);
  pthread_mutex_lock(&t->qlock);
  if (t->dead) { t->npending = t->nunmaps = 0; pthread_mutex_unlock(&t->qlock); pthread_mutex_unlock(&t->lock); return -ESRCH; }
  // The deferred maps and unmaps first, in their order: an unmap or protect after them must find them done.
  unsigned first = t->npending;
  memcpy(sp->ops, t->pending, first * sizeof *ops);
  if (t->nunmaps) { __atomic_store_n(&t->unmaps_out, true, __ATOMIC_SEQ_CST); t->nunmaps = 0; }   // before npending: as in thread_run
  __atomic_store_n(&t->npending, 0, __ATOMIC_SEQ_CST);
  pthread_mutex_unlock(&t->qlock);
  // A flush (no ops of its own) whose deferred queue a released thread drained while this caller waited for the lock has
  // nothing left to send to the service thread: no round trip, and no entry in the order histograms (OneiOS 1700e0ef,
  // from YMGPwcca/OneiOS bb950679). The taker that drained it has cleared unmaps_out before it let go of the lock.
  if (first == 0 && count == 0) { unmaps_done(t); pthread_mutex_unlock(&t->lock); return 0; }
  // The service thread on the ordering vCPU's host CPU, as an iOS thread is (cpu-pin): the order is then a switch
  // on that core and back, not the wake-up of another core.
  xh_vcpu *v = xh_cpu_self();
  const uint32_t epoch = __atomic_load_n(&xh_cpu_place_epoch, __ATOMIC_ACQUIRE);
  if (xh_cpu_place && v && xh_needs_place(t->service_placed, t->service_epoch, v->cpu.index, epoch)) {
    xh_cpu_place(t->pid, v->cpu.index);
    t->service_placed = (uint8_t)(v->cpu.index + 1);
    t->service_epoch = epoch;
  }
  if (count) memcpy(sp->ops + first, ops, count * sizeof *ops);
  sp->count = first + count;
  uint64_t t0 = xh_counter();
  __atomic_store_n(&sp->done, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&sp->request, 1, __ATOMIC_RELEASE);
  futex(&sp->request, FUTEX_WAKE, 1, NULL);
  struct timespec began, ended;
  clock_gettime(CLOCK_MONOTONIC, &began);
  int rc = wait_word(t, &sp->done, 10);
  clock_gettime(CLOCK_MONOTONIC, &ended);
  // An order the task's service thread takes long over, or never answers, stalls the vCPU that gave it: say which.
  long took_ms = (long)((ended.tv_sec - began.tv_sec) * 1000 + (ended.tv_nsec - began.tv_nsec) / 1000000);
  if (rc || took_ms >= 1000)
    LOGE("tasks: pid %d: order %u (va 0x%llx, size 0x%llx, prot %u) %s after %ld ms", t->pid, ops[0].op, (unsigned long long)ops[0].va,
         (unsigned long long)ops[0].size, ops[0].prot, rc ? "was not answered" : "took long: answered", took_ms);
  if (rc == -ETIMEDOUT) log_task_threads(t->pid);
  if (count && hist) {
    static const uint8_t which[] = { [XS_OP_MAP] = XP_ORDER_MAP, [XS_OP_UNMAP] = XP_ORDER_UNMAP, [XS_OP_PROTECT] = XP_ORDER_PROTECT,
                                     [XS_OP_CLONE] = XP_ORDER_CLONE, [XS_OP_EXIT] = XP_ORDER_UNMAP };
    xh_perf *p = xh_perf_self();
    if (ops[0].op <= XS_OP_EXIT && ops[0].op) xh_hist_add(&p->h[which[ops[0].op]], xh_ticks_ns(xh_counter() - t0));
  }
  if (rc) result = rc;
  else {
    for (unsigned i = 0; i < first; i++) log_map_failure(t, &sp->ops[i], "at the next order");
    for (unsigned i = 0; i < count; i++) if (sp->ops[first + i].result < 0) { result = sp->ops[first + i].result; break; }
  }
  unmaps_done(t);
  pthread_mutex_unlock(&t->lock);
  return result;
}

static int64_t task_create_one(uint64_t *handle);

int64_t xh_task_create(uint64_t *handle)
{
  if (!T.available && T.sock < 0) return -ENOSYS;
  // One creation at a time, from the choice of the table entry to the factory's answer. The wait for the
  // answer gives T.lock up; without this, a second vCPU creating a task meanwhile took the same entry (not
  // marked used yet) and the same answer: two address spaces of the kernel then shared one handle and one
  // Linux process (a new process found the memory of another one in place), and the other process was lost.
  static pthread_mutex_t creating = PTHREAD_MUTEX_INITIALIZER;
  pthread_mutex_lock(&creating);
  int64_t created = task_create_one(handle);
  pthread_mutex_unlock(&creating);
  return created;
}

static int64_t task_create_one(uint64_t *handle)
{
  pthread_mutex_lock(&T.lock);
  task *t = NULL;
  for (unsigned i = 0; i < MAX_TASKS && !t; i++) if (!T.tasks[i].used && !T.tasks[i].trim_hold) t = &T.tasks[i];
  int slot = t ? slot_alloc() : -1;
  if (slot < 0) { pthread_mutex_unlock(&T.lock); return -EAGAIN; }
  xb_free(&t->mb);                           // a leftover of the entry's last task (a late map after its release), not in use
  memset(t, 0, sizeof *t);
  pthread_mutex_init(&t->lock, NULL);
  pthread_mutex_init(&t->qlock, NULL);
  t->service_slot = (uint32_t)slot;
  t->last_release = xh_counter();
  // One boot has one shared cache at one slide: right for every task until a map of its own says otherwise.
  ((struct xs_service_page *)slot_page((uint32_t)slot))->x1_slide = __atomic_load_n(&T.x1_slide, __ATOMIC_ACQUIRE);
  struct message m = { .kind = M_SPAWN, .slot = (uint32_t)slot };
  T.reply_ready = false;
  if (send(T.sock, &m, sizeof m, MSG_NOSIGNAL) != (ssize_t)sizeof m) { slot_free((uint32_t)slot); pthread_mutex_unlock(&T.lock); return -EIO; }
  struct timespec until;
  clock_gettime(CLOCK_REALTIME, &until);
  until.tv_sec += 10;
  while (!T.reply_ready)
    if (pthread_cond_timedwait(&T.reply, &T.lock, &until)) break;
  if (!T.reply_ready || T.reply_pid <= 0) { slot_free((uint32_t)slot); pthread_mutex_unlock(&T.lock); return T.reply_ready ? T.reply_pid : -ETIMEDOUT; }
  t->pid = T.reply_pid;
  t->used = true;
  pthread_mutex_unlock(&T.lock);
  struct xs_service_page *sp = slot_page((uint32_t)slot);
  int rc = wait_word(t, &sp->ready, 10);
  if (rc || sp->setup_error) {
    LOGE("tasks: task process %d did not set up (%d, stub error %d)", t->pid, rc, sp->setup_error);
    xh_task_destroy((uint64_t)(t - T.tasks) + 1);
    return rc ? rc : sp->setup_error;
  }
  *handle = (uint64_t)(t - T.tasks) + 1;
  return 0;
}

// What every Linux thread of a task process is doing (state and system call from /proc), for the log, when
// the process does not answer: "tid state syscall-number first-arguments".
static void log_task_threads(int pid)
{
  char path[64], line[160];
  snprintf(path, sizeof path, "/proc/%d/task", pid);
  DIR *dir = opendir(path);
  if (!dir) { LOGE("tasks: pid %d: no /proc entry (%s)", pid, strerror(errno)); return; }
  struct dirent *e;
  int shown = 0;
  while ((e = readdir(dir)) != NULL && shown < 24) {
    if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
    char state = '?';
    snprintf(path, sizeof path, "/proc/%d/task/%s/stat", pid, e->d_name);
    FILE *f = fopen(path, "r");
    if (f) { if (fgets(line, sizeof line, f)) { char *close = strrchr(line, ')'); if (close && close[1] == ' ') state = close[2]; } fclose(f); }
    line[0] = 0;
    snprintf(path, sizeof path, "/proc/%d/task/%s/syscall", pid, e->d_name);
    f = fopen(path, "r");
    if (f) { if (fgets(line, 80, f)) line[strcspn(line, "\n")] = 0; fclose(f); }
    LOGE("tasks: pid %d thread %s: state %c, syscall %s", pid, e->d_name, state, line[0] ? line : "?");
    shown++;
  }
  closedir(dir);
}

// One Linux thread for the stall report: its state, the system call and kernel function it sits in, its signal masks.
static void log_thread_state(const char *what, int pid, uint32_t tid)
{
  char path[64], line[256], sys[96] = "?", wchan[64] = "?", pending[40] = "?", blocked[40] = "?";
  char state = '?';
  FILE *f;
  snprintf(path, sizeof path, "/proc/%d/task/%u/stat", pid, tid);
  if (!(f = fopen(path, "r"))) { LOGE("stall:   %s: pid %d thread %u: no /proc entry (%s)", what, pid, tid, strerror(errno)); return; }
  if (fgets(line, sizeof line, f)) { char *close = strrchr(line, ')'); if (close && close[1] == ' ') state = close[2]; }
  fclose(f);
  snprintf(path, sizeof path, "/proc/%d/task/%u/syscall", pid, tid);
  if ((f = fopen(path, "r"))) { if (fgets(sys, sizeof sys, f)) sys[strcspn(sys, "\n")] = 0; fclose(f); }
  snprintf(path, sizeof path, "/proc/%d/task/%u/wchan", pid, tid);
  if ((f = fopen(path, "r"))) { if (fgets(wchan, sizeof wchan, f)) wchan[strcspn(wchan, "\n")] = 0; fclose(f); }
  snprintf(path, sizeof path, "/proc/%d/task/%u/status", pid, tid);
  if ((f = fopen(path, "r"))) {
    while (fgets(line, sizeof line, f)) {
      if (!strncmp(line, "SigPnd:", 7)) sscanf(line + 7, "%39s", pending);
      if (!strncmp(line, "SigBlk:", 7)) sscanf(line + 7, "%39s", blocked);
    }
    fclose(f);
  }
  LOGE("stall:   %s: pid %d thread %u: state %c, in %s, syscall %s, signals pending %s blocked %s", what, pid, tid, state, wchan, sys, pending, blocked);
}

// Read without the vCPU's cooperation; the values may be a moment old.
void xh_task_stall_report(const xh_vcpu *v)
{
  log_thread_state("the vCPU", getpid(), (uint32_t)v->tid);
  if (!v->run.armed) { LOGE("stall:   not waiting for an iOS thread (xh_cpu_idle at %p)", (void *)xh_cpu_idle); return; }
  const uint32_t handle = v->run.handle;
  if (handle >= MAX_SLOTS || !T.threads[handle].used) { LOGE("stall:   waits for thread %u, which is gone", handle); return; }
  const task *t = &T.tasks[T.threads[handle].task];
  const struct xs_trap_page *tp = slot_page(handle);
  const uint64_t hz = g_info.timebase_hz, now = xh_counter();
  LOGE("stall:   waits for an iOS thread of pid %d (task %s): kick %s %llu ms ago, %u sent again; to_task %u to_host %u, "
       "%u deferred maps (done %u), unmaps out %u; last trap kind %u, pc 0x%llx lr 0x%llx (xh_cpu_idle at %p)", t->pid,
       t->dead ? "dead" : "alive", v->run.kicked ? "sent" : "not sent,",
       v->run.kicked && v->run.kicked_at ? (unsigned long long)((now - v->run.kicked_at) * 1000 / hz) : 0ull, v->run.rekicks,
       __atomic_load_n(&tp->to_task, __ATOMIC_ACQUIRE), __atomic_load_n(&tp->to_host, __ATOMIC_ACQUIRE), tp->nops, tp->ops_done,
       t->unmaps_out, tp->trap.kind, (unsigned long long)tp->state.pc, (unsigned long long)tp->state.x[30], (void *)xh_cpu_idle);
  log_thread_state("the iOS thread", t->pid, v->run.tid);
}

// True once `seconds` have passed since `since` (CLOCK_MONOTONIC).
static bool seconds_passed(const struct timespec *since, int seconds)
{
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return now.tv_sec - since->tv_sec > seconds || (now.tv_sec - since->tv_sec == seconds && now.tv_nsec >= since->tv_nsec);
}

static void cache_add(struct xs_cache_task *sum, const struct xs_cache_task *c)
{
  sum->served += c->served; sum->maps += c->maps; sum->map_pages += c->map_pages; sum->dropped += c->dropped;
  for (unsigned i = 0; i < XS_MISS_KINDS; i++) sum->miss[i] += c->miss[i];
}

// The task's slots go back to the pool. Only when its Linux process is gone: a slot is a page of the trap
// memfd that the process has mapped, and a thread of the old process that still waits on that page would
// answer the orders, or run the register state, of whoever gets the slot next. T.lock held.
static void task_release(task *t)
{
  const struct xs_service_page *sp = slot_page(t->service_slot);
  T.x1_gone += sp->x1_emulated - t->x1_told;
  T.x1_gone_maps += sp->island_maps;
  for (unsigned s = 0; s < MAX_SLOTS; s++)
    if (T.threads[s].used && T.threads[s].task == t - T.tasks) { T.threads[s].used = false; slot_free(s); }
  cache_add(&T.cache_gone, cache_of(t));
  slot_free(t->service_slot);
  pthread_mutex_lock(&t->qlock);
  xb_free(&t->mb);
  pthread_mutex_unlock(&t->qlock);
  t->used = t->zombie = false;
}

int64_t xh_task_destroy(uint64_t handle)
{
  task *t = task_of(handle);
  if (!t) return -ESRCH;
  __atomic_store_n(&t->killing, true, __ATOMIC_RELEASE);
  if (!t->dead) {
    struct message m = { .kind = M_KILL, .pid = t->pid };
    send(T.sock, &m, sizeof m, MSG_NOSIGNAL);
    kill(t->pid, SIGKILL);                 // at once; the factory's report (the reader marks it dead) is what is waited for
    // By the clock: usleep returns early whenever a signal arrives, and the vCPU threads get them all the time.
    struct timespec began, step = { 0, 2 * 1000 * 1000 };
    clock_gettime(CLOCK_MONOTONIC, &began);
    step.tv_nsec = 200 * 1000;
    const uint64_t t0 = xh_counter();
    while (!t->dead && !seconds_passed(&began, 20)) nanosleep(&step, NULL);
    xh_vcpu *v = xh_cpu_self();
    if (v) xh_hist_add(&v->perf.h[XP_DESTROY], xh_ticks_ns(xh_counter() - t0));
  }
  pthread_mutex_lock(&T.lock);
  if (t->dead) task_release(t);
  else {
    // Never seen so far. The slots stay taken until the factory reports the exit (reader_main).
    LOGE("tasks: pid %d did not die in 20 s: its slots are kept until it does", t->pid);
    t->zombie = true;
  }
  pthread_mutex_unlock(&T.lock);
  return 0;
}

static int64_t ram_offset(uint64_t phys, uint64_t size)
{
  if (phys < g_mem.phys || phys - g_mem.phys > g_mem.size || size > g_mem.size - (phys - g_mem.phys)) return -1;
  return (int64_t)(phys - g_mem.phys);
}

// The parts of [va, va + size) that are the task's (the macOS layout's stub region cut out): -1 when the range is not
// page-aligned or reaches past T.top, else how many (0 to 2) in part[] as {va, size}.
static int user_parts(uint64_t va, uint64_t size, uint64_t part[2][2])
{
  if (!size || ((va | size) & (g_info.host_page_size - 1)) || va >= T.top || size > T.top - va) return -1;
  const uint64_t end = va + size, lo = T.hole ? T.base : T.top, hi = T.hole ? T.base + XS_REGION_SIZE : T.top;
  int n = 0;
  if (va < lo) { part[n][0] = va; part[n][1] = (end < lo ? end : lo) - va; n++; }
  if (end > hi) { const uint64_t from = va > hi ? va : hi; part[n][0] = from; part[n][1] = end - from; n++; }
  return n;
}

// A range a task may map: all of it the task's.
static bool user_range(uint64_t va, uint64_t size)
{
  uint64_t part[2][2];
  return user_parts(va, size, part) == 1 && part[0][0] == va && part[0][1] == size;
}

// The deferred queue joins an op to the one before it where one host call does both (map-join=1; host-overhead, 2026-11-15):
// on the phone the kernel's maps and unmaps were 331,008 and 414,758 per 30 s, each an mmap or munmap of one page in the task
// (30-50 us there with the task's mmap_lock taken for writing), and many come in runs: the pmap flushes a range one page
// at a time (madvise, the pageout's reference clearing), and a fault that changes an entry is an unmap of the page and,
// at the return, the map of the same page again. xs_queue_join (stub_abi.h) is the rule, unit-tested on the build host.
// qlock held. Returns true when `op` went into the last entry (*saved: that entry as it was, for a take-back).
static bool queue_join(task *t, const struct xs_op *op, struct xs_op *saved)
{
  if (!t->npending) return false;
  struct xs_op *last = &t->pending[t->npending - 1];
  struct xs_op before = *last;
  if (!xs_queue_join(last, op)) return false;
  if (saved) *saved = before;
  return true;
}

// CSSC islands (x1_table.h): an executable map of a page the engine put branches in says where the task has the shared cache. Written to the
// task's service page before the map is queued, so before any of its threads can branch into the gap through it.
static void x1_learn(task *t, uint64_t va, uint64_t size, uint64_t offset)
{
  uint64_t slide;
  const bool known = __atomic_load_n(&t->x1_known, __ATOMIC_ACQUIRE);
  for (uint64_t at = 0; at < size; at += X1_TABLE_PAGE) {
    if (x1_table_slide((offset + at) / X1_TABLE_PAGE, (const uint32_t *)(g_mem.host + offset + at), va + at, &slide)) {
      struct xs_service_page *sp = slot_page(t->service_slot);
      if (!known) {
        __atomic_store_n(&sp->x1_slide, slide | 1, __ATOMIC_RELEASE);
        __atomic_store_n(&t->x1_known, true, __ATOMIC_RELEASE);
        if (__atomic_exchange_n(&T.x1_slide, slide | 1, __ATOMIC_ACQ_REL) != (slide | 1)) LOGI("x1: islands: pid %d has the shared cache at slide 0x%llx", t->pid, (unsigned long long)slide);
      } else if (__atomic_load_n(&sp->x1_slide, __ATOMIC_RELAXED) != (slide | 1) && !__atomic_fetch_add(&T.x1_conflicts, 1, __ATOMIC_RELAXED))
        LOGE("x1: islands: pid %d maps the shared cache at a second slide, 0x%llx: its islands are at the first", t->pid, (unsigned long long)slide);
      return;
    }
    if (known) return;
  }
}

int64_t xh_task_map(uint64_t handle, uint64_t va, uint64_t size, uint32_t prot, uint64_t phys)
{
  task *t = task_of(handle);
  int64_t offset = ram_offset(phys, size);
  if (!t) return -ESRCH;
  if (offset < 0 || !user_range(va, size)) return -EINVAL;
  struct xs_op op = { .op = XS_OP_MAP, .prot = prot, .va = va, .size = size, .offset = (uint64_t)offset };
  xh_perf *p = xh_perf_self();
  if (T.trim_ticks) __atomic_add_fetch(&t->maps_since_trim, 1, __ATOMIC_RELAXED);
  if (xh_x1_islands_fd >= 0 && (prot & XH_PROT_EXEC)) x1_learn(t, va, size, (uint64_t)offset);
  // unmap-skip: the pages count as mapped from the qlock hold in which the map is queued or ordered (below), before either:
  // an unmap that comes after sees them. Every host mapping of the task comes from this function (hostcalls.c is its only caller).
  if (T.map_defer) {
    // A TLB fill: it must be in place before any thread of the task touches the page again through this entry,
    // and before any later unmap or protect of the task; the queue gives both (task.npending). A fill that comes
    // late only costs the toucher one more fault, which the kernel fills again.
    pthread_mutex_lock(&t->qlock);
    if (T.unmap_skip) xb_set(&t->mb, T.top, va, size);
    bool joined = T.map_join && !t->dead && queue_join(t, &op, NULL);
    bool queued = joined || (!t->dead && t->npending < XS_PENDING_MAX);
    if (queued && !joined) { t->pending[t->npending] = op; __atomic_store_n(&t->npending, t->npending + 1, __ATOMIC_SEQ_CST); }   // read by releases without qlock
    pthread_mutex_unlock(&t->qlock);
    if (queued) { p->maps_deferred++; p->ops_joined += joined; return 0; }
    if (t->dead) return -ESRCH;
  }
  p->maps_ordered++;
  if (!T.map_defer && T.unmap_skip) {
    pthread_mutex_lock(&t->qlock);
    xb_set(&t->mb, T.top, va, size);
    pthread_mutex_unlock(&t->qlock);
  }
  const int64_t rc = order(t, &op, 1);
  if (T.unmap_skip) {
    // An unmap of these pages that was delivered while this order waited for the task's lock ran before the map: the map is
    // in place and that unmap cleared the bits. Set again, now that the order is done.
    pthread_mutex_lock(&t->qlock);
    xb_set(&t->mb, T.top, va, size);
    pthread_mutex_unlock(&t->qlock);
  }
  return rc;
}

// ---- asoft-cache-file (cachefile.h, stub_abi.h) ----
int64_t xh_task_cache(uint64_t handle, const struct xh_cache_region *r)
{
  task *t = task_of(handle);
  if (!t || t->dead) return -ESRCH;
  struct xs_cache_task *c = cache_of(t);
  uint64_t slide = 0;
  uint32_t level = 0;
  const int rc = xh_cache_region(r, &slide, &level);
  if (rc) return rc;
  if (__atomic_load_n(&c->ready, __ATOMIC_ACQUIRE)) return -EALREADY;       // once in a task's life: blocks given back stay the kernel's
  c->slide = slide;
  c->level = level;
  c->test_enomem = T.cache_test_enomem;
  for (unsigned i = 0; i < 64; i++) __atomic_store_n(&c->granted[i], r->nested[i], __ATOMIC_SEQ_CST);
  __atomic_store_n(&c->ready, 1, __ATOMIC_SEQ_CST);
  __atomic_add_fetch(&T.cache_tasks, 1, __ATOMIC_RELAXED);
  return 0;
}

// An unmap of the task's own range: the blocks of the shared region it touches are the kernel's from here on, for the life of the task.
// XNU makes a block the task's own (pmap_unnest: a write to it, a changed protection, a map over it) before it enters another page there,
// and that sends this unmap; what the image holds is then no longer what the task must see. Returns true when a block was given back:
// *va and *size then cover whole blocks, and the unmap must be carried out whatever unmap-skip knows (the stub's maps are not in mb).
// On return no thread of the task maps from the image in those blocks any more (struct xs_cache_task says why); what is mapped goes
// with the unmap that follows.
static bool cache_give_back(task *t, uint64_t *va, uint64_t *size)
{
  struct xs_cache_task *c = cache_of(t);
  const uint64_t end = *va + *size, top = XS_CACHE_REGION + XS_CACHE_SPAN;
  if (!__atomic_load_n(&c->ready, __ATOMIC_ACQUIRE) || end <= XS_CACHE_REGION || *va >= top) return false;
  const uint64_t from = *va > XS_CACHE_REGION ? (*va - XS_CACHE_REGION) / XS_CACHE_BLOCK : 0;
  const uint64_t to = ((end < top ? end : top) - XS_CACHE_REGION + XS_CACHE_BLOCK - 1) / XS_CACHE_BLOCK;      // exclusive
  unsigned blocks = 0;
  for (uint64_t b = from; b < to;) {
    const unsigned bit = b % 64, n = to - b < 64 - bit ? (unsigned)(to - b) : 64 - bit;
    const uint64_t mask = (n == 64 ? ~0ull : (1ull << n) - 1) << bit;
    blocks += (unsigned)__builtin_popcountll(__atomic_fetch_and(&c->granted[b / 64], ~mask, __ATOMIC_SEQ_CST) & mask);
    b += n;
  }
  if (!blocks) return false;
  const uint64_t t0 = xh_counter();
  struct timespec began, step = { 0, 20 * 1000 };
  clock_gettime(CLOCK_MONOTONIC, &began);
  for (unsigned spins = 0; __atomic_load_n(&c->busy, __ATOMIC_SEQ_CST) && !t->dead; spins++) {
    if (spins < 2000) { __asm__ volatile("yield"); continue; }
    nanosleep(&step, NULL);
    if (seconds_passed(&began, 10)) {
      LOGE("cache-file: pid %d: a thread is in its map of the image for 10 s; the unmap of 0x%llx goes on without it", t->pid, (unsigned long long)*va);
      break;
    }
  }
  const uint64_t waited = xh_counter() - t0;
  if (waited > __atomic_load_n(&T.cache_back_wait_max, __ATOMIC_RELAXED)) __atomic_store_n(&T.cache_back_wait_max, waited, __ATOMIC_RELAXED);
  if (*va <= XS_CACHE_REGION && end >= top) __atomic_add_fetch(&T.cache_back_ends, 1, __ATOMIC_RELAXED);
  else {
    __atomic_add_fetch(&T.cache_back_blocks, blocks, __ATOMIC_RELAXED);
    __atomic_add_fetch(&T.cache_back_calls, 1, __ATOMIC_RELAXED);
  }
  const uint64_t lo = XS_CACHE_REGION + from * XS_CACHE_BLOCK, hi = XS_CACHE_REGION + to * XS_CACHE_BLOCK;
  const uint64_t start = lo < *va ? lo : *va, stop = hi > end ? hi : end;
  *va = start;
  *size = stop - start;
  return true;
}

// SIGBUS in a task: under a map of the image it means the file was cut short or the storage failed. The fault goes to the kernel like
// any other (its own path reads the page again, or tells the program); the piece is not mapped again by anybody.
static void cache_bus(const task *t, const struct xh_trap *trap)
{
  const struct xs_cache_task *c = cache_of(t);
  if (trap->kind != XH_TRAP_FAULT || (trap->esr & 0x3f) == 0x21 || !__atomic_load_n(&c->ready, __ATOMIC_ACQUIRE)) return;    // 0x21: alignment
  xh_cache_bus_error(t->pid, c->slide, trap->far);
}

void xh_tasks_cache_log(void)
{
  unsigned pieces, good, bad, live = 0;
  if (!T.available || !xh_cache_level()) return;
  static struct xs_cache_task sum;           // main thread only
  static uint64_t last;
  pthread_mutex_lock(&T.lock);
  sum = T.cache_gone;
  for (unsigned i = 0; i < MAX_TASKS; i++)
    if (T.tasks[i].used) { const struct xs_cache_task *c = cache_of(&T.tasks[i]); live += c->ready != 0; cache_add(&sum, c); }
  pthread_mutex_unlock(&T.lock);
  xh_cache_counts(&pieces, &good, &bad);
  LOGI("cache-file: since the start: %llu faults served in the task from the image (+%llu), %llu maps of %llu MiB; to the kernel: %llu block not shared, %llu not in the "
       "table, %llu chunk not checked yet, %llu access, %llu map refused; %llu tasks told their region (%u live), %llu blocks of 2 MiB given back to the kernel in %llu "
       "unmaps and whole regions %llu times (longest wait %llu us), all mappings dropped at ENOMEM %llu times; pieces: %u of %u checked, %u unreadable",
       (unsigned long long)sum.served, (unsigned long long)(sum.served - last), (unsigned long long)sum.maps, (unsigned long long)(sum.map_pages >> 8),
       (unsigned long long)sum.miss[XS_MISS_GRANT], (unsigned long long)sum.miss[XS_MISS_TABLE], (unsigned long long)sum.miss[XS_MISS_UNCHECKED],
       (unsigned long long)sum.miss[XS_MISS_ACCESS], (unsigned long long)sum.miss[XS_MISS_MMAP], (unsigned long long)T.cache_tasks, live,
       (unsigned long long)T.cache_back_blocks, (unsigned long long)T.cache_back_calls, (unsigned long long)T.cache_back_ends, (unsigned long long)(xh_ticks_ns(T.cache_back_wait_max) / 1000),
       (unsigned long long)sum.dropped, good, pieces, bad);
  last = sum.served;
}

static int64_t task_unmap(uint64_t handle, uint64_t va, uint64_t size, bool nested);
int64_t xh_task_unmap(uint64_t handle, uint64_t va, uint64_t size) { return task_unmap(handle, va, size, false); }
int64_t xh_task_unmap_nested(uint64_t handle, uint64_t va, uint64_t size) { return task_unmap(handle, va, size, true); }

static int64_t task_unmap(uint64_t handle, uint64_t va, uint64_t size, bool nested)
{
  task *t = task_of(handle);
  if (!t) return -ESRCH;
  // nested: only pages the kernel put there matter (a page of RAM over the image's), and unmap-skip knows those.
  const bool gave = !nested && size && va + size > va && cache_give_back(t, &va, &size);
  // The kernel's flushes run to xh_info.user_va_limit and ignore the result: in the macOS layout a range across the
  // stub region is carried out around it, and one inside it is nothing of the task's.
  uint64_t part[2][2];
  const int n = user_parts(va, size, part);
  if (n < 0) return -EINVAL;
  if (n == 0) return 0;
  struct xs_op op[2];
  for (int i = 0; i < n; i++) op[i] = (struct xs_op){ .op = XS_OP_UNMAP, .va = part[i][0], .size = part[i][1] };
  xh_perf *p = xh_perf_self();
  bool counted = false;                     // unmap-skip: this unmap is in unmaps_flight until it is queued or its order is done
  if (T.unmap_skip) {
    // Skipped when no page of the range may be mapped in the task's process (mapbits.h) and no earlier unmap of the task is
    // still being carried out by an order (it may be one of these pages' own: the kernel must not see this flush return
    // before that one took effect). Otherwise the bits of the range are cleared here, in the same qlock hold, and the
    // unmap goes on as before: a map that comes after sets them again, under qlock, before it is queued or ordered.
    pthread_mutex_lock(&t->qlock);
    bool any = gave || t->dead || t->mb.all || __atomic_load_n(&t->unmaps_flight, __ATOMIC_ACQUIRE) != 0;
    for (int i = 0; i < n && !any; i++) any = xb_any(&t->mb, op[i].va, op[i].size);
    if (!any) {
      pthread_mutex_unlock(&t->qlock);
      p->unmaps_skipped++;
      return 0;
    }
    for (int i = 0; i < n; i++) xb_clear(&t->mb, op[i].va, op[i].size);
    __atomic_add_fetch(&t->unmaps_flight, 1, __ATOMIC_SEQ_CST);
    counted = true;
    pthread_mutex_unlock(&t->qlock);
  }
  if (T.map_defer) {
    // A TLB flush: once it returns, no thread of the task may use the old mapping. A task none of whose threads is
    // released (task.running == 0) uses nothing until its next release, which carries out the queue first; an order
    // given meanwhile takes the queue first too. So it waits in the queue, after the maps queued before it. Whoever
    // takes it holds back the task's other releases until it is done (task.unmaps_out). A full queue: ordered, and the
    // order takes the queue first.
    pthread_mutex_lock(&t->qlock);
    bool queued = false;
    bool joined = false;
    struct xs_op saved;
    const unsigned k = t->npending;
    // A range across the macOS stub region is two entries and is never joined. A single one joined to the last entry:
    // npending stays (it is not 0, so a release that counts itself after the load below sees the queue and takes it, under
    // qlock, with this unmap in it). nunmaps counts the unmap either way: after a join it is one more than the unmaps in
    // the queue, and a map that joined over an unmap leaves it above 0 with none left; it is only compared with 0 (a taker
    // then holds the task's other releases until its batch is done: more than needed, never less).
    if (n == 1 && T.map_join && !t->dead) joined = queue_join(t, &op[0], &saved);
    if (!t->dead && (joined || k + (unsigned)n <= XS_PENDING_MAX)) {
      if (!joined) for (int i = 0; i < n; i++) t->pending[k + i] = op[i];
      t->nunmaps += (unsigned)n;
      __atomic_store_n(&t->npending, joined ? k : k + (unsigned)n, __ATOMIC_SEQ_CST);
      queued = __atomic_load_n(&t->running, __ATOMIC_SEQ_CST) == 0;
      // A thread is counted: take the unmap back (a release that saw it waits for qlock to take the queue).
      if (!queued) {
        t->nunmaps -= (unsigned)n;
        if (joined) t->pending[k - 1] = saved;
        __atomic_store_n(&t->npending, k, __ATOMIC_SEQ_CST);
        joined = false;
      }
    }
    pthread_mutex_unlock(&t->qlock);
    if (queued) {
      if (counted) __atomic_sub_fetch(&t->unmaps_flight, 1, __ATOMIC_SEQ_CST);     // in the queue: a release or an order carries it, as before
      p->unmaps_deferred++; p->ops_joined += joined; return 0;
    }
    if (t->dead) { if (counted) __atomic_sub_fetch(&t->unmaps_flight, 1, __ATOMIC_SEQ_CST); return -ESRCH; }
  }
  p->unmaps_ordered++;
  const int64_t rc = order(t, op, (unsigned)n);
  if (counted) __atomic_sub_fetch(&t->unmaps_flight, 1, __ATOMIC_SEQ_CST);
  return rc;
}

// map-trim (2026-12-09, macOS 27 on the S25 Ultra): the host keeps every page a task touched mapped in its Linux process,
// one VMA per 4 KiB page, until the kernel flushes it. With macOS's ~520 processes that was 4.8 million VMAs, 1.44 GB of
// the host's unreclaimable slab (vm_area_struct 969 MB, vma_lock 311 MB, maple_node 159 MB), and 1.24 GB of page tables,
// while host MemAvailable stayed at 0.5-0.8 GB and the host kept 1.2-1.9 GB of the guest's RAM in swap. Most of those
// processes sleep for minutes. The host mappings are a TLB (hosted_pmap.h: a fault fills the page from the pmap's
// tables, a flush unmaps), so dropping all of them is always allowed: a trim never adds a mapping, and a task that runs
// again faults and the kernel fills what it touches; a copy into it from the kernel (task_write) gets EFAULT and fills.
// Every second, from the main loop: up to XH_TRIM_PER_SCAN tasks that are not running, whose last release is map-trim
// seconds old and that were given XH_TRIM_MIN_MAPS or more maps since their last trim, get one order that unmaps their
// whole range (around the macOS stub region, as the kernel's whole-range flushes are).
void xh_tasks_trim_tick(void)
{
  if (!T.available || !T.trim_ticks) return;
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  if (T.trim_scan.tv_sec && now.tv_sec == T.trim_scan.tv_sec) return;
  T.trim_scan = now;
  if (!T.trim_logged.tv_sec) T.trim_logged = now;
  uint64_t part[2][2];
  const int n = user_parts(0, T.top, part);
  if (n <= 0) return;
  struct xs_op op[2];
  for (int i = 0; i < n; i++) op[i] = (struct xs_op){ .op = XS_OP_UNMAP, .va = part[i][0], .size = part[i][1] };
  const uint64_t at = xh_counter();
  unsigned done = 0;
  for (unsigned k = 0; k < MAX_TASKS && done < XH_TRIM_PER_SCAN; k++) {
    const unsigned i = (T.trim_next + k) % MAX_TASKS;
    task *t = &T.tasks[i];
    if (!t->used) continue;
    pthread_mutex_lock(&T.lock);
    const uint32_t maps = __atomic_load_n(&t->maps_since_trim, __ATOMIC_RELAXED);
    const uint64_t last = __atomic_load_n(&t->last_release, __ATOMIC_RELAXED);
    const bool take = t->used && !t->dead && !t->zombie && !__atomic_load_n(&t->running, __ATOMIC_SEQ_CST) &&
                      maps >= XH_TRIM_MIN_MAPS && at > last && at - last >= T.trim_ticks;
    if (take) t->trim_hold = true;
    pthread_mutex_unlock(&T.lock);
    if (!take) continue;
    // Zeroed before the order: a map given while it runs counts towards the next trim.
    __atomic_store_n(&t->maps_since_trim, 0, __ATOMIC_RELAXED);
    const uint64_t t0 = xh_counter();
    const int64_t rc = order_hist(t, op, (unsigned)n, false);
    const uint64_t spent = xh_counter() - t0;
    if (rc == 0) __atomic_store_n(&t->trimmed, true, __ATOMIC_RELAXED);
    pthread_mutex_lock(&T.lock);
    t->trim_hold = false;
    pthread_mutex_unlock(&T.lock);
    if (rc) T.trim_failed++;
    else { T.trims++; T.trim_maps += maps; }
    T.trim_ticks_spent += spent;
    if (spent > T.trim_max_ticks) T.trim_max_ticks = spent;
    T.trim_next = i + 1;
    done++;
  }
  if (now.tv_sec - T.trim_logged.tv_sec >= 60) {
    const uint64_t reruns = __atomic_exchange_n(&T.trim_reruns, 0, __ATOMIC_RELAXED);
    if (T.trims || T.trim_failed || reruns)
      LOGI("tasks: map-trim: %llu idle tasks' host mappings dropped in %lld s (%llu maps given them since their last trim; %llu failed), "
           "%llu ms in all, the longest %llu ms; %llu trimmed tasks ran again", (unsigned long long)T.trims,
           (long long)(now.tv_sec - T.trim_logged.tv_sec), (unsigned long long)T.trim_maps, (unsigned long long)T.trim_failed,
           (unsigned long long)(xh_ticks_ns(T.trim_ticks_spent) / 1000000), (unsigned long long)(xh_ticks_ns(T.trim_max_ticks) / 1000000),
           (unsigned long long)reruns);
    T.trims = T.trim_maps = T.trim_ticks_spent = T.trim_max_ticks = T.trim_failed = 0;
    T.trim_logged = now;
  }
}

// The name of a task's program: its first thread starts with sp at { Mach-O header, argc, argv[0], ... } (the kernel's exec), which
// stays there. "?" for a task that did not start that way (a fork) or whose stack is not in its host mappings now (asked again next time).
static const char *x1_name(task *t)
{
  if (t->x1_named) return t->x1_name;
  uint64_t head[3] = { 0 };
  char arg[256] = "";
  struct iovec local = { head, sizeof head }, remote = { (void *)(uintptr_t)t->first_sp, sizeof head };
  if (!t->first_sp || process_vm_readv(t->pid, &local, 1, &remote, 1, 0) != sizeof head) return "?";
  if (!head[0] || (head[0] & 0xfff) || !head[1] || head[1] > 4096 || head[2] < t->first_sp || head[2] - t->first_sp > 1 << 20) { t->x1_named = true; strcpy(t->x1_name, "?"); return t->x1_name; }
  local = (struct iovec){ arg, sizeof arg - 1 };
  // not past the end of its page: the next one may not be mapped, and then nothing would be read
  const uint64_t room = 4096 - (head[2] & 4095);
  if (local.iov_len > room) local.iov_len = room;
  remote = (struct iovec){ (void *)(uintptr_t)head[2], local.iov_len };
  if (process_vm_readv(t->pid, &local, 1, &remote, 1, 0) <= 0) return "?";
  const char *base = strrchr(arg, '/');
  base = base ? base + 1 : arg;
  unsigned n = 0;
  for (; base[n] && n < sizeof t->x1_name - 1; n++) t->x1_name[n] = base[n] > ' ' && base[n] < 127 ? base[n] : '_';
  t->x1_name[n] = 0;
  t->x1_named = true;
  return t->x1_name;
}

// "x1: 10 s: N emulated (name[pid] N1, ...)": the arm64e.x1 instructions the stub emulated from SIGILL (some microseconds each), the tasks and
// the sites with the most. With islands: how often a run of them was mapped, and the pages fixed so far.
void xh_tasks_x1_tick(bool last)
{
  if (!T.available || !xh_x1) return;
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  if (!T.x1_tick.tv_sec) T.x1_tick = now;
  const long long seconds = (long long)(now.tv_sec - T.x1_tick.tv_sec);
  if (seconds < 10 && !last) return;
  T.x1_tick = now;
  enum { TOP = 6, SITES = 64 };
  struct { task *t; uint64_t n; } top[TOP] = { { 0 } };
  struct { uint64_t pc, n; uint32_t word; bool cache; } site[SITES + 1] = { { 0 } };
  unsigned nsites = 0;
  static uint64_t maps_told;
  pthread_mutex_lock(&T.lock);
  uint64_t total = T.x1_gone, maps = T.x1_gone_maps;
  T.x1_gone = 0;
  for (unsigned i = 0; i < MAX_TASKS; i++) {
    task *t = &T.tasks[i];
    if (!t->used) continue;
    struct xs_service_page *sp = slot_page(t->service_slot);
    const uint64_t have = __atomic_load_n(&sp->x1_emulated, __ATOMIC_RELAXED), n = have - t->x1_told;
    maps += sp->island_maps;
    t->x1_told = have;
    if (!n) continue;
    total += n;
    unsigned k = TOP;
    while (k && n > top[k - 1].n) { if (k < TOP) top[k] = top[k - 1]; k--; }
    if (k < TOP) { top[k].t = t; top[k].n = n; }
    for (unsigned s = 0; s < XS_X1_SITES; s++) {
      const uint32_t count = __atomic_exchange_n(&sp->x1_sites[s].count, 0, __ATOMIC_RELAXED);
      if (count < 16) continue;
      uint64_t pc = sp->x1_sites[s].pc;
      const uint64_t slide = sp->x1_slide;
      const bool cache = (slide & 1) && pc - slide + 1 - 0x180000000ull < 0x200000000ull;       // said unslid
      if (cache) pc -= slide & ~1ull;
      unsigned q = 0;
      while (q < nsites && site[q].pc != pc) q++;
      if (q == nsites) { if (nsites == SITES) continue; nsites++; site[q].pc = pc; site[q].word = sp->x1_sites[s].word; site[q].cache = cache; site[q].n = 0; }
      site[q].n += count;
    }
  }
  char line[1024];
  size_t at = 0;
#define SAY(...) do { if (at < sizeof line) { const int w = snprintf(line + at, sizeof line - at, __VA_ARGS__); if (w > 0) at += (size_t)w; } } while (0)
  line[0] = 0;
  for (unsigned k = 0; k < TOP && top[k].t; k++) SAY("%s%s[%d] %llu", k ? ", " : " (", x1_name(top[k].t), top[k].t->pid, (unsigned long long)top[k].n);
  if (at) SAY(")");
  pthread_mutex_unlock(&T.lock);
  for (unsigned k = 0; k < 6; k++) {
    unsigned best = SITES;
    for (unsigned q = 0; q < nsites; q++) if (site[q].n && (best == SITES || site[q].n > site[best].n)) best = q;
    if (best == SITES) break;
    SAY("%s%s0x%llx %s %llu", k ? ", " : "; sites ", site[best].cache ? "cache " : "", (unsigned long long)site[best].pc, x1_class_name(x1_classify(site[best].word)), (unsigned long long)site[best].n);
    site[best].n = 0;
  }
  if (xh_x1_islands_fd >= 0) {
    const x1_table_stats s = x1_table_counts();
    SAY("; islands: %llu runs mapped, %llu pages fixed with %llu branches in all, %llu pages with CSSC words not in the table", (unsigned long long)(maps - maps_told),
        (unsigned long long)s.pages, (unsigned long long)s.sites, (unsigned long long)s.unlisted);
  }
#undef SAY
  if (total || maps != maps_told) LOGI("x1: %lld s: %llu emulated%s", seconds, (unsigned long long)total, line);
  maps_told = maps;
}

int64_t xh_task_protect(uint64_t handle, uint64_t va, uint64_t size, uint32_t prot)
{
  task *t = task_of(handle);
  if (!t) return -ESRCH;
  uint64_t part[2][2];
  const int n = user_parts(va, size, part);
  if (n < 0) return -EINVAL;
  struct xs_op op[2];
  for (int i = 0; i < n; i++) op[i] = (struct xs_op){ .op = XS_OP_PROTECT, .prot = prot, .va = part[i][0], .size = part[i][1] };
  return n ? order(t, op, (unsigned)n) : 0;
}

// The deferred maps and unmaps of a task, ordered now (before a read or write of its memory from outside), and the
// unmaps a taker is carrying out waited for: a read through a mapping the kernel has flushed would see a page that
// may be another's by now, where it must fault (EFAULT, and the kernel fills the page).
static void flush_pending(task *t)
{
  if (__atomic_load_n(&t->npending, __ATOMIC_RELAXED)) order(t, NULL, 0);
  else if (__atomic_load_n(&t->unmaps_out, __ATOMIC_ACQUIRE)) { pthread_mutex_lock(&t->lock); pthread_mutex_unlock(&t->lock); }
}

#define KVA_AGAIN 100
int64_t xh_task_read(uint64_t handle, uint64_t va, void *buffer, uint64_t size)
{
  task *t = task_of(handle);
  if (!t || t->dead) return -ESRCH;
  flush_pending(t);
  struct iovec local = { buffer, size }, remote = { (void *)(uintptr_t)va, size };
  // The kernel's buffer may be in its own range, whose host mappings a flush gives back (mem.c): a system call does not
  // fault there, it fails or stops short. Mapped first, and again when a flush came between: a round of slices is some
  // fifty of them (mem.c), each moving the generation.
  ssize_t n;
  for (int again = 0;; again++) {
    const uint32_t gen = xh_kva_generation();
    xh_kva_touch(buffer, size);
    n = process_vm_readv(t->pid, &local, 1, &remote, 1, 0);
    if (n == (ssize_t)size || xh_kva_generation() == gen || again == KVA_AGAIN) break;
  }
  return n < 0 ? -errno : n;
}

int64_t xh_task_write(uint64_t handle, uint64_t va, const void *buffer, uint64_t size)
{
  task *t = task_of(handle);
  if (!t || t->dead) return -ESRCH;
  flush_pending(t);
  struct iovec local = { (void *)(uintptr_t)buffer, size }, remote = { (void *)(uintptr_t)va, size };
  ssize_t n;
  for (int again = 0;; again++) {              // as in xh_task_read
    const uint32_t gen = xh_kva_generation();
    xh_kva_touch(buffer, size);
    n = process_vm_writev(t->pid, &local, 1, &remote, 1, 0);
    if (n == (ssize_t)size || xh_kva_generation() == gen || again == KVA_AGAIN) break;
  }
  return n < 0 ? -errno : n;
}

// ---- threads ------------------------------------------------------------------------------------
int64_t xh_thread_create(uint64_t handle, uint64_t *out)
{
  task *t = task_of(handle);
  if (!t) return -ESRCH;
  pthread_mutex_lock(&T.lock);
  int area = -1;
  for (unsigned i = 0; i < XS_MAX_THREADS && area < 0; i++)
    if (!(t->areas[i / 8] & (1 << (i % 8)))) area = (int)i;
  int slot = area >= 0 ? slot_alloc() : -1;
  if (slot < 0) { pthread_mutex_unlock(&T.lock); return -EAGAIN; }
  t->areas[area / 8] |= (uint8_t)(1 << (area % 8));
  T.threads[slot] = (thread){ .used = true, .task = (uint16_t)(t - T.tasks), .area = (uint16_t)area };
  pthread_mutex_unlock(&T.lock);

  struct xs_trap_page *tp = slot_page((uint32_t)slot);
  struct xs_op op = { .op = XS_OP_CLONE, .va = (uint64_t)area, .offset = (uint64_t)slot * XS_SLOT_SIZE };
  int64_t rc = order(t, &op, 1);
  if (!rc) {
    rc = wait_word(t, &tp->to_host, 10);             // its first stop (XH_TRAP_BOOT)
    // The clone was answered and the new thread never reported: say what the host knows about it.
    if (rc) LOGE("tasks: pid %d: the thread made in area %d did not reach its first stop (%s): tid %u, the process is %s",
                 t->pid, area, rc == -ESRCH ? "the task died" : "10 s", __atomic_load_n(&tp->tid, __ATOMIC_ACQUIRE),
                 kill(t->pid, 0) == 0 ? "there" : "gone");
  }
  if (rc) {
    pthread_mutex_lock(&T.lock);
    t->areas[area / 8] &= (uint8_t)~(1 << (area % 8));
    T.threads[slot].used = false;
    slot_free((uint32_t)slot);
    pthread_mutex_unlock(&T.lock);
    return rc;
  }
  *out = (uint64_t)slot;
  return 0;
}

static thread *thread_of(uint64_t handle)
{
  return handle < MAX_SLOTS && T.threads[handle].used ? &T.threads[handle] : NULL;
}

int64_t xh_thread_destroy(uint64_t handle)
{
  thread *th = thread_of(handle);
  if (!th) return -ESRCH;
  task *t = &T.tasks[th->task];
  struct xs_trap_page *tp = slot_page((uint32_t)handle);
  if (!t->dead) {
    // The thread is stopped in the stub's handler (the kernel destroys only threads that trapped).
    tp->command = XS_EXIT;
    __atomic_store_n(&tp->to_task, 1, __ATOMIC_RELEASE);
    futex(&tp->to_task, FUTEX_WAKE, 1, NULL);
    // Linux zeroes tid when the thread is gone. Waited for by the clock (an interrupted futex wait returns at
    // once): until then the thread still has this slot's page, and the slot must not go to another thread,
    // whose register state it would take and run in this task's address space.
    struct timespec began, step = { 0, 20 * 1000 * 1000 };
    clock_gettime(CLOCK_MONOTONIC, &began);
    uint32_t tid;
    while ((tid = __atomic_load_n(&tp->tid, __ATOMIC_ACQUIRE)) != 0 && !t->dead && !seconds_passed(&began, 10))
      futex(&tp->tid, FUTEX_WAIT, tid, &step);
    if (tid != 0 && !t->dead) {
      // Never seen so far. The slot and the area stay with the task; xh_task_destroy takes them back.
      LOGE("tasks: thread %u of pid %d did not exit in 10 s: its slot is kept until the task goes", tid, t->pid);
      log_task_threads(t->pid);
      return 0;
    }
    struct xs_op op = { .op = XS_OP_UNMAP, .va = T.base + XS_THREADS_OFF + (uint64_t)th->area * XS_AREA_SIZE, .size = XS_AREA_SIZE };
    order(t, &op, 1);
  }
  pthread_mutex_lock(&T.lock);
  t->areas[th->area / 8] &= (uint8_t)~(1 << (th->area % 8));
  th->used = false;
  slot_free((uint32_t)handle);
  pthread_mutex_unlock(&T.lock);
  return 0;
}

int64_t xh_thread_set_pac(uint64_t handle, uint32_t enabled)
{
  thread *th = thread_of(handle);
  if (!th) return -ESRCH;
  struct xs_trap_page *tp = slot_page((uint32_t)handle);
  tp->pac_enabled = xh_depac ? 0 : enabled & XH_PAC_ALL;           // depac: no key on, whatever the kernel asks (the host may have PAC)
  tp->pac_set = 1;
  return 0;
}

// Debugging (SIGQUIT to xnuhost): every iOS thread, where it last trapped or was released, and whether it is
// in user code now (released and not yet back). A running thread is not disturbed.
void xh_tasks_dump(void)
{
  for (unsigned s = 0; s < MAX_SLOTS; s++) {
    if (!T.threads[s].used) continue;
    task *t = &T.tasks[T.threads[s].task];
    struct xs_trap_page *tp = slot_page(s);
    bool running = __atomic_load_n(&tp->to_task, __ATOMIC_ACQUIRE) || __atomic_load_n(&tp->to_host, __ATOMIC_ACQUIRE) != XS_HOST_TRAPPED;
    LOGI("thread %u of task pid %d (tid %u): %s; last trap kind %u far 0x%llx insn 0x%x; pc 0x%llx lr 0x%llx sp 0x%llx x16 0x%llx x0 0x%llx x1 0x%llx x2 0x%llx", s, t->pid,
         tp->tid, t->dead ? "task gone" : running ? "in user code since the state shown" : "stopped in the kernel's hands", tp->trap.kind,
         (unsigned long long)tp->trap.far, tp->trap.insn, (unsigned long long)tp->state.pc, (unsigned long long)tp->state.x[30],
         (unsigned long long)tp->state.sp, (unsigned long long)tp->state.x[16], (unsigned long long)tp->state.x[0], (unsigned long long)tp->state.x[1], (unsigned long long)tp->state.x[2]);
    // The return addresses up the frame-pointer chain, read from the task's process (scripts/debug/dsc.py names
    // them): what a thread that sits in one place is in the middle of. Nothing is printed when the read fails.
    if (!t->dead) {
      char line[14 * 20 + 1];
      size_t used = 0;
      uint64_t fp = tp->state.x[29];
      for (int depth = 0; depth < 14 && fp && !(fp & 7); depth++) {
        uint64_t pair[2];
        struct iovec local = { pair, sizeof pair }, remote = { (void *)(uintptr_t)fp, sizeof pair };
        if (process_vm_readv(t->pid, &local, 1, &remote, 1, 0) != (ssize_t)sizeof pair) break;
        used += (size_t)snprintf(line + used, sizeof line - used, " 0x%llx", (unsigned long long)(pair[1] & 0x7fffffffffffULL));
        if (pair[0] <= fp) break;
        fp = pair[0];
      }
      if (used) LOGI("thread %u frames:%s", s, line);
    }
  }
}

// The released thread is back (its trap seen with acquire, so its accesses came before), or its task is gone: it no
// longer counts as running.
static void run_ended(task *t)
{
  __atomic_sub_fetch(&t->running, 1, __ATOMIC_SEQ_CST);
}

// thread_run's end, for perf.c: the trap's kind and when it was handed to the kernel.
static void run_done(xh_vcpu *v, uint32_t kind)
{
  xh_perf *p = &v->perf;
  p->traps[kind & 15]++;
  p->ret_at = xh_counter();
  p->ret_idle = p->ticks_idle;
  p->ret_kind = kind;
}

// A stop kills the task processes itself (xh_tasks_shutdown) while the vCPUs still run. The kernel must not be told of those
// deaths: it kills the task, and for launchd it panics ("unexpected SIGKILL of launchd"), with the disks not yet stopped. A
// vCPU that meets a dead task during a stop stays here, with no lock held, until the process ends.
static void park_if_stopping(void)
{
  if (xh_stopping()) for (;;) pause();
}

int64_t xh_thread_run(xh_vcpu *v, uint64_t handle, struct xh_user_state *state, struct xh_trap *trap)
{
  thread *th = thread_of(handle);
  if (!th) return -ESRCH;
  task *t = &T.tasks[th->task];
  struct xs_trap_page *tp = slot_page((uint32_t)handle);
  xh_perf *p = &v->perf;
  uint64_t entered = xh_counter();
  // The kernel's work since the last trap this vCPU handed it (its idle time taken out).
  if (p->ret_at) {
    uint64_t gap = entered - p->ret_at, idle = p->ticks_idle - p->ret_idle;
    unsigned k = p->ret_kind == XH_TRAP_SYSCALL ? XP_K_SYSCALL : p->ret_kind == XH_TRAP_FAULT ? XP_K_FAULT :
                 p->ret_kind == XH_TRAP_INTERRUPT ? XP_K_IRQ : XP_K_OTHER;
    xh_hist_add(&p->h[k], xh_ticks_ns(gap > idle ? gap - idle : 0));
    p->ret_at = 0;
  }
  memset(trap, 0, sizeof *trap);
  if (t->dead) { park_if_stopping(); trap->kind = XH_TRAP_EXITED; trap->exit_status = t->exit_status; run_done(v, trap->kind); return 0; }
  // An interrupt already waiting is taken before any user instruction runs.
  if (v->cpu.irq_pending) { trap->kind = XH_TRAP_INTERRUPT; run_done(v, trap->kind); return 0; }
  // iOS code runs on the task's Linux thread, not on the vCPU's: it follows the vCPU's host CPUs.
  const uint32_t epoch = __atomic_load_n(&xh_cpu_place_epoch, __ATOMIC_ACQUIRE);
  if (xh_cpu_place && xh_needs_place(th->placed, th->epoch, v->cpu.index, epoch)) {
    uint32_t tid = __atomic_load_n(&tp->tid, __ATOMIC_ACQUIRE);
    if (tid) { xh_cpu_place((int)tid, v->cpu.index); th->placed = (uint8_t)(v->cpu.index + 1); th->epoch = epoch; }
  }
  // The task's deferred maps and unmaps go with this release: the thread carries them out before it runs. The task's
  // lock is held until it says they are done, so no unmap or protect of the task can pass them; with unmaps among
  // them (task.unmaps_out) no other thread of the task is released before they are done either.
  // The thread counts as running from here (task.running, under qlock in the same hold that takes the queue).
  bool draining = false;
  unsigned nops = 0;
  __atomic_add_fetch(&t->running, 1, __ATOMIC_SEQ_CST);        // counted first, then the queue is read (task.running)
  if (T.trim_ticks) {
    __atomic_store_n(&t->last_release, entered, __ATOMIC_RELAXED);
    if (__builtin_expect(__atomic_load_n(&t->trimmed, __ATOMIC_RELAXED), 0)) {
      __atomic_store_n(&t->trimmed, false, __ATOMIC_RELAXED);
      __atomic_add_fetch(&T.trim_reruns, 1, __ATOMIC_RELAXED);
    }
  }
  if (__atomic_load_n(&t->npending, __ATOMIC_SEQ_CST) || __atomic_load_n(&t->unmaps_out, __ATOMIC_SEQ_CST)) {
    // `lock`: also the wait for a taker that is carrying out unmaps (it holds `lock` until they are done).
    pthread_mutex_lock(&t->lock);
    pthread_mutex_lock(&t->qlock);
    nops = t->npending;
    if (nops && !t->dead) {
      memcpy((uint8_t *)tp + XS_OPS_OFF, t->pending, nops * sizeof(struct xs_op));
      // unmaps_out before npending goes to 0: a release that reads npending 0 from here reads unmaps_out set.
      if (t->nunmaps) { __atomic_store_n(&t->unmaps_out, true, __ATOMIC_SEQ_CST); t->nunmaps = 0; }
      __atomic_store_n(&t->npending, 0, __ATOMIC_SEQ_CST);
      tp->ops_done = 0;
      tp->nops = nops;
      draining = true;
    }
    pthread_mutex_unlock(&t->qlock);
    if (!draining) pthread_mutex_unlock(&t->lock);
  }
  if (xh_x1 && !t->first_sp) t->first_sp = state->sp;
  tp->state = *state;
  tp->command = XS_RUN;
  tp->spin_ticks = T.spin_task;
  __atomic_store_n(&tp->to_host, XS_HOST_PENDING, __ATOMIC_RELEASE);
  uint64_t released = xh_counter();
  th->released_at = released;
  // stub_abi.h: store, then wake only a sleeper.
  __atomic_store_n(&tp->to_task, 1, __ATOMIC_RELEASE);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  if (__atomic_load_n(&tp->task_sleeping, __ATOMIC_RELAXED)) { futex(&tp->to_task, FUTEX_WAKE, 1, NULL); p->task_wakes++; }
  bool sleeping = false;
  struct timespec step = { 0, 200 * 1000 * 1000 };
  // The record the vCPU's signal handler kicks by (xh_run_kick). Invariant of this loop: it is armed before the last look at
  // v->cpu.irq_pending that precedes any sleep. A raise whose signal lands after that look and before the futex is then kicked
  // by the handler; the futex waits on to_host, not on the line word, so nothing else would end it before its step (200 ms). Not
  // armed before the release above: a kick then reaches a thread that is not running. Stopping (xh_stopping) has no signal: bounded
  // by the step.
  v->run.pid = t->pid;
  v->run.tid = __atomic_load_n(&tp->tid, __ATOMIC_ACQUIRE);
  v->run.kicked = 0;
  v->run.kicked_at = 0;
  v->run.rekick_at = 0;
  v->run.rekicks = 0;
  v->run.handle = (uint32_t)handle;
  __atomic_store_n(&v->run.armed, 1, __ATOMIC_SEQ_CST);
  for (;;) {
    // One acquire snapshot per pass, also the value the futex wait below sleeps on: the stub publishes the end of the
    // deferred maps as XS_HOST_OPS_ACK on to_host itself, so an ACK that comes after this load makes FUTEX_WAIT return
    // EAGAIN instead of sleeping 200 ms with the task lock held (OneiOS 1700e0ef, from YMGPwcca/OneiOS 9e5a9933).
    uint32_t event = __atomic_load_n(&tp->to_host, __ATOMIC_ACQUIRE);
    if (draining && xs_host_event_has_ack(event)) {
      struct xs_op *ops = (struct xs_op *)((uint8_t *)tp + XS_OPS_OFF);
      for (unsigned i = 0; i < nops; i++) log_map_failure(t, &ops[i], "in the released thread");
      unmaps_done(t);
      pthread_mutex_unlock(&t->lock);
      draining = false;
      xh_hist_add(&p->h[XP_DRAIN], xh_ticks_ns(xh_counter() - released));
    }
    if (!draining && event == XS_HOST_TRAPPED) break;
    if (t->dead) {
      if (draining) { unmaps_done(t); pthread_mutex_unlock(&t->lock); }
      if (sleeping) __atomic_store_n(&tp->host_sleeping, 0, __ATOMIC_RELAXED);
      __atomic_store_n(&v->run.armed, 0, __ATOMIC_SEQ_CST);
      park_if_stopping();
      trap->kind = XH_TRAP_EXITED; trap->exit_status = t->exit_status;
      run_ended(t);
      p->ticks_user += xh_counter() - released;
      run_done(v, trap->kind);
      return 0;
    }
    // The vCPU's interrupt line rose (its timer or another CPU signalled this thread, which ended
    // the wait below): force the iOS thread to stop, once. The signal handler may do it first (xh_run_kick).
    if ((v->cpu.irq_pending || xh_stopping()) && !v->run.kicked) {
      v->run.tid = __atomic_load_n(&tp->tid, __ATOMIC_ACQUIRE);
      xh_run_kick(v);
    } else if (sleeping && v->run.kicked && (v->cpu.irq_pending || xh_stopping())) {
      // The one kick was not answered in a second: sent again. Without it this loop waits for a trap that may never come,
      // and the vCPU takes no interrupt meanwhile. A late kick is one spurious interrupt trap (below).
      const uint64_t now = xh_counter(), from = v->run.rekick_at ? v->run.rekick_at : v->run.kicked_at;
      if (from && now - from >= g_info.timebase_hz) {
        v->run.rekick_at = now;
        if (!v->run.rekicks++)
          LOGE("tasks: pid %d thread %u: the kick of cpu%u was not answered in 1 s: sent again every second", t->pid, v->run.tid, v->cpu.index);
        send_kick(t->pid, v->run.tid);
      }
    }
    if (!sleeping) {
      // Spin a while: a thread that comes back at once (a system call after a few instructions, a fault) is seen
      // without a futex sleep and wake on either side.
      if (T.spin_host && xh_counter() - released < T.spin_host) { __asm__ volatile("yield"); continue; }
      __atomic_store_n(&tp->host_sleeping, 1, __ATOMIC_RELAXED);
      __atomic_thread_fence(__ATOMIC_SEQ_CST);
      sleeping = true;
      continue;                                  // look at the words once more before the first sleep
    }
    if (xh_test_run_window) xh_test_run_window(v);   // the window: a signal lands here (tests only)
    p->host_sleeps++;
    long waited = futex(&tp->to_host, FUTEX_WAIT, event, &step);
    // A whole step with the line up and no kick sent is a kick that was lost: counted (it stays 0 while the handler covers the window).
    if (waited < 0 && errno == ETIMEDOUT && v->cpu.irq_pending && !v->run.kicked) p->missed_kicks++;
  }
  if (sleeping) __atomic_store_n(&tp->host_sleeping, 0, __ATOMIC_RELAXED);
  // No more kicks for this release (a late one stays pending in the stub's handler, which blocks the signal there, and is a spurious
  // interrupt trap at the thread's next release, which the kernel takes as an interrupt with nothing pending).
  __atomic_store_n(&v->run.armed, 0, __ATOMIC_SEQ_CST);
  bool kicked = v->run.kicked;
  uint64_t kicked_at = v->run.kicked_at;
  uint64_t seen = xh_counter();
  run_ended(t);
  p->ticks_user += seen - released;
  *state = tp->state;
  *trap = tp->trap;
  // The two hand-offs of this stay (counter ticks of the same clock in both processes).
  uint64_t woken = tp->t_woken, entered_stub = tp->t_enter;
  if (woken >= released && woken <= seen) xh_hist_add(&p->h[XP_DOWN], xh_ticks_ns(woken - released));
  if (entered_stub >= woken && entered_stub <= seen) xh_hist_add(&p->h[XP_UP], xh_ticks_ns(seen - entered_stub));
  if (tp->slept) p->task_sleeps++;
  if (kicked && trap->kind == XH_TRAP_INTERRUPT) xh_hist_add(&p->h[XP_KICK], xh_ticks_ns(seen - kicked_at));
  if (xh_text_fixup_svc && trap->kind == XH_TRAP_ILLEGAL && trap->insn == XH_SVC_MARK) {
    // The system call text_fixup marked: as a trapped svc reports it, with pc after the instruction.
    trap->kind = XH_TRAP_SYSCALL;
    trap->svc = 0x80;
    state->pc += 4;
  }
  run_done(v, trap->kind);
  v->stat_traps++;
  if (__builtin_expect(trap->signo == SIGBUS, 0)) cache_bus(t, trap);
  // A trap no fault handler of the kernel can resolve by mapping a page: a data or instruction address outside
  // what an iOS task may use (a pointer that kept its authentication code, a wild jump), an undefined instruction,
  // a breakpoint. They are rare and end the process: said here with the registers, for a boot where the kernel
  // does not log that process's exceptions (the first 64 of a run).
  static unsigned told;
  unsigned mine = ~0u;      // this trap's number among those told (the first 64), ~0 when it is not one of them
  bool outside = trap->kind == XH_TRAP_FAULT && (trap->far < 0x100000000ull || trap->far >= T.top || trap->far - T.base < XS_REGION_SIZE);
  if ((outside || trap->kind == XH_TRAP_ILLEGAL || trap->kind == XH_TRAP_BRK) && (mine = __atomic_fetch_add(&told, 1, __ATOMIC_RELAXED)) < 64)
    LOGI("tasks: pid %d (tid %u): trap kind %u signal %u far 0x%llx esr 0x%llx access %u insn 0x%x; pc 0x%llx lr 0x%llx sp 0x%llx fp 0x%llx "
         "x0 0x%llx x1 0x%llx x2 0x%llx x3 0x%llx x8 0x%llx x16 0x%llx x17 0x%llx", t->pid, __atomic_load_n(&tp->tid, __ATOMIC_ACQUIRE),
         trap->kind, trap->signo, (unsigned long long)trap->far, (unsigned long long)trap->esr, trap->access, trap->insn,
         (unsigned long long)state->pc, (unsigned long long)state->x[30], (unsigned long long)state->sp, (unsigned long long)state->x[29],
         (unsigned long long)state->x[0], (unsigned long long)state->x[1], (unsigned long long)state->x[2], (unsigned long long)state->x[3],
         (unsigned long long)state->x[8], (unsigned long long)state->x[16], (unsigned long long)state->x[17]);
  // iOS 16.7's libxpc _xpc_api_misuse (and libdispatch's client crashes) execute a breakpoint, with the reason formatted as a C string
  // just below the frame, at sp + 0x10. Only in an iOS 16 build (xh_tasks_brk_text, set by boot()): in any other the stack there is
  // anything (file names, typed text). Said only when it starts with one of the known prefixes, for the traps told above.
  if (trap->kind == XH_TRAP_BRK && mine < 64 && xh_brk_text_wanted()) {
    char text[0xa1];
    struct iovec local = { text, 0xa0 }, remote = { (void *)(uintptr_t)(state->sp + 0x10), 0xa0 };
    ssize_t n = process_vm_readv(t->pid, &local, 1, &remote, 1, 0);
    if (n > 0) {
      size_t good = xh_brk_text_pick(text, (size_t)n);
      if (good) LOGI("tasks: pid %d: breakpoint message: %.*s", t->pid, (int)good, text);
    }
  }
  return 0;
}

#else   // not AArch64 Linux: the filter above is all there is

int xh_tasks_init(const xh_config *c) { (void)c; return 0; }
bool xh_run_kick(xh_vcpu *v) { (void)v; return false; }
void xh_task_stall_report(const xh_vcpu *v) { (void)v; }
bool xh_tasks_available(void) { return false; }
bool xh_tasks_seccomp(void) { return false; }
void xh_tasks_dump(void) {}
uint64_t xh_tasks_va_limit(void) { return 0; }
void xh_tasks_shutdown(void) {}
void xh_tasks_trim_tick(void) {}
void xh_tasks_cache_log(void) {}
void xh_tasks_x1_tick(bool last) { (void)last; }

#endif

// ---- the breakpoint message of an iOS 16 build: which stack text may be logged ----------------------------------------------------------
static bool brk_text_on;
void xh_tasks_brk_text(bool on) { brk_text_on = on; }
bool xh_brk_text_wanted(void) { return brk_text_on; }

// The length of the printable text at the start of @text (@n bytes read) that may be logged, 0 when it does not start with one of the
// reasons libxpc and libdispatch of iOS 16.7 format ("XPC API Misuse: ..." was seen on 20H392; "BUG IN CLIENT OF LIBDISPATCH: ..." is
// libdispatch's own form) or is shorter than 8 characters.
size_t xh_brk_text_pick(char *text, size_t n)
{
  static const char *const prefixes[] = { "XPC API Misuse", "BUG IN CLIENT OF " };
  if (n > 0xa0) n = 0xa0;
  text[n] = 0;
  size_t len = strnlen(text, n), good = 0;
  while (good < len && (unsigned char)text[good] >= 0x20 && (unsigned char)text[good] < 0x7f) good++;
  if (good < 8) return 0;
  for (unsigned i = 0; i < sizeof prefixes / sizeof *prefixes; i++)
    if (!strncmp(text, prefixes[i], strlen(prefixes[i]))) return good;
  return 0;
}
