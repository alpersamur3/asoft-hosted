// SPDX-License-Identifier: MIT
// lifeline.c on the build host: ASOFT_LIFE_FD's parsing, the watcher noticing the end of a pipe (and ignoring bytes
// written to it), its hard limit, the lock's wait (a helper process holds the flock), and the lock's error text.
#define _GNU_SOURCE
#include "xnuhost.h"
#include "lifeline.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
static void nap(unsigned ms) { struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L }; nanosleep(&t, NULL); }

static bool log_has(const char *path, const char *text)
{
  FILE *f = fopen(path, "r");
  if (!f) return false;
  char line[1024];
  bool found = false;
  while (!found && fgets(line, sizeof line, f)) found = strstr(line, text) != NULL;
  fclose(f);
  return found;
}

static volatile int stopped, hard;
static void on_stop(void) { __atomic_store_n(&stopped, 1, __ATOMIC_SEQ_CST); }
static void on_hard(void) { __atomic_store_n(&hard, 1, __ATOMIC_SEQ_CST); }
static bool wait_for(volatile int *flag, unsigned ms)
{
  for (unsigned t = 0; t < ms; t += 10) { if (__atomic_load_n(flag, __ATOMIC_SEQ_CST)) return true; nap(10); }
  return __atomic_load_n(flag, __ATOMIC_SEQ_CST) != 0;
}

// A helper process that holds the lock for `hold_ms` (it says when it has it by closing `ready`'s write end, then
// writes its pid into the file as xnuhost does).
static pid_t hold_lock(const char *data, unsigned hold_ms)
{
  int ready[2];
  if (pipe(ready)) return -1;
  pid_t pid = fork();
  if (pid == 0) {
    close(ready[0]);
    char path[400];
    snprintf(path, sizeof path, "%s/xnuhost.lock", data);
    int fd = open(path, O_RDWR | O_CREAT, 0600);
    if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB)) _exit(1);
    char text[32];
    int n = snprintf(text, sizeof text, "%d\n", getpid());
    if (ftruncate(fd, 0) == 0) (void)!pwrite(fd, text, (size_t)n, 0);
    (void)!write(ready[1], "x", 1);
    nap(hold_ms);
    _exit(0);
  }
  close(ready[1]);
  char c;
  (void)!read(ready[0], &c, 1);
  close(ready[0]);
  return pid;
}

