// SPDX-License-Identifier: MIT
// Every thread of xnuhost takes its fault signals (diagnosis, 2026-12-13). Linked into build/android/xnuhost only, with
// -Wl,--wrap=pthread_create: every pthread_create of the static binary (ours, bionic's, virglrenderer's, the bridges')
// comes here.
//
// A synchronous fault (SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE) on a thread that has the signal blocked is delivered
// with the default action: the process ends, no handler runs, nothing is logged (S25 run pl4-thread: "ended by signal
// 11", no line). virglrenderer's u_thread_create (mesa util/u_thread.h: the drm fence thread, venus's rings and queues)
// starts its threads with every signal but SIGSYS blocked; so did kgsl_import.c and xh_cpu_start, for their own reasons.
// Here each new thread opens its fault signals before its start routine runs (blocked, they could only end the process
// without a word), so the engine's handler sees the fault: a page of the kernel's range that a flush gave back is mapped
// again (xh_kva_fault) and the access runs again; anything else is logged ("fault on a host thread", pc, x30) and ends
// the process as before. A thread without a signal stack gets one (bionic gives each thread its own; this is for the
// rest). The first thread of each start routine that came with them blocked is named in the log; the binary is linked
// at a fixed address, so the routine's address is found in build/android/xnuhost as it is.
#define _GNU_SOURCE
#include "xnuhost.h"
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

int __real_pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*fn)(void *), void *arg);
int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*fn)(void *), void *arg);

struct start { void *(*fn)(void *); void *arg; long creator; };

#define ALT_SIZE (64u << 10)
#define GUARD 4096u
static pthread_key_t alt_key;
static pthread_once_t alt_once = PTHREAD_ONCE_INIT;
static bool alt_key_ok;

// At the thread's end: the signal stack this file gave it (still its own, or replaced by the thread itself)
static void alt_free(void *stack)
{
  stack_t cur;
  if (!sigaltstack(NULL, &cur) && cur.ss_sp == stack) {
    if (cur.ss_flags & SS_ONSTACK) return;           // a thread does not end inside a handler; kept, not pulled away
    stack_t off = { .ss_flags = SS_DISABLE };
    if (sigaltstack(&off, NULL)) return;
  }
  munmap((char *)stack - GUARD, ALT_SIZE + GUARD);
}
static void alt_key_make(void) { alt_key_ok = !pthread_key_create(&alt_key, alt_free); }

static void ensure_alt_stack(void)
{
  stack_t cur;
  if (!alt_key_ok || sigaltstack(NULL, &cur) || !(cur.ss_flags & SS_DISABLE)) return;   // has one (bionic's, as a rule)
  char *base = mmap(NULL, ALT_SIZE + GUARD, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (base == MAP_FAILED) return;
  (void)mprotect(base, GUARD, PROT_NONE);
  stack_t ss = { .ss_sp = base + GUARD, .ss_size = ALT_SIZE };
  if (sigaltstack(&ss, NULL)) { munmap(base, ALT_SIZE + GUARD); return; }
  (void)pthread_setspecific(alt_key, base + GUARD);  // a failure only leaks the 68 KiB at the thread's end
}

static pthread_mutex_t seen_lock = PTHREAD_MUTEX_INITIALIZER;
static void *seen[64];
static unsigned seen_count;

static void note_blocked(void *(*fn)(void *), long creator)
{
  bool first = true;
  pthread_mutex_lock(&seen_lock);
  for (unsigned i = 0; i < seen_count; i++) if (seen[i] == (void *)fn) { first = false; break; }
  if (first && seen_count < sizeof seen / sizeof *seen) seen[seen_count++] = (void *)fn;
  pthread_mutex_unlock(&seen_lock);
  if (first)
    LOGI("threads: thread %ld (start routine %p, made by thread %ld) came with its fault signals blocked: opened (diagnosis)",
         (long)syscall(SYS_gettid), (void *)fn, creator);
}

static void *trampoline(void *p)
{
  struct start s = *(struct start *)p;
  free(p);
  ensure_alt_stack();
  static const int list[] = { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE };
  sigset_t now, faults;
  sigemptyset(&faults);
  for (unsigned i = 0; i < sizeof list / sizeof *list; i++) sigaddset(&faults, list[i]);
  bool blocked = !pthread_sigmask(SIG_BLOCK, NULL, &now) && sigismember(&now, SIGSEGV) == 1;
  pthread_sigmask(SIG_UNBLOCK, &faults, NULL);
  if (blocked) note_blocked(s.fn, s.creator);
  xh_thread_start_fn = (void *)s.fn;
  return s.fn(s.arg);
}

int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*fn)(void *), void *arg)
{
  pthread_once(&alt_once, alt_key_make);
  struct start *s = malloc(sizeof *s);
  if (!s) return __real_pthread_create(thread, attr, fn, arg);
  s->fn = fn;
  s->arg = arg;
  s->creator = (long)syscall(SYS_gettid);
  int rc = __real_pthread_create(thread, attr, trampoline, s);
  if (rc) free(s);
  return rc;
}
