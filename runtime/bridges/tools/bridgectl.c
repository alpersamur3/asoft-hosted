// SPDX-License-Identifier: MIT
// bridgectl: tries each host bridge on the phone, without xnuhost or a guest. Run as root (su):
//   bridgectl cpu [NVCPU]            the host's cores and the vCPU plan made from them
//   bridgectl haptic [MS [INTENSITY [HZ]]]   one vibration (default 200 ms, 1000, resonance)
//   bridgectl haptic-pattern         three taps and a ramp: what an iOS pattern feels like
//   bridgectl bt                     opens the Bluetooth HAL (AIDL, else HIDL), sends HCI Reset and Read BD_ADDR, prints the events
//   bridgectl bt-scan [S]            opens it, resets the controller, reads its version, then scans S s (10) for LE advertisers
//                                    and classic devices (inquiry) and lists each once: address, RSSI, name, class or appearance.
//                                    The HAL must be free: Android's Bluetooth off (or a session that stopped Android).
//   bridgectl net                    opens the tap, answers the first DHCP request it sees, counts frames for 10 s
//   bridgectl audio HELPER [S [record]]  a quiet 440 Hz tone for S s (2) through the helper (path of oneios-audio),
//                                    then 0.5 s later a 660 Hz one for 0.5 s;
//                                    with record, then 2 s of the microphone (frames, peak, RMS)
// Each prints what it found and ends with "ok" or the reason it failed.
#define _GNU_SOURCE
#include "bridges/bridges.h"
#include "bridges/port.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int cpu(int argc, char **argv)
{
  br_cpu_topology t;
  br_cpu_plan plan;
  unsigned nvcpu = argc > 2 ? (unsigned)atoi(argv[2]) : 8;
  if (br_cpu_read("/sys", &t)) { printf("no CPUs under /sys/devices/system/cpu\n"); return 1; }
  printf("host: %u CPUs, %u P, %u E\n", t.ncpu, t.n_p, t.n_e);
  for (unsigned i = 0; i < t.ncpu; i++) {
    const br_host_cpu *c = &t.cpu[i];
    if (c->present) printf("  cpu%u: %c capacity %u part 0x%03x policy %u %u..%u kHz (%u steps) L1d %u L2 %u L3 %u\n", i, c->type, c->capacity, c->part, c->policy,
                           c->min_khz, c->max_khz, c->nfreq, c->l1d_bytes, c->l2_bytes, c->l3_bytes);
  }
  if (br_cpu_plan_make(&t, nvcpu, false, &plan)) { printf("no plan for %u vCPUs\n", nvcpu); return 1; }
  printf("plan: %u vCPUs, %u E then %u P\n", plan.nvcpu, plan.n_e, plan.n_p);
  for (unsigned i = 0; i < plan.nvcpu; i++)
    printf("  vcpu%u: %c cluster %u host mask 0x%llx capacity %u max %u kHz\n", i, plan.v[i].type, plan.v[i].cluster_id, (unsigned long long)plan.v[i].affinity,
           plan.v[i].capacity, plan.v[i].max_khz);
  int rc = br_cpu_place(0, &plan, plan.nvcpu - 1);
  printf("placing this thread as vcpu%u: %s\n", plan.nvcpu - 1, rc ? strerror(-rc) : "done");
  rc = br_cpu_request(0, &plan, plan.nvcpu - 1, plan.v[plan.nvcpu - 1].max_khz);
  printf("uclamp.min %u for the top frequency: %s\n", br_cpu_util_for(&plan, plan.nvcpu - 1, plan.v[plan.nvcpu - 1].max_khz), rc ? strerror(-rc) : "done");
  return 0;
}

static int haptic(int argc, char **argv, bool pattern)
{
  br_haptic *h = br_haptic_open(NULL);
  if (!h) return 1;
  if (pattern) {
    for (unsigned i = 0; i < 3; i++) { br_haptic_vib(h, 15, 1000, 0); usleep(150000); }
    for (unsigned level = 100; level <= 1000; level += 100) { br_haptic_vib(h, 200, level, 0); usleep(60000); }
    usleep(300000);
  } else {
    unsigned ms = argc > 2 ? (unsigned)atoi(argv[2]) : 200, intensity = argc > 3 ? (unsigned)atoi(argv[3]) : 1000, hz = argc > 4 ? (unsigned)atoi(argv[4]) : 0;
    br_haptic_vib(h, ms, intensity, hz);
    usleep((ms + 100) * 1000);
  }
  br_haptic_close(h);
  return 0;
}

