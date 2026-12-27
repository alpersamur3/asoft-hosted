// SPDX-License-Identifier: MIT
// The engine's two ties to the app that started it (2026-12-10): the life line (ASOFT_LIFE_FD, a descriptor whose
// other end the app's process holds: end-of-file means the app is gone and nobody shows the screen) and the data
// folder's lock (xnuhost.lock), which waits a little for an earlier tree that is going away.
#define _GNU_SOURCE
#include "xnuhost.h"
#include "lifeline.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

// ---- the life line ----------------------------------------------------------------------------------
static int life_fd = -1;

int xh_life_parse(const char *text)
{
  if (!text || !*text) return -1;
  char *end = NULL;
  errno = 0;
  long v = strtol(text, &end, 10);
  if (errno || *end || v <= 2 || v > 1000000 || *text < '0' || *text > '9') { LOGI("life line: ASOFT_LIFE_FD=\"%s\" is not a descriptor number above 2: ignored", text); return -1; }
  if (fcntl((int)v, F_GETFD) < 0) { LOGI("life line: ASOFT_LIFE_FD=%ld is not an open descriptor: ignored", v); return -1; }
  return (int)v;
}

int xh_life_init(const char *text)
{
  life_fd = xh_life_parse(text);
  if (life_fd >= 0) fcntl(life_fd, F_SETFD, FD_CLOEXEC);
  return life_fd;
}

int xh_life_fd(void) { return life_fd; }

void xh_life_close_in_child(void)
{
  if (life_fd >= 0) { close(life_fd); life_fd = -1; }
}

void xh_life_close_for_exec(void)
{
  int keep = life_fd;
  if (keep >= 0) fcntl(keep, F_SETFD, 0);       // survives the exec: the new image reads ASOFT_LIFE_FD again
  // every descriptor but the log's and the life line's (main.c's restart closed them all with close_range; that is
  // one call for the range below and one above the line)
#ifdef SYS_close_range
  if (keep < 0 ? syscall(SYS_close_range, 3u, ~0u, 0u) == 0
               : (keep <= 3 || syscall(SYS_close_range, 3u, (unsigned)keep - 1, 0u) == 0) && syscall(SYS_close_range, (unsigned)keep + 1, ~0u, 0u) == 0) return;
#endif
  for (int fd = 3; fd < 4096; fd++) if (fd != keep) close(fd);
}

struct life_job { int fd; void (*stop)(void); void (*hard_exit)(void); unsigned limit_ms; };

static void sleep_ms(unsigned ms)
{
  struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L };
  while (nanosleep(&t, &t) && errno == EINTR) { }
}

// Blocks until the other end is gone. Bytes written to the line are read and dropped.
bool xh_life_wait_gone(int fd)
{
  for (;;) {
    struct pollfd p = { .fd = fd, .events = POLLIN };
    int n = poll(&p, 1, -1);
    if (n < 0) { if (errno == EINTR) continue; return true; }
    if (p.revents & POLLIN) {
      char sink[256];
      ssize_t got = read(fd, sink, sizeof sink);
      if (got == 0) return true;
      if (got < 0 && errno != EINTR && errno != EAGAIN) return true;
      continue;                                   // data: drained, and the hang-up shows up as the read that returns 0
    }
    if (p.revents & (POLLHUP | POLLERR | POLLNVAL)) return true;
  }
}

static void *life_main(void *arg)
{
  struct life_job *job = arg;
  sigset_t all;
  sigfillset(&all);
  static const int faults[] = { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE };   // blocked, a fault ends the process with no line
  for (unsigned i = 0; i < sizeof faults / sizeof *faults; i++) sigdelset(&all, faults[i]);
  pthread_sigmask(SIG_BLOCK, &all, NULL);
  pthread_setname_np(pthread_self(), "xnuhost-life");
  if (!xh_life_wait_gone(job->fd)) return NULL;
  LOGI("life line: the app's process is gone: shutting the guest down (storage synced), at the latest after %u s the process ends", job->limit_ms / 1000);
  job->stop();
  sleep_ms(job->limit_ms);
  LOGE("life line: the clean shutdown did not end the process in %u s: ending it now", job->limit_ms / 1000);
  job->hard_exit();
  return NULL;
}

int xh_life_start(int fd, void (*stop)(void), void (*hard_exit)(void), unsigned limit_ms)
{
  static struct life_job job;
  job = (struct life_job){ fd, stop, hard_exit, limit_ms };
  pthread_t t;
  if (pthread_create(&t, NULL, life_main, &job)) { LOGE("life line: no thread: %s", strerror(errno)); return -1; }
  pthread_detach(t);
  return 0;
}

// ---- the data folder's lock -------------------------------------------------------------------------
void xh_lock_describe(const char *data, const char *pidtext, char *out, size_t size)
{
  char *end = NULL;
  long pid = *pidtext ? strtol(pidtext, &end, 10) : 0;
  if (!*pidtext || *end || pid <= 0) {
    snprintf(out, size, "data: %s is in use by another xnuhost (pid ?): not started", data);
  } else if (kill((pid_t)pid, 0) == 0 || errno == EPERM) {
    snprintf(out, size, "data: %s is in use by another xnuhost (pid %s, alive): not started", data, pidtext);
  } else {
    snprintf(out, size, "data: %s is in use by another xnuhost (pid %s is gone: its task processes still hold the lock): not started", data, pidtext);
  }
}

int xh_data_lock(const char *data, unsigned wait_ms, unsigned step_ms, int *fd_out)
{
  char lock[600];
  snprintf(lock, sizeof lock, "%s/xnuhost.lock", data);
  int lfd = open(lock, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (lfd < 0) { LOGE("data: %s: %s", lock, strerror(errno)); return -1; }
  bool told = false;
  unsigned waited = 0;
  while (flock(lfd, LOCK_EX | LOCK_NB)) {
    if (errno != EWOULDBLOCK && errno != EINTR) { LOGE("data: %s: flock: %s", lock, strerror(errno)); close(lfd); return -1; }
    if (waited >= wait_ms) {
      char other[32] = "";
      ssize_t n = pread(lfd, other, sizeof other - 1, 0);
      other[n > 0 ? strcspn(other, "\n") : 0] = 0;
      char text[800];
      xh_lock_describe(data, other, text, sizeof text);
      LOGE("%s", text);
      close(lfd);
      return -2;
    }
    if (!told) { told = true; LOGI("data: %s is held: waiting for an earlier xnuhost to end (up to %u s)", data, wait_ms / 1000); }
    sleep_ms(step_ms);
    waited += step_ms;
  }
  char pid[32];
  int len = snprintf(pid, sizeof pid, "%d\n", getpid());
  if (ftruncate(lfd, 0) == 0) (void)!pwrite(lfd, pid, (size_t)len, 0);
  if (fd_out) *fd_out = lfd;
  return 0;
}
