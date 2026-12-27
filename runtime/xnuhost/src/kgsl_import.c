// SPDX-License-Identifier: MIT
// KGSL imports of guest pages by address from a thread that has no descriptor of the RAM memfd: see kgsl_import.h.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "kgsl_import.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/ioctl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef CLONE_FILES
#define CLONE_FILES 0x00000400
#endif

enum { MODE_AUTO, MODE_DIRECT, MODE_THREAD };

static void (*log_sink)(const char *line);
static char node_path[256];
static int mode_cache = -1;          // MODE_*, read from the environment once
static int decided;                  // auto mode: an import worked in place, so the kernel takes the memfd's pointer: later refusals are the import's own
static int preferred;                // auto mode: an import was refused in place and the thread's worked: every import goes there now
static int told_switch, told_start_fail, told_both_fail;     // one log line each

void xh_kgsl_import_set_log(void (*sink)(const char *line)) { log_sink = sink; }

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
  if (!log_sink) return;
  char line[300];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  log_sink(line);
}

void xh_kgsl_import_set_node(const char *node) { snprintf(node_path, sizeof node_path, "%s", node && *node ? node : ""); }

static const char *node_of(void)
{
  if (!*node_path) {
    const char *e = getenv("ASOFT_KGSL_NODE");
    snprintf(node_path, sizeof node_path, "%s", e && *e ? e : "/dev/kgsl-3d0");
  }
  return node_path;
}

static int mode(void)
{
  int m = __atomic_load_n(&mode_cache, __ATOMIC_ACQUIRE);
  if (m < 0) {
    const char *e = getenv("ASOFT_KGSL_IMPORT");
    m = e && !strcmp(e, "direct") ? MODE_DIRECT : e && !strcmp(e, "thread") ? MODE_THREAD : MODE_AUTO;
    __atomic_store_n(&mode_cache, m, __ATOMIC_RELEASE);
  }
  return m;
}

const char *xh_kgsl_import_mode_name(void) { int m = mode(); return m == MODE_DIRECT ? "direct" : m == MODE_THREAD ? "thread" : "auto"; }
const char *xh_kgsl_import_route(void)
{
  int m = mode();
  return m == MODE_THREAD || (m == MODE_AUTO && __atomic_load_n(&preferred, __ATOMIC_ACQUIRE)) ? "thread" : "direct";
}

// ---- the import thread ------------------------------------------------------------------------------------------------
// It works with raw system calls for its descriptors: Android's fdsan tracks ownership by number for the whole process, so libc's
// close() of a descriptor another thread owns would abort. Nothing is allocated or logged in it after it started.
struct dirent64_raw { uint64_t d_ino; int64_t d_off; unsigned short d_reclen; unsigned char d_type; char d_name[]; };

#define MAX_CLOSE 4096

static void close_all_but(int keep)
{
  long dirfd = syscall(SYS_openat, AT_FDCWD, "/proc/thread-self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dirfd < 0) {                                   // no /proc: close by number up to the limit
    struct rlimit rl;
    long max = 1024;
    if (!getrlimit(RLIMIT_NOFILE, &rl)) max = rl.rlim_cur > 65536 ? 65536 : (long)rl.rlim_cur;
    for (long n = 0; n < max; n++) if (n != keep) syscall(SYS_close, n);
    return;
  }
  int fds[MAX_CLOSE];
  char buf[4096] __attribute__((aligned(8)));
  for (int pass = 0; pass < 16; pass++) {
    int count = 0;
    int more = 0;
    syscall(SYS_lseek, dirfd, 0, SEEK_SET);
    for (;;) {
      long n = syscall(SYS_getdents64, (int)dirfd, buf, sizeof buf);
      if (n <= 0) break;
      for (long pos = 0; pos < n;) {
        struct dirent64_raw *d = (struct dirent64_raw *)(buf + pos);
        pos += d->d_reclen;
        if (d->d_name[0] < '0' || d->d_name[0] > '9') continue;
        int fd = 0;
        for (const char *c = d->d_name; *c >= '0' && *c <= '9'; c++) fd = fd * 10 + (*c - '0');
        if (fd == keep || fd == (int)dirfd) continue;
        if (count < MAX_CLOSE) fds[count++] = fd; else more = 1;
      }
    }
    for (int i = 0; i < count; i++) syscall(SYS_close, fds[i]);
    if (count == 0 || !more) break;
  }
  syscall(SYS_close, (int)dirfd);
}

