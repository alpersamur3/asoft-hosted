// SPDX-License-Identifier: MIT
// xnuhost: boots a source-built XNU as a process on Android's Linux kernel (docs/booter.md).
#define _GNU_SOURCE
#include "xnuhost.h"
#include "gpu3d.h"
#include "viewbench.h"
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "bridges/devices.h"
#include "bridges/camera.h"
#include "bridges/port.h"
#include "imageset.h"
#include "lifeline.h"
#include "xnuloader/boot.h"
#include "xnuloader/machine.h"
#include "xnuloader/macho.h"

#define EXIT_GUEST_OFF 0
#define EXIT_SETUP 2
#define EXIT_RESTART 3
#define EXIT_PANIC 4

static xh_config config;
static struct { uint32_t requested, reason, code; char why[96]; } stop_state;
static pthread_mutex_t stop_lock = PTHREAD_MUTEX_INITIALIZER;
static bool guest_ready;
static uint64_t boot_fb_pa;
static unsigned fb_width, fb_height, fb_hz;

bool xh_stopping(void) { return __atomic_load_n(&stop_state.requested, __ATOMIC_ACQUIRE) != 0; }

void xh_stop(uint32_t reason, uint32_t code, const char *why)
{
  pthread_mutex_lock(&stop_lock);
  if (!stop_state.requested) {
    stop_state.reason = reason;
    stop_state.code = code;
    snprintf(stop_state.why, sizeof stop_state.why, "%s", why);
    __atomic_store_n(&stop_state.requested, 1, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&stop_lock);
}

// The life line's two calls (lifeline.c): the clean stop is the one a SIGTERM makes (the main loop sees it and runs the
// ordinary shutdown: devices closed, sync(), tasks shut down), and the hard end if that has not ended the process in 20 s
// (the factory and the tasks die with it: PR_SET_PDEATHSIG, the factory's socket).
static void life_stop(void) { xh_stop(XH_HALT_OFF, 0, "the app's process is gone (life line)"); }
static void life_hard_exit(void) { _exit(EXIT_GUEST_OFF); }

static void session_file(const char *name, const char *content)
{
  char path[600];
  if (!*config.session || snprintf(path, sizeof path, "%s/%s", config.session, name) >= (int)sizeof path) return;
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) { LOGE("session: %s: %s", path, strerror(errno)); return; }
  (void)!write(fd, content, strlen(content));
  close(fd);
}

// The guest's display power, from its kernel's console line (log.c's hook): <session>/display-power holds "1" or
// "0", replaced whole by a rename, so an app showing the screen can cover it while iOS's display is off and wake
// iOS with a key on a tap. No file until the guest's first change (the display starts on).
static void display_power_line(const char *line, size_t length)
{
  static int last = -1;
  int on = xh_display_power_parse(line, length);
  if (on < 0 || on == last) return;
  last = on;
  char path[600], tmp[620];
  if (snprintf(path, sizeof path, "%s/display-power", config.session) >= (int)sizeof path) return;
  snprintf(tmp, sizeof tmp, "%s.tmp", path);
  int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) { LOGE("session: %s: %s", tmp, strerror(errno)); return; }
  bool written = write(fd, on ? "1\n" : "0\n", 2) == 2;
  close(fd);
  if (!written || rename(tmp, path)) { LOGE("session: %s: %s", path, strerror(errno)); unlink(tmp); return; }
  LOGI("display: the guest's display is %s (session/display-power)", on ? "on" : "off");
}

// The guest's first frame is on screen (or the kernel said so): the switch's dead-man timer stops.
void xh_guest_ready(void)
{
  if (__atomic_exchange_n(&guest_ready, true, __ATOMIC_ACQ_REL)) return;
  session_file("ready", "ready\n");
  LOGI("guest ready: first frame");
}

static uint8_t *read_file(const char *path, size_t *size, size_t limit)
{
  struct stat st;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return NULL;
  uint8_t *data = NULL;
  if (fstat(fd, &st) == 0 && st.st_size > 0 && (size_t)st.st_size <= limit && (data = malloc((size_t)st.st_size))) {
    size_t done = 0;
    while (done < (size_t)st.st_size) {
      ssize_t n = read(fd, data + done, (size_t)st.st_size - done);
      if (n <= 0) { free(data); data = NULL; break; }
      done += (size_t)n;
    }
    *size = (size_t)st.st_size;
  }
  close(fd);
  return data;
}

// A sidecar of the kernel collection, DarwinBoot's naming: <kernel>.<suffix>.
static xl_blob sidecar(const char *suffix, size_t limit)
{
  char path[600];
  xl_blob blob = { 0 };
  size_t size = 0;
  if (snprintf(path, sizeof path, "%s.%s", config.kernel, suffix) >= (int)sizeof path) return blob;
  blob.data = read_file(path, &size, limit);
  blob.size = blob.data ? size : 0;
  if (blob.data) LOGI("sidecar %s: %zu bytes", path, size);
  return blob;
}

#if defined(__aarch64__) && defined(__linux__)
#include <pthread.h>
#include <sys/auxv.h>
#ifdef __ANDROID__
#include <android/api-level.h>
void android_set_application_target_sdk_version(int target);
#endif
#include <sys/prctl.h>
#ifndef HWCAP_PACA
#define HWCAP_PACA (1 << 30)
#endif

static uint64_t pac_sign(uint64_t value)
{
  register uint64_t x17 __asm__("x17") = value, x16 __asm__("x16") = 0x1234;
  __asm__ volatile("hint #8" : "+r"(x17) : "r"(x16));       // pacia1716: a NOP without PAC
  return x17;
}

// One key set for the kernel and every task: a pointer signed here must come out the same in a
// forked child (it would not after an exec, which is why nothing in the tree of xnuhost execs).
static bool pac_shared_by_fork(void)
{
  int pipe_fd[2];
  uint64_t probe = 0x0000001234567000ull, mine = pac_sign(probe), theirs = 0;
  if (pipe(pipe_fd)) return false;
  pid_t pid = fork();
  if (pid == 0) { uint64_t v = pac_sign(probe); (void)!write(pipe_fd[1], &v, 8); _exit(0); }
  close(pipe_fd[1]);
  bool ok = pid > 0 && read(pipe_fd[0], &theirs, 8) == 8 && theirs == mine;
  close(pipe_fd[0]);
  if (pid > 0) waitpid(pid, NULL, 0);
  // Signing must also do something. One signature can be all zero bits by chance (1 in 128 with
  // the 7 signature bits of a 47-bit address space), so several values are tried.
  bool signs = false;
  for (uint64_t i = 0; i < 16 && !signs; i++) signs = pac_sign(probe + (i << 12)) != probe + (i << 12);
  return ok && signs;
}

// The same must hold for xnuhost's own threads: the kernel's code runs on the vCPU threads and signs
// pointers that every other vCPU and every task authenticates. Linux copies the keys to a new thread,
// but bionic's pthread start resets the thread's APIA key (prctl PR_PAC_RESET_KEYS) for programs whose
// target SDK is 31 or later, which a static binary is by default. main() lowers the target SDK first;
// this checks that it worked.
static void *pac_thread_probe(void *arg) { *(uint64_t *)arg = pac_sign(0x0000001234567000ull); return NULL; }
static bool pac_shared_by_threads(void)
{
  uint64_t theirs = 0;
  pthread_t thread;
  if (pthread_create(&thread, NULL, pac_thread_probe, &theirs)) return false;
  pthread_join(thread, NULL);
  return theirs == pac_sign(0x0000001234567000ull);
}

static unsigned user_va_bits(void)
{
  static const unsigned candidates[] = { 52, 48, 47, 42, 39, 36 };
  for (unsigned i = 0; i < sizeof candidates / sizeof *candidates; i++) {
    void *want = (void *)((1ull << candidates[i]) - 0x10000000ull), *p = mmap(want, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p != MAP_FAILED) { munmap(p, 4096); if (p == want) return candidates[i]; }
  }
  return 0;
}

static void host_facts(void)
{
  g_info.abi = XH_ABI_VERSION;
  g_info.host_page_size = (uint32_t)sysconf(_SC_PAGESIZE);
  g_info.user_va_bits = user_va_bits();
  g_info.timebase_hz = xh_counter_hz();
  bool paca = getauxval(AT_HWCAP) & HWCAP_PACA;
  bool by_fork = paca && pac_shared_by_fork(), by_thread = paca && pac_shared_by_threads();
  if (by_fork && by_thread) g_info.features |= XH_FEATURE_PAC;
  if (prctl(PR_PAC_SET_ENABLED_KEYS, 0, 0, 0, 0) == 0) g_info.features |= XH_FEATURE_PAC_KEYS_OFF;   // a no-op call: only asks
  LOGI("host: page %u, user VA %u bits, counter %llu Hz, PAC %s%s", g_info.host_page_size, g_info.user_va_bits,
       (unsigned long long)g_info.timebase_hz, paca ? ((g_info.features & XH_FEATURE_PAC) ? "yes, keys shared across fork and threads" : !by_fork ? "present but keys differ after fork" : "present but keys differ between threads") : "no",
       (g_info.features & XH_FEATURE_PAC_KEYS_OFF) ? ", per-thread key control" : "");
}
#else
static void host_facts(void)
{
  g_info.abi = XH_ABI_VERSION;
  g_info.host_page_size = (uint32_t)sysconf(_SC_PAGESIZE);
  g_info.timebase_hz = xh_counter_hz();
  LOGI("host: not AArch64 Linux: the kernel cannot be entered here");
}
#endif

static bool gic_line(unsigned cpu, bool line) { return xh_cpu_line(cpu, line); }

// The pool behind /arm-io/virtio-gpu drm-host-pool, as Droid-VM's boards size it (--pre-alloc drm-host-mb=8):
// drm2kgsl keeps its first 2 MiB unused, the rest holds 16 KiB of response buffer per 3D context.
#define GPU_POOL_BYTES (8ull << 20)
static void gpu_log(int level, const char *line) { xh_log(level == 0 ? XH_LOG_ERROR : level == 1 ? XH_LOG_INFO : XH_LOG_DEBUG, "%s", line); }

