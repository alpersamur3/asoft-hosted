// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include "xnuhost.h"
#include "gpuhost.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct xh_gpuhost {
  pid_t pid;
  int wire;                  // our end
  pthread_t watcher;
  bool watcher_started;
  volatile int there, gone, stopping;
  // G1: the guest's register block. req_mu serialises requests (a read and its reply are one step; writes keep their order).
  pthread_mutex_t req_mu;
  pthread_mutex_t rep_mu;    // the reply slot
  pthread_cond_t rep_cv;
  bool rep_have; uint64_t rep_value; int rep_status;
  volatile int dead, dead_logged;
  // IRQs
  xh_gpuhost_irq_fn irq_sink; unsigned irq_base, irq_nvec;
  pthread_mutex_t irq_mu;
  uint32_t irq_edge;         // bit v: a raise that came before the sink was set
  volatile int irq_bad_logged;
};

bool xh_gpuhost_mode_valid(const char *v) { return v && (!strcmp(v, "kgsl") || !strcmp(v, "remote")); }
bool xh_gpuhost_mode_remote(const char *v) { return v && !strcmp(v, "remote"); }

bool xh_gpuhost_resolve(const char *configured, const char *exe, char *out, size_t size)
{
  if (configured && *configured) return snprintf(out, size, "%s", configured) < (int)size;
  const char *slash = exe ? strrchr(exe, '/') : NULL;
  if (!slash) return snprintf(out, size, "%s", access("libasoftgpuhost.so", F_OK) == 0 ? "libasoftgpuhost.so" : "asoft-gpu-host") < (int)size;
  // beside the engine: the app's name first, then the old one (also what is written when neither exists, so that the start says which file is missing)
  int n = snprintf(out, size, "%.*s/libasoftgpuhost.so", (int)(slash - exe), exe);
  if (n < 0 || n >= (int)size) return false;
  if (access(out, F_OK) == 0) return true;
  return snprintf(out, size, "%.*s/asoft-gpu-host", (int)(slash - exe), exe) < (int)size;
}

static void nap_ms(unsigned ms) { struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L }; nanosleep(&t, NULL); }

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }

static void mark_dead(xh_gpuhost *h, const char *why);

// An IRQ message of the host: vector -> SPI base + vector. Level 0 lowers, anything else raises (G1-CONTRACT: level lines; see G1-D.md).
static void irq_in(xh_gpuhost *h, uint32_t vector, uint32_t level)
{
  pthread_mutex_lock(&h->irq_mu);
  if (vector >= 32 || (h->irq_sink && vector >= h->irq_nvec)) {
    if (!__sync_lock_test_and_set(&h->irq_bad_logged, 1)) LOGE("gpu-host: IRQ for vector %u, only %u are wired: dropped", vector, h->irq_nvec);
    pthread_mutex_unlock(&h->irq_mu);
    return;
  }
  xh_gpuhost_irq_fn sink = h->irq_sink;
  unsigned base = h->irq_base;
  if (!sink) { if (level) h->irq_edge |= 1u << vector; }
  else sink(base + vector, level != 0);             // under irq_mu: a lower never overtakes the raise before it
  pthread_mutex_unlock(&h->irq_mu);
}

void xh_gpuhost_set_irq(xh_gpuhost *h, unsigned base, unsigned nvec, xh_gpuhost_irq_fn sink)
{
  if (!h) return;
  pthread_mutex_lock(&h->irq_mu);
  h->irq_base = base; h->irq_nvec = nvec; h->irq_sink = sink;
  if (sink) for (unsigned v = 0; v < nvec && v < 32; v++) if (h->irq_edge & (1u << v)) { h->irq_edge &= ~(1u << v); sink(base + v, true); }   // raised before the sink was known
  pthread_mutex_unlock(&h->irq_mu);
}