static struct {
  pthread_t thread;
  int state;                  // 0 none, 1 starting, 2 running, 3 failed to start
  int start_errno;
  int fd;                     // the thread's own KGSL descriptor (a number in ITS table)
  int stop, busy, done;
  unsigned long request;
  void *arg;
  int ret, err;
} T;
static int keep_fd = -1;                    // xh_kgsl_import_set_thread_hooks
static void (*thread_init)(void);
void xh_kgsl_import_set_thread_hooks(int keep, void (*init)(void)) { keep_fd = keep; thread_init = init; }
static pthread_mutex_t call_lock = PTHREAD_MUTEX_INITIALIZER;   // one round trip at a time
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;        // T
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;

static void *thread_main(void *unused)
{
  (void)unused;
  int err = 0, fd = -1;
  if (syscall(SYS_unshare, CLONE_FILES)) err = errno;
  else {
    close_all_but(keep_fd);   // every descriptor of the private copy, the RAM memfd's included (the log's kept); its own is opened next
    fd = open(node_of(), O_RDWR | O_CLOEXEC);
    if (fd < 0) err = errno;
  }
  if (!err && thread_init) thread_init();
  pthread_mutex_lock(&lock);
  T.start_errno = err;
  T.fd = fd;
  T.state = err ? 3 : 2;
  pthread_cond_broadcast(&cond);
  if (err) { pthread_mutex_unlock(&lock); return NULL; }
  for (;;) {
    while (!T.stop && !T.busy) pthread_cond_wait(&cond, &lock);
    if (T.stop) break;
    unsigned long request = T.request;
    void *arg = T.arg;
    pthread_mutex_unlock(&lock);
    int ret;
    do ret = ioctl(fd, request, arg); while (ret == -1 && (errno == EINTR || errno == EAGAIN));
    int e = ret ? errno : 0;
    pthread_mutex_lock(&lock);
    T.ret = ret; T.err = e; T.busy = 0; T.done = 1;
    pthread_cond_broadcast(&cond);
  }
  pthread_mutex_unlock(&lock);
  return NULL;
}

// 0: done (the ioctl's own result in *ret, its errno in *err); -1: the thread could not start (*err says why)
static int thread_call(unsigned long request, void *arg, int *ret, int *err)
{
  pthread_mutex_lock(&call_lock);
  pthread_mutex_lock(&lock);
  if (T.state == 0) {
    T.state = 1;
    // every signal blocked while it is created, so that it starts with them blocked: the engine's handlers use descriptors this
    // thread no longer has
    sigset_t full, old;
    sigfillset(&full);
    pthread_sigmask(SIG_SETMASK, &full, &old);
    int rc = pthread_create(&T.thread, NULL, thread_main, NULL);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (rc) { T.state = 3; T.start_errno = rc; }
    else while (T.state == 1) pthread_cond_wait(&cond, &lock);
    if (T.state == 3 && !rc) { pthread_mutex_unlock(&lock); pthread_join(T.thread, NULL); pthread_mutex_lock(&lock); }
  }
  if (T.state != 2) {
    *err = T.start_errno;
    pthread_mutex_unlock(&lock);
    pthread_mutex_unlock(&call_lock);
    return -1;
  }
  T.request = request; T.arg = arg; T.done = 0; T.busy = 1;
  pthread_cond_broadcast(&cond);
  while (!T.done) pthread_cond_wait(&cond, &lock);
  *ret = T.ret; *err = T.err;
  pthread_mutex_unlock(&lock);
  pthread_mutex_unlock(&call_lock);
  return 0;
}