// ---- the host bridges (runtime/bridges): CPU placement, cpufreq, haptics, Bluetooth, network, sound ---
static br_cpu_plan cpu_plan;
static br_haptic *haptic;
static br_camera *camera;          // the camera helper process (runtime/bridges/camera, bin/oneios-camera)
static br_bright *brightness;     // the panel's backlight and the light sensor (runtime/bridges/brightness)

// The side key pressed while iOS keeps the panel dark: the last lit level and the touch IC back (br_bright_wake).
// The touch IC's double tap wakes the guest only while iOS keeps the panel dark (xh_input_wake_gesture).
static bool panel_dark(void) { return brightness && br_bright_dark(brightness); }
static void power_key_wake(void)
{
  if (brightness && br_bright_wake(brightness))
    LOGI("brightness: side key while iOS keeps the panel dark: its last lit level again, the touch IC awake");
}
static br_battery *battery;       // the phone's battery for iOS (runtime/bridges/battery)
static br_thermal *thermal;       // the phone's temperatures: iOS's pressure level and xnuhost's CPU step (runtime/bridges/thermal)
static br_hostcap *hostcap;       // the host's clock, GPU and charging limits by the case temperature (thermal/hostcap.c)
static br_touchboost *touchboost; // the clusters' lowest clock raised while a finger is down (thermal/hostcap.c, touch-boost=)
static void touch_frame(void) { br_touchboost_kick(touchboost); }
static br_cpu_topology cpu_host;  // the host's CPUs, and the plan as made: the thermal steps narrow it
static br_cpu_plan cpu_plan_base;
static bool cpu_planned;
extern unsigned xh_cpu_place_epoch;   // task.c: an iOS thread is placed again when it runs after this changes
void xh_sysreg_stats_log(void);       // sysreg.c: the most frequent trapped instructions
static bool net_up;
static bool wifi_up;                // wlan0 is the guest's en0 (runtime/bridges/wifi)
static bool user_up;                // wifi=user: the guest's en0 is a made-up access point with libslirp's NAT behind it (runtime/bridges/user)

static void bridge_log(int level, const char *line) { xh_log(level == 0 ? XH_LOG_ERROR : level == 1 ? XH_LOG_INFO : XH_LOG_DEBUG, "%s", line); }

// baseband=auto|sim: the guest's baseband (drivers/baseband) behind the bridge device's baseband channel, and the /baseband
// node of the device tree (CommCenter's cellular job loads only where it exists). NULL for baseband=off: no node, no channel.
static br_baseband_config baseband_cfg;
static xh_virtio *bridge_dev;              // the bridge device (br_bridge_stop at the end); NULL: none
static const br_baseband_config *baseband_config(xl_machine *m)
{
  if (!strcmp(config.baseband, "off")) return NULL;
  baseband_cfg = (br_baseband_config){ .mode = !strcmp(config.baseband, "sim") ? BR_BB_SIM : BR_BB_AUTO,
                                       .trace_path = *config.baseband_trace ? config.baseband_trace : NULL };
  m->baseband = true;
  LOGI("baseband: on (baseband=%s): /baseband in the device tree, the guest's interfaces behind the bridge device%s", config.baseband,
       baseband_cfg.mode == BR_BB_SIM ? "; no modem, a canned endpoint answers" : "; the modem over QRTR");
  return &baseband_cfg;
}

// bluetooth=sim: the guest's /bluetooth node as with the phone's controller (H4, transport 1), with a made-up address
// that the stand-in controller (runtime/bridges/bt/hci_sim.c) reports too.
static void bt_sim_on(xl_machine *m)
{
  m->bt_transport = 1;
  m->bt_speed = 3000000;
  xl_machine_mac(m, 0, m->bt_mac);
  br_hci_sim_set_address(m->bt_mac);
  LOGI("bluetooth: on: a stand-in controller (bluetooth=sim), address %02x:%02x:%02x:%02x:%02x:%02x; no radio, no HAL",
       m->bt_mac[0], m->bt_mac[1], m->bt_mac[2], m->bt_mac[3], m->bt_mac[4], m->bt_mac[5]);
}
// cpu-pin (default on): vCPU `vcpu`'s one host CPU, the rank-th CPU of its plan's mask among the vCPUs of its kind (so
// the vCPUs of a kind take different CPUs while there are enough). The iOS thread a vCPU runs goes on the same CPU:
// the hand-off between them is then a switch on one core, not a wake-up of another (docs/booter.md 2.6a: 3 us for a
// system call there and back against 30 us across cores). Otherwise, and whenever a thermal step leaves fewer CPUs
// than vCPUs of the kind (br_cpu_pin_mask; before 2026-11-13 they were stacked rank % CPUs, three to a core at
// "trapping"), the plan's whole mask.
static uint64_t place_mask(unsigned vcpu)
{
  uint64_t mask = __atomic_load_n(&cpu_plan.v[vcpu].affinity, __ATOMIC_ACQUIRE);     // the thermal step may narrow it
  if (!config.cpu_pin || !mask) return mask;
  return br_cpu_pin_mask(&cpu_plan, &cpu_plan_base, vcpu);
}
// The thermal step's ceiling on what a thread may ask of its cores (uclamp.max, percent of their capacity). Sticky: once a
// step has clamped, threads placed later are lifted back to 1024 when the step ends.
static unsigned thermal_util_pct = 100;
static bool util_clamped;
static void place(int tid, unsigned vcpu)
{
  if (vcpu >= cpu_plan.nvcpu) return;
  uint64_t mask = place_mask(vcpu);
  cpu_set_t set;
  CPU_ZERO(&set);
  for (unsigned i = 0; i < 64 && i < CPU_SETSIZE; i++) if (mask >> i & 1) CPU_SET(i, &set);
  if (sched_setaffinity(tid, sizeof set, &set) && tid == 0) LOGE("cpu: vCPU %u on host CPUs 0x%llx: %s", vcpu, (unsigned long long)mask, strerror(errno));
  if (__atomic_load_n(&util_clamped, __ATOMIC_ACQUIRE)) {
    static bool util_failed;
    int rc = br_cpu_util_max(tid, br_cpu_util_ceiling(&cpu_host, mask, __atomic_load_n(&thermal_util_pct, __ATOMIC_ACQUIRE)));
    if (rc && !__atomic_exchange_n(&util_failed, true, __ATOMIC_ACQ_REL)) LOGE("cpu: uclamp.max on host CPUs 0x%llx: %s (once)", (unsigned long long)mask, strerror(-rc));
  }
}
static int vcpu_tid(unsigned vcpu) { return vcpu < g_ncpu ? g_vcpu[vcpu].tid : 0; }
// The thermal bridge's step (br_thermal_cap_for): the vCPUs and the iOS threads they run keep to fewer, slower cores
// while the phone is hot. Affinities of xnuhost's own threads and its tasks' only: they end with the session, nothing
// outside the process is written, so a SIGKILL leaves nothing to restore. The host limits (hostcap) are written to sysfs
// and are put back at the stop; after a SIGKILL the fork's return script restores the clocks.
// The listener also fires when only a host limit changed: those do not re-place any thread.
static void thermal_step(void *ctx, const br_thermal_state *state)
{
  static unsigned told_cap, told_util = 100;
  (void)ctx;
  br_hostcap_apply(hostcap, state);
  if (state->cap == told_cap && state->util_pct == told_util) return;
  told_cap = state->cap;
  told_util = state->util_pct;
  if (!cpu_planned) return;
  // First, so that the threads the epoch bump re-places see it.
  __atomic_store_n(&thermal_util_pct, state->util_pct, __ATOMIC_RELEASE);
  if (state->util_pct < 100) __atomic_store_n(&util_clamped, true, __ATOMIC_RELEASE);
  br_cpu_plan_cap(&cpu_plan, &cpu_plan_base, &cpu_host, state->cap);
  __atomic_fetch_add(&xh_cpu_place_epoch, 1, __ATOMIC_ACQ_REL);
  for (unsigned i = 0; i < cpu_plan.nvcpu; i++) { int tid = vcpu_tid(i); if (tid > 0) place(tid, i); }
  uint64_t p = cpu_plan.nvcpu ? __atomic_load_n(&cpu_plan.v[cpu_plan.nvcpu - 1].affinity, __ATOMIC_ACQUIRE) : 0;
  char util[48] = "";
  if (state->util_pct < 100) snprintf(util, sizeof util, ", at most %u%% of their capacity", state->util_pct);
  LOGI("thermal: step %u (%s): P vCPUs on host CPUs 0x%llx%s%s", state->cap, br_thermal_level_name(state->level), (unsigned long long)p,
       state->cap ? "" : " (all of their kind)", util);
}
static uint64_t cpufreq_read(void *opaque, uint64_t offset, unsigned size) { return br_cpufreq_read(opaque, offset, size); }
static void cpufreq_write(void *opaque, uint64_t offset, unsigned size, uint64_t value) { br_cpufreq_write(opaque, offset, size, value); }

static bool net_script(const char *verb)
{
  char command[700];
  if (!*config.runtime || snprintf(command, sizeof command, "sh %s/bin/oneios-net.sh %s", config.runtime, verb) >= (int)sizeof command) return false;
  int status = system(command);
  if (status) LOGE("network: `oneios-net.sh %s` ended with status %d: the guest has no route out", verb, status);
  return status == 0;
}

// ---- the image set (imageset.c): which disk is which volume, and the checks on what the guest reads ----
static xh_imageset image_set;
static bool have_image_set;
static xh_disk_identity disk_identity[XH_MAX_DISKS];
static char seed_sha256[65];