static volatile int bt_state = -1;
static volatile unsigned bt_events;
static void bt_rx(void *ctx, uint8_t type, const uint8_t *packet, size_t length)
{
  (void)ctx;
  printf("  <- type %u, %zu bytes:", type, length);
  for (size_t i = 0; i < length && i < 24; i++) printf(" %02x", packet[i]);
  printf("\n");
  bt_events++;
}
static void bt_changed(void *ctx, int state) { (void)ctx; bt_state = state; printf("  state %d\n", state); }

// The HAL this phone has: AIDL first (the S25 Ultra), then HIDL (the S24 Ultra). NULL when neither is registered.
static br_hci *bt_open_hal(br_hci_rx_fn rx)
{
  const char *backend = br_hci_backend_name();
  if (strcmp(backend, "hidl") && *backend && br_hci_aidl_probe() > 0) {
    char name[128];
    br_hci_aidl_name(name, sizeof name);
    printf("HAL: AIDL %s registered\n", name);
    return br_hci_open_aidl(rx, bt_changed, NULL);
  }
  if (!strcmp(backend, "aidl")) { printf("no AIDL Bluetooth HAL found\n"); return NULL; }
  int hal = br_hci_hidl_probe();
  if (hal < 0) { printf("no Bluetooth HAL found (%d)\n", hal); return NULL; }
  printf("HAL: HIDL %s registered\n", hal == 11 ? "1.1" : "1.0");
  return br_hci_open_hidl(rx, bt_changed, NULL);
}

static int bt_ready(br_hci *h)
{
  if (!h || br_hci_open(h)) return 1;
  for (unsigned i = 0; i < 200 && bt_state < 1; i++) usleep(100000);      // the firmware download takes seconds
  if (bt_state != 1) { printf("the HAL did not become ready (state %d)\n", bt_state); return 1; }
  return 0;
}

static int bt(void)
{
  static const uint8_t reset[] = { 0x03, 0x0c, 0x00 }, read_address[] = { 0x09, 0x10, 0x00 };
  uint8_t address[6];
  if (!br_bt_address("/mnt/vendor/efs/bluetooth/bt_addr", address)) printf("address file: %02x:%02x:%02x:%02x:%02x:%02x\n", address[0], address[1], address[2], address[3], address[4], address[5]);
  br_hci *h = bt_open_hal(bt_rx);
  if (bt_ready(h)) return 1;
  int rc = br_hci_send(h, 1, reset, sizeof reset);
  usleep(500000);
  if (!rc) rc = br_hci_send(h, 1, read_address, sizeof read_address);
  usleep(500000);
  br_hci_close(h);
  usleep(200000);
  if (rc || bt_events < 2) { printf("send %d, %u events (2 expected)\n", rc, bt_events); return 1; }
  printf("bt: ok: %u events (Command Complete of HCI Reset and Read BD_ADDR expected)\n", bt_events);
  return 0;
}

// ---- bt-scan: what the controller hears ----
#define SCAN_MAX 64
typedef struct { uint8_t addr[6], kind; int8_t rssi; char name[40]; uint32_t cod; uint16_t appearance; unsigned seen; } scan_dev;
static scan_dev scan_devs[SCAN_MAX];
static unsigned scan_n, scan_cc;
static volatile uint16_t scan_last_opcode;
static volatile uint8_t scan_last_status = 0xff;

static scan_dev *scan_find(const uint8_t addr[6], uint8_t kind)
{
  for (unsigned i = 0; i < scan_n; i++) if (scan_devs[i].kind == kind && !memcmp(scan_devs[i].addr, addr, 6)) return &scan_devs[i];
  if (scan_n == SCAN_MAX) return NULL;
  scan_dev *d = &scan_devs[scan_n++];
  memset(d, 0, sizeof *d);
  memcpy(d->addr, addr, 6);
  d->kind = kind;
  return d;
}