// Ends the thread (the probe's end); a later call starts a new one.
static void thread_stop(void)
{
  pthread_mutex_lock(&call_lock);
  pthread_mutex_lock(&lock);
  int running = T.state == 2;
  if (running) { T.stop = 1; pthread_cond_broadcast(&cond); }
  pthread_mutex_unlock(&lock);
  if (running) pthread_join(T.thread, NULL);
  pthread_mutex_lock(&lock);
  memset(&T, 0, sizeof T);
  pthread_mutex_unlock(&lock);
  pthread_mutex_unlock(&call_lock);
}

// ---- the import ----------------------------------------------------------------------------------------------------------
static int in_thread(unsigned long request, void *arg, int *err)
{
  int ret = -1;
  if (thread_call(request, arg, &ret, err)) return -2;
  return ret;
}

int xh_kgsl_import_ioctl(int fd, unsigned long request, void *arg)
{
  const int m = mode();
  int ret, e = 0;
  if (m == MODE_AUTO && !__atomic_load_n(&preferred, __ATOMIC_ACQUIRE)) {
    do ret = ioctl(fd, request, arg); while (ret == -1 && (errno == EINTR || errno == EAGAIN));
    if (!ret) { __atomic_store_n(&decided, 1, __ATOMIC_RELEASE); return 0; }
    int direct = errno;
    // the thread is for the kernel that refuses the memfd itself: that shows at the first import (the renderer's own probe of one page), so a
    // refusal after an import that worked is that import's own (size, address, a view that is gone) and is returned as it is
    if (__atomic_load_n(&decided, __ATOMIC_ACQUIRE) || (direct != EINVAL && direct != ENODEV)) { errno = direct; return -1; }
    int te = 0;
    int r = in_thread(request, arg, &te);
    if (r == 0) {
      __atomic_store_n(&preferred, 1, __ATOMIC_RELEASE);
      if (!__atomic_exchange_n(&told_switch, 1, __ATOMIC_ACQ_REL))
        say("kgsl: an import of guest pages was refused in place (%s: an old KGSL looks the memfd's descriptor up); every import now runs from a thread with no descriptor but its own KGSL one",
            strerror(direct));
    } else if (r == -2) {
      if (!__atomic_exchange_n(&told_start_fail, 1, __ATOMIC_ACQ_REL))
        say("kgsl: an import was refused in place (%s) and the import thread cannot start (%s)", strerror(direct), strerror(te));
    } else if (!__atomic_exchange_n(&told_both_fail, 1, __ATOMIC_ACQ_REL))
      say("kgsl: an import was refused in place (%s) and from the import thread too (%s)", strerror(direct), strerror(te));
    errno = r == 0 ? 0 : direct;
    return r == 0 ? 0 : -1;
  }
  if (m == MODE_DIRECT) {
    do ret = ioctl(fd, request, arg); while (ret == -1 && (errno == EINTR || errno == EAGAIN));
    return ret;
  }
  ret = in_thread(request, arg, &e);
  if (ret == -2) {                                   // no thread: the plain import is all there is
    if (!__atomic_exchange_n(&told_start_fail, 1, __ATOMIC_ACQ_REL)) say("kgsl: the import thread cannot start (%s): importing in place", strerror(e));
    do ret = ioctl(fd, request, arg); while (ret == -1 && (errno == EINTR || errno == EAGAIN));
    return ret;
  }
  if (ret) errno = e;
  return ret;
}