static int image_set_open(void)
{
  const char *error = NULL;
  int rc = xh_imageset_load(config.image, &image_set, &error);
  if (rc < 0) { LOGE("image set %s: %s", config.image, error); return -1; }
  if (rc > 0) { LOGI("image set: no manifest.json in %s: its disks are not verified and carry no identity", config.image); return 0; }
  have_image_set = true;
  const xh_imageset_file *seed = xh_imageset_role(&image_set, "data-seed");
  for (unsigned i = 0; seed && i < 32; i++) snprintf(seed_sha256 + i * 2, 3, "%02x", seed->sha256[i]);
  // The seed is unpacked by the kernel (0004: its node carries the hash); no helper disk.
  return 0;
}

// The identity of disk i in its device tree node; a read-only image of the set gets its chunk checks.
// The Data store's disk, for the line about its discards at exit.
static xh_blk *data_store_disk;

static int image_set_disk(unsigned i, xh_blk *disk)
{
  const char *error = NULL;
  const xh_disk_config *c = &config.disk[i];
  xh_disk_identity *id = &disk_identity[i];
  if (!have_image_set || id->role) return 0;
  if (c->data_store) {
    *id = (xh_disk_identity){ .role = "data", .volume_uuid = image_set.data_uuid, .volume_name = image_set.data_name, .sha256_hex = seed_sha256 };
    return 0;
  }
  const xh_imageset_file *f = xh_imageset_find(&image_set, c->path);
  if (!f || c->writable) return 0;
  if (!strcmp(f->role, "os") || !strcmp(f->role, "systemos") || !strcmp(f->role, "app")) {
    xh_verify *verify = xh_verify_open(&image_set, f, &error);
    if (!verify) { LOGE("disk %s: %s", c->path, error); return -1; }
    if (xh_blk_bytes(disk) != f->size) { LOGE("disk %s: %llu bytes, manifest.json lists %llu", c->path, (unsigned long long)xh_blk_bytes(disk), (unsigned long long)f->size); return -1; }
    xh_blk_set_verify(disk, verify);
    *id = (xh_disk_identity){ .role = f->role, .verified = xh_verify_digest(verify), .volume_uuid = f->volume_uuid };
  } else if (!strcmp(f->role, "data-seed")) {
    *id = (xh_disk_identity){ .role = "seed", .bytes = f->size, .sha256_hex = seed_sha256 };
  }
  return 0;
}

