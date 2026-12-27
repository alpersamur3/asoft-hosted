// SPDX-License-Identifier: MIT
// gpuhost.c on the build host: the path rule, the config key, and the process's life (spawn, READY, BYE, a host that exits, a host that
// ignores BYE and SIGTERM, a path that does not exist). The stand-in host is this very binary run with --serve (it speaks the wire's
// header: ASGW, version 0, op, len, status).
#define _GNU_SOURCE
#include "xnuhost.h"
#include "gpuhost.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <pthread.h>
#include <sys/wait.h>
#include "xnuloader/machine.h"
#include <time.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static void nap(unsigned ms) { struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L }; nanosleep(&t, NULL); }
static bool wait_for(bool (*f)(const xh_gpuhost *), const xh_gpuhost *h, unsigned ms) { for (unsigned t = 0; t < ms; t += 10) { if (f(h)) return true; nap(10); } return f(h); }
static bool alive(pid_t pid) { return kill(pid, 0) == 0; }

// ---- the stand-in host --------------------------------------------------------------------------------
static void put_msg(int fd, unsigned op, int status, const char *text)
{
  unsigned char m[16 + 64] = { 0x41, 0x53, 0x47, 0x57, 0, 0, (unsigned char)op, (unsigned char)(op >> 8) };
  size_t n = text ? strlen(text) : 0;
  m[8] = (unsigned char)n;
  memcpy(m + 12, &status, 4);
  if (n) memcpy(m + 16, text, n);
  send(fd, m, 16 + n, MSG_NOSIGNAL);
}

static int stub_main(int argc, char **argv)
{
  // argv: --serve WIRE RAM --ram-base HEX --ram-size N
  if (argc < 8 || strcmp(argv[1], "--serve") || strcmp(argv[4], "--ram-base") || strcmp(argv[6], "--ram-size")) return 64;
  int wire = atoi(argv[2]), ram = atoi(argv[3]);
  if (fcntl(ram, F_GETFD) < 0) return 65;                  // the RAM descriptor must have reached us
  const char *mode = getenv("STUB_MODE");
  if (mode && !strcmp(mode, "exit3")) return 3;
  if (mode && !strcmp(mode, "refuse")) { put_msg(wire, 0x100, -19, "no device"); nap(200); return 0; }
  if (mode && !strcmp(mode, "stubborn")) { signal(SIGTERM, SIG_IGN); put_msg(wire, 0x100, 0, NULL); for (;;) pause(); }
  if (mode && !strcmp(mode, "orphan")) { put_msg(wire, 0x100, 0, NULL); for (;;) pause(); }
  put_msg(wire, 0x100, 0, NULL);
  const bool mmio = mode && !strcmp(mode, "mmio");
  uint64_t in_order = 0, seen = 0, expect = 1;
  for (;;) {
    unsigned char b[128];
    ssize_t n = recv(wire, b, sizeof b, 0);
    if (n <= 0) return 0;                                  // the peer closed
    unsigned op = b[6] | b[7] << 8;
    if (n >= 16 && op == 4) return 0;                      // BYE
    if (!mmio || n < 16) continue;
    if (op == 0x10 && n >= 32) {                           // MMIO_READ {bar,size,off}
      uint32_t bar = b[16] | b[17] << 8 | b[18] << 16 | (uint32_t)b[19] << 24, size = b[20];
      uint64_t off; memcpy(&off, b + 24, 8);
      uint64_t v = off * 3 + size + bar;                   // a value the test can predict
      if (off == 0x800) { unsigned char irq[24] = { 0x41, 0x53, 0x47, 0x57, 1, 0, 0x01, 0x01, 8 }; irq[16] = 2; irq[20] = 1; send(wire, irq, 24, MSG_NOSIGNAL); }   // IRQ vector 2 up, before the answer
      if (off == 0x804) { unsigned char irq[24] = { 0x41, 0x53, 0x47, 0x57, 1, 0, 0x01, 0x01, 8 }; irq[16] = 2; irq[20] = 0; send(wire, irq, 24, MSG_NOSIGNAL); }   // and down
      if (off == 0x808) { unsigned char irq[24] = { 0x41, 0x53, 0x47, 0x57, 1, 0, 0x01, 0x01, 8 }; irq[16] = 9; irq[20] = 1; send(wire, irq, 24, MSG_NOSIGNAL); }   // a vector that is not wired
      if (off == 0x810) { unsigned char irq[24] = { 0x41, 0x53, 0x47, 0x57, 1, 0, 0x01, 0x01, 8 }; irq[16] = 1; irq[20] = 1; send(wire, irq, 24, MSG_NOSIGNAL); irq[20] = 0; send(wire, irq, 24, MSG_NOSIGNAL); nap(400); }   // a pulse, then the host is busy (a STATUS=0 write waiting for GPU work) before it answers
      if (off == 0x900) v = in_order | seen << 32;         // the writes seen, and how many of them in the order 1, 2, 3 ...
      unsigned char r[24] = { 0x41, 0x53, 0x47, 0x57, 1, 0, 0x11, 0, 8 };
      memcpy(r + 16, &v, 8);
      send(wire, r, 24, MSG_NOSIGNAL);
    } else if (op == 0x12 && n >= 40) {                    // MMIO_WRITE {bar,size,off,value}
      uint64_t value; memcpy(&value, b + 32, 8);
      seen++;
      if (value == expect) { in_order++; expect++; }
    }
  }
}