// ---- the probe -----------------------------------------------------------------------------------------------------------
struct k_import { uint64_t priv, priv_len, flags; uint32_t type, id; };      // msm_kgsl.h's kgsl_gpuobj_import
struct k_useraddr { uint64_t virtaddr; };
struct k_free { uint64_t flags, priv; uint32_t id, type, len; };
#define K_IMPORT _IOWR(0x09, 0x48, struct k_import)
#define K_FREE   _IOW(0x09, 0x46, struct k_free)
#define K_FLAGS  ((1u << 31) | (3u << 26))      // IOCOHERENT | CACHEMODE_WRITEBACK: what drm2kgsl imports guest pages with
#define PROBE_BYTES (1u << 20)

static const char *errno_name(int e)
{
  static __thread char other[16];
  switch (e) {
  case 0: return "ok";
  case EINVAL: return "EINVAL";
  case ENODEV: return "ENODEV";
  case ENOMEM: return "ENOMEM";
  case EPERM: return "EPERM";
  case EACCES: return "EACCES";
  case EFAULT: return "EFAULT";
  case ENOENT: return "ENOENT";
  case ENOSYS: return "ENOSYS";
  case ENOTTY: return "ENOTTY";
  case EBUSY: return "EBUSY";
  default: snprintf(other, sizeof other, "E%d", e); return other;
  }
}

int xh_kgsl_import_probe(const char *node, char *out, size_t size)
{
  const char *path = node && *node ? node : node_of();
  char saved_node[sizeof node_path];
  snprintf(saved_node, sizeof saved_node, "%s", node_path);
  xh_kgsl_import_set_node(path);
  int kgsl = open(path, O_RDWR | O_CLOEXEC);
  if (kgsl < 0) {
    snprintf(out, size, "variant=absent node=%s error=%s", path, strerror(errno));
    snprintf(node_path, sizeof node_path, "%s", saved_node);
    return 2;
  }
  int fd = (int)syscall(SYS_memfd_create, "xnuhost-kgsl-probe", 0u);
  void *map = MAP_FAILED;
  if (fd >= 0 && ftruncate(fd, PROBE_BYTES) == 0) map = mmap(NULL, PROBE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (map == MAP_FAILED) {
    snprintf(out, size, "variant=none node=%s note=the probe's memfd could not be mapped (%s)", path, strerror(errno));
    if (fd >= 0) close(fd);
    close(kgsl);
    snprintf(node_path, sizeof node_path, "%s", saved_node);
    return 1;
  }
  memset(map, 0x5a, PROBE_BYTES);                    // pages exist before KGSL pins them
  // fd stays open through both tries: that is the case that matters (the engine's RAM memfd is open in the process)
  struct k_useraddr u = { .virtaddr = (uintptr_t)map };
  struct k_import a = { .priv = (uintptr_t)&u, .priv_len = PROBE_BYTES, .flags = K_FLAGS, .type = 2 /* KGSL_USER_MEM_TYPE_ADDR */ };
  int direct = ioctl(kgsl, K_IMPORT, &a) ? errno : 0;
  struct k_import b = a;
  b.id = 0;
  int te = 0, tr = in_thread(K_IMPORT, &b, &te);
  int thread = tr == 0 ? 0 : te;
  if (direct == 0) { struct k_free f = { .id = a.id }; ioctl(kgsl, K_FREE, &f); }
  if (tr == 0) { struct k_free f = { .id = b.id }; ioctl(kgsl, K_FREE, &f); }
  thread_stop();
  munmap(map, PROBE_BYTES);
  close(fd);
  close(kgsl);
  const char *variant = direct == 0 ? "direct" : thread == 0 ? "thread" : "none";
  size_t n = (size_t)snprintf(out, size, "variant=%s direct=%s thread=%s node=%s", variant, errno_name(direct), tr == -2 ? "no-thread" : errno_name(thread), path);
  if (tr == -2 && n < size) snprintf(out + n, size - n, " note=the import thread could not start (%s)", strerror(te));
  snprintf(node_path, sizeof node_path, "%s", saved_node);
  return direct == 0 || thread == 0 ? 0 : 1;
}