// Advertising data or an extended inquiry response: length-type-value records. Names (0x08, 0x09) and the appearance (0x19).
static void scan_eir(scan_dev *d, const uint8_t *p, size_t n)
{
  for (size_t i = 0; i + 1 < n && p[i];) {
    size_t len = p[i];
    if (i + 1 + len > n) break;
    uint8_t type = p[i + 1];
    const uint8_t *v = p + i + 2;
    size_t vlen = len - 1;
    if ((type == 0x09 || (type == 0x08 && !d->name[0])) && vlen) {
      size_t c = vlen < sizeof d->name - 1 ? vlen : sizeof d->name - 1;
      for (size_t k = 0; k < c; k++) d->name[k] = v[k] >= 0x20 && v[k] < 0x7f ? (char)v[k] : '?';
      d->name[c] = 0;
    }
    if (type == 0x19 && vlen >= 2) d->appearance = (uint16_t)(v[0] | v[1] << 8);
    i += 1 + len;
  }
}

static void scan_rx(void *ctx, uint8_t type, const uint8_t *e, size_t n)
{
  (void)ctx;
  bt_events++;
  if (type != 4 || n < 2) return;
  if (e[0] == 0x0e && n >= 6) { scan_last_opcode = (uint16_t)(e[3] | e[4] << 8); scan_last_status = e[5]; scan_cc++;
    if (scan_last_opcode == 0x1001 && n >= 14) printf("  controller: HCI version %u, revision 0x%04x, LMP %u, manufacturer 0x%04x, subversion 0x%04x\n",
                                                     e[6], e[7] | e[8] << 8, e[9], e[10] | e[11] << 8, e[12] | e[13] << 8);
    if (scan_last_opcode == 0x1009 && n >= 12) printf("  controller: address %02x:%02x:%02x:%02x:%02x:%02x\n", e[11], e[10], e[9], e[8], e[7], e[6]);
    return; }
  if (e[0] == 0x0f && n >= 6) { scan_last_opcode = (uint16_t)(e[4] | e[5] << 8); scan_last_status = e[2]; return; }   // Command Status
  if (e[0] == 0x3e && n >= 3 && e[2] == 0x0d) {                       // LE Extended Advertising Report
    unsigned reports = e[3];
    size_t i = 4;
    for (unsigned r = 0; r < reports && i + 24 <= n; r++) {
      const uint8_t *a = e + i + 3;
      int8_t rssi = (int8_t)e[i + 13];
      size_t dlen = e[i + 23];
      if (i + 24 + dlen > n) break;
      scan_dev *d = scan_find(a, 1);
      if (d) { d->rssi = rssi; d->seen++; scan_eir(d, e + i + 24, dlen); }
      i += 24 + dlen;
    }
  } else if (e[0] == 0x3e && n >= 3 && e[2] == 0x02) {                // LE Advertising Report
    unsigned reports = e[3];
    size_t i = 4;
    for (unsigned r = 0; r < reports && i + 9 <= n; r++) {
      const uint8_t *a = e + i + 2;
      size_t dlen = e[i + 8];
      if (i + 9 + dlen + 1 > n) break;
      scan_dev *d = scan_find(a, 1);
      if (d) { d->rssi = (int8_t)e[i + 9 + dlen]; d->seen++; scan_eir(d, e + i + 9, dlen); }
      i += 10 + dlen;
    }
  } else if (e[0] == 0x2f && n >= 2 + 14) {                          // Extended Inquiry Result
    scan_dev *d = scan_find(e + 3, 0);
    if (d) { d->cod = (uint32_t)(e[11] | e[12] << 8 | e[13] << 16); d->rssi = (int8_t)e[16]; d->seen++; scan_eir(d, e + 17, n - 17); }
  } else if (e[0] == 0x22 && n >= 17) {                              // Inquiry Result with RSSI
    for (unsigned r = 0; r < e[2] && 3 + 14 * (r + 1) <= n; r++) {
      const uint8_t *x = e + 3 + 14 * r;
      scan_dev *d = scan_find(x, 0);
      if (d) { d->cod = (uint32_t)(x[9] | x[10] << 8 | x[11] << 16); d->rssi = (int8_t)x[13]; d->seen++; }
    }
  } else if (e[0] == 0x07 && n >= 10 && e[2] == 0) {                 // Remote Name Request Complete
    scan_dev *d = scan_find(e + 3, 0);
    if (d) { size_t k = 0; for (; k < sizeof d->name - 1 && 9 + k < n && e[9 + k]; k++) d->name[k] = e[9 + k] >= 0x20 && e[9 + k] < 0x7f ? (char)e[9 + k] : '?'; d->name[k] = 0; }
  }
}