// ---- the tests ----------------------------------------------------------------------------------------
static void test_config_and_paths(void)
{
  CHECK(xh_gpuhost_mode_valid("kgsl") && xh_gpuhost_mode_valid("remote") && !xh_gpuhost_mode_valid("vulkan") && !xh_gpuhost_mode_valid("") && !xh_gpuhost_mode_valid(NULL));
  CHECK(!xh_gpuhost_mode_remote("kgsl") && xh_gpuhost_mode_remote("remote") && !xh_gpuhost_mode_remote(NULL));
  xh_config c;
  xh_config_defaults(&c);
  CHECK(!strcmp(c.asoft_gpu, "kgsl") && !*c.asoft_gpu_host);                         // default off
  CHECK(xh_config_set(&c, "asoft-gpu", "remote") == 0 && !strcmp(c.asoft_gpu, "remote"));
  CHECK(xh_config_set(&c, "asoft-gpu", "vulkan") != 0 && !strcmp(c.asoft_gpu, "remote"));   // a bad value changes nothing
  CHECK(xh_config_set(&c, "asoft-gpu", "kgsl") == 0 && !strcmp(c.asoft_gpu, "kgsl"));
  CHECK(xh_config_set(&c, "asoft-gpu-host", "/data/x/asoft-gpu-host") == 0 && !strcmp(c.asoft_gpu_host, "/data/x/asoft-gpu-host"));
  char big[600]; memset(big, 'a', sizeof big - 1); big[sizeof big - 1] = 0;
  CHECK(xh_config_set(&c, "asoft-gpu-host", big) != 0);
  CHECK(!*c.asoft_gpu_lib);                                                              // the library: beside the process by default
  CHECK(xh_config_set(&c, "asoft-gpu-lib", "/data/user/0/x/files/vulkan-layer/libreims_vgpu.so") == 0
        && !strcmp(c.asoft_gpu_lib, "/data/user/0/x/files/vulkan-layer/libreims_vgpu.so"));
  CHECK(xh_config_set(&c, "asoft-gpu-lib", big) != 0);
  CHECK(!*c.asoft_gpu_states);                                                           // the state list: none by default
  CHECK(xh_config_set(&c, "asoft-gpu-states", "/data/local/tmp/warm") == 0 && !strcmp(c.asoft_gpu_states, "/data/local/tmp/warm"));
  CHECK(xh_config_set(&c, "asoft-gpu-states", big) != 0);
  CHECK(!*c.asoft_gpu_trace);                                                            // the trace: none by default
  CHECK(xh_config_set(&c, "asoft-gpu-trace", "/data/local/tmp/t.txt") == 0 && !strcmp(c.asoft_gpu_trace, "/data/local/tmp/t.txt"));
  CHECK(!*c.asoft_gpu_log);                                                              // the log filter: not given by default
  CHECK(xh_config_set(&c, "asoft-gpu-log", "warn,reims_vgpu::graphics::compile=debug") == 0 && !strcmp(c.asoft_gpu_log, "warn,reims_vgpu::graphics::compile=debug"));
  CHECK(xh_config_set(&c, "asoft-gpu-log", big) != 0 && !strcmp(c.asoft_gpu_log, "warn,reims_vgpu::graphics::compile=debug"));   // too long: refused, unchanged
  char out[64];
  CHECK(xh_gpuhost_resolve("/a/b", "/lib/xnuhost", out, sizeof out) && !strcmp(out, "/a/b"));
  CHECK(xh_gpuhost_resolve("", "/data/app/lib/arm64/libxnuhost.so", out, sizeof out) && !strcmp(out, "/data/app/lib/arm64/asoft-gpu-host"));   // neither exists: the old name
  {
    // the app's name wins when it is there; the old name when only it is
    char dir[] = "/tmp/gpuhost-resolve-XXXXXX", exe[128], want[160], f[160];
    CHECK(mkdtemp(dir) != NULL);
    snprintf(exe, sizeof exe, "%s/libxnuhost.so", dir);
    snprintf(f, sizeof f, "%s/asoft-gpu-host", dir); close(open(f, O_CREAT | O_WRONLY, 0755));
    CHECK(xh_gpuhost_resolve("", exe, out, sizeof out) && (snprintf(want, sizeof want, "%s/asoft-gpu-host", dir), !strcmp(out, want)));
    snprintf(f, sizeof f, "%s/libasoftgpuhost.so", dir); close(open(f, O_CREAT | O_WRONLY, 0755));
    CHECK(xh_gpuhost_resolve("", exe, out, sizeof out) && (snprintf(want, sizeof want, "%s/libasoftgpuhost.so", dir), !strcmp(out, want)));
    CHECK(xh_gpuhost_resolve("/x/y", exe, out, sizeof out) && !strcmp(out, "/x/y"));   // configured wins over both
    snprintf(f, sizeof f, "%s/libasoftgpuhost.so", dir); unlink(f);
    snprintf(f, sizeof f, "%s/asoft-gpu-host", dir); unlink(f);
    rmdir(dir);
  }
  CHECK(xh_config_set(&c, "asoft-gpu-region", "1024") == 0 && c.asoft_gpu_region_mb == 1024);
  CHECK(xh_config_set(&c, "asoft-gpu-region", "512") != 0 && xh_config_set(&c, "asoft-gpu-region", "2048") != 0 && c.asoft_gpu_region_mb == 1024);   // the library's region is exactly 1 GiB
  { xh_config d; xh_config_defaults(&d); CHECK(d.asoft_gpu_region_mb == 1024 && ((uint64_t)d.asoft_gpu_region_mb << 20) == 0x40000000ull && XH_REIMS_REGION_MB == 1024); }
  CHECK(xh_gpuhost_resolve(NULL, "xnuhost", out, sizeof out) && !strcmp(out, "asoft-gpu-host"));
  CHECK(!xh_gpuhost_resolve("", "/very/long/folder/name/that/does/not/fit/in/the/buffer/xnuhost", out, sizeof out));
}

