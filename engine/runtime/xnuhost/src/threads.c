// SPDX-License-Identifier: MIT
// The threads an app may ask the system about, and the vCPU threads' scheduling settings.
//
// <session>/threads lists xnuhost's busy threads, one "tid name" line each: the vCPUs (xnu-cpuN), the GPU's command
// threads (xnuhost-gpu, xnuhost-gpuslow), the display's copy threads (xnuhost-copy) and its finishers (xnuhost-show).
// The test app hands these tids to an Android performance hint session (ADPF), which only takes threads of its own uid;
// xnuhost's threads are. The file is rewritten whole (a temporary file and a rename) each time a thread registers, so
// a reader sees the old list or the new one. A stale file from an earlier run is removed at the start.
//
// vcpu-nice=N (-20..19, 0 = left as it is) and vcpu-uclamp=N (0..1024, -1 = left as it is) are applied by each vCPU
// thread to itself when it registers. An app's process may lower its nice down to -20 (Android's RLIMIT_NICE is 40);
// a refusal is logged once and the run goes on.
#define _GNU_SOURCE
#include "xnuhost.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#define THREADS_MAX 64

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct { int tid; char name[16]; } list[THREADS_MAX];
static unsigned count;
static char path[600], tmp[610];
static int vcpu_nice, vcpu_uclamp = -1;
static unsigned vcpus_expected, vcpus_seen;
static bool nice_said, uclamp_said;

// The kernel's struct sched_attr (include/uapi/linux/sched/types.h); bionic has no wrapper for sched_setattr.
struct xh_sched_attr {
  uint32_t size, sched_policy;
  uint64_t sched_flags;
  int32_t sched_nice;
  uint32_t sched_priority;
  uint64_t sched_runtime, sched_deadline, sched_period;
  uint32_t sched_util_min, sched_util_max;
};
#define XH_SCHED_FLAG_KEEP_POLICY 0x08
#define XH_SCHED_FLAG_KEEP_PARAMS 0x10
#define XH_SCHED_FLAG_UTIL_CLAMP_MIN 0x20

void xh_threads_init(const char *session, int nice, int uclamp, unsigned vcpus)
{
  pthread_mutex_lock(&lock);
  vcpus_expected = vcpus;
  vcpus_seen = 0;
  vcpu_nice = nice;
  vcpu_uclamp = uclamp;
  path[0] = tmp[0] = 0;
  count = 0;
  if (session && *session && snprintf(path, sizeof path, "%s/threads", session) < (int)sizeof path) {
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    unlink(path);
    unlink(tmp);
  } else path[0] = 0;
  pthread_mutex_unlock(&lock);
}

// With the lock held.
static void write_list(void)
{
  if (!*path) return;
  int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) { LOGE("threads: %s: %s", tmp, strerror(errno)); return; }
  char line[40];
  bool ok = true;
  for (unsigned i = 0; i < count && ok; i++) {
    int n = snprintf(line, sizeof line, "%d %s\n", list[i].tid, list[i].name);
    ok = n > 0 && write(fd, line, (size_t)n) == n;
  }
  if (close(fd) || !ok || rename(tmp, path)) { LOGE("threads: %s not written: %s", path, strerror(errno)); unlink(tmp); }
}

static void apply_vcpu(int tid, const char *name)
{
  if (vcpu_nice && setpriority(PRIO_PROCESS, (id_t)tid, vcpu_nice) && !nice_said) {
    nice_said = true;
    LOGI("threads: %s at nice %d: %s (vcpu-nice; the vCPUs stay at their nice)", name, vcpu_nice, strerror(errno));
  }
  if (vcpu_uclamp >= 0) {
    struct xh_sched_attr a = { .size = sizeof a, .sched_flags = XH_SCHED_FLAG_KEEP_POLICY | XH_SCHED_FLAG_KEEP_PARAMS | XH_SCHED_FLAG_UTIL_CLAMP_MIN,
                               .sched_util_min = (uint32_t)vcpu_uclamp, .sched_util_max = 1024 };
    if (syscall(SYS_sched_setattr, tid, &a, 0) && !uclamp_said) {
      uclamp_said = true;
      LOGI("threads: %s: uclamp.min %d refused: %s (vcpu-uclamp)", name, vcpu_uclamp, strerror(errno));
    }
  }
}

void xh_thread_register(const char *name, bool vcpu)
{
  const int tid = (int)syscall(SYS_gettid);
  pthread_mutex_lock(&lock);
  if (vcpu) apply_vcpu(tid, name);
  if (count < THREADS_MAX) {
    list[count].tid = tid;
    snprintf(list[count].name, sizeof list[count].name, "%s", name);
    count++;
    write_list();
  }
  const bool last = vcpu && ++vcpus_seen == vcpus_expected;
  pthread_mutex_unlock(&lock);
  if (last) xh_threads_say();
}

// The settings as one log line, when the last vCPU registered.
void xh_threads_say(void)
{
  pthread_mutex_lock(&lock);
  LOGI("threads: %u listed%s%s; vCPUs: nice %d%s, uclamp.min %d%s", count, *path ? " in " : " (no session folder)", path,
       vcpu_nice, nice_said ? " (refused)" : "", vcpu_uclamp, vcpu_uclamp < 0 ? " (unset)" : uclamp_said ? " (refused)" : "");
  pthread_mutex_unlock(&lock);
}