// One command, then wait up to 2 s for its Command Complete / Status. Its status, or -1 on no answer.
static int scan_cmd(br_hci *h, uint16_t opcode, const uint8_t *params, uint8_t plen)
{
  uint8_t c[3 + 255] = { (uint8_t)opcode, (uint8_t)(opcode >> 8), plen };
  memcpy(c + 3, params, plen);
  scan_last_opcode = 0;
  scan_last_status = 0xff;
  if (br_hci_send(h, 1, c, 3u + plen)) return -1;
  for (unsigned i = 0; i < 200 && scan_last_opcode != opcode; i++) usleep(10000);
  return scan_last_opcode == opcode ? scan_last_status : -1;
}

static const char *cod_kind(uint32_t cod)
{
  unsigned major = cod >> 8 & 0x1f, minor = cod >> 2 & 0x3f;
  if (major == 5) return (minor & 0x30) == 0x30 ? "keyboard+pointer" : minor & 0x10 ? "keyboard" : minor & 0x20 ? "mouse/pointer" : "peripheral";
  static const char *const names[] = { "misc", "computer", "phone", "network", "audio/video", "peripheral", "imaging", "wearable", "toy", "health" };
  return major < 10 ? names[major] : "?";
}
static const char *appearance_kind(uint16_t a)
{
  switch (a) { case 0x03c1: return "keyboard"; case 0x03c2: return "mouse"; case 0x03c3: return "joystick"; case 0x03c4: return "gamepad"; case 0x03c0: return "HID"; }
  return a >> 6 == 0x0f ? "HID" : "";
}