static void test_there_and_bye(void)
{
  unsetenv("STUB_MODE");
  xh_gpuhost *h = xh_gpuhost_start("/proc/self/exe", 2, 0x800000000ull, 4096, NULL);       // fd 2 = stderr: open in the child
  CHECK(h != NULL);
  if (!h) return;
  pid_t pid = xh_gpuhost_pid(h);
  CHECK(pid > 1 && alive(pid));
  CHECK(wait_for(xh_gpuhost_is_there, h, 3000));
  CHECK(!xh_gpuhost_is_gone(h));
  xh_gpuhost_stop(h, 3000);                                // BYE: the stand-in ends by itself, no signal
  CHECK(!alive(pid) || waitpid(pid, NULL, WNOHANG) < 0);   // reaped by the watcher
}

static void test_host_that_exits(void)
{
  setenv("STUB_MODE", "exit3", 1);
  xh_gpuhost *h = xh_gpuhost_start("/proc/self/exe", 2, 0, 4096, NULL);
  CHECK(h != NULL);
  if (!h) return;
  CHECK(wait_for(xh_gpuhost_is_gone, h, 3000));
  CHECK(!xh_gpuhost_is_there(h));
  xh_gpuhost_stop(h, 100);                                 // already gone: returns at once
}

static void test_refused_device(void)
{
  setenv("STUB_MODE", "refuse", 1);
  xh_gpuhost *h = xh_gpuhost_start("/proc/self/exe", 2, 0, 4096, NULL);
  CHECK(h != NULL);
  if (!h) return;
  CHECK(wait_for(xh_gpuhost_is_gone, h, 3000));
  CHECK(!xh_gpuhost_is_there(h));                          // READY with a status is not "there"
  xh_gpuhost_stop(h, 100);
}

