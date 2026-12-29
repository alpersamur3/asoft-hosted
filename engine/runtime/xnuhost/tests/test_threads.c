// SPDX-License-Identifier: MIT
// threads.c on the build host: <session>/threads from threads that register themselves (one "tid name" line each,
// replaced whole, no temporary file left), the stale file removed at init, no file without a session folder, the
// 64-thread cap, a vCPU's nice applied to the vCPU only, and the log lines (the say line once the last vCPU came).
#define _GNU_SOURCE
#include "xnuhost.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static char dir[256], file[300], tmpfile_[310];

struct job { const char *name; bool vcpu; int tid, nice; };
static void *run(void *arg)
{
  struct job *j = arg;
  j->tid = (int)syscall(SYS_gettid);
  xh_thread_register(j->name, j->vcpu);
  j->nice = getpriority(PRIO_PROCESS, (id_t)j->tid);
  return NULL;
}

static void start_all(struct job *jobs, unsigned n)
{
  pthread_t t[80];
  for (unsigned i = 0; i < n; i++) pthread_create(&t[i], NULL, run, &jobs[i]);
  for (unsigned i = 0; i < n; i++) pthread_join(t[i], NULL);
}

// The file's lines into tids[] / names[]; the count, or -1 when there is no file.
static int read_list(int *tids, char names[][16], int max)
{
  FILE *f = fopen(file, "r");
  if (!f) return -1;
  int n = 0;
  while (n < max && fscanf(f, "%d %15s", &tids[n], names[n]) == 2) n++;
  fclose(f);
  return n;
}

static bool listed(const int *tids, char names[][16], int n, int tid, const char *name)
{
  for (int i = 0; i < n; i++) if (tids[i] == tid && !strcmp(names[i], name)) return true;
  return false;
}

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

static int count_in_log(const char *path, const char *text)
{
  FILE *f = fopen(path, "r");
  if (!f) return 0;
  char line[1024];
  int n = 0;
  while (fgets(line, sizeof line, f)) n += strstr(line, text) != NULL;
  fclose(f);
  return n;
}

int main(void)
{
  snprintf(dir, sizeof dir, "/tmp/test_threads.XXXXXX");
  if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
  snprintf(file, sizeof file, "%s/threads", dir);
  snprintf(tmpfile_, sizeof tmpfile_, "%s/threads.tmp", dir);
  char logpath[300];
  snprintf(logpath, sizeof logpath, "%s/log", dir);
  xh_log_open(logpath, XH_LOG_INFO);

  // a stale list and a stale temporary file of an earlier run go at init
  FILE *f = fopen(file, "w"); fputs("1 old\n", f); fclose(f);
  f = fopen(tmpfile_, "w"); fputs("2 old\n", f); fclose(f);
  xh_threads_init(dir, 5, -1, 2);               // nice 5: raising one's nice is always allowed
  CHECK(access(file, F_OK) != 0);
  CHECK(access(tmpfile_, F_OK) != 0);

  // two vCPUs and a copy thread
  struct job jobs[3] = { { "xnu-cpu0", true, 0, 0 }, { "xnu-cpu1", true, 0, 0 }, { "xnuhost-copy", false, 0, 0 } };
  const int before = getpriority(PRIO_PROCESS, 0);
  start_all(jobs, 3);
  int tids[80];
  char names[80][16];
  int n = read_list(tids, names, 80);
  CHECK(n == 3);
  for (unsigned i = 0; i < 3; i++) CHECK(listed(tids, names, n, jobs[i].tid, jobs[i].name));
  CHECK(access(tmpfile_, F_OK) != 0);
  CHECK(jobs[0].nice == 5 && jobs[1].nice == 5);  // the vCPUs took vcpu-nice
  CHECK(jobs[2].nice == before);                  // the copy thread kept its nice
  CHECK(getpriority(PRIO_PROCESS, 0) == before);  // and so did this one
  CHECK(count_in_log(logpath, "threads: ") == 1); // the say line, once, when the second vCPU came
  CHECK(log_has(logpath, " listed in "));         // 2 or 3: the copy thread may come before or after the last vCPU
  CHECK(log_has(logpath, "vCPUs: nice 5, uclamp.min -1 (unset)"));

  // the file is replaced whole: one more thread, four lines
  struct job more = { "xnuhost-gpu", false, 0, 0 };
  start_all(&more, 1);
  n = read_list(tids, names, 80);
  CHECK(n == 4);
  CHECK(listed(tids, names, n, more.tid, "xnuhost-gpu"));

  // the cap: 64 listed at most; the 15-character name comes through whole
  xh_threads_init(dir, 0, -1, 0);
  CHECK(access(file, F_OK) != 0);
  struct job many[70];
  for (unsigned i = 0; i < 70; i++) many[i] = (struct job){ i ? "xnu-cpu" : "xnuhost-gpuslow", false, 0, 0 };
  start_all(many, 70);
  n = read_list(tids, names, 80);
  CHECK(n == 64);
  CHECK(listed(tids, names, n, many[0].tid, "xnuhost-gpuslow"));

  // no session folder: no file, registering still works
  xh_threads_init("", 0, -1, 1);
  unlink(file);
  struct job lone = { "xnu-cpu0", true, 0, 0 };
  start_all(&lone, 1);
  CHECK(access(file, F_OK) != 0);
  CHECK(log_has(logpath, "(no session folder)"));

  // a uclamp request: refused or taken, the run goes on, and the say line says which
  xh_threads_init(dir, 0, 0, 1);
  struct job clamp = { "xnu-cpu0", true, 0, 0 };
  start_all(&clamp, 1);
  CHECK(log_has(logpath, "uclamp.min 0"));

  unlink(file);
  unlink(logpath);
  rmdir(dir);
  printf("%d checks, %d failed\n", checks, failures);
  return failures != 0;
}