static int bt_scan(int argc, char **argv)
{
  unsigned seconds = argc > 2 ? (unsigned)atoi(argv[2]) : 10;
  if (seconds < 1 || seconds > 120) seconds = 10;
  br_hci *h = bt_open_hal(scan_rx);
  if (bt_ready(h)) return 1;
  static const uint8_t mask[] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x3f };   // every event, LE Meta included
  static const uint8_t le_mask[] = { 0xff, 0xff, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00 };
  static const uint8_t inq_mode[] = { 0x02 };                                         // with RSSI or extended
  int rc = scan_cmd(h, 0x0c03, NULL, 0);                                              // HCI Reset
  printf("reset: %d\n", rc);
  if (rc) { br_hci_close(h); return 1; }
  scan_cmd(h, 0x1001, NULL, 0);                                                       // Read Local Version Information
  scan_cmd(h, 0x1009, NULL, 0);                                                       // Read BD_ADDR
  scan_cmd(h, 0x0c01, mask, sizeof mask);                                             // Set Event Mask
  scan_cmd(h, 0x2001, le_mask, sizeof le_mask);                                       // LE Set Event Mask
  scan_cmd(h, 0x0c45, inq_mode, sizeof inq_mode);                                     // Write Inquiry Mode
  // LE: the legacy scan first (every controller has it), the extended one when that is refused (a 5.x controller that
  // was told to use extended commands only once it has seen one).
  static const uint8_t params[] = { 0x01, 0x30, 0x00, 0x30, 0x00, 0x00, 0x00 };       // active, 30 ms / 30 ms, public, all
  static const uint8_t enable[] = { 0x01, 0x00 };
  bool extended = false;
  int sp = scan_cmd(h, 0x200b, params, sizeof params);
  int se = sp == 0 ? scan_cmd(h, 0x200c, enable, sizeof enable) : -1;
  if (sp || se) {
    static const uint8_t xparams[] = { 0x00, 0x00, 0x01, 0x01, 0x30, 0x00, 0x30, 0x00 };   // public, all, 1M PHY: active, 30/30 ms
    static const uint8_t xenable[] = { 0x01, 0x00, 0x00, 0x00, 0x00, 0x00 };
    sp = scan_cmd(h, 0x2041, xparams, sizeof xparams);
    se = sp == 0 ? scan_cmd(h, 0x2042, xenable, sizeof xenable) : -1;
    extended = true;
  }
  printf("LE scan (%s): parameters %d, enable %d\n", extended ? "extended" : "legacy", sp, se);
  uint8_t inquiry[] = { 0x33, 0x8b, 0x9e, (uint8_t)(seconds * 100 / 128 > 0 ? (seconds * 100 / 128 > 0x30 ? 0x30 : seconds * 100 / 128) : 1), 0x00 };
  printf("inquiry: %d\n", scan_cmd(h, 0x0401, inquiry, sizeof inquiry));               // GIAC
  sleep(seconds);
  static const uint8_t disable[] = { 0x00, 0x00 }, xdisable[] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
  if (extended) scan_cmd(h, 0x2042, xdisable, sizeof xdisable); else scan_cmd(h, 0x200c, disable, sizeof disable);
  scan_cmd(h, 0x0402, NULL, 0);                                                       // Inquiry Cancel
  // Names of the classic devices that sent none in their inquiry response.
  for (unsigned i = 0; i < scan_n; i++) {
    scan_dev *d = &scan_devs[i];
    if (d->kind || d->name[0]) continue;
    uint8_t req[10] = { 0 };
    memcpy(req, d->addr, 6);
    req[6] = 0x02;
    scan_cmd(h, 0x0419, req, sizeof req);
    for (unsigned w = 0; w < 300 && !d->name[0]; w++) usleep(10000);
  }
  br_hci_close(h);
  usleep(300000);
  printf("bt-scan: %u device(s) in %u s (%u events):\n", scan_n, seconds, bt_events);
  for (unsigned i = 0; i < scan_n; i++) {
    scan_dev *d = &scan_devs[i];
    char what[48] = "";
    if (d->kind == 0) snprintf(what, sizeof what, "class 0x%06x %s", (unsigned)d->cod, cod_kind(d->cod));
    else if (d->appearance) snprintf(what, sizeof what, "appearance 0x%04x %s", d->appearance, appearance_kind(d->appearance));
    printf("  %s %02x:%02x:%02x:%02x:%02x:%02x rssi %4d  %-24s %s (x%u)\n", d->kind ? "LE     " : "classic", d->addr[5], d->addr[4], d->addr[3], d->addr[2],
           d->addr[1], d->addr[0], d->rssi, d->name[0] ? d->name : "-", what, d->seen);
  }
  return 0;
}

static volatile unsigned net_frames;
static void net_rx(void *ctx, const uint8_t *frame, size_t length) { (void)ctx; (void)frame; (void)length; net_frames++; }

static int net(void)
{
  br_net_config c;
  br_net_config_defaults(&c);
  br_net *n = br_net_open_tap(&c, net_rx, NULL);
  if (!n) return 1;
  printf("tap %s is open; run `oneios-net.sh up` in another shell, then `ping -I %s 192.168.77.2` shows ARP requests here\n", c.ifname, c.ifname);
  sleep(10);
  printf("%u frames from the tap in 10 s\n", net_frames);
  br_net_close(n);
  return 0;
}