static int boot(void)
{
  const char *error = NULL;
  static xl_kernel kernel;
  size_t image_size = 0;
  uint8_t *image = read_file(config.kernel, &image_size, 1ull << 31);
  if (!image) { LOGE("cannot read the kernel collection %s: %s", config.kernel, strerror(errno)); return -1; }
  if (xl_macho_parse(image, image_size, &kernel, &error)) { LOGE("%s: %s", config.kernel, error); return -1; }
  LOGI("kernel: %s, %s %s, link base 0x%llx, %u segments, %u members", config.kernel, kernel.fileset ? "collection" : "MH_EXECUTE",
       kernel.cpusubtype == 2 ? "arm64e" : "arm64", (unsigned long long)kernel.base, kernel.nseg, kernel.nentries);
  if (kernel.cpusubtype == 2 && !(g_info.features & XH_FEATURE_PAC)) { LOGE("an arm64e kernel needs pointer authentication with keys shared across fork; this host has none"); return -1; }

  // RAM: the kernel's window, then the GPU's pool (the memory of the renderer's that the guest maps: each 3D
  // context's response buffer), then the boot framebuffer the kernel's console draws into.
  uint64_t fb_bytes = ((uint64_t)fb_width * fb_height * 4 + 0x1fffff) & ~0x1fffffull;
  uint64_t pool_bytes = strcmp(config.gpu, "2d") ? GPU_POOL_BYTES : 0;
  uint64_t window = config.ram_bytes - fb_bytes - pool_bytes;
  if (xh_mem_map(kernel.base) || xh_mem_io(XL_BOARD_IO_BASE, XL_BOARD_IO_SIZE)) return -1;
  uint64_t phys = g_mem.phys;                       // physical = where it is mapped (mem.c)
  boot_fb_pa = phys + window + pool_bytes;
  if (xh_mem_kva() == 0) { g_info.kva_base = g_mem.kva; g_info.kva_size = g_mem.kva_size; }
  LOGI("memory: %llu MiB at 0x%llx, physical = virtual (slide 0x%llx); I/O aperture 0x%llx",
       (unsigned long long)(window >> 20), (unsigned long long)phys,
       (unsigned long long)((uintptr_t)g_mem.host - kernel.base), (unsigned long long)(uintptr_t)g_mem.io_host);

  { static bool vbench_started; if (config.view_bench > 0 && !vbench_started) { vbench_started = true; xh_viewbench_start(g_mem.fd, g_mem.size, (unsigned)config.view_bench); } }   // once, though a restart boots again

  // The board: GIC, console, disks, input, display.
  xl_device_kind kinds[XL_MAX_DEVICES];
  unsigned ndev = 0;
  xh_gic_init(config.ncpu, XL_BOARD_GIC_DIST, XL_BOARD_GIC_REDIST);
  xh_gic_notify = gic_line;
  xh_gic_wake = xh_cpu_wake;
  xh_gic_map();
  xh_uart_init(XL_BOARD_UART);
  if (image_set_open()) return -1;
  for (unsigned i = 0; i < config.ndisk; i++) {
    xh_blk *disk = xh_blk_open(&config.disk[i], &error);
    if (!disk) { LOGE("disk %s: %s (%s)", config.disk[i].path, error, strerror(errno)); return -1; }
    if (image_set_disk(i, disk)) return -1;
    if (config.disk[i].data_store) data_store_disk = disk;
    if (!xh_virtio_blk_create(XL_BOARD_VIRTIO + ndev * XL_BOARD_VIRTIO_SIZE, XL_BOARD_VIRTIO_SPI + ndev, disk)) return -1;
    LOGI("disk %u: %s, %llu MiB, %s%s%s%s", ndev, config.disk[i].path, (unsigned long long)(xh_blk_bytes(disk) >> 20),
         config.disk[i].data_store ? "Data store" : config.disk[i].writable ? "writable" : "read-only",
         disk_identity[i].role ? ", role " : "", disk_identity[i].role ? disk_identity[i].role : "", disk_identity[i].verified ? ", chunks verified" : "");
    kinds[ndev++] = config.disk[i].data_store ? XL_DEV_DATA_STORE : XL_DEV_BLOCK;
  }
  xh_virtio *input = xh_virtio_input_create(XL_BOARD_VIRTIO + ndev * XL_BOARD_VIRTIO_SIZE, XL_BOARD_VIRTIO_SPI + ndev);
  kinds[ndev++] = XL_DEV_INPUT;
  // The GPU: the 2D scanout always; with it the 3D half on the phone's Adreno (drm2kgsl on KGSL), when the host has it.
  xh_gpu3d *gpu3d = NULL;
  if (pool_bytes) {
    const char *why = "";
    if (*config.gpu_pages) xh_gpu3d_pages_mode(config.gpu_pages);
    // The fence wait, read at the first context: unless one of these two is set, drm2kgsl's own rule picks it by chip (the pin's: sync-file on the Adreno 830); a value here replaces both.
    if (!strcmp(config.gpu_fence, "timestamp")) { setenv("NCTX_WAITTS", "1", 1); unsetenv("NCTX_NO_WAITTS"); }
    else if (!strcmp(config.gpu_fence, "sync-file")) { setenv("NCTX_NO_WAITTS", "1", 1); unsetenv("NCTX_WAITTS"); }
    if (config.gpu_stitch >= 0) { char n[16]; snprintf(n, sizeof n, "%d", config.gpu_stitch); setenv("DRM2KGSL_STITCH_MIN_RUNS", n, 1); }   // drm2kgsl reads it once, at its first blob
    if (config.gpu_blob_cache >= 0) { char n[16]; snprintf(n, sizeof n, "%d", config.gpu_blob_cache); setenv("DRM2KGSL_BLOB_CACHE_RUNS", n, 1); }   // read once, at the first stitched blob (0 = off)
    if (config.gpu_blob_cache_mb >= 0) { char n[16]; snprintf(n, sizeof n, "%d", config.gpu_blob_cache_mb); setenv("DRM2KGSL_BLOB_CACHE_MB", n, 1); }
    if (config.gpu_chunk >= 0) { char n[16]; snprintf(n, sizeof n, "%d", config.gpu_chunk); setenv("DRM2KGSL_CHUNK_KB", n, 1); }   // read once too (blobs bound from kept chunk objects; 0 = off)
    if (config.gpu_slice_mode >= 0) { char n[16]; snprintf(n, sizeof n, "%d", config.gpu_slice_mode); setenv("DRM2KGSL_SLICE_MODE", n, 1); }   // read once, at the first context
    if (config.gpu_chunk_keep >= 0) { char n[16]; snprintf(n, sizeof n, "%d", config.gpu_chunk_keep); setenv("DRM2KGSL_CHUNK_KEEP_MB", n, 1); }
    gpu3d = xh_gpu3d_kgsl_open(g_mem.fd, phys, g_mem.size, xh_ram(phys + window, pool_bytes), phys + window, pool_bytes, gpu_log, &why);
    if (!gpu3d && !strcmp(config.gpu, "3d")) { LOGE("gpu: no 3D: %s", why); return -1; }
    if (!gpu3d) LOGI("gpu: 2D only: %s", why);
  }
  if (!input || !xh_virtio_gpu_create_3d(XL_BOARD_VIRTIO + ndev * XL_BOARD_VIRTIO_SIZE, XL_BOARD_VIRTIO_SPI + ndev, fb_width, fb_height, gpu3d)) return -1;
  kinds[ndev++] = XL_DEV_GPU;
  if (*config.session) xh_virtio_gpu_trace_folder(config.session);
  // The touch IC's double tap (input.c): where the port turns it on, for the touchscreen the port names.
  if (br_port_int_or("touch.wake_gesture", 0, 1, 0) == 1) xh_input_wake_name = br_port_text_or("touch.ic_name", BR_SHAPE_INPUT_NAME, "");
  if (config.input && xh_input_start(input, fb_width, fb_height)) LOGE("input: could not start; continuing without");
  if (config.input_socket && xh_input_socket_start(input, config.session, fb_width, fb_height)) return -1;   // before the script: its abs lines win
  if (xh_input_script_start(input, config.input_script)) return -1;

  static xl_machine machine;
  machine.chip_id = 0x8150;
  if (gpu3d) { machine.gpu_pool_base = phys + window; machine.gpu_pool_size = pool_bytes; }
  // The guest's unique chip ID: made once, kept with the guest's data, so its MAC addresses and
  // everything keyed on the ID stay the same across sessions.
  if (*config.data) {
    char path[600];
    size_t size = 0;
    snprintf(path, sizeof path, "%s/unique-chip-id", config.data);
    uint8_t *saved = read_file(path, &size, 64);
    if (saved && size == 8) memcpy(&machine.unique_chip_id, saved, 8);
    else if (getentropy(&machine.unique_chip_id, 8) == 0) {
      machine.unique_chip_id &= 0x0000ffffffffffffull;
      int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
      if (fd >= 0) { (void)!write(fd, &machine.unique_chip_id, 8); close(fd); }
    }
    free(saved);
    machine.have_chip_id = machine.unique_chip_id != 0;
  }

  // The bridges, by mode (config.c, xh_bridge_set_for: takeover has all of them, overlay the ones an app's sandbox can have, bench
  // none). Each one whose Linux side is missing says so and is left out; nothing else changes. The log lists what the mode
  // leaves off, so that a missing feature of a run in overlay is never a mystery.
  const xh_bridge_set bs = xh_bridge_set_for(&config);
  const bool bridge_block = bs.cpu || bs.bluetooth || bs.haptics || bs.brightness || bs.battery || bs.thermal || bs.wlan || bs.audio || bs.camera || bs.baseband;
  if (bridge_block) {
    char on[320], off[320];
    br_log_sink = bridge_log;
    xh_bridge_set_text(&bs, true, on, sizeof on);
    xh_bridge_set_text(&bs, false, off, sizeof off);
    LOGI("bridges: mode %s: on: %s", config.mode, on);
    if (*off) LOGI("bridges: mode %s: off: %s%s", config.mode, off, bs.overlay ? " (an app's sandbox has no root for them; baseband=sim and bluetooth=sim need none)" : "");
  } else LOGI("bridges: none (mode %s, bridges=%d)", config.mode, config.bridges);
  if (bs.cpu) {
    br_cpu_topology host;
    if (br_cpu_read("/sys", &host) == 0 && br_cpu_plan_make(&host, config.ncpu, false, &cpu_plan) == 0) {
      cpu_host = host;
      cpu_plan_base = cpu_plan;
      cpu_planned = true;
      for (unsigned i = 0; i < config.ncpu; i++) machine.cpu_cluster[i] = cpu_plan.v[i].type;      // E vCPUs first, then P
      xh_cpu_place = place;
      br_cpufreq *cpufreq = br_cpufreq_create(&cpu_plan, vcpu_tid);
      if (cpufreq && xh_mmio_add(&(xh_mmio_region){ .base = XL_BOARD_CPUFREQ, .size = (uint64_t)config.ncpu * BR_CPUFREQ_WINDOW, .name = "cpufreq",
                                                    .opaque = cpufreq, .read = cpufreq_read, .write = cpufreq_write }) == 0) {
        machine.cpufreq_base = XL_BOARD_CPUFREQ;
        machine.cpufreq_size = (uint64_t)config.ncpu * BR_CPUFREQ_WINDOW;
      }
      LOGI("cpu: %u E + %u P vCPUs on the host's %u E + %u P cores%s", cpu_plan.n_e, cpu_plan.n_p, host.n_e, host.n_p,
           config.cpu_pin ? "; each vCPU and the iOS thread it runs on one core (cpu-pin=1)" : " (cpu-pin=0: a vCPU on any core of its kind)");
      if (config.cpu_pin)
        for (unsigned i = 0; i < config.ncpu; i++) LOGI("cpu%u: host CPU mask 0x%llx", i, (unsigned long long)place_mask(i));
    } else LOGI("cpu: no host topology under /sys: vCPUs are not placed");
  }
  if (!cpu_planned && config.cpu_pin == 2) {
    // A bench run (make bench-arm64): vCPU i and the iOS thread it runs on host CPU i, as cpu-pin does on the phone.
    cpu_plan.nvcpu = config.ncpu;
    for (unsigned i = 0; i < config.ncpu; i++) cpu_plan.v[i].affinity = cpu_plan_base.v[i].affinity = 1ull << (i % 64), cpu_plan_base.v[i].type = 'P';
    config.cpu_pin = 0;                       // the masks are single CPUs already
    xh_cpu_place = place;
    LOGI("cpu: cpu-pin=2: vCPU i and the iOS thread it runs on host CPU i");
  }
  if (bridge_block) {

    // Bluetooth: the phone's controller through its HAL (hidl), or none (virtual). auto: hidl when the HAL is
    // registered; the HAL itself is opened only when bluetoothd connects. (Not in overlay: the HAL is root's.)
    bool hidl = bs.bluetooth && !strcmp(config.bluetooth, "hidl"), sim = !strcmp(config.bluetooth, "sim");
    int hal = 0;
    if (bs.bluetooth && !strcmp(config.bluetooth, "auto")) { hal = br_hci_hidl_probe(); hidl = hal > 0; }
    if (bs.haptics) haptic = bs.overlay ? br_haptic_open_publish(config.session) : br_haptic_open(NULL);
    if (!config.touch_sleep) setenv("ONEIOS_TSP_OFF", "0", 1);   // touch-sleep=0: the bridge reads this
    if (bs.brightness) {
      // overlay: the level is a file for the app (no backlight node, no touch IC, no light sensor to a sandbox)
      br_bright_options published = { .panel_dir = config.session, .no_als = true, .no_touch = true };
      if (!bs.overlay) brightness = br_bright_open(NULL);
      else if (*config.session) brightness = br_bright_open(&published);
      else LOGI("brightness: off: overlay has no session folder to publish the level into");
    }
    if (brightness) xh_input_power_key = power_key_wake;
    if (brightness && !bs.overlay) xh_input_wake_gesture = panel_dark;      // not in an app: Android has the touchscreen there
    if (bs.battery) {
      br_battery_options from = { 0 };
      char copy[600];
      if (*config.battery_dir) { from.dir = config.battery_dir; battery = br_battery_open(&from); }
      else battery = br_battery_open(NULL);
      // An app may not read /sys/class/power_supply: the app's own copy of the tree (ACTION_BATTERY_CHANGED), if it keeps one
      if (!battery && bs.overlay && !*config.battery_dir && *config.session && snprintf(copy, sizeof copy, "%s/power_supply", config.session) < (int)sizeof copy) {
        from.dir = copy;
        battery = br_battery_open(&from);
      }
    }
    if (bs.thermal) {
      br_thermal_options topts = { .cap_dwell_ms = (uint32_t)config.thermal_cap_dwell_ms };     // every other field 0/NULL = as NULL
      thermal = br_thermal_open(&topts);
    }
    if (thermal) {
      hostcap = br_hostcap_open(NULL);
      br_thermal_on_cap(thermal, thermal_step, NULL);
    }
    // One UI's power HAL raises the clocks on a touch; nobody does in a session. 300 ms after the last touch frame.
    if (bs.thermal) touchboost = br_touchboost_open(NULL, (unsigned)config.touch_boost, 300);
    if (touchboost) xh_input_touch_frame = touch_frame;
    else if (bs.thermal && !config.touch_boost) LOGI("thermal: touch boost: off (touch-boost=0)");
    br_bridge_config bridge = { .haptic = haptic, .hci_factory = hidl ? br_hci_open_hidl : sim ? br_hci_open_sim : NULL,
                                .brightness = brightness, .battery = battery, .thermal = thermal, .baseband = baseband_config(&machine) };
    bridge_dev = br_bridge_create(XL_BOARD_VIRTIO + ndev * XL_BOARD_VIRTIO_SIZE, XL_BOARD_VIRTIO_SPI + ndev, &bridge);
    bool have_bridge = bridge_dev != NULL;
    if (have_bridge) kinds[ndev++] = XL_DEV_BRIDGE;
    else machine.baseband = false;
    if (sim && have_bridge) bt_sim_on(&machine);
    else if (sim) LOGI("bluetooth: off: no bridge device for the stand-in controller's packets");
    else if (hidl && have_bridge) {
      // The phone's controller, H4 over the bridge. bluetoothd's encodings (24A446, read from the binary): 1 H4,
      // 2 H4DS, 3 H4BC, 10 virtual. Plain H4 is the one UniXNU carries to this bluetoothd over the same Skywalk UART
      // pipe (drivers/bluetooth/oneios_bt_sk.c); the boot argument bt-transport-override=N tries another.
      machine.bt_transport = 1;
      machine.bt_speed = 3000000;
      const char *address_file = br_bt_address_file();
      bool address = address_file && br_bt_address(address_file, machine.bt_mac) == 0;
      char made_up[300] = "";
      if (!address) snprintf(made_up, sizeof made_up, address_file ? " (made up: %s not read)" : " (made up: this phone has no address file)", address_file);
      if (!address) xl_machine_mac(&machine, 0, machine.bt_mac);
      LOGI("bluetooth: on: the phone's controller through its HAL%s, address %02x:%02x:%02x:%02x:%02x:%02x%s; the HAL is opened when bluetoothd connects",
           hal == 11 ? " 1.1" : hal == 10 ? " 1.0" : "", machine.bt_mac[0], machine.bt_mac[1], machine.bt_mac[2], machine.bt_mac[3],
           machine.bt_mac[4], machine.bt_mac[5], made_up);
    } else if (hidl) LOGI("bluetooth: off: no bridge device for the controller's packets");
    else LOGI("bluetooth: off (%s): iOS gets no controller%s", config.bluetooth,
              !strcmp(config.bluetooth, "virtual") ? "; bluetooth=hidl in xnuhost.conf (or --bluetooth hidl) for the phone's" : "");

    // The network: the phone's Wi-Fi. wlan0 is iOS's for the session (docs/hardware.md section 3): en0 has wlan0's
    // address, frames go between them as they are, scans and joins go to the vendor's Wi-Fi stack; no NAT.
    // wifi=tap: the old route (a tap and oneios-net.sh's NAT), for a bench.
    br_net_config net;
    br_net_config_defaults(&net);
    xl_machine_mac(&machine, 1, net.guest_mac);     // en0 (the tap's; the Wi-Fi's is wlan0's)
    if (bs.wlan && !strcmp(config.wifi, "tap")) {
      if (br_virtio_net_create(XL_BOARD_VIRTIO + ndev * XL_BOARD_VIRTIO_SIZE, XL_BOARD_VIRTIO_SPI + ndev, &net, br_net_open_tap)) {
        kinds[ndev++] = XL_DEV_NET;
        net_up = net_script("up");                  // address, forwarding and NAT for the tap; undone at stop
      }
    } else if (bs.wlan && !strcmp(config.wifi, "auto")) {
      const char *wifi_if = br_port_text_or("wifi.interface", BR_SHAPE_IFNAME, "wlan0");      // the Wi-Fi's interface: the port's, else the engine's own
      if (!*wifi_if) LOGI("wifi: off: the port file names no Wi-Fi interface");
      br_net_open_fn wlan = *wifi_if ? br_wlan_prepare(wifi_if, config.session, net.guest_mac) : NULL;
      if (wlan && br_virtio_net_create_backend(XL_BOARD_VIRTIO + ndev * XL_BOARD_VIRTIO_SIZE, XL_BOARD_VIRTIO_SPI + ndev, &net, wlan, br_wlan_send)) {
        kinds[ndev++] = XL_DEV_NET;
        wifi_up = true;
      } else if (wlan) br_wlan_close();
    }                                               // wifi=off, sim and user: below, with the bridges on or off

    // The sound: the AAudio helper process (the phone's own audio server plays it), or silence when there is none.
    // takeover: <runtime>/bin/oneios-audio; overlay: liboneiosaudio.so beside this executable (xh_audio_helper_path).
    if (bs.audio) {
      // An app has no AudioSystem to carry iOS's volume (libaudioclient is not in an app's linker namespace: the samples carry it) and
      // no microphone before the guest records (RECORD_AUDIO, and Android's recording indicator): the helper opens its input stream at
      // the guest's first START, not 15 s after its own start. A setting in the environment stays.
      if (bs.overlay) { setenv("ASOFT_AUDIO_MEDIA_VOLUME", "keep", 0); setenv("ASOFT_AUDIO_MIC_AHEAD_S", "0", 0); }
      char helper[600], exe[512] = "";
      void *audio_ctx = NULL;
      const br_audio_backend *audio = NULL;
      ssize_t exe_length = readlink("/proc/self/exe", exe, sizeof exe - 1);
      if (exe_length > 0) exe[exe_length] = 0;
      if (xh_audio_helper_path(&config, exe, helper, sizeof helper)) audio = br_audio_helper(helper, &audio_ctx);
      else LOGI("audio: no helper to start (no audio-helper=, no runtime folder%s)", bs.overlay ? ", no executable path to look beside" : "");
      if (!audio) { audio = br_audio_null(&audio_ctx); LOGI("audio: silent: the guest's sound goes nowhere"); }
      if (audio && br_virtio_snd_create(XL_BOARD_VIRTIO + ndev * XL_BOARD_VIRTIO_SIZE, XL_BOARD_VIRTIO_SPI + ndev, audio, audio_ctx)) kinds[ndev++] = XL_DEV_SND;
    }

    // The camera: a helper process (Android's camera libraries are shared libraries) that opens a camera only
    // when the guest asks. ONEIOS_CAMERA=0 leaves it out; ONEIOS_CAMERA_BACKEND picks its back end (auto).
    const char *camera_switch = getenv("ONEIOS_CAMERA");
    char helper[600];
    if (bs.camera && ndev < XL_MAX_DEVICES && !(camera_switch && !strcmp(camera_switch, "0")) && *config.runtime &&
        snprintf(helper, sizeof helper, "%s/bin/oneios-camera", config.runtime) < (int)sizeof helper && access(helper, X_OK) == 0) {
      camera = br_camera_helper(helper, getenv("ONEIOS_CAMERA_BACKEND"));
      if (camera && br_camera_create(XL_BOARD_VIRTIO + ndev * XL_BOARD_VIRTIO_SIZE, XL_BOARD_VIRTIO_SPI + ndev, camera)) kinds[ndev++] = XL_DEV_CAMERA;
    }
  }

  // wifi=sim: a made-up radio (runtime/bridges/wifi/sim.c) for a boot with no phone, with the bridges on or off:
  // the guest's Wi-Fi driver and wifid get two networks to scan and join; no frame goes anywhere.
  if (!strcmp(config.wifi, "sim") && ndev < XL_MAX_DEVICES) {
    br_net_config net;
    br_net_config_defaults(&net);
    xl_machine_mac(&machine, 1, net.guest_mac);
    br_net_open_fn sim = br_wifi_sim_prepare(net.guest_mac);
    if (sim && br_virtio_net_create_backend(XL_BOARD_VIRTIO + ndev * XL_BOARD_VIRTIO_SIZE, XL_BOARD_VIRTIO_SPI + ndev, &net, sim, br_wifi_sim_send))
      kinds[ndev++] = XL_DEV_NET;
  }
  // wifi=user: the same Wi-Fi station with a made-up access point and user-mode NAT (libslirp, runtime/bridges/user): no root, no tap, no
  // wlan0, with the bridges on or off. The guest joins the open network (Settings, once; iOS remembers it), asks DHCP and goes out through
  // sockets of this process. wifi-dns= names the host's nameservers (the app reads them from ConnectivityManager), wifi-ssid= the network.
  if (!strcmp(config.wifi, "user") && ndev < XL_MAX_DEVICES) {
    br_net_config net;
    br_net_config_defaults(&net);
    xl_machine_mac(&machine, 1, net.guest_mac);
    br_user_config user = { .resolv_dir = *config.session ? config.session : NULL };
    snprintf(user.ssid, sizeof user.ssid, "%s", config.wifi_ssid);
    memcpy(user.dns, config.wifi_dns, sizeof user.dns);
    br_log_sink = bridge_log;
    br_net_open_fn open = br_user_prepare(net.guest_mac, &user);
    if (open && br_virtio_net_create_backend(XL_BOARD_VIRTIO + ndev * XL_BOARD_VIRTIO_SIZE, XL_BOARD_VIRTIO_SPI + ndev, &net, open, br_user_send)) {
      kinds[ndev++] = XL_DEV_NET;
      user_up = true;
    } else if (open) br_user_close();
    else LOGI("wifi: user: not started (%s): iOS gets no network device", br_user_available() ? "libslirp or the thread could not be made" : "this build has no libslirp");
  }
  if (!strcmp(config.wifi, "off")) LOGI("wifi: off (wifi=off%s): iOS gets no network device", bs.overlay ? ", the overlay mode's default: wifi=user is the NAT'ed network an app can have" : "");

  // bluetooth=sim with the bridges off (a PC boot): a bridge device that serves only the stand-in controller.
  // baseband=sim with the bridges off needs the same device for its channel.
  bool bb_sim_alone = !bridge_block && !strcmp(config.baseband, "sim");
  if (!bridge_block && (!strcmp(config.bluetooth, "sim") || bb_sim_alone) && ndev < XL_MAX_DEVICES) {
    br_log_sink = bridge_log;
    bool bt_sim = !strcmp(config.bluetooth, "sim");
    br_bridge_config bridge = { .hci_factory = bt_sim ? br_hci_open_sim : NULL, .baseband = bb_sim_alone ? baseband_config(&machine) : NULL };
    if ((bridge_dev = br_bridge_create(XL_BOARD_VIRTIO + ndev * XL_BOARD_VIRTIO_SIZE, XL_BOARD_VIRTIO_SPI + ndev, &bridge))) {
      kinds[ndev++] = XL_DEV_BRIDGE;
      if (bt_sim) bt_sim_on(&machine);
    } else {
      machine.baseband = false;
      LOGI("bluetooth/baseband: off: no bridge device for the stand-in controller's packets or the baseband's frames");
    }
  }

  // clusters=EEPPPPPP: the cluster types by hand (a bench run with no host topology to plan from).
  for (unsigned i = 0; i < config.ncpu && config.clusters[i]; i++) machine.cpu_cluster[i] = config.clusters[i];

  // The device tree.
  xl_machine_board(&machine, config.ncpu, kinds, ndev);
  machine.timebase_hz = (uint32_t)g_info.timebase_hz;
  machine.dram_base = phys;
  machine.dram_size = window;
  machine.model = "iPhone18,2";
  // The board name: CommCenter (hidden from the VMM answers when the baseband is on) asks MobileGestalt for the hardware
  // model and gives up as an "unknown Telephony product" on "oneios,xnuhost". The whole identity tree instead stalled the
  // root mount on the S25 (2026-11-15), so only this one name is taken: iPhone18,2 is V54AP.
  if (!*config.board && strcmp(config.baseband, "off")) snprintf(config.board, sizeof config.board, "V54AP");
  machine.board = *config.board ? config.board : NULL;
  machine.serial = *config.serial ? config.serial : NULL;
  memcpy(machine.product_id, config.product_id, config.product_id_length);
  machine.product_id_length = config.product_id_length;
  machine.display_width = fb_width;
  machine.display_height = fb_height;
  machine.display_scale = config.scale;
  machine.display_hz = fb_hz;
  // Signed text the kernel changes at page-in (/chosen text-fixups): the configured ones, and what the UI scale needs.
  if (config.scale_fixup)
    config.text_fixups_length = xh_scale_fixups(have_image_set ? image_set.build : NULL, config.scale, config.text_fixups,
                                                config.text_fixups_length, sizeof config.text_fixups);
  if (machine.baseband) {
    unsigned before = config.text_fixups_length;
    config.text_fixups_length = xh_baseband_fixups(have_image_set ? image_set.build : NULL, config.text_fixups, before, sizeof config.text_fixups);
    if (config.text_fixups_length == before) LOGE("baseband: no text fixup for this build: ABM will try to load firmware and declare the baseband dead");
  }
  // The guest's timebase: Apple's 24 MHz over this host's counter (config.c), where the build has the fixup that keeps
  // mach_absolute_time in user space. A droidvm-timebase-hz on the command line is taken as given, fixup or not.
  {
    const uint64_t given = xh_timebase_given(config.boot_args);
    const uint64_t guest_hz = given ? given : config.timebase_hz < 0 ? XH_TIMEBASE_APPLE : (uint64_t)config.timebase_hz;
    xh_timebase scale;
    if (xh_timebase_scale(g_info.timebase_hz, guest_hz, &scale)) {
      const unsigned before = config.text_fixups_length;
      config.text_fixups_length = xh_timebase_fixups(have_image_set ? image_set.build : NULL, scale, config.text_fixups, before, sizeof config.text_fixups);
      const bool fixed = config.text_fixups_length != before;
      if (!fixed && !given) {
        LOGI("timebase: the host's counter as it is, %llu Hz: no mach_absolute_time fixup for this build, and a trap for every read is not worth %llu Hz",
             (unsigned long long)g_info.timebase_hz, (unsigned long long)guest_hz);
      } else {
        if (xh_timebase_boot_args(config.boot_args, sizeof config.boot_args, guest_hz)) { LOGE("no room in the boot arguments for droidvm-timebase-hz"); return -1; }
        g_timebase = scale;
        LOGI("timebase: %llu Hz for the guest over the host's %llu Hz counter (x %u/%u)%s", (unsigned long long)guest_hz,
             (unsigned long long)g_info.timebase_hz, scale.num, scale.den, fixed ? "" : "; no mach_absolute_time fixup for this build: every read is a trap");
      }
    } else if (guest_hz && guest_hz != g_info.timebase_hz) {
      LOGI("timebase: the host's counter as it is, %llu Hz: no small ratio to %llu Hz", (unsigned long long)g_info.timebase_hz, (unsigned long long)guest_hz);
    }
  }
  if (config.text_fixups_length) {
    machine.text_fixups = config.text_fixups;
    machine.text_fixups_length = config.text_fixups_length;
    unsigned count = 0;
    for (unsigned i = 0; i < config.text_fixups_length; i++) count += !config.text_fixups[i];
    LOGI("text fixups: %u for /chosen text-fixups (UI scale @%ux, baseband %s, timebase x %u/%u)", count, config.scale, machine.baseband ? "on" : "off",
         g_timebase.num, g_timebase.den);
  }
  machine.host_vector = (uint64_t)(uintptr_t)xh_vector();
  machine.user_va_limit = xh_tasks_va_limit();
  machine.host_page_size = g_info.host_page_size;
  if (getentropy(machine.random_seed, sizeof machine.random_seed)) { LOGE("no entropy for the kernel's seed"); return -1; }
  xl_blob ramdisk = sidecar("ramdisk", 1ull << 30), trust = sidecar("trustcache", 16 << 20), addon = sidecar("gpuaddon", 64 << 20),
          policies = sidecar("vroot", 128 << 20);
  // The add-on's CDHash list, <kernel>.gpuaddon.cdhashes (read only when there is an add-on). No list = today's boot, the add-on as it
  // is. A list that is malformed or empty refuses the add-on for this boot (as upstream OneiOS refuses a runtime add-on without its
  // list); a good one adds its CDHashes to this boot's trust cache below.
  uint8_t (*extra)[20] = NULL;
  size_t nextra = 0;
  char hashes_path[620] = "";
  if (addon.data && snprintf(hashes_path, sizeof hashes_path, "%s.gpuaddon.cdhashes", config.kernel) < (int)sizeof hashes_path) {
    const char *why = NULL;
    if (xh_addon_cdhashes(hashes_path, &extra, &nextra, &why) == XH_CDHASHES_BAD) {
      LOGE("gpuaddon: %s: %s: add-on refused", hashes_path, why);
      free((void *)addon.data);
      addon = (xl_blob){ 0 };
    }
  }
  // Apple's trust caches of the set (IM4P) and the owner module, as the sidecar the kernel takes, unless one is shipped.
  if (trust.data && nextra) {
    xl_blob merged = xh_trustcaches_sidecar_trusting(trust.data, trust.size, extra, nextra, &error);
    if (!merged.data) { LOGE("trust caches of %s: %s", config.kernel, error); free(extra); return -1; }
    free((void *)trust.data);
    trust = merged;
    LOGI("trust caches: added %zu CDHashes of %s to the kernel sidecar", nextra, hashes_path);
  } else if (!trust.data && have_image_set && xh_imageset_find(&image_set, "trust/static.trustcache")) {
    trust = xh_imageset_trustcaches_trusting(&image_set, extra, nextra, &error);
    if (!trust.data) { LOGE("trust caches of %s: %s", config.image, error); free(extra); return -1; }
    LOGI("trust caches: %u modules from the image set, %zu bytes", (unsigned)trust.data[0], trust.size);
    if (nextra) LOGI("gpuaddon: %zu CDHashes of %s added to the owner module of the image set's trust caches", nextra, hashes_path);
  } else if (!trust.data && nextra) {
    LOGE("gpuaddon: no trust-cache source is available for its %zu CDHashes", nextra);
  }
  free(extra);
  // The root: the OS volume, matched by its APFS volume UUID.
  const xh_imageset_file *os = have_image_set ? xh_imageset_role(&image_set, "os") : NULL;
  if (os && *os->volume_uuid) machine.root_volume_uuid = os->volume_uuid;
  machine.ramdisk = ramdisk.data != NULL;
  machine.trust_cache = trust.data != NULL;
  machine.gpu_addon = addon.data != NULL;
  machine.root_policies = policies.data != NULL;
  xl_adt_node *identity = NULL;
  if (*config.identity) {
    size_t size = 0;
    uint8_t *data = read_file(config.identity, &size, 16 << 20);
    identity = data ? xl_adt_parse(data, size, &error) : NULL;
    if (!identity) { LOGE("identity tree %s: %s", config.identity, data ? error : strerror(errno)); return -1; }
    machine.identity = identity;
  }
  xl_adt_node *tree = xl_machine_tree(&machine, &error);
  if (!tree) { LOGE("device tree: %s", error); return -1; }
  // A device tree shipped beside the kernel replaces the generated one node by node at the top
  // level, except the nodes that describe this machine.
  xl_blob shipped = sidecar("adt", 16 << 20);
  if (shipped.data) {
    xl_adt_node *other = xl_adt_parse(shipped.data, shipped.size, &error);
    if (!other) { LOGE("%s.adt: %s", config.kernel, error); return -1; }
    static const char *const ours[] = { "cpus", "arm-io", "psci", "pram" };
    for (unsigned i = 0; i < other->nchildren; i++) {
      const char *name = xl_adt_name(other->children[i]);
      bool keep = false;
      for (unsigned k = 0; k < sizeof ours / sizeof *ours; k++) keep |= !strcmp(name, ours[k]);
      if (keep || !strcmp(name, "chosen")) continue;
      size_t size = xl_adt_flat_size(other->children[i]);
      uint8_t *flat = malloc(size);
      xl_adt_flatten(other->children[i], flat);
      xl_adt_remove(tree, name);
      xl_adt_node *copy = xl_adt_parse(flat, size, &error), *slot = xl_adt_add(tree, name);
      // xl_adt_add made an empty node of that name: fill it from the copy
      for (unsigned p = 0; copy && p < copy->nprops; p++) xl_adt_set(slot, copy->props[p].name, copy->props[p].value, copy->props[p].length);
      for (unsigned ch = 0; copy && ch < copy->nchildren; ch++) {
        size_t csize = xl_adt_flat_size(copy->children[ch]);
        uint8_t *cflat = malloc(csize);
        xl_adt_flatten(copy->children[ch], cflat);
        xl_adt_node *sub = xl_adt_parse(cflat, csize, &error), *into = xl_adt_add(slot, xl_adt_name(copy->children[ch]));
        for (unsigned p = 0; sub && p < sub->nprops; p++) xl_adt_set(into, sub->props[p].name, sub->props[p].value, sub->props[p].length);
        xl_adt_free(sub);
        free(cflat);
      }
      xl_adt_free(copy);
      free(flat);
    }
    // /chosen: the shipped properties are added to ours; the machine's own stay.
    const xl_adt_node *their_chosen = xl_adt_child(other, "chosen");
    xl_adt_node *chosen = xl_adt_find(tree, "chosen");
    for (unsigned p = 0; their_chosen && p < their_chosen->nprops; p++)
      if (!xl_adt_get(chosen, their_chosen->props[p].name))
        xl_adt_set(chosen, their_chosen->props[p].name, their_chosen->props[p].value, their_chosen->props[p].length);
    xl_adt_free(other);
  }

  // Each disk's identity for the kernel's storage (imageset.h).
  for (unsigned i = 0, blocks = 0; have_image_set && i < config.ndisk; i++) {
    char name[40];
    if (config.disk[i].data_store) snprintf(name, sizeof name, "arm-io/data-store");
    else snprintf(name, sizeof name, "arm-io/virtio-mmio-%u", blocks++);
    xh_imageset_describe(xl_adt_find(tree, name), &disk_identity[i]);
  }

  br_port_report();                                  // the keys of the port file the bridges and the renderer took (nothing when there is none)
  xl_boot_request request = {
    .image = { image, image_size }, .kernel = &kernel, .ram = g_mem.host, .window = window, .phys_base = phys,
    .virt_base = (uint64_t)(uintptr_t)g_mem.host, .tree = tree, .command_line = config.boot_args,
    .video = { boot_fb_pa, 1, (uint64_t)fb_width * 4, fb_width, fb_height, 32 },
    .legacy_boot_args = config.legacy_boot_args, .ramdisk = ramdisk, .trustcache = trust, .gpu_addon = addon, .root_policies = policies,
  };
  xl_boot_layout layout;
  if (xl_boot_place(&request, &layout, &error)) { LOGE("placing the kernel: %s", error); return -1; }
  __builtin___clear_cache((char *)g_mem.host, (char *)g_mem.host + layout.used);
  LOGI("placed: entry 0x%llx, boot_args 0x%llx, device tree %llu bytes, %llu MiB of the window used; boot-args \"%s\"",
       (unsigned long long)layout.entry_va, (unsigned long long)layout.args_va, (unsigned long long)layout.tree_size,
       (unsigned long long)(layout.used >> 20), config.boot_args);

  g_info.ncpu = config.ncpu;
  xh_setway_skip = config.setway_skip != 0;
  LOGI("cpu: a trapped dc set/way %s (setway-skip=%d)", xh_setway_skip ? "ends the loop of its level at once" : "is one trap per line", xh_setway_skip ? 1 : 0);
  g_info.ram_phys = phys; g_info.ram_virt = (uint64_t)(uintptr_t)g_mem.host; g_info.ram_size = window;
  g_info.io_phys = g_mem.io_phys; g_info.io_virt = (uint64_t)(uintptr_t)g_mem.io_host; g_info.io_size = g_mem.io_size;
  g_info.user_va_min = 0x100000000ull;
  g_info.user_va_limit = xh_tasks_va_limit();
  if (xh_tasks_available()) g_info.features |= XH_FEATURE_TASKS;
  memcpy(g_info.video, request.video, sizeof g_info.video);
  free(image);
  xl_adt_free(tree);
  xl_adt_free(identity);

  if (xh_cpu_init(config.ncpu)) { LOGE("cannot set up %u CPUs", config.ncpu); return -1; }
  if (!xh_vector()) { LOGE("this build cannot enter the kernel (not AArch64 Linux)"); return -1; }
  return xh_cpu_start(0, layout.entry_va, layout.args_va, (uint64_t)(uintptr_t)xh_vector(), (uint64_t)(uintptr_t)&g_vcpu[0].cpu);
}