// One request on the wire; the caller holds req_mu. false: not sent (the host is dead; says so once).
static bool send_req(xh_gpuhost *h, unsigned op, const uint8_t *payload, size_t len)
{
  uint8_t m[XH_GPUHOST_HEADER + 32] = { 0x41, 0x53, 0x47, 0x57 };
  m[4] = XH_GPUHOST_WIRE_VERSION; m[6] = (uint8_t)op; m[7] = (uint8_t)(op >> 8); put32(m + 8, (uint32_t)len);
  memcpy(m + XH_GPUHOST_HEADER, payload, len);
  struct pollfd p = { h->wire, POLLOUT, 0 };
  int n;
  do n = poll(&p, 1, 30000); while (n < 0 && errno == EINTR);
  if (n <= 0 || send(h->wire, m, XH_GPUHOST_HEADER + len, MSG_NOSIGNAL | MSG_DONTWAIT) != (ssize_t)(XH_GPUHOST_HEADER + len)) {
    mark_dead(h, n <= 0 ? "the wire does not take a message for 30 s" : "the wire refused a message");
    return false;
  }
  return true;
}

uint64_t xh_gpuhost_mmio_read(void *opaque, uint64_t off, unsigned size)
{
  xh_gpuhost *h = opaque;
  if (!h || h->dead) return ~0ull;
  uint64_t value = ~0ull;
  pthread_mutex_lock(&h->req_mu);
  uint8_t pl[16];
  put32(pl, 0); put32(pl + 4, size); put64(pl + 8, off);
  pthread_mutex_lock(&h->rep_mu);
  h->rep_have = false;
  pthread_mutex_unlock(&h->rep_mu);
  if (!h->dead && send_req(h, XH_GPUHOST_OP_MMIO_READ, pl, sizeof pl)) {
    struct timespec until;
    clock_gettime(CLOCK_MONOTONIC, &until);
    // A STATUS=0 write can block the host's wire thread until GPU work is done, and a read goes behind it: the wait is long (a dead
    // process or a closed wire ends it at once; only a hung host runs it out). The IRQ reader is another thread and takes no lock held here.
    unsigned ms = h->there ? 60000 : 120000;
    until.tv_sec += ms / 1000; until.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&h->rep_mu);
    int r = 0;
    while (!h->rep_have && !h->dead && r != ETIMEDOUT) r = pthread_cond_timedwait(&h->rep_cv, &h->rep_mu, &until);
    if (h->rep_have) value = h->rep_value;
    pthread_mutex_unlock(&h->rep_mu);
    if (!h->rep_have && r == ETIMEDOUT) mark_dead(h, "a read was not answered in time");
  }
  pthread_mutex_unlock(&h->req_mu);
  return value;
}

void xh_gpuhost_mmio_write(void *opaque, uint64_t off, unsigned size, uint64_t value)
{
  xh_gpuhost *h = opaque;
  if (!h || h->dead) return;
  pthread_mutex_lock(&h->req_mu);
  uint8_t pl[24];
  put32(pl, 0); put32(pl + 4, size); put64(pl + 8, off); put64(pl + 16, value);
  if (!h->dead) (void)send_req(h, XH_GPUHOST_OP_MMIO_WRITE, pl, sizeof pl);
  pthread_mutex_unlock(&h->req_mu);
}

// Reaps the child when it has ended; returns true and says how.
static bool reap(xh_gpuhost *h, int *status)
{
  pid_t r;
  do r = waitpid(h->pid, status, WNOHANG); while (r < 0 && errno == EINTR);
  return r == h->pid;
}

// The host cannot answer any more: wake a read that waits, once log it.
static void mark_dead(xh_gpuhost *h, const char *why)
{
  if (!h->stopping && !__sync_lock_test_and_set(&h->dead_logged, 1)) LOGE("gpu-host: the register block is dead (%s): reads give all ones, writes are dropped", why);
  h->dead = 1;
  pthread_mutex_lock(&h->rep_mu);
  pthread_cond_broadcast(&h->rep_cv);
  pthread_mutex_unlock(&h->rep_mu);
}