// A quiet tone (-30 dBFS: never loud, whatever the media volume) paced by the clock as the guest's engine paces
// its periods; then, with `record`, two seconds of the microphone: frames, peak and RMS. The helper's own lines
// (its stream's mode, the ring's report) are on stderr.
static int audio(int argc, char **argv)
{
  const char *path = argv[2];
  unsigned seconds = argc > 3 ? (unsigned)atoi(argv[3]) : 2;
  bool record = argc > 4 && !strcmp(argv[4], "record");
  if (seconds < 1 || seconds > 30) seconds = 2;
  void *ctx;
  const br_audio_backend *b = br_audio_helper(path, &ctx);
  if (!b || b->start(ctx, true, 48000, 2)) return 1;
  int16_t period[480];
  double phase = 0;
  struct timespec at;
  clock_gettime(CLOCK_MONOTONIC, &at);
  unsigned sent = 0;
  for (unsigned p = 0; p < seconds * 200; p++) {                // 5 ms periods
    for (unsigned i = 0; i < 240; i++) { period[2 * i] = period[2 * i + 1] = (int16_t)(1000 * sin(phase)); phase += 2 * M_PI * 440 / 48000; }
    if (b->write(ctx, period, 240) == 240) sent++;
    at.tv_nsec += 5000000;
    if (at.tv_nsec >= 1000000000) { at.tv_nsec -= 1000000000; at.tv_sec++; }
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &at, NULL);
  }
  printf("audio: %u of %u periods of a 440 Hz tone at -30 dBFS sent\n", sent, seconds * 200);
  b->stop(ctx, true);
  // A second, short tone 0.5 s later, as iOS stops and starts its device around each sound: the helper's stream
  // lingers, so this one starts without the track's stall (its report says so).
  usleep(500000);
  if (b->start(ctx, true, 48000, 2)) return 1;
  clock_gettime(CLOCK_MONOTONIC, &at);
  for (unsigned p = 0; p < 100; p++) {
    for (unsigned i = 0; i < 240; i++) { period[2 * i] = period[2 * i + 1] = (int16_t)(1000 * sin(phase)); phase += 2 * M_PI * 660 / 48000; }
    (void)b->write(ctx, period, 240);
    at.tv_nsec += 5000000;
    if (at.tv_nsec >= 1000000000) { at.tv_nsec -= 1000000000; at.tv_sec++; }
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &at, NULL);
  }
  b->stop(ctx, true);
  int rc = sent ? 0 : 1;
  if (record) {
    if (b->start(ctx, false, 48000, 1)) { b->close(ctx); return 1; }
    int16_t pcm[240];
    uint64_t frames = 0, counted = 0;
    double sum = 0;
    int peak = 0;
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    do {
      int n = b->read(ctx, pcm, 240);
      if (n < 0) break;
      // The first 250 ms are the input's start (a full-scale click on the phone): not counted in the peak and RMS.
      for (int i = 0; i < n && frames + (uint64_t)i >= 12000; i++) { int v = abs(pcm[i]); if (v > peak) peak = v; sum += (double)pcm[i] * pcm[i]; counted++; }
      frames += (uint64_t)(n > 0 ? n : 0);
      clock_gettime(CLOCK_MONOTONIC, &t);
    } while ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000 < 2000);
    b->stop(ctx, false);
    double rms = counted ? sqrt(sum / (double)counted) : 0;
    printf("audio: microphone: %llu frames in 2 s (96000 expected), peak %d (%.1f dBFS), RMS %.1f dBFS%s\n", (unsigned long long)frames, peak,
           peak ? 20 * log10(peak / 32768.0) : -999.0, rms > 0 ? 20 * log10(rms / 32768.0) : -999.0,
           frames && !peak ? " (all zero: silenced?)" : "");
    if (!frames) rc = 1;
  }
  usleep(300000);                                               // the helper's last report
  b->close(ctx);
  usleep(100000);
  return rc;
}

// The bridges' own lines (why a HAL was not found, the HAL's state), as xnuhost logs them.
static void say(int level, const char *line) { printf("  %s%s\n", level == 0 ? "error: " : "", line); }

int main(int argc, char **argv)
{
  int rc = 2;
  setvbuf(stdout, NULL, _IOLBF, 0);
  br_log_sink = say;
  if (br_port_load_env()) return 2;                    // ASOFT_PORT: this phone's port file, as the engine reads it
  if (argc < 2) { fprintf(stderr, "usage: bridgectl cpu|haptic|haptic-pattern|bt|bt-scan|net|audio ... (see tools/bridgectl.c)\n"); return 2; }
  if (!strcmp(argv[1], "cpu")) rc = cpu(argc, argv);
  else if (!strcmp(argv[1], "haptic")) rc = haptic(argc, argv, false);
  else if (!strcmp(argv[1], "haptic-pattern")) rc = haptic(argc, argv, true);
  else if (!strcmp(argv[1], "bt")) rc = bt();
  else if (!strcmp(argv[1], "bt-scan")) rc = bt_scan(argc, argv);
  else if (!strcmp(argv[1], "net")) rc = net();
  else if (!strcmp(argv[1], "audio") && argc > 2) rc = audio(argc, argv);
  printf("%s\n", rc == 0 ? "ok" : rc == 2 ? "unknown command" : "failed");
  return rc;
}