// A guest restart (PSCI SYSTEM_RESET, XH_HALT_RESTART: iOS restarting itself, or the kernel starting the
// Data volume over for a new seed) is not the end of the session: for the OneOS fork xnuhost exiting means
// "back to One UI". xnuhost starts itself again in place, same pid, cgroup and namespace: exec ends every
// vCPU thread, the tasks went with xh_tasks_shutdown, and every descriptor but the log is closed (the RAM
// memfd would otherwise stay alive). XNUHOST_RESTARTS counts them: a guest that restarts 8 times in a row
// without ever getting ready is left, with exit 3.
static char **start_argv;
static void guest_restart(void)
{
  const char *counted = getenv("XNUHOST_RESTARTS");
  int n = counted ? atoi(counted) : 0;
  if (guest_ready) n = 0;
  if (n >= 8) { LOGE("the guest restarted %d times without getting ready: not starting it again", n); return; }
  char text[16];
  snprintf(text, sizeof text, "%d", n + 1);
  setenv("XNUHOST_RESTARTS", text, 1);
  LOGI("the guest asked for a restart: starting again (%d)", n + 1);
  xh_life_close_for_exec();         // all of them but the life line (ASOFT_LIFE_FD, read again by the new image)
  // XNUHOST_RUNNER: the emulator xnuhost itself runs under ("qemu-aarch64 -cpu cortex-a710"), which a PC with
  // no binfmt entry needs in front of the program; unset on the phone.
  const char *runner = getenv("XNUHOST_RUNNER");
  if (runner && *runner) {
    static char words[256];
    static char *args[64];
    int n = 0, argc = 0;
    snprintf(words, sizeof words, "%s", runner);
    for (char *w = strtok(words, " "); w && n < 8; w = strtok(NULL, " ")) args[n++] = w;
    while (start_argv[argc]) argc++;
    if (n && n + argc < 63) {
      for (int i = 0; i < argc; i++) args[n + i] = start_argv[i];
      execvp(args[0], args);
    }
  }
  execv("/proc/self/exe", start_argv);
  LOGE("restart: exec /proc/self/exe: %s", strerror(errno));
}