static void test_stubborn_host_is_killed(void)
{
  setenv("STUB_MODE", "stubborn", 1);
  xh_gpuhost *h = xh_gpuhost_start("/proc/self/exe", 2, 0, 4096, NULL);
  CHECK(h != NULL);
  if (!h) return;
  pid_t pid = xh_gpuhost_pid(h);
  CHECK(wait_for(xh_gpuhost_is_there, h, 3000));
  struct timespec a, b;
  clock_gettime(CLOCK_MONOTONIC, &a);
  xh_gpuhost_stop(h, 150);                                 // BYE ignored, SIGTERM ignored, SIGKILL
  clock_gettime(CLOCK_MONOTONIC, &b);
  double s = (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9;
  CHECK(s < 3.0);
  CHECK(kill(pid, 0) != 0);                                // really gone
}

static void test_missing_file_and_bad_descriptor(void)
{
  CHECK(xh_gpuhost_start("/nonexistent/asoft-gpu-host", 2, 0, 4096, NULL) == NULL);
  CHECK(xh_gpuhost_start("", 2, 0, 4096, NULL) == NULL);
  setenv("STUB_MODE", "", 1);
  xh_gpuhost *h = xh_gpuhost_start("/proc/self/exe", 977, 0, 4096, NULL);   // not an open descriptor: the stand-in says 65
  CHECK(h != NULL);
  if (h) { CHECK(wait_for(xh_gpuhost_is_gone, h, 3000)); xh_gpuhost_stop(h, 100); }
}

// The engine's end: when it dies without a word, the host goes with it (PR_SET_PDEATHSIG). A forked "engine" starts the host, reports its pid
// on a pipe, and _exits; the host must be gone soon after.
static void test_host_dies_with_the_engine(void)
{
  int p[2];
  CHECK(pipe(p) == 0);
  pid_t engine = fork();
  if (engine == 0) {
    setenv("STUB_MODE", "orphan", 1);
    xh_gpuhost *h = xh_gpuhost_start("/proc/self/exe", 2, 0, 4096, NULL);
    int pid = h ? xh_gpuhost_pid(h) : -1;
    (void)!write(p[1], &pid, sizeof pid);
    _exit(0);
  }
  int pid = -1;
  CHECK(read(p[0], &pid, sizeof pid) == (ssize_t)sizeof pid && pid > 1);
  waitpid(engine, NULL, 0);
  bool gone = false;
  for (int i = 0; i < 300 && !gone; i++) { gone = !alive(pid) || kill(pid, 0) != 0; if (!gone) { char path[64]; snprintf(path, sizeof path, "/proc/%d/stat", pid); FILE *f = fopen(path, "r"); char line[256] = ""; if (f) { if (fgets(line, sizeof line, f)) { char *r = strrchr(line, ')'); gone = r && r[2] == 'Z'; } fclose(f); } else gone = true; } if (!gone) nap(10); }
  CHECK(gone);
  if (!gone) kill(pid, SIGKILL);
}

// ---- the register block and the interrupts (G1) ----------------------------------------------------------
#define NLEV 8
static struct { unsigned intid; int level; } irq_log[64];
static int irq_n;
static pthread_mutex_t irq_log_mu = PTHREAD_MUTEX_INITIALIZER;
static void fake_gic(unsigned intid, bool level) { pthread_mutex_lock(&irq_log_mu); if (irq_n < 64) { irq_log[irq_n].intid = intid; irq_log[irq_n].level = level; irq_n++; } pthread_mutex_unlock(&irq_log_mu); }
static int irq_count(void) { pthread_mutex_lock(&irq_log_mu); int n = irq_n; pthread_mutex_unlock(&irq_log_mu); return n; }
static bool wait_irqs(int n) { for (int t = 0; t < 3000; t += 5) { if (irq_count() >= n) return true; nap(5); } return false; }

static void *reader(void *arg)
{
  xh_gpuhost *h = arg;
  static _Atomic int bad;
  for (int i = 0; i < 300; i++) {
    uint64_t off = (uint64_t)(i + 1) * 16 + (uint64_t)(pthread_self() & 0xfff) * 65536;
    uint64_t v = xh_gpuhost_mmio_read(h, off, 4);
    if (v != off * 3 + 4) bad++;
  }
  return (void *)(intptr_t)bad;
}

static volatile int slow_done; static uint64_t slow_value;
static void *slow_read(void *arg) { slow_value = xh_gpuhost_mmio_read(arg, 0x810, 4); slow_done = 1; return NULL; }

static void test_mmio_and_irq(void)
{
  setenv("STUB_MODE", "mmio", 1);
  xh_gpuhost *h = xh_gpuhost_start("/proc/self/exe", 2, 0x800000000ull, 4096, NULL);
  CHECK(h != NULL);
  if (!h) return;
  CHECK(wait_for(xh_gpuhost_is_there, h, 3000));
  CHECK(xh_gpuhost_mmio_read(h, 0x10, 4) == 0x10 * 3 + 4);          // forwarded, answered by the host
  CHECK(xh_gpuhost_mmio_read(h, 0x18, 8) == 0x18 * 3 + 8);
  // interrupts: the host raises vector 2 while it answers a read; SPI base + 2 goes up, then down
  xh_gpuhost_set_irq(h, XH_REIMS_SPI_BASE, XH_REIMS_VECTORS, fake_gic);
  (void)xh_gpuhost_mmio_read(h, 0x800, 4);
  CHECK(wait_irqs(1));
  CHECK(irq_log[0].intid == XH_REIMS_SPI_BASE + 2 && irq_log[0].level == 1);
  (void)xh_gpuhost_mmio_read(h, 0x804, 4);
  CHECK(wait_irqs(2));
  CHECK(irq_log[1].intid == XH_REIMS_SPI_BASE + 2 && irq_log[1].level == 0);
  // the host is busy and has not answered a read yet: its pulse still reaches the sink meanwhile (the IRQ reader holds nothing the read holds)
  {
    int before = irq_count();
    uint64_t t0 = 0; (void)t0;
    pthread_t rt; pthread_create(&rt, NULL, slow_read, h);
    bool got = wait_irqs(before + 2);
    CHECK(got && !slow_done);                                       // both edges of the pulse arrived while the read still waits
    pthread_join(rt, NULL);
    CHECK(slow_done && slow_value == 0x810 * 3 + 4);
    CHECK(irq_log[before].intid == XH_REIMS_SPI_BASE + 1 && irq_log[before].level == 1 && irq_log[before + 1].level == 0);
    irq_n = 2;                                                      // back to the two entries the checks below count
  }
  (void)xh_gpuhost_mmio_read(h, 0x808, 4);                          // vector 9 is not wired: dropped, nothing reaches the GIC
  nap(100);
  CHECK(irq_count() == 2);
  // writes keep their order: 1 ... 500, then the host says how many arrived as 1, 2, 3 ...
  for (uint64_t i = 1; i <= 500; i++) xh_gpuhost_mmio_write(h, 0x40, 4, i);
  uint64_t r = xh_gpuhost_mmio_read(h, 0x900, 4);                   // a read goes behind the writes
  CHECK((r & 0xffffffffu) == 500 && (r >> 32) == 500);
  // four threads reading at once: each gets its own answer
  pthread_t t[4]; void *bad[4];
  for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, reader, h);
  for (int i = 0; i < 4; i++) pthread_join(t[i], &bad[i]);
  CHECK(!bad[0] && !bad[1] && !bad[2] && !bad[3]);
  pid_t pid = xh_gpuhost_pid(h);
  kill(pid, SIGKILL);                                               // a dead host: reads give all ones at once, writes are dropped
  CHECK(wait_for(xh_gpuhost_is_gone, h, 3000));
  struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a);
  CHECK(xh_gpuhost_mmio_read(h, 0x10, 4) == ~0ull);
  xh_gpuhost_mmio_write(h, 0x40, 4, 1);
  clock_gettime(CLOCK_MONOTONIC, &b);
  CHECK(b.tv_sec - a.tv_sec < 1);
  xh_gpuhost_stop(h, 100);
}

