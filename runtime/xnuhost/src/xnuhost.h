// SPDX-License-Identifier: MIT
// xnuhost internals.
#ifndef XNUHOST_INTERNAL_H
#define XNUHOST_INTERNAL_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <pthread.h>
#include "xnuhost/hostcall.h"
#include "asoft_osk.h"
#include "asoft_trackpad.h"

#define XH_MAX_CPUS 8

// ---- log (log.c) --------------------------------------------------------------------------------
enum { XH_LOG_ERROR, XH_LOG_INFO, XH_LOG_DEBUG };
void xh_log_open(const char *path, int level);
int  xh_log_level(void);
int  xh_log_fd(void);                                     // the log's descriptor (the KGSL import thread keeps it open)
void xh_log(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void xh_log_raw(const char *text, size_t length);       // guest console bytes, line-buffered
// Called with each completed guest console line that names a display power change (request_power_change), after
// the log's lock is released, so it may log. main.c sets it when there is a session folder (display-power).
extern void (*xh_console_line_hook)(const char *line, size_t length);
// The main display's power in a guest console line ("request_power_change ... second_external 0 powerstate N", the
// display driver's): 1 on, 0 off, -1 for any other line. Pure.
int  xh_display_power_parse(const char *line, size_t length);
// Which panel such a line is about: the driver of a foldable's inner panel says fId 18 (1), every other says 17 (0).
unsigned xh_display_power_panel(const char *line, size_t length);
// threads.c: <session>/threads ("tid name" lines of the busy threads, for an app's performance hint session) and the
// vCPUs' vcpu-nice / vcpu-uclamp. Init once before any thread registers; a thread registers itself (vcpu: it is a vCPU,
// the settings are applied to it). The say line goes to the log when the last of `vcpus` registered.
void xh_threads_init(const char *session, int vcpu_nice, int vcpu_uclamp, unsigned vcpus);
void xh_thread_register(const char *name, bool vcpu);
void xh_threads_say(void);
// Async-signal-safe: fixed text and hex numbers straight to the log descriptor.
void xh_log_signal(const char *text, uint64_t a, uint64_t b);
extern __thread void *xh_thread_start_fn;  // the start routine of this thread (thread_wrap.c), NULL when unknown
void xh_cpu_dump_all(void);
void xh_kstack_tick(void);                      // main loop: the "kstack:" line every 60 s
void xh_kstack_log(void);                       // the line now (the stop)
#define LOGE(...) xh_log(XH_LOG_ERROR, __VA_ARGS__)
#define LOGI(...) xh_log(XH_LOG_INFO, __VA_ARGS__)
#define LOGD(...) xh_log(XH_LOG_DEBUG, __VA_ARGS__)

// ---- configuration (config.c) -------------------------------------------------------------------
#define XH_MAX_DISKS 6
typedef struct {
  char path[512];
  bool writable;
  bool data_store;          // the "droidvm,data-store" window
  char seed[512];           // read-only image under a writable store ("" = none)
} xh_disk_config;

typedef struct {
  int   session_abi;
  char  mode[16];           // "takeover" (the OneOS session), "overlay" (an Android app's sandbox: the bridges that need no root, see
                            // xh_bridge_set_for) or "bench" (a shell, no session files)
  char  runtime[512], image[512], data[512], session[512];
  char  kernel[512];        // default <image>/kernel.kc
  char  board[32];          // board=NAME: the board name without an identity tree (the hardware model MobileGestalt reports)
  char  mac_model[32];      // asoft-mac-model=MODEL: the root's model instead of the identity tree's (a test: kexts and daemons may key on it)
  char  mac_chip[64];       // asoft-mac-chip=NAME: About This Mac's Chip (/product product-soc-name); default: the phone's chip by ro.soc.model
  char  serial[32];         // serial=VALUE: root serial-number (diagnostic; empty = none). IOPlatformSerialNumber / MGCopyAnswer(SerialNumber)
  uint8_t product_id[32];   // product-id=HEX: /product product-id, 1-32 bytes in hex pairs (diagnostic; empty = none). absd reads it
  unsigned product_id_length;
  char  identity[512];      // decoded device tree of the device, default <image>/identity.adt if present
  char  boot_args[1024];
  char  boot_args_add[512]; // boot-args-add=: appended to the boot arguments, wherever they came from (a diagnosis)
  unsigned ncpu;
  // ram=SIZE or ram=auto (the default). Auto (xh_ram_auto) is resolved by xh_config_finish from ram_meminfo:
  // ram_bytes is then the guest's size and ram_auto_total/available what was read (both 0: not auto).
  uint64_t ram_bytes;       // 0 = auto
  bool  ram_given;          // ram= was set here (the command line wins over the image set's xnuhost.conf)
  int   ram_percent;        // ram-percent=: the guest's share of MemTotal for ram=auto, 10-100; -1 = unset (90)
  int64_t ram_host_floor;   // ram-host-floor=: what ram=auto always leaves the host, bytes; -1 = unset (1.5 GiB)
  char  ram_meminfo[256];   // ram-meminfo=FILE: where ram=auto reads MemTotal (tests); default /proc/meminfo
  uint64_t ram_auto_total, ram_auto_available;
  int   host_mem_log;       // host-mem-log=SECONDS: the host's MemAvailable in the log every so often; 0 = off; -1 = unset (30)
  xh_disk_config disk[XH_MAX_DISKS];
  unsigned ndisk;
  char  display[16];        // "shm", "drm", "none"
  char  display2[16];       // a second display (a monitor on the phone's USB-C): "auto" (default: always there, connected while the display
                            // helper reports a monitor, plugged in at any time), "off", or WxH (that frame, always connected). See xh_display2_choose
  char  gpu[8];             // "auto" (3D when the host has KGSL, a way to give it guest pages and a dma heap), "3d" (or do not start), "2d"
  char  gpu_pages[8];       // gpu-pages=: how guest pages reach KGSL: "udmabuf", "addr" (by address; what an app without /dev/udmabuf needs), "auto"; empty = not given (XNUHOST_GPU_PAGES, else auto)
  char  gpu_fence[12];      // gpu-fence=: how a submission's fence is waited for: "timestamp" (WAITTIMESTAMP_CTXTID: NCTX_WAITTS), "sync-file" (TIMESTAMP_EVENT fence fds polled: NCTX_NO_WAITTS), "auto" = drm2kgsl's own rule (sync-file on the Adreno 830, timestamp on the others); empty = not given
  char  kgsl_import[8];     // kgsl-import=: where KGSL imports of guest pages by address run: "auto" (in place; from a thread with no memfd descriptor after the first refusal: msm-5.4 and older), "direct", "thread"; empty = not given (ASOFT_KGSL_IMPORT, else auto)
  char  asoft_gpu[8];       // asoft-gpu=: "kgsl" (the default: drm2kgsl on the phone's own Adreno) or "remote" (the separate asoft-gpu-host process; M0: it only starts and ends, the guest has no 3D)
  int   asoft_gpu_region_mb;// asoft-gpu-region=MiB: only 1024 (the library region is exactly 1 GiB), carved from the RAM memfd after the guest RAM, sparse
  char  asoft_gpu_host[512];// asoft-gpu-host=PATH: the process's file; empty = asoft-gpu-host beside the engine's own file
  char  asoft_gpu_lib[512]; // asoft-gpu-lib=PATH: the Metal-to-Vulkan library the process loads (its --lib: the app downloads it into its files folder, which the process only dlopens and never runs); empty = libreims_vgpu.so beside the process's own file
  char  asoft_gpu_states[256]; // asoft-gpu-states=DIR: the GPU library writes there the list of shader states the guest made (ASOFT_WARM_RECORD of the host process: libraries, functions and pipeline states, no guest data), the warm-up list of an OS build; empty = none
  char  asoft_gpu_trace[256]; // asoft-gpu-trace=PATH: the GPU library's timeline file (REIMS_VGPU_TRACE of the host process: ring 0's takes, jobs, posts, wakes); empty = no trace
  char  asoft_gpu_log[256]; // asoft-gpu-log=FILTER: the GPU library's log filter (REIMS_VGPU_LOG of the host process, e.g. warn,reims_vgpu::graphics::compile=debug); empty = not given (the host's default)
  int   gpu_udmabuf_fail;   // gpu-udmabuf-fail=N (a test): every Nth udmabuf is taken as refused, so that its blob goes by address (ASOFT_UDMABUF_FAIL_EVERY); 0 = not given
  int   gpu_stitch;         // gpu-stitch=N: a blob of N or more address runs goes to the GPU as ONE KGSL object (0 = never, one per run); -1 = not given (DRM2KGSL_STITCH_MIN_RUNS, else 2)
  int   gpu_blob_cache;     // gpu-blob-cache=RUNS: the KGSL objects of freed stitched blobs kept for the next blob over the same pages, up to this many runs (DRM2KGSL_BLOB_CACHE_RUNS); 0 = off (the default); -1 = not given
  int   gpu_blob_cache_mb;  // gpu-blob-cache-mb=MiB: the most memory those kept objects may pin (DRM2KGSL_BLOB_CACHE_MB, else 256; 0 = no limit); -1 = not given
  int   gpu_chunk;          // gpu-chunk=KiB: guest pages bound from kept chunk objects of this size (a power of two, 4..4096; DRM2KGSL_CHUNK_KB); 0 = off (the default); -1 = not given
  int   gpu_slice_mode;     // gpu-slice-mode=N: DRM2KGSL_SLICE_MODE, bits: 1 = a slice given back unused is kept for the next context of that name (the default), 2 = a test that takes the freed slice at once; -1 = not given
  int   gpu_chunk_keep;     // gpu-chunk-keep=MiB: chunk objects with no bind a context keeps (DRM2KGSL_CHUNK_KEEP_MB, else 1024); -1 = not given
  int   view_bench;         // view-bench=SECONDS: every so often one round of the mmap-cost probe (viewbench.c) in the log; 0 = off
  unsigned width, height;   // guest framebuffer; 0 = the panel's native (largest) mode, 1440x3120 where it cannot be read
  unsigned hz;              // the guest display's refresh rate; 0 = the panel's highest at that mode, 120 where unknown
  unsigned ppi;             // ppi=N: the panel's density in pixels per inch (72..1000), answered as the framebuffer's dot pitch; 0 = not stated (the driver has none: MobileGestalt then has no screen class)
  unsigned scale;           // UI scale, pixels per point: 3 (480x1040 points, the default) or 2 (720x1560); 0 = the image set's
  int   display_fixup;      // the QuartzCore text fixups that make a process wait 30 s, not 5, for the render server's displays and ask again on any answer (xh_display_fixups): 1, 0, -1 = unset (on)
  unsigned chip_id;         // chip-id=: /chosen chip-id; 0 = the engine's 0x8150
  int   product_displays;   // product-displays=off|cover|both: the identity tree's /product/display0 (cover), display1 too
  int   hinge_start;        // hinge-start=DEGREES (0, closed): a foldable's angle until the app sends one (fold.c)
  char  build[16];          // build=: the image set's build for a set with no manifest.json (the text fixup lists)
  int   scale_fixup;        // the QuartzCore text fixups a scale of 3 needs (xh_scale_fixups): 1, 0, -1 = unset (on)
  int   ios16_fixup;        // the iOS 16 text fixups of build 20H392 (xh_ios16_fixups): 1, 0, -1 = unset (on)
  int   ios16_metal;        // set by main(): the image set has the Metal add-on and gpu is not 2d: xh_ios16_apply words the boot arguments for Metal
  char  ios16_serial[24];   // ios16-serial=: the serial an iOS 16 guest shows (8 to 20 of A-Z 0-9); empty = XH_IOS16_SERIAL
  int   render_fast;        // render=fast: a @3x frame drawn at two thirds of its size, @2x (the same points); 1, 0, -1 = unset (full)
  int   rotate;             // rotate=0|90|180|270: the guest's picture turned on the panel, as Android's Surface.ROTATION_* x 90
                            // (90 = the phone turned a quarter counter-clockwise, its top to the left: landscape). The frame takes
                            // the turned panel's size, the display helper turns the display's projection (display.c "XHDO"), the
                            // touchscreen's axes are turned to match (input.c). -1 = unset (0)
  char  text_fixups[2048];  // text-fixup=FILE,OFFSET,ORIGINAL,REPLACEMENT entries for /chosen text-fixups, NUL-separated
  unsigned text_fixups_length;
  int64_t timebase_hz;      // timebase-hz=: the guest's timebase; 0 = the host's counter as it is; -1 = unset (24 MHz, Apple's)
  bool  input;              // read /dev/input
  bool  touch_sleep;        // touch-sleep=0: the brightness bridge never puts the touch IC to sleep (ONEIOS_TSP_OFF=0)
  int   touch_boost;        // touch-boost=PCT: the clusters' lowest clock at PCT% of their top while touched (0 off); -1 = unset (60)
  bool  input_socket;       // input-socket=1: touches from <session>/input.sock (input_socket.c)
  bool  camera_socket;      // camera-socket=1 (overlay): the app's cameras over <session>/camera.sock (runtime/bridges/camera/link.c); 0: no camera
  bool  keyboard;           // keyboard=1: a second virtio-input device, a keyboard: the keys of a keyboard the host has
                            // (an evdev keyboard in a root session: USB, or Bluetooth through uhid; the app's socket in
                            // overlay) reach the guest as Linux key codes. Off by default: iOS hides its on-screen
                            // keyboard while one is attached; macOS has its own keyboard device either way
  int   trackpad;           // asoft-trackpad=0|1: the panel's touches as a trackpad's from the start (1) or switchable later (0);
  int   trackpad_speed;     //   unset (-1): no trackpad. It needs mouse=1 (set with it) and the guest's relative mouse.
  int   osk;                // asoft-osk=1: a keyboard on the screen of a rooted session (asoft_osk.c); it needs keyboard=1; -1: unset
  char  osk_style;          //   asoft-osk-style=silver|black|glass, as 'a', 'b', 'c' (0: glass)
  bool  mouse;              // mouse=1: a third virtio-input device, a pointer with hover (virtio_input.c); the guest
                            // transport's pointer sink takes it (a kernel without it leaves it alone). The app learns
                            // that it did from <session>/mouse. Positions come from the app's socket (frame pixels) and
                            // from evdev mice (relative: the cursor is kept here)
  char  input_script[512];  // a file of scripted touches and keys (input_script.c), "" = none
  bool  tasks;              // start the task factory
  int   task_uid;           // uid of iOS task processes, -1 = xnuhost's own
  int   log_level;
  bool  legacy_boot_args;
  char  x1_table[512];      // x1-table=PATH: the CSSC islands of the shared cache (x1_table.h); empty: none, every CSSC word is emulated
  bool  x1_islands;         // x1-islands=on|off (default on): use the table
  char  depac_map[512];     // depac-map=auto|off|PATH: the code map for the text fixup (depac_map.h); auto: depac.map in the image set's directory
  bool  x1;                 // x1=on|off (default off): the arm64e.x1 instructions (PAuth_LR, CPA, CSSC) on a CPU without them (x1.h)
  int   depac;              // depac=auto|on|off: the host has no pointer authentication (PACLESS-IOS27.md): 1 on, 0 off, -1 = auto (on when the CPU has no PAC)
  int   setway_skip;        // a trapped dc set/way ends the guest's set/way loop of its level at once (sysreg.c): 1 (default), 0, -1 = unset
  int   lock_wait_ab;       // lock-wait-ab=N: a measuring run: the kernel lock's sleep is off and on in turn, N seconds each; 0 = always on
  int   perf_log;           // perf.c: seconds between two "perf:" reports; 0 = only at the stop and on SIGQUIT; -1 = unset (30)
  int   spin_host, spin_task;   // task.c: microseconds a vCPU (spin-host) and an iOS thread (spin-task) spin for the other
                            // side of a hand-off before they sleep in a futex; -1 = unset (the defaults in task.c)
  int   cpu_little;         // cpu-little: E vCPUs on a host with weak little cores: 1 auto (every core), 0 keep, 2 wide (any host)
  int   cpu_pin;            // main.c: a vCPU and the iOS thread it runs share one host CPU of the vCPU's mask: 1, 0, -1 = unset (1);
                            // 2 = also with no CPU plan (a bench run): vCPU i on host CPU i
  int   map_defer;          // task.c: task_map orders ride on the next release of one of the task's threads: 1, 0, -1 = unset (1)
  int   task_va;            // task.c: tasks' address layout: 0 = ios (stub region at the top), 1 = macos (stub region in the
                           // GPU carveout, tasks up to 512 GiB), -1 = unset (ios)
  int   map_join;           // task.c: the deferred queue joins a map or unmap to the entry before it where one host call does both
                            // (stub_abi.h xs_queue_join); map-defer=1 only: 1, 0, -1 = unset (0, until a phone run has compared them)
  int   pressure;           // pressure.c: asoft-pressure=0|1; -1 = unset (1, or 0 with ASOFT_PRESSURE=0)
  int   pressure_note;      // pressure.c: asoft-pressure-note=0|1 (kernel 0095); -1 = unset (1, or 0 with ASOFT_PRESSURE_NOTE=0)
  int   pressure_low, pressure_high, pressure_swap, pressure_max, pressure_step;   // asoft-pressure-*: MiB; -1 = unset (the
                            // environment's ASOFT_PRESSURE_*, else pressure.c's defaults)
  int   unmap_skip;         // task.c: unmap-skip=0|1: a task_unmap of pages the engine never mapped in the task is counted, not delivered;
                            // 1, 0, -1 = unset (1)
  int   cache_file;         // cachefile.c: asoft-cache-file=0|1|2: clean pages of the dyld shared cache from the system image: 1 = its read-only
                            // data, 2 = text too, -1 = unset (0 = off)
  char  cache_file_table[512];   // asoft-cache-file-table=FILE; "" = <kernel>.cachetab
  int   map_trim;           // task.c: map-trim=SECONDS (0..86400): a task none of whose threads was released for this long has its host
                            // mappings dropped (one whole TLB flush; the kernel fills again what it touches); 0 = off; -1 = unset (60)
  int   thermal_cap_dwell_ms;   // thermal-cap-dwell-ms=MS (0..600000): the thermal step's lower value applies only once the step has stood this long, a raise at once
                            // (thermal.h br_thermal_dwell_cap); 0 = none (today's); -1 = unset (0, until a phone run has compared them)
  bool  selftest;
  int   bridges;            // runtime/bridges devices (network, sound, haptics, Bluetooth, CPU placement): 1, 0, -1 = by mode;
                            // finish makes it 1 in takeover and overlay, 0 in bench. What 1 means is xh_bridge_set_for's
  char  audio_helper[512];  // audio-helper=PATH: the AAudio helper process (bridges/audio); "" = by mode (xh_audio_helper_path)
  char  battery_dir[256];   // battery-dir=DIR: a power_supply tree to read in place of /sys/class/power_supply ("" = by mode: overlay
                            // falls back to <session>/power_supply, the app's copy, when /sys/class/power_supply cannot be read)
  char  port[512];          // port=FILE: this phone's port file (bridges/port.h): its names and numbers for the bridges, and (panel.*) the
                            // lowest-priority source of the guest's mode. "" = none: every site keeps its own built-in value. ASOFT_PORT
  unsigned port_width, port_height, port_hz, port_scale;   // panel.width/height/hz/scale of the port file, read by xh_config_finish; 0 = not given
  bool  wifi_given;         // wifi= was set (the overlay mode turns the default off, and refuses what needs root)
  char  wifi_ssid[33];      // wifi-ssid=NAME: the made-up access point's name for wifi=user; "" = ASoftware
  uint32_t wifi_dns[3];     // wifi-dns=A,B,C: the host nameservers wifi=user's libslirp forwards the guest's DNS to (IPv4 literals, host byte
                            // order, the first is the one used); none given: 8.8.8.8 and 1.1.1.1, the tap path's. The app reads them from ConnectivityManager
  char  clusters[XH_MAX_CPUS + 1]; // "EEPPPPPP": the cluster type of each vCPU, overriding the bridges' plan ("" = the plan, else all P)
  char  bluetooth[16];      // "auto" (the phone's HAL when the bridges are on and it is registered: AIDL first, then HIDL, as
                            // the port's bluetooth.hal allows; else virtual), "virtual" (no controller, transport 10), "aidl" or
                            // "hidl" (the phone's controller through that HAL, transport 1, H4)
                            // or "sim" (a stand-in controller, bridges/bt/hci_sim.c, transport 1: a boot with no phone;
                            // works with the bridges off)
  char  wifi[8];            // "auto" (the phone's wlan0 for iOS's en0 when the bridges are on), "off" (no network
                            // device), "tap" (the old route: a tap and bin/oneios-net.sh's NAT), "sim" (a made-up
                            // radio with two networks, for a boot with no phone; works with the bridges off)
  char  baseband[8];        // "off" (the default for now: no baseband node, launchd loads CommCenter-noncellular), "auto" (the phone's
                            // modem over QRTR behind a QMUX proxy, bridges on), "sim" (a canned endpoint, no modem; works with the
                            // bridges off); anything but "off" puts the /baseband node back in the device tree
  char  baseband_trace[256]; // every QMUX frame hex-dumped to this file (mode 0600); "" = none
  bool  display_fps;        // display-fps=1: one `display: fps:` line a second and <session>/frames.csv (display.c); off by default
  bool  frame_gap_probe;    // frame-gap-probe=1: one `frame-gap:` line every 10 s, where the vCPUs' time between flushes went (frame_path.c); off by default
  bool  frame_line;         // frame-line=1: one `frame:` line every 10 s with the stages of a frame (frame_path.c); off by default
  int   pacing;             // asoft-pacing=0|1|2 (ASOFT_PACING): 0 off (default); 1 a frame that shares a refresh with the one before it, soon after it, is held
                            // one refresh; 2 every such frame and the ones at the latch deadline too (pacing.h, display.c). Needs the helper's vsync times
  int   pacing_lead_us;     // asoft-pacing-lead-us=US: frame named to the helper -> the first panel vsync it can still make (0: 9000)
  int   pacing_margin_us;   // asoft-pacing-margin-us=US: mode 2: closer than this to that deadline moves a frame to the next vsync (0: 1000)
  int   pacing_burst_us;    // asoft-pacing-burst-us=US: mode 1: closer than this to the frame before is a pair (0: 5000)
  int   pacing_depth;       // asoft-pacing-depth=N: the most frames held, 1..3 (0: 1)
  bool  vsync_lock;         // asoft-vsync-lock=0|1 (ASOFT_VSYNC_LOCK): 1 puts the guest's display tick on the panel's vsync (vsynclock.h,
                            // display.c); needs the helper's vsync times and a kernel with the asoft-vsync patch. Off by default
  int   vsync_margin_us;    // asoft-vsync-lock-margin-us=US: the hand-offs' mode this long before the latch deadline (0: 3000)
  int   vsync_latch_us;     // asoft-vsync-lock-latch-us=US: the latch deadline's distance before a present until measured (0: 9100)
  int   vsync_lead_us;      // asoft-vsync-lock-lead-us=US: a fixed tick phase, this long before a vsync time (0: the loop decides)
  int   vsync_stale_ms;     // asoft-vsync-lock-stale-ms=MS: free again this long after the last vsync time (0: 500)
  int   vcpu_nice;          // vcpu-nice=N: the vCPU threads' nice, -20..19; 0 = left as it is (threads.c)
  int   vcpu_uclamp;        // vcpu-uclamp=N: the vCPU threads' uclamp.min, 0..1024; -1 = left as it is (threads.c)
} xh_config;

void xh_config_defaults(xh_config *c);
// Applies "key=value" lines of a file (missing file is fine). Returns -1 on a bad line.
int  xh_config_file(xh_config *c, const char *path);
int  xh_config_set(xh_config *c, const char *key, const char *value);
// Parses argv (and the ONEIOS_* environment). Returns 0, or -1 after printing what is wrong.
int  xh_config_args(xh_config *c, int argc, char **argv);
// Fills what depends on other values (kernel path, the image set's disks). Returns -1 on a problem.
int  xh_config_finish(xh_config *c);
uint64_t xh_parse_size(const char *text, bool *ok);

// Which host bridges (runtime/bridges) a run has, by mode (config.c). takeover (the OneOS session, with root) has all of them. overlay
// (an Android app's sandbox, no root) has the four that need nothing of the phone's /dev, /sys or system settings that an app is
// refused: audio (the AAudio helper, `liboneiosaudio.so` in the app's native library folder), the battery level (the app's
// power_supply copy when /sys is closed), the brightness and the vibration iOS asks for, which are written as files into the session's
// folder for the app (bridges.h br_publish: <session>/brightness, <session>/haptic),
// and with camera-socket=1 the app's cameras (<session>/camera.sock). Everything else stays off, and the log says so:
// the CPU plan and cpufreq window, the Bluetooth HAL, the thermal reads, the host's clock, GPU and charging limits (hostcap) and the
// touch boost, wlan0 or a tap, the baseband (rild), and the touch ICs and backlight of sysfs. bench has none. bridges=0 has
// none in any mode; bridges=1 in bench has the takeover set (a rooted shell test).
typedef struct {
  bool overlay;           // the sandbox set: nothing in it needs root
  bool cpu;               // host topology, the vCPU plan, thread placement, the cpufreq window
  bool bluetooth;         // the phone's controller through its HAL
  bool haptics;           // overlay: <session>/haptic; takeover: the force-feedback device
  bool brightness;        // overlay: <session>/brightness; takeover: the backlight, the touch ICs and the light sensor
  bool battery;
  bool thermal;           // the thermal reads, xnuhost's CPU step, hostcap's writes and the touch boost
  bool wlan;              // wifi=auto (wlan0) and wifi=tap
  bool audio;
  bool camera;
  bool baseband;          // baseband=auto (the modem over QRTR)
} xh_bridge_set;
xh_bridge_set xh_bridge_set_for(const xh_config *c);
// wifi-dns=: one to three IPv4 literals (dotted quads) separated by commas, none 0.0.0.0, no empty part. 0 and the addresses in host byte
// order (the rest of out left 0), or -1 and out as it was.
int xh_parse_dns(const char *list, uint32_t out[3]);
// The names of the bridges that are on (on = true) or off, as a log line lists them. Returns the length written (the text is cut to size).
size_t xh_bridge_set_text(const xh_bridge_set *s, bool on, char *out, size_t size);
// Adds asoft-display-ppi=PPI (the dot pitch the display driver answers) unless PPI is 0 (not stated: args stay as they are) or the
// command line already has one (a given value stays). -1: no room.
int  xh_display_ppi_boot_args(char *args, size_t size, unsigned ppi);
// The AAudio helper's path: audio-helper= if given; else in overlay `liboneiosaudio.so` beside the xnuhost executable (`exe`, what
// /proc/self/exe names; the app's native library folder is the only place an app may execute from); else, with a runtime folder,
// <runtime>/bin/oneios-audio. false: none (the output is empty).
bool xh_audio_helper_path(const xh_config *c, const char *exe, char *out, size_t size);

// ram=auto (docs/booter.md 1): min(percent % of total, total - floor), rounded down to 256 MiB, at most XH_RAM_MAX;
// 0 when that leaves the guest less than 1 GiB. Portable (unit-tested).
#define XH_RAM_AUTO_PERCENT 90
#define XH_RAM_AUTO_FLOOR   (3ull << 29)    // 1.5 GiB
#define XH_RAM_MAX (64ull << 30)            // the RAM window and the kernel's own range share 0x20_0000_0000 .. 0x3c_0000_0000
uint64_t xh_ram_auto(uint64_t total, unsigned percent, uint64_t floor);
// MemTotal and MemAvailable of a /proc/meminfo file, in bytes: 0, or -1 when the file has not both.
int      xh_meminfo(const char *path, uint64_t *total, uint64_t *available);
// One line of a /proc/meminfo file ("Key:  N kB"), in bytes: 0, or -1 when the file has no such line.
int      xh_meminfo_value(const char *path, const char *key, uint64_t *bytes);

// The display's mode plumbing (config.c; docs/booter.md 2.8).
#define XH_PANEL_WIDTH  1440u          // the Galaxy S24 Ultra's panel, where the host's cannot be read
#define XH_PANEL_HEIGHT 3120u
#define XH_PANEL_HZ     120u
typedef struct { unsigned width, height, hz; } xh_panel_mode;
// The panel's native mode among the modes of its connector: the largest, at its highest refresh rate. Not the
// current one: One UI's resolution setting may run the panel at 1080x2340.
bool xh_panel_native(const xh_panel_mode *modes, unsigned count, xh_panel_mode *native);
// Whether a DRM connector of this type (DRM_MODE_CONNECTOR_*) can be the built-in panel.
bool xh_panel_connector(unsigned type);
// The display helper's report on display.sock: { "XHDP", width, height, hz, 0 }. false: not a usable one.
bool xh_panel_report(const void *message, size_t length, xh_panel_mode *panel);
// The guest's mode: width, height and hz where configured (command line, then the image set's xnuhost.conf), else
// the mode of the panel (NULL: not known), else the port file's panel.*, else 1440x3120 at 120 Hz.
xh_panel_mode xh_display_mode(const xh_config *c, const xh_panel_mode *panel);
// The display helper's report of a monitor on display.sock, straight after its panel report: { "XHDE", width, height, hz, 0 }. false: not a usable one.
bool xh_monitor_report(const void *message, size_t length, xh_panel_mode *monitor);
// The second display's frame: display2=off none; display2=WxH that size (hz: the monitor's, else 60); display2=auto (the default) the
// reported monitor's mode, halved while it has more than 2560x1440 pixels (a 4K monitor gets 1920x1080 and the helper scales it) and
// made even; 1920x1080 at 60 Hz without a monitor at the start (the display exists, not connected, until one is plugged in). false: none.
bool xh_display2_choose(const xh_config *c, const xh_panel_mode *monitor, xh_panel_mode *out);
// What is assumed where the panel cannot be read: the port file's panel.* where it gives them, else the fixed numbers above.
xh_panel_mode xh_panel_fallback(const xh_config *c);
bool xh_render_fast(xh_panel_mode *mode, unsigned *scale);
// render=fast on a foldable (product-displays=) needs text fixups of its own (xh_scale_fixups at @2x): true for the builds that have them.
bool xh_render_fast_foldable(const char *build);
// Adds the display driver's two switches to the kernel's command line unless it already has them:
// offline-legacy-unit-scale=SCALE (/chosen display-scale) and sheng-vsync=HZ (the vsync tick and, above 60 Hz,
// the refresh properties). -1: no room.
int  xh_display_boot_args(char *args, size_t size, unsigned scale, unsigned hz);
int  xh_half2d_boot_args(char *args, size_t size);
// asoft-vsync=0x<the vsync page> for the kernel when the vsync lock is on (display.c); -1: no room.
int  xh_display_vsync_boot_args(char *args, size_t size);
// baseband=auto|sim: adds CommCenter and the baseband daemons to the owner-hide-vmm list (made, or extended when it is there). -1: no room.
int  xh_baseband_boot_args(char *args, size_t size, bool on);
// With a camera: cameracaptured is not told of the virtual machine (owner-hide-vmm). -1: no room.
int  xh_camera_boot_args(char *args, size_t size);
// The build as the text fixup lists below are keyed: the build itself, or XH_BUILD_DUO_24C69 for the iPhone Duo's 24C69 (model
// from the identity tree), whose shared cache is not the iPhone 18's of the same build.
#define XH_BUILD_DUO_24C69 "24C69/iPhone19,4"
const char *xh_fixup_build(const char *build, const char *model);
// Appends the text fixups a UI scale needs on this build's dyld shared cache to a NUL-separated list
// (/chosen text-fixups). Returns the list's new length; unknown builds add nothing, nor does a scale of 2 but for the iPhone Duo's.
unsigned xh_display_fixups(const char *build, char *list, unsigned length, unsigned size);   // CADisplay's wait for the render server: 5 s -> 30 s, any answer asked again
unsigned xh_audio_fixups(const char *build, char *list, unsigned length, unsigned size);     // VirtualAudio on the Duo: no webcam recording
unsigned xh_scale_fixups(const char *build, unsigned scale, char *list, unsigned length, unsigned size);
// ---- an iOS 16 userland on the 24A446 kernel (kernel/IOS16.md of asoft-hosted): off for every other build ----
#define XH_IOS16_BUILD "20H392"                      // iOS 16.7.16, iPhone10,3 (iPhone X, D22AP): the one iOS 16 build read so far
#define XH_IOS16_SERIAL "ASOFTIOS16"                 // the made-up serial of its About page
extern const uint8_t xh_ios16_product_id[20];        // /product product-id of the iPhone10,3 (libMobileGestalt's product 36)
bool xh_ios16_build(const char *build);              // true for XH_IOS16_BUILD only
#define XH_IOS7_BUILD "11D257"                       // iOS 7.1.2, iPhone6,1 (iPhone 5s, N51AP), its userland patched for this kernel (tools/ios7 of the app)
bool xh_ios7_build(const char *build);
bool xh_plain_arm64_userland(const char *build);     // the programs of this build are arm64, not arm64e: a CPU without PAC runs them as they are
int xh_ios7_boot_args(const char *build, char *args, size_t size);   // the kernel's switches for iOS 7: how many were added, -1 no room
int xh_ios7_kernel(const char *build, void *image, size_t size);   // the kernel image before it is placed: 1 changed, 0 another build, -1 the place was not found once
int xh_ios16_kernel(const char *build, void *image, size_t size);  // the same for iOS 16: the sandbox's verdicts
bool xh_ios16_serial_ok(const char *serial);
// Adds the boot arguments an iOS 16 userland needs (kernel 0140-0150) that `args` does not name already; `added` gets the names,
// space-separated. -1: no room in `size` bytes, `args` unchanged. `skipped` counts the idle jobs that do not fit the kernel's list.
int  xh_ios16_boot_args(const char *build, char *args, size_t size, char *added, size_t added_size, unsigned *skipped);
// Appends the text fixups of build 20H392 that `list` does not have yet and that fit; the new length (= `length` for another build).
unsigned xh_ios16_fixups(const char *build, char *list, unsigned length, unsigned size);
// Both, on the configuration (boot arguments and text fixups; ios16-fixup=0 leaves the fixups out); 0, or -1 for no room. Another build: nothing changes.
int  xh_ios16_apply(const char *build, xh_config *c, unsigned *fixups_added, char *added, size_t added_size, unsigned *skipped);
unsigned xh_baseband_fixups(const char *build, char *list, unsigned length, unsigned size);   // ABM's "fake boot" path; no provisioning profiles

// The guest's timebase (config.c): Apple's 24 MHz over a host counter of another rate. guest ticks = counter * num / den,
// with the kernel's arithmetic (droidvm-timebase-24mhz.patch, timebase_from_counter); 1/1 = the host's counter as it is.
#define XH_TIMEBASE_APPLE 24000000u
typedef struct { uint32_t num, den; } xh_timebase;
extern xh_timebase g_timebase;                        // set once, before the guest starts
// The scale the kernel takes for droidvm-timebase-hz=guest_hz on a counter of host_hz. false (and 1/1): the same rate, or
// no ratio of two 16-bit numbers (the kernel then leaves the timebase alone too).
bool     xh_timebase_scale(uint64_t host_hz, uint64_t guest_hz, xh_timebase *scale);
static inline uint64_t xh_timebase_ticks(xh_timebase t, uint64_t counter) { return counter / t.den * t.num + counter % t.den * t.num / t.den; }
// Adds timebase-hz=guest_hz, the name macOS's kernel reads it by, unless the line has one. -1: no room.
int      xh_timebase_macos_args(char *args, size_t size, uint64_t guest_hz);
// droidvm-timebase-hz of a command line, 0 = not there.
uint64_t xh_timebase_given(const char *args);
// Adds droidvm-timebase-hz=guest_hz to the kernel's command line unless it has one. -1: no room.
int      xh_boot_utc_args(char *args, size_t size, uint64_t utc, uint64_t counter, uint64_t hz);   // asoft-boot-utc= (iOS 7)
int      xh_timebase_boot_args(char *args, size_t size, uint64_t guest_hz);
// Appends the fixups that make this build's libsystem_kernel scale the counter itself in mach_absolute_time (no trap) to a
// NUL-separated list. Returns the list's new length; unknown builds, 1/1 and a list with no room for all four add nothing.
unsigned xh_timebase_fixups(const char *build, xh_timebase scale, char *list, unsigned length, unsigned size);

// ---- registers of a trapped kernel context (arch) -----------------------------------------------
typedef struct { uint64_t x[31], sp, pc, pstate; } xh_regs;
static inline uint64_t xh_reg_get(const xh_regs *r, unsigned n) { return n == 31 ? 0 : r->x[n]; }
static inline void xh_reg_set(xh_regs *r, unsigned n, uint64_t v) { if (n != 31) r->x[n] = v; }

// ---- instruction decoding (insn.c) --------------------------------------------------------------
typedef struct {
  bool     load;            // load (to rt) or store (from rt)
  unsigned size;            // access bytes: 1, 2, 4, 8
  unsigned rt;              // 31 = zero register
  bool     sign_extend;     // loads
  bool     to64;            // sign-extend to 64 bits (else 32)
  bool     writeback;       // pre/post index: base updated by `offset`
  unsigned rn;              // base register (31 = sp)
  int64_t  offset;          // writeback amount
  bool     pair;            // ldp/stp: second register rt2 at address + size
  unsigned rt2;
} xh_mem_insn;
// Decodes an AArch64 integer load/store. Returns false for anything else (SIMD, exclusive, ...).
bool xh_decode_mem(uint32_t insn, xh_mem_insn *out);

typedef struct {
  bool     read;            // mrs (to rt) or msr (from rt)
  unsigned op0, op1, crn, crm, op2, rt;
} xh_sys_insn;
#define XH_SYSREG(op0, op1, crn, crm, op2) ((op0) << 14 | (op1) << 11 | (crn) << 7 | (crm) << 3 | (op2))
static inline unsigned xh_sys_key(const xh_sys_insn *s) { return XH_SYSREG(s->op0, s->op1, s->crn, s->crm, s->op2); }
// Whether a thread last put on `placed` (vCPU + 1, 0 = never) during `placed_epoch` must be placed again for `vcpu` at `epoch`
// (xh_cpu_place_epoch; kept whole, an 8-bit epoch aliased after 256 changes: upstream 06ce786f).
static inline bool xh_needs_place(uint8_t placed, uint32_t placed_epoch, unsigned vcpu, uint32_t epoch)
{
  return placed != vcpu + 1 || placed_epoch != epoch;
}
// Where a divert puts its xh_frame on the interrupted kernel stack: 16 bytes below sp, 16-byte aligned. The 16 bytes are the
// only red zone the kernels use: no STP/STUR with a negative offset off sp without write-back in the watch k15, iOS 27 (b1ad0cef),
// iOS 16 (a5b1df2e) or macOS kernel collections, but corecrypto's AES key code (_ccaes_arm_decrypt_key+0x18, the same kext in the
// three 24A446 collections) reads `ldp x3, x30, [sp, #-16]` right after `ldp x1, x2, [sp], #0x20`: a frame in those 16 bytes
// would overwrite its x3 and return address. A thread's kernel stack is 16 KiB of which a divert, a preemption in it and a second
// divert have taken 0x340 + 0x380 + 0x340 + 0x390 bytes before the kernel's own code runs; the old 256-byte gap per divert was 512
// of the 16,496 bytes the 2026-12-16/17 stops of the watch needed (112 more than there are). 16 instead gives back 480.
static inline uint64_t xh_divert_frame_at(uint64_t sp, uint64_t frame_size) { return (sp - 16 - frame_size) & ~15ull; }
// How far above the bottom of its kernel stack a divert's frame sits. A thread's kernel stack is 16 KiB at [A + 0x1000, A + 0x5000)
// for A 32 KiB aligned (XNU's guard page, then the stack from the page after it; 2026-12-17 analysis of the watch stops), so the stack
// of an sp is found from sp & ~0x7fff. False when sp is not in that range (another kind of stack: the interrupt or exception one, none
// known): then there is no figure. `room` is 0 when the frame is already below the stack's bottom (what the overflow stop looks for).
static inline bool xh_kstack_room(uint64_t sp, uint64_t frame_at, uint64_t *room)
{
  const uint64_t low = sp & 0x7fff;
  if (low < 0x1000 || low > 0x5000) return false;
  const uint64_t bottom = (sp & ~0x7fffull) + 0x1000;
  *room = frame_at > bottom ? frame_at - bottom : 0;
  return true;
}
// mrs/msr with a register operand. Returns false otherwise.
bool xh_decode_sys(uint32_t insn, xh_sys_insn *out);
// TPIDRRO_EL0 reads rewritten to TPIDR_EL0 reads in [text, text+size). Returns the count.
uint32_t xh_text_fixup(uint32_t *text, uint64_t size);
uint64_t xh_text_fixup_id(bool depac, bool x1);      // of what it rewrites; 0 = the plain fixup (insn.c)
// depac (depac.h): a host without pointer authentication. xh_depac turns it on: the kernel image is rewritten in
// memory at load (xh_depac_macho), the text fixup rewrites every page of iOS code at its first execute mapping
// (xh_text_fixup_depac), and what cannot be rewritten is emulated from SIGILL (sysreg.c for the kernel, the stub for tasks).
extern bool xh_depac, xh_text_fixup_depac;
extern uint64_t xh_text_fixup_headers;
extern bool xh_text_fixup_keep_headers;
uint32_t xh_depac_macho(uint8_t *image, size_t size, uint64_t *traps);
// x1 (x1.h): the arm64e.x1 instructions, independent of depac, through the same three places (image, text fixup, SIGILL).
extern bool xh_x1, xh_text_fixup_x1;
extern int  xh_x1_islands_fd;          // the memfd of the CSSC islands (x1_table.h), -1: none
uint32_t xh_image_rewrite(uint8_t *image, size_t size, bool depac, bool x1, uint64_t *traps);

// ---- guest RAM and the I/O aperture (mem.c) -----------------------------------------------------
typedef struct {
  int      fd;              // memfd of the RAM
  uint8_t *host;            // where the window is mapped in xnuhost (= what the kernel sees)
  uint64_t phys, size;      // size: the whole memfd (the guest's RAM, then asoft-gpu=remote's region)
  uint64_t ram_size;        // the RAM the guest is given (the memfd's first ram_size bytes); = size when there is no region
  uint8_t *io_host;         // PROT_NONE reservation for the board's devices
  uint64_t io_phys, io_size;
  uint64_t kva, kva_size;   // reservation for the kernel's own mappings
} xh_mem;
extern xh_mem g_mem;
// Creates the RAM memfd (before the task factory forks).
int  xh_mem_create(uint64_t size);
// Maps the window at an address congruent to `low21` modulo 2 MiB; that address is also its
// physical address (g_mem.phys == g_mem.host).
int  xh_mem_map(uint64_t low21);
// Reserves the PROT_NONE aperture the board's device windows live in.
int  xh_mem_io(uint64_t phys, uint64_t size);
int  xh_mem_kva(void);
int64_t xh_mem_kernel_map(uint64_t va, uint64_t size, uint32_t prot, uint64_t phys);
int64_t xh_mem_kernel_unmap(uint64_t va, uint64_t size);
void xh_mem_map_limit(void);                       // raises vm.max_map_count when it can
// The kernel's own range under vm.max_map_count (mem.c, "the kernel's range as a TLB with a size").
bool xh_kva_fault(uint64_t addr, int access);                          // SIGSEGV: a page a flush took is mapped again; run the access again
void xh_kva_pin(unsigned cpu, uint64_t addr, uint64_t size);   // mapped and kept until xh_kva_unpin: the signal handler's writes
void xh_kva_unpin(unsigned cpu);
void xh_kva_touch(const void *buffer, uint64_t size);          // a kernel buffer for a system call: mapped now
void xh_kva_describe(uint64_t addr, uint64_t out[4]);   // diagnosis: what the table says of the page of addr (entry, generation, flushing, pins)
bool xh_kva_flushed(uint64_t addr);                // mapped for the kernel, taken by a flush since
uint32_t xh_kva_generation(void);                  // moves at every flush and every slice of one
bool xh_kva_flush(bool full);
void xh_kva_tick(void);                            // the main loop, ten times a second; without root it flushes in slices
void xh_kva_slow_log(bool last);                   // the kernel's mmaps that took long (at most every 60 s from the tick; `last`: at the stop)
// Host pointer for guest physical [pa, pa+len), NULL if not inside RAM.
void *xh_ram(uint64_t pa, uint64_t len);
// ram_discard (discard.c): pages the guest gave back, a hole punched in the RAM memfd. Counted for the log's
// `memory:` line: calls that punched, bytes given back, failures of fallocate, calls refused (unaligned or outside
// the RAM), nanoseconds spent in fallocate.
typedef struct { uint64_t calls, bytes, failed, refused, ns; } xh_discard_stats;
extern xh_discard_stats g_discard;
int64_t xh_ram_discard_fd(int fd, uint64_t fd_base, uint64_t lo, uint64_t len, uint64_t phys, uint64_t size, uint64_t page);
// The bytes of [base, base + size) of a shared mapping of the RAM memfd that are in the host's RAM (mincore: a page the
// host swapped out, to zram on the phone, is not; nor one never touched or given back). `page` is the host's page
// size. A range mincore refuses (not mapped) counts nothing. The `memory:` line's swap figure is the memfd's held
// pages (st_blocks, which counts swapped ones too) less this.
uint64_t xh_ram_resident(const void *base, uint64_t size, uint64_t page);

// A long look at the process's memory (mincore, /proc/self/maps) holds its mmap lock, and whoever mmaps meanwhile waits: a
// vCPU in the kernel's map or unmap, at times under a guest spin lock. So it goes in small pieces with a sleep between them
// (discard.c). A phone may let a thread's sleep run to 40 ms (timer slack in the background): `budget` ns after `from`
// (xh_mono_ns) the sleeps stop.
#define XH_BREATH_NS 10000
uint64_t xh_mono_ns(void);
void xh_breathe(uint64_t from, uint64_t budget);

// What ran while one of the kernel's mmaps took long (mem.c, xh_kva_slow_log): per kind, how many have begun (the high
// half) and how many run now (the low half), so that one load before and one after tell.
enum { XH_BUSY_MAPS, XH_BUSY_MINCORE, XH_BUSY_GIVE, XH_BUSY_KINDS };
extern uint64_t xh_busy[XH_BUSY_KINDS];
static inline void xh_busy_begin(int kind) { __atomic_fetch_add(&xh_busy[kind], (1ull << 32) + 1, __ATOMIC_RELAXED); }
static inline void xh_busy_end(int kind)   { __atomic_fetch_sub(&xh_busy[kind], 1, __ATOMIC_RELAXED); }
// The guest's RAM kept out of the host's swap in a rooted session (ramlock.c; ASOFT_RAM_LOCK=1). Taken when MemAvailable
// covers what the lock brings back from swap, what the guest has not touched yet, how much the rest of xnuhost may still
// grow (page tables to 256 MiB, GPU buffers to 512 MiB, the screen's 64 MiB) and 500 MiB to spare; given up for good
// under 200 MiB.
#define XH_RAM_LOCK_SPARE   (500ull << 20)
#define XH_RAM_LOCK_GIVE_UP (200ull << 20)
#define XH_RAM_LOCK_TABLES  (256ull << 20)
#define XH_RAM_LOCK_GPU     (512ull << 20)
#define XH_RAM_LOCK_SCREEN  (64ull << 20)
bool     xh_ram_lock_wanted(const char *env, const char *mode, unsigned euid);
uint64_t xh_ram_lock_growth(uint64_t page_tables, uint64_t gpu);
uint64_t xh_ram_lock_need(uint64_t swapped, uint64_t untouched, uint64_t growth);
// Locks [base, base + size), a mapping of the memfd `fd` from its start, and brings back the pages that are swapped out; the
// memfd's holes stay holes. 0, -errno of mlock2, or -ECANCELED when go_on said no (asked before each 64 MiB); the caller unlocks.
int  xh_ram_lock_range(int fd, void *base, uint64_t size, uint64_t page, bool (*go_on)(void *), void *opaque);
void xh_ram_unlock_range(void *base, uint64_t size);
void xh_ram_lock_init(const char *meminfo, bool wanted);
void xh_ram_lock_tick(void);             // the main loop
void xh_ram_lock_state(char *out, size_t size, uint64_t locked_kb);   // the main loop: for the "memory:" line

// The pressure bridge (pressure.c): the host's memory state as a balloon target for the guest (ram_target, kernel asoft 0093).
typedef struct { uint64_t low, high, swap, max, step; } xh_pressure_cfg;    // bytes; 0 = unset
void     xh_pressure_defaults(xh_pressure_cfg *c, uint64_t host_total, uint64_t guest_ram);
uint64_t xh_pressure_next(const xh_pressure_cfg *c, uint64_t target, uint64_t available, uint64_t swapped);
bool     xh_pressure_short(const xh_pressure_cfg *c, uint64_t target, uint64_t available, uint64_t swapped);
void     xh_pressure_init(const xh_config *c);
void     xh_pressure_tick(void);         // the main loop
int64_t  xh_pressure_ask(uint64_t guest_held, uint64_t guest_available);
void     xh_pressure_log(void);

// ---- MMIO dispatch (mmio.c) ---------------------------------------------------------------------
typedef struct xh_mmio_region {
  uint64_t base, size;
  const char *name;
  void *opaque;
  uint64_t (*read)(void *opaque, uint64_t offset, unsigned size);
  void (*write)(void *opaque, uint64_t offset, unsigned size, uint64_t value);
} xh_mmio_region;
int      xh_mmio_add(const xh_mmio_region *region);
uint64_t xh_mmio_read(uint64_t pa, unsigned size);
void     xh_mmio_write(uint64_t pa, unsigned size, uint64_t value);
bool     xh_mmio_covers(uint64_t pa);
// Emulates the load/store `insn` at regs->pc against physical address pa; advances pc.
bool     xh_mmio_emulate(xh_regs *regs, uint32_t insn, uint64_t pa);

// ---- interrupt controller: a GICv3 as ArmCpu drives it (gic.c) ----------------------------------
// INTIDs 32..1019. The board's devices use the low ones (32 + n); ArmCpu's software IPIs
// (boot-arg armcpu-spi-ipi=1) are SPIs 1008 + core, pended by a GICD_ISPENDR write.
#define XH_GIC_SPIS 992
#define XH_GIC_IPI_SPI 1008
void     xh_gic_init(unsigned ncpu, uint64_t dist_base, uint64_t redist_base);
void     xh_gic_set_spi(unsigned intid, bool level);          // device line
void     xh_gic_pulse_spi(unsigned intid);                    // an edge: pending until taken (gic.c)
void     xh_gic_set_ppi(unsigned cpu, unsigned intid, bool level);
void     xh_gic_send_sgi(unsigned cpu, unsigned sgi);
uint32_t xh_gic_ack(unsigned cpu);
void     xh_gic_eoi(unsigned cpu, uint32_t intid);
void     xh_gic_enable(unsigned cpu, uint32_t intid, bool enable);
void     xh_gic_dump(void);                                   // SIGQUIT: CPU interfaces, IPI SPIs, pending SPIs
bool     xh_gic_pending(unsigned cpu);
void     xh_gic_lock_stats(uint64_t *takes, uint64_t *waits);   // GIC lock takes, and takes that waited for another thread
// ICC_* system registers. Returns false if the register is not the GIC's.
bool     xh_gic_sysreg(unsigned cpu, const xh_sys_insn *insn, uint64_t *value);
// Set by the machine layer: called with the state of a CPU's interrupt line whenever it may have changed.
extern bool (*xh_gic_notify)(unsigned cpu, bool line);   // under the GIC's lock; true = the CPU's wake is owed
extern void (*xh_gic_wake)(unsigned cpu);                // called after the lock is released, once per CPU owed
unsigned xh_gic_depth(void);                              // host tests only: the calling thread's holds of the GIC's lock
uint64_t xh_gic_owed(void);                               // host tests only: CPUs with a wake owed and not sent
void     xh_gic_map(void);                                    // registers the MMIO frames

// ---- system-register and PSCI emulation (sysreg.c) ----------------------------------------------
typedef struct {
  uint64_t cntv_ctl, cntv_cval;
  uint64_t daif;
  uint64_t shadow[64];      // other EL1 registers the kernel writes and reads back
  unsigned shadow_key[64];
  unsigned nshadow;
} xh_sysreg_state;
typedef struct xh_vcpu xh_vcpu;

// ---- cost of the trap path (perf.c; docs/booter.md 2.6a) ----------------------------------------
// Histograms of durations in nanoseconds: 4 buckets per power of two, up to 2^32 ns.
#define XH_HIST_BUCKETS 128
typedef struct { uint64_t n, sum_ns, max_ns, b[XH_HIST_BUCKETS]; } xh_hist;
enum {
  XP_UP,                    // the stub's handler entered -> the vCPU has the trap (register copy, the hand-off)
  XP_DOWN,                  // the vCPU released the thread -> the thread's handler has seen it (the hand-off back)
  XP_K_SYSCALL, XP_K_FAULT, XP_K_IRQ, XP_K_OTHER,   // the kernel's work after a trap of that kind: from thread_run's
                            // return to this vCPU's next thread_run, the time it idled taken out
  XP_ORDER_MAP, XP_ORDER_UNMAP, XP_ORDER_PROTECT, XP_ORDER_CLONE,   // one order to a task's service thread, there and back
  XP_DRAIN,                 // deferred maps carried out by the released thread itself (task.c, map-defer)
  XP_KICK,                  // the vCPU signalled a running thread (its interrupt line rose) -> it has the thread's trap
  // How late the kernel's timer is, from the deadline it set (timer_set) to: the host timer's signal on the vCPU thread;
  // the end of an idle wait the deadline fell into; the kernel's acknowledge of the timer interrupt (once per deadline).
  XP_T_SIGNAL, XP_T_IDLE, XP_T_ACK, XP_DESTROY,
  XP_COUNT
};
typedef struct {
  xh_hist  h[XP_COUNT];
  uint64_t traps[16];       // by xh_trap kind
  uint64_t host_sleeps, task_sleeps, host_wakes, task_wakes;   // futex waits and wakes the hand-offs made
  uint64_t maps_deferred, maps_ordered;   // task_map calls carried by a release / sent to the service thread
  uint64_t unmaps_deferred, unmaps_ordered;   // task_unmap calls queued (no thread of the task ran) / sent as an order
  uint64_t unmaps_skipped;                // task_unmap calls not delivered: no page of the range was ever mapped in the task (unmap-skip)
  uint64_t ops_joined;                    // task_map/task_unmap calls joined to the queue's last entry (stub_abi.h xs_queue_join)
  uint64_t timer_sets, timer_calls;       // the kernel's timer_set calls; those that reached timer_settime
  uint64_t kicks, kicks_skipped;          // raises of another vCPU's line that signalled or woke it; those it had up already
  uint64_t missed_kicks;                  // thread_run's futex ran its whole step with the line up and no kick sent (should stay 0)
  uint64_t lock_waits, lock_kicks, lock_timeouts, lock_irqs, ticks_lock;   // cpu_wait_kick: sleeps, kicks sent, ends without a kick
                                          // (after the whole 2 ms; for an interrupt), counter ticks slept
  uint64_t ticks_user, ticks_idle;        // counter ticks spent inside thread_run (the iOS thread's turn) and cpu_idle
  // thread_run's bookkeeping between two calls
  uint64_t ret_at, ret_idle;
  uint32_t ret_kind;
} xh_perf;
void     xh_hist_add(xh_hist *h, uint64_t ns);
uint64_t xh_hist_quantile(const xh_hist *h, double q);   // ns (the upper bound of the bucket it falls in)
uint64_t xh_ticks_ns(uint64_t ticks);                   // counter ticks to nanoseconds
xh_perf *xh_perf_self(void);                            // the calling vCPU's, else a shared one
void     xh_perf_init(const xh_config *c);
void     xh_perf_tick(void);                            // main loop: a report every perf-log seconds
void     xh_perf_log(bool since_start);                 // the report now (the stop, SIGQUIT)

// ---- the frame line, on request (frame_path.c; frame-line=1) ------------------------------------
// One `frame:` line every 10 s with the stages of a frame: the render server's CPU, its GPU work, the guest's flush. The hooks
// of the GPU (submission, retirement) are declared in gpu3d.h, which gpu3d_kgsl.c includes. Off: each is one branch.
void     xh_frame_path_start(const xh_config *c);       // main: frame-line=1 turns it on (one line says so)
void     xh_frame_touch(uint64_t scan_us);              // input.c: a touch frame was sent (its scan time, CLOCK_MONOTONIC us)
void     xh_frame_flush(uint64_t began_us);             // virtio_gpu.c: a flush that began at began_us showed a frame
void     xh_frame_flush_at(uint64_t now_us, uint64_t flush_took_us);   // the same with the times given (the tests drive it)
// frame-gap-probe (frame_path.c): where the vCPUs' counter ticks between two flushes went. A mark is a vCPU's last sample.
typedef struct { uint64_t busy, idle, kernel, wait; } xh_gap_part;
typedef struct { uint64_t wall, busy, idle, wait_ns; } xh_gap_mark;
typedef struct { xh_gap_part part[XH_MAX_CPUS]; } xh_gap_sample;
xh_gap_part xh_gap_delta(xh_gap_mark *mark, uint64_t now, uint64_t busy, uint64_t idle, uint64_t wait_ns, uint64_t hz);   // pure but for the mark
void     xh_gap_sample_now(xh_gap_sample *out);         // every started vCPU's deltas since the last sample
void     xh_frame_flush_gap_at(uint64_t now_us, uint64_t flush_took_us, const xh_gap_sample *gap);   // with the sample given (NULL: no probe)
void     xh_frame_path_test_probe(bool on);             // tests: the probe on or off
uint64_t xh_frame_path_test_samples(void);              // tests: how many samples were taken
bool     xh_frame_path_test_take_gap(uint64_t now_us, char *gap, size_t gn);   // tests: the period's frame-gap line if 10 s are up
void     xh_frame_path_test_reset(bool on);             // tests: empty the state, switch on or off
bool     xh_frame_path_test_take(uint64_t now_us, char *line, size_t n);   // tests: the period's line if 10 s are up
uint64_t xh_frame_path_test_events(void);               // tests: 0 while nothing was recorded

// Emulates the undefined instruction `insn` trapped in kernel context. Returns false if it is not
// one the host emulates. Advances regs->pc itself.
bool xh_sysreg_emulate(xh_vcpu *vcpu, xh_regs *regs, uint32_t insn);

// ---- vCPUs (cpu.c, arch) ------------------------------------------------------------------------
struct xh_vcpu {
  struct xh_cpu cpu;        // first: the ABI block
  pthread_t thread;
  int       tid;
  bool      started;
  uint64_t  entry, arg0, arg1, arg2;
  uint8_t  *boot_stack, *host_stack, *sig_stack;
  void     *timer;          // timer_t
  bool      timer_armed;
  uint64_t  timer_deadline;
  bool      timer_acked;                // this deadline's interrupt was acknowledged (perf: XP_T_ACK counts it once)
  // Where the vCPU was when this deadline's signal came (a late acknowledge's log line): state bit 0 in a host call,
  // bit 1 interrupts masked, bit 2 the signal came (0: the deadline passed inside an idle wait or a call that blocks it).
  uint32_t  sig_state;
  uint64_t  sig_at, sig_pc, sig_lr[4];
  uint32_t  idle;           // 1 while in cpu_idle
  uint32_t  kick_wait;      // 1 while in cpu_wait_kick (a kernel lock's wait)
  uint32_t  kick;           // the word that wait sleeps on: 1 = kicked, or its interrupt line went up
  // The iOS thread this vCPU released and waits for (task.c thread_run), for its own signal handler (xh_run_kick): armed before the
  // loop's first look at the line, disarmed at every exit of the loop. Only this vCPU's thread touches it (the handler runs on it).
  struct {
    volatile int      pid;          // the iOS thread's process
    volatile uint32_t tid;          // its thread id; 0: not known (no kick is sent, and none is counted as sent)
    volatile uint32_t armed;        // 1 while the vCPU waits in thread_run's loop
    volatile uint32_t kicked;       // the one kick of this release was sent (exchange: the handler and the loop race for it)
    volatile uint64_t kicked_at;    // the counter when it was sent
    // A kick the thread has not answered in a second is sent again (thread_run's loop); the handle is for the stall report.
    volatile uint64_t rekick_at;
    volatile uint32_t rekicks;
    volatile uint32_t handle;       // the thread_run's thread handle (its trap page's slot)
  } run;
  xh_sysreg_state sys;
  uint64_t  stat_irqs, stat_mmio, stat_sysreg, stat_traps;
  uint64_t  kstack_n, kstack_other, kstack_min, kstack_pc, kstack_kind;   // diverts on a thread kernel stack / on another sp; the lowest room seen, where, and the frame kind then (cpu.c divert; read by main)
  uint64_t  stat_acks, acks_mark;     // interrupts acknowledged; the count when the last interrupt upcall began
  uint64_t  stat_reraised, stat_timer, stat_sgi;   // frame_resume re-raises; INTID 27 and SGIs acknowledged
  xh_perf   perf;
};
extern xh_vcpu g_vcpu[XH_MAX_CPUS];
extern unsigned g_ncpu;
extern struct xh_upcalls g_upcalls;
extern bool g_upcalls_set;

int      xh_cpu_init(unsigned ncpu);

// ---- a vCPU that takes no interrupt while its line is up (cpu.c xh_cpu_stall_tick) ------------------------------------
// A Galaxy S22 Ultra's iOS panicked with "Debugger synch pending on cpu 2" (2026-12-14): a vCPU had not taken an interrupt for
// 56 s and nothing in the log said where it sat.
#define XH_STALL_AFTER_S 3
#define XH_STALL_AGAIN_S 30
typedef struct { uint64_t mark, since, told; } xh_stall;
// One look at a vCPU. `up`: it is started, not idle, and its line is up. `mark` grows with every trap and interrupt it takes.
// Returns 1 when the stall is to be reported (after XH_STALL_AFTER_S, then every XH_STALL_AGAIN_S), 2 when a reported one
// is over, else 0.
static inline int xh_stall_step(xh_stall *s, bool up, uint64_t mark, uint64_t now, uint64_t hz)
{
  if (!up || !s->since || mark != s->mark) {
    const int over = s->told ? 2 : 0;
    s->mark = mark;
    s->since = up ? now : 0;
    s->told = 0;
    return over;
  }
  if (now - s->since < XH_STALL_AFTER_S * hz || (s->told && now - s->told < XH_STALL_AGAIN_S * hz)) return 0;
  s->told = now;
  return 1;
}
void     xh_cpu_stall_tick(void);                     // the main loop's
void     xh_task_stall_report(const xh_vcpu *v);      // task.c: what the vCPU's thread and the iOS thread it waits for are doing
// Starts vCPU `index` at `entry` (x0..x2 = args). entry 0: upcalls->cpu_entry(cpu, a0).
int      xh_cpu_start(unsigned index, uint64_t entry, uint64_t a0, uint64_t a1, uint64_t a2);
bool     xh_cpu_line(unsigned index, bool line);     // the interrupt line of a CPU (the GIC's notify hook): true = a wake is owed
void     xh_cpu_wake(unsigned index);                // the wake xh_cpu_line owed (the GIC's wake hook), outside the GIC's lock
void     xh_cpu_timer_set(xh_vcpu *v, uint64_t deadline);
// The kick of the iOS thread this vCPU released, once per release (task.c; async-signal-safe): from thread_run's loop and from the vCPU's
// own SIG_KICK / SIG_TIMER handler. True if this call sent it.
bool     xh_run_kick(xh_vcpu *v);
void     xh_cpu_test_kick_self(xh_vcpu *v);          // the test hook (task.c, XNUHOST_TEST_RUN_WINDOW): raise the line, land a SIG_KICK on this thread
void     xh_cpu_idle(xh_vcpu *v);
void     xh_cpu_wait_kick(xh_vcpu *v);     // a kernel lock's wait: until xh_cpu_kick, the interrupt line, or 2 ms
void     xh_cpu_kick(unsigned index);
void     xh_lock_wait_tick(int ab_seconds);   // main loop: lock-wait-ab
extern bool xh_setway_skip;         // sysreg.c: config.setway_skip (the idle set/way flush, docs/booter.md 2.5)
bool     xh_cpu_timer_due(unsigned index);            // the level of a CPU's timer line (INTID 27)
void     xh_cpu_frame_resume(xh_vcpu *v, const struct xh_frame *frame);
uint64_t xh_counter(void);                            // CNTVCT_EL0 (host builds: a monotonic clock)
uint64_t xh_counter_hz(void);
void     xh_cpu_host_thread_faults(void);             // in a thread that starts with every signal blocked: its fault signals opened, logged
xh_vcpu *xh_cpu_self(void);                           // the calling vCPU, NULL on other threads
// Set before the vCPUs start: puts a Linux thread (0 = the caller) on the host CPUs of a vCPU. Called
// by each vCPU thread for itself and for the iOS thread a vCPU runs, when that vCPU changes.
extern void (*xh_cpu_place)(int tid, unsigned vcpu);

// ---- machine stop (main.c) ----------------------------------------------------------------------
void xh_stop(uint32_t reason, uint32_t code, const char *why);     // any thread; returns
bool xh_stopping(void);
void xh_guest_ready(void);

// ---- host-call vector (hostcalls.c, arch thunks) ------------------------------------------------
extern struct xh_info g_info;
const struct xh_vector *xh_vector(void);

// ---- devices ------------------------------------------------------------------------------------
// PL011 console (uart.c)
void xh_uart_init(uint64_t base);

// Disks (blk.c)
typedef struct xh_blk xh_blk;
xh_blk  *xh_blk_open(const xh_disk_config *config, const char **error);
int      xh_blk_make_container(xh_blk *b, const char *path, const char **error);   // 1 = written, 0 = the store has one, -1 = error
uint64_t xh_blk_bytes(const xh_blk *b);
int      xh_blk_fd(const xh_blk *b);
bool     xh_blk_writable(const xh_blk *b);
int      xh_blk_read(xh_blk *b, uint64_t offset, void *buffer, uint64_t length);
int      xh_blk_write(xh_blk *b, uint64_t offset, const void *buffer, uint64_t length);
// A read that does not wait for the disk: 0 = all of it was in the page cache (and its chunks are checked already),
// 1 = it would wait, or anything else went wrong: xh_blk_read says which. Never without xh_blk_nowait().
int      xh_blk_read_nowait(xh_blk *b, uint64_t offset, void *buffer, uint64_t length);
bool     xh_blk_nowait(xh_blk *b);        // whether this host takes preadv2(RWF_NOWAIT) on this file; asked once, at setup
extern long (*xh_blk_preadv2)(int fd, void *buffer, uint64_t length, uint64_t offset, int flags);   // test hook
int      xh_blk_flush(xh_blk *b);
int      xh_blk_discard(xh_blk *b, uint64_t offset, uint64_t length);   // the range's whole 4096-byte blocks become a hole
uint64_t xh_blk_discarded(const xh_blk *b);                             // bytes of the ranges the guest freed (whole blocks)
uint64_t xh_blk_freed(const xh_blk *b);                                 // bytes of them the file held, which the host got back
void     xh_blk_report(const xh_blk *b);                                // the two, as one log line (nothing without a discard)
void     xh_blk_close(xh_blk *b);

// virtio-mmio transport, version 2, split queues (virtio.c)
#define XH_VIRTIO_QUEUES 4
// The largest queue a driver may ask for. 1024 as crosvm offers: Droid-VM's virtio-gpu driver needs 512 for its
// control queue (two descriptors for each of 256 slots) and refused the device at 256.
#define XH_VIRTIO_QSIZE  1024
typedef struct xh_virtio xh_virtio;
typedef struct { uint8_t *data; uint32_t length; bool writable; } xh_viov;
typedef struct {
  uint32_t device_id;
  uint64_t features;                    // device features besides VERSION_1
  unsigned nqueues;
  // A buffer chain arrived on `queue`: iov[0..n). Returns the bytes written into writable parts;
  // the transport puts the chain on the used ring and raises the interrupt.
  // Returning -1 keeps the chain (the device completes it later with xh_virtio_push).
  int64_t (*handle)(xh_virtio *dev, unsigned queue, uint16_t head, xh_viov *iov, unsigned n);
  uint32_t (*config_read)(xh_virtio *dev, uint32_t offset, unsigned size);
  void (*config_write)(xh_virtio *dev, uint32_t offset, unsigned size, uint32_t value);
  void (*reset)(xh_virtio *dev);
  // A driver that took one of these features gets no interrupt for a chain completed inside its own kick (it looks at
  // the used ring on return): only for what a device's thread completes later.
  uint64_t quiet;
  // Queues (bit per index) the transport does not pop on a kick: the device takes their buffers
  // itself with xh_virtio_pop when it has data (device-to-driver queues). kick() says buffers came.
  uint32_t manual;
  void (*kick)(xh_virtio *dev, unsigned queue);
} xh_virtio_ops;
xh_virtio *xh_virtio_create(uint64_t base, unsigned spi, const xh_virtio_ops *ops, void *opaque, const char *name);
void      *xh_virtio_opaque(xh_virtio *dev);
// The device's lock (recursive): what a device's own threads take around its state, so that it
// nests the same way in them as in the vCPU that handles a register access.
void       xh_virtio_lock(xh_virtio *dev);
void       xh_virtio_unlock(xh_virtio *dev);
// Takes the next available chain of `queue` without the guest's kick (device-initiated data, as
// input events). Returns the count of parts, 0 if the guest has posted none.
unsigned   xh_virtio_pop(xh_virtio *dev, unsigned queue, uint16_t *head, xh_viov *iov, unsigned max);
void       xh_virtio_push(xh_virtio *dev, unsigned queue, uint16_t head, uint32_t written);
// Changes at every reset of the queue (or of the device). A chain kept past its handler (-1) is completed only when
// the value is still the one its handler saw, both under xh_virtio_lock: otherwise its memory is no longer the device's.
uint32_t   xh_virtio_generation(xh_virtio *dev, unsigned queue);
uint64_t   xh_virtio_accepted(xh_virtio *dev);     // the feature bits the guest's driver took
void       xh_virtio_config_changed(xh_virtio *dev);
// Whether the guest's driver has set DRIVER_OK: the device's queues are in use.
bool       xh_virtio_ready(xh_virtio *dev);
// Test hook: guest memory translation (default xh_ram).
extern void *(*xh_virtio_translate)(uint64_t pa, uint64_t len);
uint64_t   xh_virtio_mmio_read(xh_virtio *dev, uint64_t offset, unsigned size);
void       xh_virtio_mmio_write(xh_virtio *dev, uint64_t offset, unsigned size, uint64_t value);

xh_virtio *xh_virtio_blk_create(uint64_t base, unsigned spi, xh_blk *disk);
// The engine stops: waits for the flushes under way and ends the flush threads. A later flush runs in its doorbell.
void       xh_virtio_blk_stop(void);
extern uint64_t xh_blk_write_behind;     // bytes a disk answers ahead of its pwrite (the tests make it small)
xh_virtio *xh_virtio_input_create(uint64_t base, unsigned spi);
// A keyboard (keyboard=1): name "OneiOS keyboard", every key code 1..255, no axes. The guest's transport takes a device
// with KEY_A and KEY_ENTER for a keyboard and makes HID boot reports of its keys.
xh_virtio *xh_virtio_input_create_keyboard(uint64_t base, unsigned spi);
// A pointer (mouse=1): name "OneiOS mouse", ABS_RX and ABS_RY 0..XH_MOUSE_RANGE (not ABS_X/Y: a transport without the
// pointer sink then leaves it alone), BTN_LEFT, BTN_RIGHT, BTN_MIDDLE and REL_WHEEL. `driven` is called once, when the
// guest first posts event buffers (its driver took the device); it is called with the device's lock held.
#define XH_MOUSE_RANGE 32767
xh_virtio *xh_virtio_input_create_mouse(uint64_t base, unsigned spi, void (*driven)(void));
xh_virtio *xh_virtio_gpu_create(uint64_t base, unsigned spi, unsigned width, unsigned height);
// The folder watched for a frame-timeline request (frames-trace; the result in frames-trace.txt): the session's.
void       xh_virtio_gpu_trace_folder(const char *folder);

// Display (display.c): the scanout the guest draws.
typedef struct {
  unsigned width, height, stride;       // pixels, pixels, bytes; XRGB8888 (BGRA in memory)
  uint8_t *pixels;                      // xnuhost's shadow of the visible frame
  unsigned slot;                        // 0; a buffer of the helper's (xh_display_ring_take): its index + 1
  bool rgbx;                            // the helper's buffer holds R,G,B,X bytes (its XHDB said XH_BUFFER_RGBX), not B,G,R,X
} xh_display;
// In the index word of the helper's XHDB: the buffer is R,G,B,A in memory (AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM), not B,G,R,A.
// Android 16's first release (Skia's AHardwareBufferUtils of android16-release) gives a B,G,R,A buffer the colour type
// kBGRA_8888, which a GLES RenderEngine cannot wrap: surfaceflinger aborts when it composes such a layer on the GPU (#979).
#define XH_BUFFER_RGBX (1u << 16)
// n pixels B,G,R,X -> R,G,B,X (and back: the same swap). to and from may be the same.
static inline void xh_swap_rb(uint8_t *to, const uint8_t *from, size_t n)
{
  for (size_t i = 0; i < n; i++) {
    uint32_t v;
    memcpy(&v, from + i * 4, 4);
    v = (v & 0xff00ff00u) | (v >> 16 & 0xffu) | (v & 0xffu) << 16;
    memcpy(to + i * 4, &v, 4);
  }
}
int   xh_display_init(xh_config *c, unsigned *width, unsigned *height, unsigned *hz);   // render=fast sets c->scale
xh_display *xh_display_get(void);
// The rectangle changed (already copied into pixels).
void  xh_display_flush(unsigned x, unsigned y, unsigned w, unsigned h);
// The display helper's own buffers (display.c, "the helper's buffers"): when the helper shows Android buffers itself, a
// whole frame is written straight into one of them. take: 0 when the helper has none (pixels is the frame shown), -1 when
// none came back within timeout_ms (the frame is not shown), 1: *out is a free buffer of the display's size, to be
// written whole and passed to xh_display_ring_show (shown false: given back unshown).
int   xh_display_ring_take(xh_display *out, int timeout_ms);
// fn runs (on the helper socket's thread, with the ring's lock held: it may only signal) when a buffer comes back after a take found none.
void  xh_display_on_ring_free(void (*fn)(void *), void *ctx);
// The second display (display.c "the second display", served on <session>/display2.sock in the hello and flush messages of display.sock):
// its mode and frame while it exists (false / NULL: the guest has one scanout), the changed rectangle (already copied into pixels).
bool  xh_display2_mode(unsigned *width, unsigned *height, unsigned *hz);
// Whether a monitor is connected to the second display now (the helper's reports on display2.sock; display2=WxH: always), and the
// one function told when that changes (virtio_gpu.c: the guest's display event), called on the helper's reader thread.
bool  xh_display2_connected(void);
void  xh_display2_on_change(void (*changed)(void *arg), void *arg);
xh_display *xh_display2_get(void);
void  xh_display2_flush(unsigned x, unsigned y, unsigned w, unsigned h);
void  xh_display_ring_show(const xh_display *taken, bool shown);
// The statistics of the `display: fps:` line over n frame intervals (us): min, mean, p99 and max; dt is sorted in place.
typedef struct { uint64_t min, mean, p99, max; } xh_fps_stat;
void  xh_fps_stats(uint64_t *dt, unsigned n, xh_fps_stat *out);
void  xh_display_close(void);

// A foldable's two panels and its hinge (fold.c; product-displays=both). Panel 0 is the cover (scanout 0), 1 the inner one (scanout 1).
#define XH_INNER_WIDTH  2007
#define XH_INNER_HEIGHT 2853
void xh_display_inner_size(unsigned *width, unsigned *height);   // what the guest draws on it: the above, or two thirds with render=fast; after xh_display_init
#define XH_FOLD_OPEN 18000              // flat open, in hundredths of a degree; 0 is closed
typedef struct {
  int32_t angle;                        // hundredths of a degree
  int power[2];                         // the guest's last word on each panel's power: 1 on, 0 off, -1 none yet
  bool picture[2];                      // the panel has shown a frame
  unsigned lit;                         // the panel chosen last
} xh_fold_state;
unsigned xh_fold_choose(const xh_fold_state *s);
void     xh_fold_start(int start_degrees);           // once, before the display, the devices and their threads
bool     xh_fold_on(void);                            // false: every guest that is no foldable; the rest then does nothing
unsigned xh_fold_lit(void);
// Told of every change of the lit panel, in the order they were added, one change at a time; fn may not call into fold.c but for xh_fold_lit.
void     xh_fold_on_change(void (*fn)(void *arg, unsigned panel), void *arg);
void     xh_fold_hinge(xh_virtio *dev);               // the input device that carries the angle to the guest
void     xh_fold_angle(int32_t centidegrees);
void     xh_fold_power(unsigned panel, bool on);
void     xh_fold_drawn(unsigned panel);
bool     xh_fold_any_power(void);
bool     xh_fold_powered(unsigned panel);             // the guest's last word; not told yet counts as on once the panel has drawn
void     xh_fold_tick(void);                          // once a second: the angle again for a guest that has not taken it

// Both panels at once for the app's picture of the fold (foldview.c, <session>/fold.sock). take: a free buffer of the client's for a whole
// frame of @panel, false when none is wanted or free; every taken one goes back through give (written false: nothing is shown).
int      xh_foldview_start(const char *session, unsigned width, unsigned height, unsigned inner_width, unsigned inner_height);
bool     xh_foldview_wanted(void);
bool     xh_foldview_take(unsigned panel, xh_display *out);
void     xh_foldview_give(unsigned panel, const xh_display *taken, bool written);
void     xh_foldview_power(unsigned panel, bool on);
void     xh_foldview_on_redraw(void (*fn)(void *arg), void *arg);     // each panel's newest frame is asked for again; fn may only signal

// Input (input.c): /dev/input/event* into the virtio-input device.
int   xh_input_start(xh_virtio *dev, unsigned width, unsigned height);
// A phone with more than one touchscreen (a folding phone: the inner panel's and the cover's): the index of the one
// whose coordinate ranges have the screen's shape, the picture turned or not. x_span/y_span: each candidate's
// ABS_MT_POSITION range (maximum - minimum + 1). -1 with fewer than two candidates or an unknown screen: the caller
// then takes the first, as it always did.
int   xh_input_touch_choice(const unsigned *x_span, const unsigned *y_span, unsigned count, unsigned width, unsigned height);
void  xh_input_stop(void);
// The display showed a guest frame (display.c): the end of input.c's touch-to-frame measurement.
void  xh_input_frame_shown(void);
// One reader's filter, the part of input.c the host tests run. An event as read, its time on CLOCK_MONOTONIC.
#define XH_INPUT_SLOTS 16
typedef struct { int64_t time_ns; uint16_t type, code; int32_t value; } xh_input_ev;
// A device's state as its ioctls give it: per slot the tracking id (-1 none) and position; the current slot; the side
// keys held (bit 0 volume down, 1 volume up, 2 power).
typedef struct { int32_t id[XH_INPUT_SLOTS], x[XH_INPUT_SLOTS], y[XH_INPUT_SLOTS]; unsigned slot, keys; } xh_input_state;
// What one gesture (first finger down to last finger up) looked like: logged when it ends.
typedef struct {
  unsigned frames, began, held;                   // touch frames; contacts begun; frames the guest had no buffers for
  bool     still;                                 // the guest showed no frame for 100 ms before the touch-down
  int64_t  first_scan_ns, last_scan_ns, gap_min_ns, gap_max_ns, read_sum_ns, read_min_ns, read_max_ns;
} xh_input_timing;
// The panel as a trackpad (asoft_trackpad.c, asoft-trackpad=): its socket record (EV_MSC, this code, value 0 direct touch, 1 trackpad).
#define XH_MSC_TRACKPAD 0x40
typedef struct xh_input_source {
  xh_virtio *dev;
  char       name[24];
  bool       touch, dropping;                     // dropping: after SYN_DROPPED, until the next SYN_REPORT
  int        fd;
  int      (*read_state)(struct xh_input_source *s, xh_input_state *state);   // 0 when read
  unsigned   slot, sent_keys, began, frame_began, drops;
  bool       wake;                                // this device's KEY_WAKEUP (the touch IC's double tap) is taken: xh_input_wake_gesture
  int64_t    wake_ns;                             // the last double tap that became a side-key press, 0 = none
  unsigned   wakes;
  int32_t    sent_id[XH_INPUT_SLOTS];             // the tracking id the guest was last sent per slot
  xh_input_timing timing;
  unsigned   rotation;                            // rotate= / 90 (0 = as the panel reports); a touchscreen's only
  int32_t    x_min, x_max, y_min, y_max;          // the panel's position ranges, for the turn
  bool       keyboard;     // its other keys are a keyboard's (an evdev keyboard, the app's socket): set after the init
  uint32_t   kbd_down[8];  // keyboard keys sent down (bits by code), for xh_input_keys_up
  bool       mouse;        // its pointer events (ABS_X/Y or REL_X/Y, the buttons, REL_WHEEL) are the mouse device's
  unsigned   frame_width, frame_height;   // the guest frame its pointer positions are in (0: already 0..XH_MOUSE_RANGE)
  int32_t    pointer_x, pointer_y, pointer_wheel;   // the cursor, in the frame's pixels; wheel steps not yet sent
  int32_t    pointer_dx, pointer_dy;      // motion not yet sent, unclamped (xh_input_mouse_relative)
  uint8_t    pointer_buttons, pointer_sent;         // buttons held (1 left, 2 right, 4 middle), and as last sent
  bool       pointer_pending;
  bool       frame_kbd, frame_dev;   // the frame being read holds keyboard keys / something for the device `dev`
  // The trackpad (xh_input_source_pad): the contacts as the device has them, turned (xh_input_turn), whatever goes to the guest.
  bool       pad, control;          // pad: these touches can be a trackpad's; control: XH_MSC_TRACKPAD is taken from this source
  bool       tp_frame, tp_shift;    // the frame holds touches the trackpad took; Shift held for a horizontal scroll
  uint8_t    gesture;               // the touch gesture in progress: 0 none, 1 direct (to `dev`), 2 trackpad
  uint8_t    tp_buttons;            // the mouse buttons the trackpad holds
  unsigned   tp_slot, guest_slot;   // the device's current slot; the one `dev` was last told
  int32_t    tp_id[XH_INPUT_SLOTS], tp_x[XH_INPUT_SLOTS], tp_y[XH_INPUT_SLOTS];
  int32_t    pad_x0, pad_x1, pad_y0, pad_y1;   // the turned axes' ranges
  unsigned   pad_w, pad_h;          // the guest frame they span
  xh_trackpad tp;
  // The keyboard on the screen (xh_osk_on): it takes its fingers out of a pad source's touches, direct or trackpad.
  bool       osk_frame;             // this frame holds touches for its filter
  uint32_t   osk_mask;              // the slots that are the keyboard's
  bool       saw_major, saw_pressure;       // the device reports them
  int32_t    tp_major[XH_INPUT_SLOTS], tp_pressure[XH_INPUT_SLOTS];
  int32_t    sent_x[XH_INPUT_SLOTS], sent_y[XH_INPUT_SLOTS], sent_major[XH_INPUT_SLOTS], sent_pressure[XH_INPUT_SLOTS];   // as `dev` was told
  struct { int64_t first_ns, last_ns; unsigned frames, left, right, held; long dx, dy, wheel; } tp_log;    // the gesture under way, for its line
} xh_input_source;
// The keyboard on the screen (asoft_osk_session.c): one for the session, fed by whichever pad source has fingers down.
void     xh_osk_start(unsigned frame_w, unsigned frame_h, bool has_mode, char style, int speed);
int      xh_osk_bind(const char *session);                   // the socket alone, before the display's hello
int      xh_osk_listen(const char *session);                 // <session>/osk.sock, for the display helper
void     xh_osk_stop(void);
void     xh_osk_helper(bool there);                          // the link's: a helper draws it (else it takes no touch)
bool     xh_osk_on(void);
uint32_t xh_osk_touch(const void *source, const xh_osk_contact *c, unsigned n, int64_t time_ns);   // its slots, a bit each
void     xh_osk_click(void);                                 // the guest was clicked: latched modifiers go
void     xh_osk_release(const void *source);                 // the source went away: everything held is let go
bool     xh_osk_holds(uint16_t code);
void     xh_osk_changed(void);                               // the helper's picture is old
size_t   xh_osk_state(char *out, size_t size);               // what the helper draws (xh_osk_describe)
// Whether the next touch gesture is the trackpad's (a gesture under way stays what it began as), its speed (asoft-trackpad-speed, percent).
void  xh_input_set_trackpad(bool on);
bool  xh_input_trackpad(void);
extern bool xh_input_trackpad_switchable;     // asoft-trackpad= is set: a client may switch between the two (XH_MSC_TRACKPAD)
void  xh_input_set_trackpad_speed(int percent);
// A touch source's raw axis ranges and the guest frame they map to (after xh_input_source_turned, for a turned one): it can then be
// the trackpad's. Without the mouse device in relative mode (xh_input_mouse_relative) its touches stay touches.
void  xh_input_source_pad(xh_input_source *s, int32_t x_min, int32_t x_max, int32_t y_min, int32_t y_max, unsigned frame_w, unsigned frame_h);
// A trackpad gesture of `s` is let go (its client went away): releases what it holds.
void  xh_input_trackpad_cancel(xh_input_source *s);
// rotate=: the touchscreen's positions turned with the picture (input.c). set_rotation is main.c's, before xh_input_start;
// source_turned and turn are the parts the host tests run.
void  xh_input_set_rotation(unsigned rotation);
void  xh_input_source_turned(xh_input_source *s, unsigned rotation, int32_t x_min, int32_t x_max, int32_t y_min, int32_t y_max);
void  xh_input_turn(const xh_input_source *s, uint16_t *code, int32_t *value);
extern void (*xh_input_power_key)(void);
#define XH_INPUT_WAKE_GAP_NS 800000000            // a double tap within this of the last one that woke the guest is dropped
extern bool (*xh_input_wake_gesture)(void);      // true: the panel is dark, a double tap is to wake the guest; NULL: never
extern const char *xh_input_wake_name;           // set before xh_input_start: the touchscreen whose double tap is taken; NULL or "": none
// The keyboard device (keyboard=1), NULL without one: input.c's filter sends it the keys (codes 1..255 other than the
// side keys and Home) of a source marked `keyboard`, each press and release a report of its own; a held key's repeats
// (value 2) are not sent (the guest repeats by itself). The phone's own devices keep their other keys to themselves.
extern xh_virtio *xh_input_keyboard;
// Releases the keyboard keys and pointer buttons `s` left down (its client went away): 0 when none was.
unsigned xh_input_keys_up(xh_input_source *s);
// The pointer device (mouse=1), NULL without one.
extern xh_virtio *xh_input_mouse;
// The guest has a second display: the cursor can no longer be kept here, in the panel's frame. The pointer device then also says
// REL_X and REL_Y (set before the guest reads the device's configuration), and each report carries the motion since the last one, not
// stopped at the frame's edges, beside the absolute position (a guest without relative support keeps reading that one).
extern bool xh_input_mouse_relative;
void xh_virtio_input_mouse_set_relative(xh_virtio *dev);
// A source that is a pointer, in a frame of width x height: the cursor starts in the middle.
void xh_input_source_pointer(xh_input_source *s, unsigned width, unsigned height);
extern void (*xh_input_touch_frame)(void);       // each touch frame of a gesture, the lift's too (the touch boost); NULL: none
void  xh_input_source_init(xh_input_source *s, xh_virtio *dev, const char *name, bool touch);
// Events read at now_ns (CLOCK_MONOTONIC) = now_counter (the guest's mach_absolute_time, hz ticks a second: CNTVCT through
// g_timebase), to the guest.
void  xh_input_feed(xh_input_source *s, const xh_input_ev *ev, unsigned n, int64_t now_ns, uint64_t now_counter, uint64_t hz);
// virtio-input side
void  xh_virtio_input_event(xh_virtio *dev, uint16_t type, uint16_t code, int32_t value);
void  xh_virtio_input_set_abs(xh_virtio *dev, unsigned axis, int32_t min, int32_t max, int32_t res);
unsigned xh_virtio_input_backlog(xh_virtio *dev);   // events still waiting for the guest's buffers
// A head pose (input-socket=1, message "XHP1"): the quaternion w, x, y, z in 16.16 as four EV_KEY events of the codes
// XH_POSE_CODE..XH_POSE_CODE+3, with no EV_MSC and no SYN_REPORT (no touch frame), handed to the guest at once. false: dropped,
// more than XH_POSE_BACKLOG_MAX events are already waiting (touches come first).
#define XH_POSE_CODE 0x2e0
// visionOS's Digital Crown turned: one EV_KEY whose value is the signed count of steps (positive: more immersion), from the
// app's socket through input.c's filter to the guest, whose kernel makes the crown's HID wheel of it (OneiOSCrown.inc). A
// relative value, not a key state: nothing is held, repeated or released. A kernel without that code ignores it.
#define XH_CROWN_CODE 0x2e7
#define XH_POSE_BACKLOG_MAX 64
bool  xh_virtio_input_pose(xh_virtio *dev, const int32_t q[4]);
// The same with the head's position (message "XHP2"): v is the quaternion w, x, y, z and the position x, y, z in 1/65536 metre.
// Seven EV_KEY events: the position first, XH_POSITION_CODE..+2, then the quaternion's four as above, so that a pose still ends
// with XH_POSE_CODE+3 (a guest kernel that knows only the four ignores the three). Same drain, same limit.
#define XH_POSITION_CODE 0x2e4
bool  xh_virtio_input_pose6(xh_virtio *dev, const int32_t v[7]);
// Input script (input_script.c): touches and key presses from a text file (input-script=FILE), for a host with no
// touchscreen and for repeatable checks. The file's format is at the top of input_script.c.
typedef enum { XH_STEP_ABS, XH_STEP_READY, XH_STEP_WAIT, XH_STEP_EVENT, XH_STEP_REPEAT } xh_input_step_kind;
typedef struct { xh_input_step_kind kind; uint16_t type, code; int32_t value, min, max; } xh_input_step;
// The file's text as steps (malloc'ed); -1 and the line's number for a line that is not understood.
int   xh_input_script_parse(const char *text, xh_input_step **steps, unsigned *count, unsigned *bad_line);
int   xh_input_script_start(xh_virtio *dev, const char *path);   // 0: running, or no path; -1: unreadable or a bad line
void  xh_input_script_stop(void);
// Input socket (input_socket.c): touches sent by the app over <session>/input.sock (input-socket=1). The wire format is at the
// top of input_socket.c. Parse: one message to evdev events (a SYN_REPORT appended when missing); the count of events, or -1 for
// a bad message; `out` holds `max` events, at least 65.
int   xh_input_socket_parse(const void *msg, size_t len, xh_input_ev *out, unsigned max, int64_t time_ns);
// Parse one head pose message into q (w, x, y, z); 0, or -1: not 24 bytes, another magic, flags, or a length not within 0.9..1.1.
int   xh_input_socket_parse_pose(const void *msg, size_t len, int32_t q[4]);
// Parse one "XHP2" message into v (w, x, y, z, then the position); 0, or -1: not 36 bytes, another magic, flags, a quaternion as
// above, or a position further than 100 m from the origin on any axis.
int   xh_input_socket_parse_pose6(const void *msg, size_t len, int32_t v[7]);
// Sets the touch axes (the frame size) on the device and listens in the session folder; 0 also when there is no folder; -1: no socket.
int   xh_input_socket_start(xh_virtio *dev, const char *session, unsigned width, unsigned height);
// The inner panel's touchscreen (fold.c), before xh_input_socket_start: the client's touches go to the lit panel's.
void  xh_input_socket_inner(xh_virtio *dev, unsigned width, unsigned height);
// An XHF1 message's angle in hundredths of a degree, clamped to 0..18000; false: not one.
bool  xh_input_socket_parse_fold(const void *msg, size_t len, int32_t *centidegrees);
void  xh_input_socket_stop(void);

// ---- iOS tasks (task.c; aarch64 Linux only) -----------------------------------------------------
// The hand-off's spin defaults (spin-host, spin-task), in microseconds: docs/booter.md 2.6a has the measurement.
#define XH_SPIN_HOST_US 0
#define XH_SPIN_TASK_US 0
// Forks the task factory. Must run before any other thread exists and before RAM is mapped.
int     xh_tasks_init(const xh_config *c);
bool    xh_tasks_available(void);      // tasks can run and their system calls reach the kernel
void    xh_tasks_dump(void);           // debugging: log every iOS thread
bool    xh_tasks_seccomp(void);        // ... trapped by a seccomp filter (the phone); else by text_fixup (qemu-user)
#define XH_SVC_MARK 0x00005c80u        // udf #0x5c80: what text_fixup leaves in place of `svc #0x80` without seccomp
extern bool xh_text_fixup_svc;
uint64_t xh_tasks_va_limit(void);
void    xh_tasks_shutdown(void);
void    xh_tasks_x1_tick(bool last);   // x1=on: "x1: 10 s: N emulated ..." (from the main loop; last: what is left, at the stop)
void    xh_tasks_trim_tick(void);      // map-trim: drop idle tasks' host mappings (from the main loop)
int64_t xh_task_create(uint64_t *task);
int64_t xh_task_destroy(uint64_t task);
int64_t xh_task_map(uint64_t task, uint64_t va, uint64_t size, uint32_t prot, uint64_t phys);
int64_t xh_task_unmap(uint64_t task, uint64_t va, uint64_t size);          // the task's own range: also takes shared blocks back (asoft-cache-file)
int64_t xh_task_unmap_nested(uint64_t task, uint64_t va, uint64_t size);   // a flush of the shared region, sent to this task
int64_t xh_task_cache(uint64_t task, const struct xh_cache_region *region);
void    xh_tasks_cache_log(void);      // asoft-cache-file's line of the periodic report (nothing when it is off)
int64_t xh_task_protect(uint64_t task, uint64_t va, uint64_t size, uint32_t prot);
int64_t xh_task_read(uint64_t task, uint64_t va, void *buffer, uint64_t size);
int64_t xh_task_write(uint64_t task, uint64_t va, const void *buffer, uint64_t size);
int64_t xh_thread_create(uint64_t task, uint64_t *thread);
int64_t xh_thread_destroy(uint64_t thread);
int64_t xh_thread_run(xh_vcpu *v, uint64_t thread, struct xh_user_state *state, struct xh_trap *trap);
// The breakpoint message of an iOS 16 build: a BRK trap then reads the C string under the frame (sp + 0x10) and logs it when it starts with a
// known reason (xh_brk_text_pick: length to log, 0 for none). Off in every other build: no guest memory is read for it.
void   xh_tasks_brk_text(bool on);
bool   xh_brk_text_wanted(void);
size_t xh_brk_text_pick(char *text, size_t n);
int64_t xh_thread_set_pac(uint64_t thread, uint32_t enabled);

#endif