// The guest's RAM as chosen (config.c, ram=auto), once at the start.
static void ram_choice_log(void)
{
  if (!config.ram_auto_total) { LOGI("memory: the guest gets %llu MiB (ram=%s)", (unsigned long long)(config.ram_bytes >> 20), config.ram_given ? "SIZE" : "auto: no MemTotal, 4 GiB"); return; }
  uint64_t total = config.ram_auto_total, floor = (uint64_t)config.ram_host_floor;
  LOGI("memory: ram=auto: host MemTotal %llu MiB, MemAvailable %llu MiB; the guest gets %llu MiB: the least of %d%% (%llu MiB) and "
       "MemTotal less the host's floor of %llu MiB (%llu MiB), in 256 MiB steps", (unsigned long long)(total >> 20),
       (unsigned long long)(config.ram_auto_available >> 20), (unsigned long long)(config.ram_bytes >> 20), config.ram_percent,
       (unsigned long long)(total / 100 * (unsigned)config.ram_percent >> 20), (unsigned long long)(floor >> 20),
       (unsigned long long)((total > floor ? total - floor : 0) >> 20));
}

// Every host-mem-log seconds: what the host has left and how much of the guest's RAM it holds (the memfd's pages that
// were touched; the guest's free pages that were never touched, or were given back with ram_discard, are not), and what
// the guest gave back with ram_discard. The
// host's low-memory killer may end xnuhost when the host runs out: then the watcher returns to One UI. Read only.
static void host_memory_tick(bool now)
{
  static struct timespec last;
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  if (config.host_mem_log <= 0 && !now) return;
  if (!now && last.tv_sec && t.tv_sec - last.tv_sec < config.host_mem_log) return;
  last = t;
  uint64_t total = 0, available = 0;
  struct stat st;
  uint64_t held = g_mem.fd >= 0 && fstat(g_mem.fd, &st) == 0 ? (uint64_t)st.st_blocks * 512 : 0;
  if (xh_meminfo(config.ram_meminfo, &total, &available)) return;
  // What the guest gave back since the start (ram_discard: its free pages, kernel 0058), and the time it took.
  uint64_t calls = __atomic_load_n(&g_discard.calls, __ATOMIC_RELAXED), bytes = __atomic_load_n(&g_discard.bytes, __ATOMIC_RELAXED);
  uint64_t failed = __atomic_load_n(&g_discard.failed, __ATOMIC_RELAXED), ns = __atomic_load_n(&g_discard.ns, __ATOMIC_RELAXED);
  LOGI("memory: host MemAvailable %llu MiB of %llu MiB; the guest's RAM holds %llu of %llu MiB; given back %llu MiB of free pages "
       "in %llu calls (%llu failed, %llu ms)", (unsigned long long)(available >> 20), (unsigned long long)(total >> 20),
       (unsigned long long)(held >> 20), (unsigned long long)(g_mem.size >> 20), (unsigned long long)(bytes >> 20),
       (unsigned long long)calls, (unsigned long long)failed, (unsigned long long)(ns / 1000000));
  // Where the host's memory is besides (2026-11-13): the guest's RAM that the host swapped out (zram on the phone: every
  // touch of such a page is a fault in a vCPU or a task that decompresses it), the host's swap in use, and its page
  // tables (each iOS task is a Linux process mapping the memfd). st_blocks counts a swapped page as held; mincore
  // does not count it as in RAM. A second line, so that the one above keeps its form for the log tools.
  uint64_t in_ram = xh_ram_resident(g_mem.host, g_mem.size, (uint64_t)sysconf(_SC_PAGESIZE));
  uint64_t swap_total = 0, swap_free = 0, tables = 0;
  (void)xh_meminfo_value(config.ram_meminfo, "SwapTotal", &swap_total);
  (void)xh_meminfo_value(config.ram_meminfo, "SwapFree", &swap_free);
  (void)xh_meminfo_value(config.ram_meminfo, "PageTables", &tables);
  LOGI("memory: the guest's RAM: %llu MiB in the host's RAM, %llu MiB swapped out by the host; host swap %llu of %llu MiB used, "
       "page tables %llu MiB", (unsigned long long)(in_ram >> 20), (unsigned long long)((held > in_ram ? held - in_ram : 0) >> 20),
       (unsigned long long)((swap_total > swap_free ? swap_total - swap_free : 0) >> 20), (unsigned long long)(swap_total >> 20),
       (unsigned long long)(tables >> 20));
}