static void say_gone(xh_gpuhost *h, bool reaped, int status)
{
  mark_dead(h, "the GPU process is gone");
  if (__sync_lock_test_and_set(&h->gone, 1)) return;
  if (!reaped) LOGI("gpu-host: gone (pid %d, the wire closed)", (int)h->pid);
  else if (WIFEXITED(status)) LOGI("gpu-host: gone (pid %d, exit %d)", (int)h->pid, WEXITSTATUS(status));
  else if (WIFSIGNALED(status)) LOGI("gpu-host: gone (pid %d, signal %d)", (int)h->pid, WTERMSIG(status));
  else LOGI("gpu-host: gone (pid %d)", (int)h->pid);
}

static void *watch(void *arg)
{
  xh_gpuhost *h = arg;
  uint8_t buf[XH_GPUHOST_HEADER + 65536];
  for (;;) {
    struct pollfd p = { h->wire, POLLIN, 0 };
    int n = poll(&p, 1, 200);
    if (n < 0 && errno != EINTR) break;
    if (n > 0) {
      ssize_t got = recv(h->wire, buf, sizeof buf, MSG_DONTWAIT);
      if (got == 0 || (got < 0 && errno != EINTR && errno != EAGAIN)) break;
      if (got >= XH_GPUHOST_HEADER && le32(buf) == XH_GPUHOST_MAGIC) {
        unsigned op = buf[6] | buf[7] << 8;
        int status = (int)le32(buf + 12);
        if (op == XH_GPUHOST_OP_READY && !h->there) {
          if (status == 0) { h->there = 1; LOGI("gpu-host: there (pid %d, the device is made)", (int)h->pid); }
          else LOGI("gpu-host: pid %d refused the device (status %d): %.*s", (int)h->pid, status, (int)(got - XH_GPUHOST_HEADER), (char *)buf + XH_GPUHOST_HEADER);
        } else if (op == XH_GPUHOST_OP_MMIO_VALUE) {
          pthread_mutex_lock(&h->rep_mu);
          h->rep_value = got >= XH_GPUHOST_HEADER + 8 && status == 0 ? le64(buf + XH_GPUHOST_HEADER) : ~0ull;
          h->rep_status = status;
          h->rep_have = true;
          pthread_cond_broadcast(&h->rep_cv);
          pthread_mutex_unlock(&h->rep_mu);
        } else if (op == XH_GPUHOST_OP_IRQ && got >= XH_GPUHOST_HEADER + 8) {
          irq_in(h, le32(buf + XH_GPUHOST_HEADER), le32(buf + XH_GPUHOST_HEADER + 4));
        }
      } else if (got > 0) LOGI("gpu-host: a packet of %zd bytes that is not the wire's: dropped", got);
    }
    int st;
    if (reap(h, &st)) { say_gone(h, true, st); return NULL; }
  }
  // The wire ended: the host is going or gone. Give it a moment to be reaped so the line says how it ended.
  for (int i = 0; i < 50; i++) {
    int st;
    if (reap(h, &st)) { say_gone(h, true, st); return NULL; }
    nap_ms(20);
  }
  say_gone(h, false, 0);
  return NULL;
}