// A level raised before the sink is set is replayed to it.
static void test_irq_replay(void)
{
  setenv("STUB_MODE", "mmio", 1);
  irq_n = 0;
  xh_gpuhost *h = xh_gpuhost_start("/proc/self/exe", 2, 0, 4096, NULL);
  CHECK(h != NULL);
  if (!h) return;
  CHECK(wait_for(xh_gpuhost_is_there, h, 3000));
  (void)xh_gpuhost_mmio_read(h, 0x800, 4);                          // vector 2 up, no sink yet
  nap(100);
  CHECK(irq_count() == 0);
  xh_gpuhost_set_irq(h, 100, 4, fake_gic);
  CHECK(irq_count() == 1 && irq_log[0].intid == 102 && irq_log[0].level == 1);
  xh_gpuhost_stop(h, 3000);
}

// The node: /arm-io/reims-gpu, as the loader writes it.
static uint64_t be_or_le64(const xl_adt_prop *p, unsigned i) { uint64_t v; memcpy(&v, p->value + i * 8, 8); return v; }
static void test_node(void)
{
  static const xl_device_kind kinds[] = { XL_DEV_BLOCK, XL_DEV_INPUT, XL_DEV_GPU };
  xl_machine m;
  memset(&m, 0, sizeof m);
  xl_machine_board(&m, 4, kinds, 3);
  m.timebase_hz = 19200000; m.dram_base = 0x800004000ull; m.dram_size = 0x40000000; m.model = "iPhone18,2";
  m.host_vector = 0x2000100000ull; m.user_va_limit = 0x7e00000000ull; m.host_page_size = 4096;
  const char *err = NULL;
  xl_adt_node *t = xl_machine_tree(&m, &err);                       // without the device: no node
  CHECK(t && !xl_adt_find(t, "arm-io/reims-gpu") && xl_adt_find(t, "arm-io/virtio-gpu"));
  m.reims_reg_base = XH_REIMS_REG_PA; m.reims_reg_size = XH_REIMS_REG_SIZE;
  m.reims_region_pa = 0x2040000000ull; m.reims_region_size = 256ull << 20;
  m.reims_intid_base = XH_REIMS_SPI_BASE; m.reims_nvec = XH_REIMS_VECTORS;
  t = xl_machine_tree(&m, &err);
  CHECK(t != NULL);
  const xl_adt_node *n = t ? xl_adt_find(t, "arm-io/reims-gpu") : NULL;
  CHECK(n != NULL);
  if (!n) return;
  const xl_adt_prop *p = xl_adt_get(n, "compatible");
  CHECK(p && p->length == strlen("reims-gpu,asoft") + 1 && !memcmp(p->value, "reims-gpu,asoft", p->length));
  p = xl_adt_get(n, "reg");
  CHECK(p && p->length == 32);
  if (p && p->length == 32) {
    CHECK(be_or_le64(p, 0) == XH_REIMS_REG_PA - XL_BOARD_ARMIO_BASE && be_or_le64(p, 1) == XH_REIMS_REG_SIZE);     // armio-relative, as virtio-gpu's reg
    CHECK(be_or_le64(p, 2) == 0x2040000000ull - XL_BOARD_ARMIO_BASE && be_or_le64(p, 3) == (256ull << 20));
  }
  const xl_adt_node *v = xl_adt_find(t, "arm-io/virtio-gpu");
  const xl_adt_prop *vr = xl_adt_get(v, "reg");
  CHECK(vr && vr->length == 16);                                    // the precedent: one range in the same encoding
  p = xl_adt_get(n, "droidvm,intid");
  CHECK(p && p->length == 4 && *(const uint32_t *)p->value == XH_REIMS_SPI_BASE);
  p = xl_adt_get(n, "droidvm,intids");
  CHECK(p && p->length == 4 * XH_REIMS_VECTORS && ((const uint32_t *)p->value)[0] == 64 && ((const uint32_t *)p->value)[3] == 67);
  p = xl_adt_get(n, "reims-region");
  CHECK(p && p->length == 16 && be_or_le64(p, 0) == 0x2040000000ull && be_or_le64(p, 1) == (256ull << 20));
  CHECK(xl_adt_get(n, "dma-coherent") != NULL && xl_adt_get(n, "interrupts") == NULL);
  // the register block is clear of every virtio window (16 of them) and of the GIC and cpufreq windows
  CHECK(XH_REIMS_REG_PA >= XL_BOARD_VIRTIO + 16 * XL_BOARD_VIRTIO_SIZE && XH_REIMS_REG_PA + XH_REIMS_REG_SIZE <= XL_BOARD_IO_BASE + XL_BOARD_IO_SIZE);
  CHECK(XH_REIMS_SPI_BASE >= XL_BOARD_VIRTIO_SPI + 16 && XH_REIMS_SPI_BASE + XH_REIMS_VECTORS <= 992);
}

int main(int argc, char **argv)
{
  if (argc > 1 && !strcmp(argv[1], "--serve")) return stub_main(argc, argv);
  xh_log_open(NULL, XH_LOG_INFO);
  test_config_and_paths();
  test_there_and_bye();
  test_host_that_exits();
  test_refused_device();
  test_stubborn_host_is_killed();
  test_missing_file_and_bad_descriptor();
  test_host_dies_with_the_engine();
  test_mmio_and_irq();
  test_irq_replay();
  test_node();
  printf("test_gpuhost: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