int main(int argc, char **argv)
{
  start_argv = argv;
#if defined(__ANDROID__) && defined(__aarch64__)
  // Before any thread exists: bionic gives each new thread of a program with target SDK >= 31 its own
  // APIA key. The kernel's vCPUs and the tasks need one key set (pac_shared_by_threads).
  android_set_application_target_sdk_version(30);
#endif
  xh_config_defaults(&config);
  if (xh_config_args(&config, argc, argv) || xh_config_finish(&config)) return EXIT_SETUP;
  xh_log_open(NULL, config.log_level);
  LOGI("xnuhost: session ABI %d, mode %s, pid %d", config.session_abi, config.mode, getpid());
  // One xnuhost per data folder: a second one on the same data.img corrupts the Data container (2026-11-20 23:29:
  // a test app's return from Recents started one beside the first; the next start found "Container corruption").
  // The lock lasts as long as this process (and its forks, which keep the descriptor) lives.
  if (*config.data && !config.selftest) {
    // An earlier tree that is going away (the app's process died: its life line ended it) frees the lock within seconds:
    // wait up to 15 s before giving up.
    int lfd;
    if (xh_data_lock(config.data, 15000, 200, &lfd)) return EXIT_SETUP;
  }
  // The life line: the app's process holds the other end of ASOFT_LIFE_FD. Set up here, before the task factory forks
  // (which closes its copy); the watcher thread starts with the other threads, below.
  if (!config.selftest) xh_life_init(getenv("ASOFT_LIFE_FD"));
  host_facts();
  if (!config.selftest) ram_choice_log();
  if (config.selftest) {
    // What must hold on a phone before anything else is worth trying.
    bool ok = g_info.host_page_size <= 16384 && g_info.user_va_bits >= 39 && (g_info.features & XH_FEATURE_PAC);
    int fd = (int)syscall(SYS_memfd_create, "xnuhost-selftest", 0u);
    void *x = fd >= 0 && ftruncate(fd, 16384) == 0 ? mmap(NULL, 16384, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_SHARED, fd, 0) : MAP_FAILED;
    LOGI("selftest: executable shared memfd mapping: %s", x != MAP_FAILED ? "yes" : strerror(errno));
    xh_mem_map_limit();
    ok = ok && x != MAP_FAILED;
    if (xh_mem_create(64 << 20) == 0 && xh_tasks_init(&config) == 0) {
      LOGI("selftest: task factory: started; system-call trapping (seccomp): %s", xh_tasks_seccomp() ? "yes" : "NO");
      ok = ok && xh_tasks_seccomp();
      xh_tasks_shutdown();
    } else ok = false;
    LOGI("selftest: %s", ok ? "this host can run xnuhost" : "this host lacks something xnuhost needs (see above)");
    return ok ? 0 : 1;
  }

  // Order matters: the RAM memfd and the task factory come first, while this process is still
  // single-threaded and has nothing of the guest mapped.
  xh_mem_map_limit();
  if (xh_mem_create(config.ram_bytes)) return EXIT_SETUP;
  if (config.tasks && xh_tasks_init(&config)) return EXIT_SETUP;

  // Signals: the main thread waits for the stop signals; every thread started from here on
  // inherits them blocked. vCPU threads open the ones they take themselves.
  sigset_t stops;
  sigemptyset(&stops);
  sigaddset(&stops, SIGTERM); sigaddset(&stops, SIGINT); sigaddset(&stops, SIGHUP); sigaddset(&stops, SIGQUIT);
  for (int s = SIGRTMIN; s <= SIGRTMIN + 3; s++) sigaddset(&stops, s);
  pthread_sigmask(SIG_BLOCK, &stops, NULL);
  signal(SIGPIPE, SIG_IGN);

  xh_threads_init(config.session, config.vcpu_nice, config.vcpu_uclamp, config.ncpu);
  if (xh_life_fd() >= 0) xh_life_start(xh_life_fd(), life_stop, life_hard_exit, 20000);
  if (*config.session) {
    char pid[32];
    snprintf(pid, sizeof pid, "%d\n", getpid());
    session_file("xnuhost.pid", pid);
    // a run before this one may have left its last state
    char stale[600];
    if (snprintf(stale, sizeof stale, "%s/display-power", config.session) < (int)sizeof stale) unlink(stale);
    xh_console_line_hook = display_power_line;
  }
  if (xh_display_init(&config, &fb_width, &fb_height, &fb_hz)) return EXIT_SETUP;
  // The display driver's scale and refresh rate go on the kernel's command line (a value given there stays).
  if (xh_display_boot_args(config.boot_args, sizeof config.boot_args, config.scale, fb_hz)) { LOGE("no room in the boot arguments for the display's switches"); return EXIT_SETUP; }
  // The baseband's switches: owner-hide-vmm for CommCenter, and Messages' daemon on with the modem, off without it.
  if (xh_baseband_boot_args(config.boot_args, sizeof config.boot_args, strcmp(config.baseband, "off") != 0)) { LOGE("no room in the boot arguments for the baseband's switches"); return EXIT_SETUP; }
  xh_perf_init(&config);
  xh_frame_path_start(&config);
  if (boot()) { xh_tasks_shutdown(); return EXIT_SETUP; }

  xh_ram_lock_init(config.ram_meminfo, xh_ram_lock_wanted(getenv("ASOFT_RAM_LOCK"), config.mode, geteuid()));

  sigset_t waited;
  sigemptyset(&waited);
  sigaddset(&waited, SIGTERM); sigaddset(&waited, SIGINT); sigaddset(&waited, SIGHUP); sigaddset(&waited, SIGQUIT);
  while (!xh_stopping()) {
    struct timespec tick = { 0, 100 * 1000 * 1000 };
    int signo = sigtimedwait(&waited, NULL, &tick);
    if (signo == SIGQUIT) { xh_cpu_dump_all(); xh_tasks_dump(); xh_sysreg_stats_log(); xh_perf_log(true); continue; }      // debugging: where each vCPU is
    if (signo > 0) {
      char why[48];
      snprintf(why, sizeof why, "signal %d", signo);
      xh_stop(XH_HALT_OFF, 0, why);
    }
    xh_perf_tick();                         // "perf:" lines every perf-log seconds
    host_memory_tick(false);                // "memory: host MemAvailable" every host-mem-log seconds
    xh_ram_lock_tick();                     // a rooted session: the guest's RAM out of the host's swap
    xh_tasks_trim_tick();                   // map-trim: idle tasks' host mappings, once a second
    xh_kva_tick();                          // the kernel's own host mappings under vm.max_map_count
    // Until the guest's display driver presents, show what its kernel console draws.
    xh_display *d = xh_display_get();
    uint8_t *fb = xh_ram(boot_fb_pa, (uint64_t)fb_width * fb_height * 4);
    if (!guest_ready && d && fb && memcmp(d->pixels, fb, (size_t)d->stride * d->height)) {
      memcpy(d->pixels, fb, (size_t)d->stride * d->height);
      xh_display_flush(0, 0, d->width, d->height);
    }
  }

  LOGI("stopping: %s (reason %u, code %u)", stop_state.why, stop_state.reason, stop_state.code);
  host_memory_tick(true);
  for (unsigned i = 0; i < g_ncpu; i++)
    LOGI("cpu%u: %s, %llu interrupts (%llu timer, %llu IPI acknowledged, %llu re-raised), %llu device accesses, %llu emulated instructions, %llu task traps", i,
         g_vcpu[i].started ? "started" : "never started",
         (unsigned long long)g_vcpu[i].stat_irqs, (unsigned long long)g_vcpu[i].stat_timer, (unsigned long long)g_vcpu[i].stat_sgi,
         (unsigned long long)g_vcpu[i].stat_reraised, (unsigned long long)g_vcpu[i].stat_mmio, (unsigned long long)g_vcpu[i].stat_sysreg,
         (unsigned long long)g_vcpu[i].stat_traps);
  xh_sysreg_stats_log();                    // which trapped instructions kept the vCPUs busy
  xh_perf_log(true);                        // what the trap path cost, step by step (perf.c)
  // Debugging aid: XNUHOST_DUMP=FILE writes the first 64 MiB of the kernel's window at the stop (XNUHOST_DUMP_MB=N
  // for more: a kernel collection's data is past 64 MiB).
  if (getenv("XNUHOST_DUMP")) {
    FILE *dump = fopen(getenv("XNUHOST_DUMP"), "wb");
    uint64_t limit = (uint64_t)(getenv("XNUHOST_DUMP_MB") ? strtoul(getenv("XNUHOST_DUMP_MB"), NULL, 0) : 64) << 20;
    if (dump) { fwrite(g_mem.host, 1, g_mem.size < limit ? g_mem.size : limit, dump); fclose(dump); }
  }
  if (bridge_dev) br_bridge_stop(bridge_dev);       // a call's sound: Android's call mode back to normal
  xh_tasks_shutdown();
  if (haptic) br_haptic_close(haptic);      // stops the motor
  if (camera) br_camera_close(camera);      // the helper closes the camera and exits
  if (brightness) br_bright_close(brightness);      // One UI's backlight level again, the light sensor as it was
  if (battery) br_battery_close(battery);           // read only: the worker stops
  if (thermal) br_thermal_close(thermal);           // the step was affinities of our own threads
  br_hostcap_close(hostcap);                        // after the worker stopped: the host's clocks, GPU level and charging limit as found
  if (wifi_up) br_wlan_close();                     // the network left, the supplicant and wlan0 as One UI left them
  if (user_up) br_user_close();                     // libslirp's sockets closed
  if (net_up) net_script("down");
  xh_input_script_stop();
  xh_input_socket_stop();
  xh_input_stop();
  xh_input_touch_frame = NULL;
  br_touchboost_close(touchboost);                  // after the input reader stopped: the clusters' lowest clocks as found
  xh_display_close();
  sync();                                   // the Data store's pages
  xh_blk_report(data_store_disk);           // what the guest's discards gave back (the disks are not closed: the process ends)
  if (stop_state.reason == XH_HALT_RETURN) session_file("return.request", "the guest asked to return\n");
  if (stop_state.reason == XH_HALT_RESTART) guest_restart();     // returns only if it could not
  int code = stop_state.reason == XH_HALT_RESTART ? EXIT_RESTART : stop_state.reason == XH_HALT_PANIC ? EXIT_PANIC :
             stop_state.code ? EXIT_PANIC : EXIT_GUEST_OFF;
  LOGI("exit %d", code);
  _exit(code);
}