xh_gpuhost *xh_gpuhost_start(const char *path, int ram_fd, uint64_t ram_base, uint64_t ram_size, const char *const *extra)
{
  if (!path || !*path) { LOGE("gpu-host: no path (asoft-gpu-host=)"); return NULL; }
  if (access(path, X_OK) != 0) { LOGE("gpu-host: %s: %s", path, strerror(errno)); return NULL; }
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) < 0) { LOGE("gpu-host: socketpair: %s", strerror(errno)); return NULL; }
  // The child's descriptors keep their numbers; argv names them. Everything is made before the fork.
  char wirearg[16], ramarg[16], basearg[32], sizearg[32];
  snprintf(wirearg, sizeof wirearg, "%d", sv[1]);
  snprintf(ramarg, sizeof ramarg, "%d", ram_fd);
  snprintf(basearg, sizeof basearg, "0x%llx", (unsigned long long)ram_base);
  snprintf(sizearg, sizeof sizearg, "%llu", (unsigned long long)ram_size);
  const char *argv[16 + 32];
  int ac = 0;
  argv[ac++] = path; argv[ac++] = "--serve"; argv[ac++] = wirearg; argv[ac++] = ramarg;
  argv[ac++] = "--ram-base"; argv[ac++] = basearg; argv[ac++] = "--ram-size"; argv[ac++] = sizearg;
  for (int i = 0; extra && extra[i] && ac < 16 + 30; i++) argv[ac++] = extra[i];
  argv[ac] = NULL;

  xh_gpuhost *h = calloc(1, sizeof *h);
  if (!h) { close(sv[0]); close(sv[1]); return NULL; }
  pthread_mutex_init(&h->req_mu, NULL); pthread_mutex_init(&h->rep_mu, NULL); pthread_mutex_init(&h->irq_mu, NULL);
  { pthread_condattr_t ca; pthread_condattr_init(&ca); pthread_condattr_setclock(&ca, CLOCK_MONOTONIC); pthread_cond_init(&h->rep_cv, &ca); pthread_condattr_destroy(&ca); }
  pid_t parent = getpid();
  pid_t pid = fork();
  if (pid < 0) { LOGE("gpu-host: fork: %s", strerror(errno)); close(sv[0]); close(sv[1]); free(h); return NULL; }
  if (pid == 0) {
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (getppid() != parent) _exit(127);
    sigset_t none; sigemptyset(&none); sigprocmask(SIG_SETMASK, &none, NULL);   // the engine blocks its stop signals; the host must see them
    fcntl(sv[1], F_SETFD, 0);
    fcntl(ram_fd, F_SETFD, 0);
    execv(path, (char *const *)argv);
    _exit(127);
  }
  close(sv[1]);
  h->pid = pid; h->wire = sv[0];
  LOGI("gpu-host: started %s (pid %d), wire fd %s, ram fd %s base %s size %s", path, (int)pid, wirearg, ramarg, basearg, sizearg);
  if (pthread_create(&h->watcher, NULL, watch, h) == 0) h->watcher_started = true;
  else LOGE("gpu-host: no watcher thread: the log will not say when it is there or gone");
  return h;
}

int  xh_gpuhost_pid(const xh_gpuhost *h) { return h ? (int)h->pid : -1; }
bool xh_gpuhost_is_there(const xh_gpuhost *h) { return h && h->there && !h->gone; }
bool xh_gpuhost_is_gone(const xh_gpuhost *h) { return h && h->gone; }

void xh_gpuhost_stop(xh_gpuhost *h, unsigned grace_ms)
{
  if (!h) return;
  h->stopping = 1;
  if (!h->gone) {
    uint8_t bye[XH_GPUHOST_HEADER] = { 0x41, 0x53, 0x47, 0x57, 0, 0, XH_GPUHOST_OP_BYE, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    (void)send(h->wire, bye, sizeof bye, MSG_NOSIGNAL | MSG_DONTWAIT);
    for (unsigned t = 0; t < grace_ms && !h->gone; t += 10) nap_ms(10);
    if (!h->gone) { LOGI("gpu-host: pid %d did not end after BYE: SIGTERM", (int)h->pid); kill(h->pid, SIGTERM); for (unsigned t = 0; t < grace_ms && !h->gone; t += 10) nap_ms(10); }
    if (!h->gone) { LOGI("gpu-host: pid %d did not end after SIGTERM: SIGKILL", (int)h->pid); kill(h->pid, SIGKILL); }
  }
  if (h->watcher_started) pthread_join(h->watcher, NULL);
  else { int st; if (waitpid(h->pid, &st, 0) == h->pid) say_gone(h, true, st); }
  close(h->wire);
  free(h);
}