int main(void)
{
  char dir[256], logpath[300];
  snprintf(dir, sizeof dir, "/tmp/xh-lifeline-%d", getpid());
  mkdir(dir, 0700);
  snprintf(logpath, sizeof logpath, "%s/log", dir);
  xh_log_open(logpath, XH_LOG_INFO);

  // ---- ASOFT_LIFE_FD
  int p[2];
  CHECK(pipe(p) == 0);
  CHECK(p[0] > 2);
  char num[16];
  snprintf(num, sizeof num, "%d", p[0]);
  CHECK(xh_life_parse(NULL) == -1);                // not set: no line in the log
  CHECK(xh_life_parse("") == -1);
  CHECK(!log_has(logpath, "life line: ASOFT_LIFE_FD"));
  CHECK(xh_life_parse(num) == p[0]);
  CHECK(xh_life_parse("1") == -1);                 // 0, 1, 2 are the standard streams
  CHECK(xh_life_parse("2") == -1);
  CHECK(xh_life_parse("0") == -1);
  CHECK(xh_life_parse("-5") == -1);
  CHECK(xh_life_parse("abc") == -1);
  CHECK(xh_life_parse("7x") == -1);
  CHECK(xh_life_parse(" 7") == -1);
  CHECK(xh_life_parse("99999") == -1);             // not open
  CHECK(xh_life_parse("99999999999999999999") == -1);
  CHECK(log_has(logpath, "is not an open descriptor"));
  CHECK(log_has(logpath, "is not a descriptor number above 2"));
  CHECK(xh_life_init("nope") == -1 && xh_life_fd() == -1);
  CHECK(xh_life_init(num) == p[0] && xh_life_fd() == p[0]);
  CHECK(fcntl(p[0], F_GETFD) & FD_CLOEXEC);

  // ---- the watcher: bytes are ignored, the end of the pipe is noticed once
  CHECK(xh_life_start(p[0], on_stop, on_hard, 600) == 0);
  CHECK(write(p[1], "hello", 5) == 5);
  nap(150);
  CHECK(!stopped && !hard);
  CHECK(write(p[1], "more", 4) == 4);
  nap(100);
  CHECK(!stopped);
  double t0 = now();
  close(p[1]);
  CHECK(wait_for(&stopped, 2000));
  CHECK(now() - t0 < 1.0);
  CHECK(log_has(logpath, "life line: the app's process is gone"));
  CHECK(!hard);                                    // the limit has not passed yet
  CHECK(wait_for(&hard, 3000));                    // and after it the hard end is called (in the engine: _exit)
  CHECK(now() - t0 >= 0.55);
  CHECK(log_has(logpath, "did not end the process"));

  // xh_life_wait_gone on a socket pair: hang-up of the other end
  int sv[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  pid_t kid = fork();
  if (kid == 0) { close(sv[0]); nap(200); _exit(0); }
  close(sv[1]);
  t0 = now();
  CHECK(xh_life_wait_gone(sv[0]));
  CHECK(now() - t0 < 2.0);
  waitpid(kid, NULL, 0);
  close(sv[0]);

  // ---- the error text
  char text[800];
  xh_lock_describe("/d", "", text, sizeof text);
  CHECK(strstr(text, "is in use by another xnuhost (pid ?)"));
  char mine[16];
  snprintf(mine, sizeof mine, "%d", getpid());
  xh_lock_describe("/d", mine, text, sizeof text);
  CHECK(strstr(text, "is in use by another xnuhost (pid ") && strstr(text, ", alive)"));
  pid_t dead = fork();
  if (dead == 0) _exit(0);
  waitpid(dead, NULL, 0);
  char gone[16];
  snprintf(gone, sizeof gone, "%d", dead);
  xh_lock_describe("/d", gone, text, sizeof text);
  CHECK(strstr(text, "is in use by another xnuhost (pid ") && strstr(text, " is gone: its task processes still hold the lock)"));

  // ---- the lock: free, then held a second (the retry gets it), then held longer than the limit
  int fd = -1;
  CHECK(xh_data_lock(dir, 3000, 50, &fd) == 0 && fd >= 0);
  char buf[32] = "";
  CHECK(pread(fd, buf, sizeof buf - 1, 0) > 0 && atoi(buf) == getpid());
  close(fd);
  pid_t holder = hold_lock(dir, 1000);
  CHECK(holder > 0);
  t0 = now();
  CHECK(xh_data_lock(dir, 5000, 50, &fd) == 0);
  double waited = now() - t0;
  CHECK(waited > 0.6 && waited < 3.0);
  CHECK(log_has(logpath, "waiting for an earlier xnuhost to end"));
  waitpid(holder, NULL, 0);
  close(fd);

  holder = hold_lock(dir, 2500);
  t0 = now();
  CHECK(xh_data_lock(dir, 600, 50, &fd) == -2);
  waited = now() - t0;
  CHECK(waited >= 0.55 && waited < 2.0);
  char expect[64];
  snprintf(expect, sizeof expect, "(pid %d, alive)", holder);
  CHECK(log_has(logpath, expect));
  kill(holder, SIGKILL);                           // its own pid, started here
  waitpid(holder, NULL, 0);
  // the file still names the dead holder, the lock is free again: no wait, our pid is written
  CHECK(xh_data_lock(dir, 600, 50, &fd) == 0);
  close(fd);
  // one wait line per start, none per retry: two waits so far
  FILE *f = fopen(logpath, "r");
  int waits = 0;
  char line[1024];
  while (f && fgets(line, sizeof line, f)) if (strstr(line, "waiting for an earlier xnuhost")) waits++;
  if (f) fclose(f);
  CHECK(waits == 2);

  // a holder that is gone but whose pid a descendant keeps the lock for: the file names a dead pid
  {
    int pr[2];
    CHECK(pipe(pr) == 0);
    pid_t parent = fork();
    if (parent == 0) {
      close(pr[0]);
      char path[400];
      snprintf(path, sizeof path, "%s/xnuhost.lock", dir);
      int lf = open(path, O_RDWR | O_CREAT, 0600);
      flock(lf, LOCK_EX | LOCK_NB);
      char t[32];
      int n = snprintf(t, sizeof t, "%d\n", getpid());
      if (ftruncate(lf, 0) == 0) (void)!pwrite(lf, t, (size_t)n, 0);
      if (fork() == 0) { nap(2500); _exit(0); }       // the "task process" that inherited the lock
      (void)!write(pr[1], "x", 1);
      _exit(0);                                        // the "engine" ends first
    }
    close(pr[1]);
    char c;
    (void)!read(pr[0], &c, 1);
    close(pr[0]);
    waitpid(parent, NULL, 0);
    CHECK(xh_data_lock(dir, 400, 50, &fd) == -2);
    snprintf(expect, sizeof expect, "(pid %d is gone: its task processes still hold the lock)", parent);
    CHECK(log_has(logpath, expect));
    nap(2300);                                         // the helper child ends by itself
    CHECK(xh_data_lock(dir, 2000, 50, &fd) == 0);
    close(fd);
  }

  char rm[400];
  snprintf(rm, sizeof rm, "%s/xnuhost.lock", dir);
  unlink(rm);
  unlink(logpath);
  rmdir(dir);
  printf("%d checks, %d failed\n", checks, failures);
  return failures != 0;
}
