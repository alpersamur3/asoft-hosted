// SPDX-License-Identifier: MIT
// Host tests of the bridges: no phone, no Android, no Apple files. The virtio devices run on
// xnuhost's real transport (runtime/xnuhost/src/virtio.c) against a guest made of plain memory.
#define _GNU_SOURCE
#include "bridges/devices.h"
#include "bridges/port.h"
#include "oneios_bridge_proto.h"
#include "../wifi/supplicant.h"
#include "../bt/hidl_parcel.h"
#include "../baseband/celldata.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

// ---- what xnuhost supplies around virtio.c -------------------------------------------------------
static unsigned irq_raised;
void xh_gic_set_spi(unsigned intid, bool level) { (void)intid; if (level) irq_raised++; }
int xh_mmio_add(const xh_mmio_region *region) { (void)region; return 0; }
void *xh_ram(uint64_t pa, uint64_t len) { (void)len; return (void *)(uintptr_t)pa; }      // guest "physical" = host pointer

// ---- a guest's side of one virtio-mmio device ----------------------------------------------------
#define QN 16u
typedef struct { uint64_t addr; uint32_t len; uint16_t flags, next; } vdesc;
typedef struct {
  vdesc desc[QN];
  struct { uint16_t flags, idx, ring[QN]; } avail;
  struct { uint16_t flags, idx; struct { uint32_t id, len; } ring[QN]; } used;
  uint16_t next_desc, seen_used;
} gqueue;
typedef struct { xh_virtio *dev; gqueue q[4]; } guest;

static void w32(guest *g, uint64_t off, uint32_t v) { xh_virtio_mmio_write(g->dev, off, 4, v); }
static uint32_t r32(guest *g, uint64_t off) { return (uint32_t)xh_virtio_mmio_read(g->dev, off, 4); }

static void guest_up(guest *g, xh_virtio *dev, unsigned nqueues, uint32_t low_features)
{
  memset(g, 0, sizeof *g);
  g->dev = dev;
  w32(g, 0x70, 0); w32(g, 0x70, 1); w32(g, 0x70, 3);
  w32(g, 0x24, 0); w32(g, 0x20, low_features); w32(g, 0x24, 1); w32(g, 0x20, 1);
  w32(g, 0x70, 11);
  CHECK(r32(g, 0x70) & 8);
  for (unsigned q = 0; q < nqueues; q++) {
    w32(g, 0x30, q); w32(g, 0x38, QN);
    uint64_t d = (uint64_t)(uintptr_t)g->q[q].desc, a = (uint64_t)(uintptr_t)&g->q[q].avail, u = (uint64_t)(uintptr_t)&g->q[q].used;
    w32(g, 0x80, (uint32_t)d); w32(g, 0x84, (uint32_t)(d >> 32));
    w32(g, 0x90, (uint32_t)a); w32(g, 0x94, (uint32_t)(a >> 32));
    w32(g, 0xa0, (uint32_t)u); w32(g, 0xa4, (uint32_t)(u >> 32));
    w32(g, 0x44, 1);
  }
  w32(g, 0x70, 15);
}

// Posts a chain of `n` buffers (writable[i] says which the device fills) and kicks the queue.
static uint16_t post(guest *g, unsigned q, void **bufs, const uint32_t *lens, const bool *writable, unsigned n)
{
  gqueue *gq = &g->q[q];
  uint16_t head = gq->next_desc;
  for (unsigned i = 0; i < n; i++) {
    uint16_t at = (uint16_t)((gq->next_desc + i) % QN);
    gq->desc[at] = (vdesc){ (uint64_t)(uintptr_t)bufs[i], lens[i], (uint16_t)((writable[i] ? 2 : 0) | (i + 1 < n ? 1 : 0)), (uint16_t)((at + 1) % QN) };
  }
  gq->next_desc = (uint16_t)((gq->next_desc + n) % QN);
  gq->avail.ring[gq->avail.idx % QN] = head;
  gq->avail.idx++;
  w32(g, 0x50, q);
  return head;
}
static uint16_t post1(guest *g, unsigned q, void *buf, uint32_t len, bool writable) { return post(g, q, &buf, &len, &writable, 1); }

// The length of the next used element of q, or -1 when the device has returned nothing new.
static int reap(guest *g, unsigned q)
{
  gqueue *gq = &g->q[q];
  if (gq->used.idx == gq->seen_used) return -1;
  return (int)gq->used.ring[gq->seen_used++ % QN].len;
}

static void wait_for(bool (*done)(void *), void *ctx)
{
  for (unsigned i = 0; i < 2000 && !done(ctx); i++) usleep(1000);
}

// ---- CPU -----------------------------------------------------------------------------------------
static void put_file(const char *root, const char *rel, const char *text)
{
  char path[600], cmd[700];
  snprintf(path, sizeof path, "%s/%s", root, rel);
  char *slash = strrchr(path, '/');
  *slash = 0;
  snprintf(cmd, sizeof cmd, "mkdir -p '%s'", path);
  if (system(cmd)) abort();
  *slash = '/';
  FILE *f = fopen(path, "w");
  if (!f) abort();
  fputs(text, f);
  fclose(f);
}

// A /sys/devices/system/cpu shaped like an SM8650's (made-up frequencies and capacities, the real core kinds):
// cpu0-1 A520, cpu2-6 A720 in two frequency domains, cpu7 X4.
static void make_sm8650(const char *root)
{
  static const struct { unsigned capacity, max, min, policy, midr; const char *table; } cpus[8] = {
    { 325, 2265600, 364800, 0, 0x410fd801, "364800 460800 556800 672000 787200 902400 1017600 1132800 1248000 1344000 1459200 1574400 1689600 1804800 1920000 2035200 2150400 2265600" },
    { 325, 2265600, 364800, 0, 0x410fd801, NULL },
    { 792, 3148800, 499200, 2, 0x411fd811, "499200 614400 729600 844800 960000 1075200 1190400 1286400 1401600 1497600 1612800 1708800 1824000 1920000 2035200 2131200 2188800 2246400 2323200 2380800 2438400 2515200 2572800 2630400 2707200 2764800 2841600 2899200 2956800 3014400 3072000 3148800" },
    { 792, 3148800, 499200, 2, 0x411fd811, NULL }, { 792, 3148800, 499200, 2, 0x411fd811, NULL },
    { 790, 2956800, 499200, 5, 0x411fd811, "499200 2956800" }, { 790, 2956800, 499200, 5, 0x411fd811, NULL },
    { 1024, 3398400, 480000, 7, 0x411fd821, "480000 3398400" },
  };
  for (unsigned i = 0; i < 8; i++) {
    char rel[128], text[512];
    snprintf(rel, sizeof rel, "devices/system/cpu/cpu%u/cpu_capacity", i); snprintf(text, sizeof text, "%u\n", cpus[i].capacity); put_file(root, rel, text);
    snprintf(rel, sizeof rel, "devices/system/cpu/cpu%u/cpufreq/cpuinfo_max_freq", i); snprintf(text, sizeof text, "%u\n", cpus[i].max); put_file(root, rel, text);
    snprintf(rel, sizeof rel, "devices/system/cpu/cpu%u/cpufreq/cpuinfo_min_freq", i); snprintf(text, sizeof text, "%u\n", cpus[i].min); put_file(root, rel, text);
    snprintf(rel, sizeof rel, "devices/system/cpu/cpu%u/cpufreq/related_cpus", i); snprintf(text, sizeof text, "%u %u\n", cpus[i].policy, i); put_file(root, rel, text);
    snprintf(rel, sizeof rel, "devices/system/cpu/cpu%u/regs/identification/midr_el1", i); snprintf(text, sizeof text, "0x%016x\n", cpus[i].midr); put_file(root, rel, text);
    if (cpus[i].table) { snprintf(rel, sizeof rel, "devices/system/cpu/cpu%u/cpufreq/scaling_available_frequencies", i); snprintf(text, sizeof text, "%s \n", cpus[i].table); put_file(root, rel, text); }
    snprintf(rel, sizeof rel, "devices/system/cpu/cpu%u/cache/index0/level", i); put_file(root, rel, "1\n");
    snprintf(rel, sizeof rel, "devices/system/cpu/cpu%u/cache/index0/type", i); put_file(root, rel, "Data\n");
    snprintf(rel, sizeof rel, "devices/system/cpu/cpu%u/cache/index0/size", i); put_file(root, rel, i < 2 ? "32K\n" : "64K\n");
    snprintf(rel, sizeof rel, "devices/system/cpu/cpu%u/cache/index2/level", i); put_file(root, rel, "2\n");
    snprintf(rel, sizeof rel, "devices/system/cpu/cpu%u/cache/index2/type", i); put_file(root, rel, "Unified\n");
    snprintf(rel, sizeof rel, "devices/system/cpu/cpu%u/cache/index2/size", i); put_file(root, rel, i == 7 ? "2048K\n" : i < 2 ? "256K\n" : "512K\n");
  }
}

static void test_cpu(const char *tmp)
{
  char root[400];
  snprintf(root, sizeof root, "%s/sys", tmp);
  make_sm8650(root);
  br_cpu_topology t;
  CHECK(br_cpu_read(root, &t) == 0);
  CHECK(t.ncpu == 8 && t.n_e == 2 && t.n_p == 6);
  CHECK(t.cpu[0].type == 'E' && t.cpu[1].type == 'E' && t.cpu[2].type == 'P' && t.cpu[7].type == 'P');
  CHECK(t.cpu[0].part == 0xd80 && t.cpu[2].part == 0xd81 && t.cpu[7].part == 0xd82);
  CHECK(t.cpu[0].nfreq == 18 && t.cpu[0].freq_khz[0] == 364800 && t.cpu[0].freq_khz[17] == 2265600);
  CHECK(t.cpu[1].nfreq == 2 && t.cpu[1].freq_khz[1] == 2265600);          // no table: the two ends
  CHECK(t.cpu[7].l2_bytes == 2048 * 1024 && t.cpu[0].l1d_bytes == 32 * 1024 && t.cpu[5].policy == 5);

  br_cpu_plan plan;
  CHECK(br_cpu_plan_make(&t, 8, false, &plan) == 0);
  CHECK(plan.n_e == 2 && plan.n_p == 6);
  CHECK(plan.v[0].type == 'E' && plan.v[1].type == 'E' && plan.v[2].type == 'P' && plan.v[7].type == 'P');
  CHECK(plan.v[0].affinity == 0x03 && plan.v[2].affinity == 0xfc);
  CHECK(plan.v[0].cluster_id == 0 && plan.v[7].cluster_id == 1);
  CHECK(plan.v[2].max_khz == 3398400 && plan.v[2].capacity == 1024);      // the P cluster's fastest core
  CHECK(br_cpu_plan_make(&t, 8, true, &plan) == 0);
  CHECK(plan.v[0].affinity == 0x01 && plan.v[1].affinity == 0x02 && plan.v[2].affinity == 0x80 && plan.v[3].affinity == 0x04);
  CHECK(plan.v[2].max_khz == 3398400 && plan.v[3].max_khz == 3148800);
  CHECK(br_cpu_plan_make(&t, 4, false, &plan) == 0 && plan.n_e == 1 && plan.n_p == 3 && plan.v[0].type == 'E' && plan.v[1].type == 'P');
  CHECK(br_cpu_plan_make(&t, 1, false, &plan) == 0 && plan.n_e == 0 && plan.v[0].type == 'P');
  CHECK(br_cpu_plan_make(&t, 9, false, &plan) == -1 && br_cpu_plan_make(&t, 0, false, &plan) == -1);

  CHECK(br_cpu_plan_make(&t, 8, false, &plan) == 0);
  CHECK(br_cpu_util_for(&plan, 2, 3398400) == 1024 && br_cpu_util_for(&plan, 2, 1699200) == 512 && br_cpu_util_for(&plan, 2, 0) == 0);
  CHECK(br_cpu_util_for(&plan, 0, 2265600) == 325);
  br_cpufreq *d = br_cpufreq_create(&plan, NULL);
  CHECK(br_cpufreq_read(d, 0x08, 4) == 18);                                // vCPU 0: the E table
  br_cpufreq_write(d, 0x0c, 4, 17);
  CHECK(br_cpufreq_read(d, 0x10, 4) == 2265600);
  CHECK(br_cpufreq_read(d, 2 * BR_CPUFREQ_WINDOW + 0x08, 4) == 2 && br_cpufreq_read(d, 2 * BR_CPUFREQ_WINDOW + 0x14, 4) == 1);
  br_cpufreq_write(d, 2 * BR_CPUFREQ_WINDOW + 0x04, 4, 3398400);
  CHECK(br_cpufreq_requested(d, 2) == 3398400 && br_cpufreq_read(d, 2 * BR_CPUFREQ_WINDOW, 4) == 3398400);
  br_cpufreq_write(d, 2 * BR_CPUFREQ_WINDOW + 0x04, 4, 480000);            // the lowest entry drops the request
  CHECK(br_cpufreq_requested(d, 2) == 0);
  CHECK(br_cpufreq_read(d, 9 * BR_CPUFREQ_WINDOW + 0x08, 4) == 0);
  br_cpufreq_destroy(d);

  // A host with one kind of core: all P.
  char flat[400];
  snprintf(flat, sizeof flat, "%s/flat", tmp);
  for (unsigned i = 0; i < 4; i++) { char rel[128]; snprintf(rel, sizeof rel, "devices/system/cpu/cpu%u/cpu_capacity", i); put_file(flat, rel, "1024\n"); }
  CHECK(br_cpu_read(flat, &t) == 0 && t.n_p == 4 && t.n_e == 0);
  CHECK(br_cpu_plan_make(&t, 4, false, &plan) == 0 && plan.n_e == 0 && plan.v[0].affinity == 0xf);
  CHECK(br_cpu_read("/nonexistent", &t) == -1);

  // Weak little cores (325 of 1024 here): the E vCPUs get every core and are not pinned; the P vCPUs stay as they were.
  CHECK(br_cpu_read(root, &t) == 0 && br_cpu_weak_little(&t));
  br_cpu_plan base, now;
  CHECK(br_cpu_plan_make(&t, 8, true, &base) == 0);
  br_cpu_plan_widen_e(&base, &t);
  CHECK(base.v[0].affinity == 0xff && base.v[1].affinity == 0xff && base.v[2].affinity == 0x80 && base.v[0].type == 'E');
  now = base;
  CHECK(br_cpu_pin_mask(&now, &base, 0) == 0xff && br_cpu_pin_mask(&now, &base, 1) == 0xff && br_cpu_pin_mask(&now, &base, 2) == 0x80);
  br_cpu_plan_cap(&now, &base, &t, 3);                                     // trapping: the little cores only
  CHECK(now.v[0].affinity == 0x03);
  br_cpu_plan_cap(&now, &base, &t, 1);                                     // without the prime core
  CHECK(now.v[0].affinity == 0x7f);
  br_cpu_plan_cap(&now, &base, &t, 0);                                     // back: every core again
  CHECK(now.v[0].affinity == 0xff && br_cpu_pin_mask(&now, &base, 0) == 0xff);
  CHECK(br_cpu_read(flat, &t) == 0 && !br_cpu_weak_little(&t));
}

// ---- haptics -------------------------------------------------------------------------------------
typedef struct { unsigned uploads, plays, stops, last_length, last_period, last_magnitude, gain; int next_id; } fake_motor;
static int fm_upload(void *ctx, int id, unsigned length_ms, unsigned period_ms, unsigned magnitude)
{
  fake_motor *m = ctx;
  m->uploads++; m->last_length = length_ms; m->last_period = period_ms; m->last_magnitude = magnitude;
  return id < 0 ? m->next_id++ : id;
}
static int fm_play(void *ctx, int id, bool on) { fake_motor *m = ctx; (void)id; if (on) m->plays++; else m->stops++; return 0; }
static int fm_gain(void *ctx, unsigned gain) { ((fake_motor *)ctx)->gain = gain; return 0; }
static const br_haptic_backend fake_motor_backend = { .upload = fm_upload, .play = fm_play, .gain = fm_gain };

static void test_haptic(void)
{
  unsigned period, magnitude;
  br_haptic_map(1000, 0, &period, &magnitude);
  CHECK(period == 6 && magnitude == 255);
  br_haptic_map(0, 0, &period, &magnitude);
  CHECK(magnitude == 0);
  br_haptic_map(1, 0, &period, &magnitude);
  CHECK(magnitude >= 40 && magnitude < 60);
  br_haptic_map(500, 230, &period, &magnitude);
  CHECK(period == 4 && magnitude > 100 && magnitude < 200);
  br_haptic_map(5000, 20, &period, &magnitude);
  CHECK(period == 10 && magnitude == 255);

  fake_motor motor = { .next_id = 3 };
  br_haptic *h = br_haptic_open_backend(&fake_motor_backend, &motor);
  CHECK(h && motor.gain == 10000);
  br_haptic_vib(h, 400, 1000, 0);
  br_haptic_flush(h);
  CHECK(motor.uploads == 1 && motor.plays == 1 && motor.last_length == 400 && motor.last_magnitude == 255);
  br_haptic_vib(h, 60000, 500, 0);                 // longer than one effect may be
  br_haptic_flush(h);
  CHECK(motor.uploads == 2 && motor.last_length == 10000);
  br_haptic_stop(h);
  br_haptic_flush(h);
  CHECK(motor.stops == 1);
  br_haptic_stop(h);                               // a stop with nothing playing does not touch the device
  br_haptic_flush(h);
  CHECK(motor.stops == 1);
  br_haptic_vib(h, 100, 0, 0);                     // intensity 0 is a stop
  br_haptic_flush(h);
  CHECK(motor.uploads == 2);
  br_haptic_vib(h, 100, 300, 0);
  br_haptic_flush(h);
  br_haptic_close(h);                              // close stops a running effect
  CHECK(motor.stops == 2);
}

// ---- network -------------------------------------------------------------------------------------
static size_t make_dhcp(uint8_t *frame, uint8_t kind, uint32_t xid)
{
  memset(frame, 0, 342);
  memset(frame, 0xff, 6);
  memcpy(frame + 6, "\x02\xd7\x01\x02\x03\x04", 6);
  frame[12] = 0x08;
  uint8_t *ip = frame + 14, *udp = ip + 20, *b = udp + 8;
  ip[0] = 0x45; ip[9] = 17; memset(ip + 16, 0xff, 4);
  udp[1] = 68; udp[3] = 67;
  b[0] = 1; b[1] = 1; b[2] = 6; memcpy(b + 4, &xid, 4);
  memcpy(b + 28, frame + 6, 6);
  memcpy(b + 236, "\x63\x82\x53\x63", 4);
  b[240] = 53; b[241] = 1; b[242] = kind; b[243] = 55; b[244] = 2; b[245] = 1; b[246] = 3; b[247] = 255;
  return 342;
}

static uint8_t dhcp_option(const uint8_t *reply, size_t length, uint8_t want, uint8_t *out)
{
  const uint8_t *b = reply + 42;
  for (size_t i = 240; i + 2 <= length - 42;) {
    if (b[i] == 255) break;
    if (b[i] == 0) { i++; continue; }
    if (b[i] == want) { memcpy(out, b + i + 2, b[i + 1]); return b[i + 1]; }
    i += 2u + b[i + 1];
  }
  return 0;
}

typedef struct { uint8_t frame[2000]; size_t length; unsigned count; } rx_record;
static void record_rx(void *ctx, const uint8_t *frame, size_t length) { rx_record *r = ctx; memcpy(r->frame, frame, length); r->length = length; __atomic_add_fetch(&r->count, 1, __ATOMIC_RELEASE); }
static bool rx_arrived(void *ctx) { return __atomic_load_n(&((rx_record *)ctx)->count, __ATOMIC_ACQUIRE) > 0; }

static void test_net(void)
{
  br_net_config c;
  br_net_config_defaults(&c);
  uint8_t frame[400], reply[600], value[16];
  size_t n = make_dhcp(frame, 1, 0x11223344);
  size_t size = br_dhcp_reply(&c, frame, n, reply, sizeof reply);
  CHECK(size >= 342);
  CHECK(reply[42] == 2 && !memcmp(reply + 42 + 4, "\x44\x33\x22\x11", 4));          // BOOTREPLY, the request's xid
  CHECK(!memcmp(reply + 42 + 16, "\xc0\xa8\x4d\x02", 4));                           // yiaddr 192.168.77.2
  CHECK(!memcmp(reply + 42 + 28, "\x02\xd7\x01\x02\x03\x04", 6));
  CHECK(dhcp_option(reply, size, 53, value) == 1 && value[0] == 2);                 // OFFER
  CHECK(dhcp_option(reply, size, 3, value) == 4 && !memcmp(value, "\xc0\xa8\x4d\x01", 4));
  CHECK(dhcp_option(reply, size, 6, value) == 8 && !memcmp(value, "\x08\x08\x08\x08\x01\x01\x01\x01", 8));
  CHECK(dhcp_option(reply, size, 1, value) == 4 && !memcmp(value, "\xff\xff\xff\x00", 4));
  // The IPv4 header checksum verifies (sums to 0xffff).
  uint32_t sum = 0;
  for (unsigned i = 0; i < 20; i += 2) sum += (uint32_t)(reply[14 + i] << 8 | reply[15 + i]);
  while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
  CHECK(sum == 0xffff);
  n = make_dhcp(frame, 3, 7);
  size = br_dhcp_reply(&c, frame, n, reply, sizeof reply);
  CHECK(size && dhcp_option(reply, size, 53, value) == 1 && value[0] == 5);         // REQUEST -> ACK
  n = make_dhcp(frame, 7, 7);
  CHECK(br_dhcp_reply(&c, frame, n, reply, sizeof reply) == 0);                     // RELEASE: no answer
  n = make_dhcp(frame, 1, 7);
  frame[14 + 20 + 3] = 53;                                                          // not the DHCP server port
  CHECK(br_dhcp_reply(&c, frame, n, reply, sizeof reply) == 0);
  CHECK(br_dhcp_reply(&c, frame, 60, reply, sizeof reply) == 0);
  n = make_dhcp(frame, 1, 7);
  frame[42 + 241] = 200;                                                            // an option running past the frame
  CHECK(br_dhcp_reply(&c, frame, n, reply, sizeof reply) == 0);

  // The fd back end: frames both ways, DHCP answered without reaching the wire.
  int pair[2];
  CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0);
  rx_record record = { .count = 0 };
  br_net *net = br_net_open_fd(&c, pair[0], record_rx, &record);
  CHECK(net != NULL);
  uint8_t ping[64] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 0x08, 0x06 };
  CHECK(br_net_send(net, ping, sizeof ping) == 0);
  CHECK(recv(pair[1], reply, sizeof reply, 0) == 64 && !memcmp(reply, ping, 64));
  CHECK(send(pair[1], ping, 60, 0) == 60);
  wait_for(rx_arrived, &record);
  CHECK(record.count == 1 && record.length == 60);
  n = make_dhcp(frame, 1, 9);
  CHECK(br_net_send(net, frame, n) == 0);
  CHECK(record.count == 2 && record.frame[42] == 2);                                // the offer came back to the guest
  CHECK(recv(pair[1], reply, sizeof reply, MSG_DONTWAIT) < 0);                      // and nothing went to the wire
  CHECK(br_net_send(net, ping, 10) == -EINVAL && br_net_send(net, ping, 2000) == -EINVAL);
  br_net_close(net);
  close(pair[1]);
}

// ---- Bluetooth -----------------------------------------------------------------------------------
typedef struct { unsigned opens, closes, sends; uint8_t last_type; uint8_t last[300]; size_t last_length; br_hci *hci; } fake_radio;
static int fr_open(void *ctx) { ((fake_radio *)ctx)->opens++; return 0; }
static int fr_send(void *ctx, uint8_t type, const uint8_t *packet, size_t length)
{
  fake_radio *r = ctx;
  r->sends++; r->last_type = type; r->last_length = length;
  memcpy(r->last, packet, length < sizeof r->last ? length : sizeof r->last);
  return 0;
}
static void fr_close(void *ctx) { ((fake_radio *)ctx)->closes++; }
static const br_hci_backend fake_radio_backend = { fr_open, fr_send, fr_close };

typedef struct { unsigned packets, states; int state; uint8_t type; size_t length; } hci_record;
static void hr_rx(void *ctx, uint8_t type, const uint8_t *packet, size_t length) { hci_record *r = ctx; (void)packet; r->packets++; r->type = type; r->length = length; }
static void hr_state(void *ctx, int state) { hci_record *r = ctx; r->states++; r->state = state; }

static void test_bt(const char *tmp)
{
  static const uint8_t reset[] = { 0x03, 0x0c, 0x00 }, complete[] = { 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00 };
  static const uint8_t acl[] = { 0x40, 0x20, 0x03, 0x00, 1, 2, 3 }, iso[] = { 0x01, 0x00, 0x02, 0x40, 9, 9 };
  CHECK(br_hci_packet_ok(1, reset, 3) && !br_hci_packet_ok(1, reset, 2) && !br_hci_packet_ok(1, complete, 6));
  CHECK(br_hci_packet_ok(4, complete, 6) && !br_hci_packet_ok(4, complete, 5));
  CHECK(br_hci_packet_ok(2, acl, 7) && !br_hci_packet_ok(2, acl, 8) && br_hci_packet_ok(5, iso, 6) && !br_hci_packet_ok(9, acl, 7));

  fake_radio radio = { 0 };
  hci_record record = { 0 };
  br_hci *h = br_hci_create(&fake_radio_backend, &radio, hr_rx, hr_state, &record);
  CHECK(br_hci_send(h, 1, reset, 3) == -ENOTCONN);                    // not open
  CHECK(br_hci_open(h) == 0 && radio.opens == 1 && br_hci_open(h) == 0 && radio.opens == 1);
  CHECK(br_hci_send(h, 1, reset, 3) == -ENOTCONN);                    // open, the HAL has not finished
  br_hci_set_state(h, 1);
  CHECK(record.states == 1 && record.state == 1);
  CHECK(br_hci_send(h, 1, reset, 3) == 0 && radio.sends == 1 && radio.last_type == 1);
  CHECK(br_hci_send(h, 4, complete, 6) == -EINVAL);                   // a guest does not send events
  CHECK(br_hci_send(h, 2, acl, 6) == -EINVAL && radio.sends == 1);
  br_hci_deliver(h, 4, complete, 6);
  br_hci_deliver(h, 4, complete, 3);                                   // malformed: dropped
  CHECK(record.packets == 1 && record.type == 4 && record.length == 6);
  br_hci_close(h);
  CHECK(radio.closes == 1 && record.state == 0);
  br_hci_destroy(h);

  // The address file, as text and as bytes.
  char path[400];
  uint8_t address[6];
  snprintf(path, sizeof path, "%s/bt_addr", tmp);
  FILE *f = fopen(path, "w"); fputs("A4:75:B9:01:02:03\n", f); fclose(f);
  CHECK(br_bt_address(path, address) == 0 && !memcmp(address, "\xa4\x75\xb9\x01\x02\x03", 6));
  f = fopen(path, "w"); fwrite("A4:75:B9:01:02:03\0", 1, 18, f); fclose(f);        // the S24 Ultra's file: 17 characters and a NUL
  CHECK(br_bt_address(path, address) == 0 && !memcmp(address, "\xa4\x75\xb9\x01\x02\x03", 6));
  f = fopen(path, "w"); fputs("a475b9010203", f); fclose(f);
  CHECK(br_bt_address(path, address) == 0 && address[5] == 3);
  f = fopen(path, "w"); fwrite("\x10\x20\x30\x40\x50\x60", 1, 6, f); fclose(f);
  CHECK(br_bt_address(path, address) == 0 && address[0] == 0x10);
  f = fopen(path, "w"); fputs("00:00:00:00:00:00", f); fclose(f);
  CHECK(br_bt_address(path, address) == -1 && br_bt_address("/nonexistent", address) == -1);

  // IServiceManager::get: the token, then two hidl_strings of two buffer objects each.
  static hb_parcel p, reply;
  bt_parcel_get_service(&p, BT_HCI_1_1, "default");
  CHECK(!p.overflow && p.nobjects == 4 && !strcmp((const char *)p.data, HIDL_MANAGER));
  size_t token = (strlen(HIDL_MANAGER) + 1 + 3) & ~(size_t)3;
  CHECK(p.offsets[0] == token && p.offsets[1] == token + 40 && p.size == token + 160);
  struct hb_buffer_object o0, o1, o3;
  memcpy(&o0, p.data + p.offsets[0], 40); memcpy(&o1, p.data + p.offsets[1], 40); memcpy(&o3, p.data + p.offsets[3], 40);
  CHECK(o0.type == HB_TYPE_PTR && o0.length == 16 && o0.flags == 0);
  CHECK(o1.flags == HB_BUFFER_HAS_PARENT && o1.parent == 0 && o1.parent_offset == 0 && o1.length == strlen(BT_HCI_1_1) + 1);
  CHECK(!strcmp((const char *)(uintptr_t)o1.buffer, BT_HCI_1_1) && o3.parent == 2 && o3.length == 8);
  CHECK(p.buffers_size == 16 + ((strlen(BT_HCI_1_1) + 1 + 7) & ~7ull) + 16 + 8);
  struct hb_hidl_ref ref;
  memcpy(&ref, (const void *)(uintptr_t)o0.buffer, 16);
  CHECK(ref.size == strlen(BT_HCI_1_1) && ref.pointer == o1.buffer);

  bt_parcel_initialize(&p, true, 0x1234);
  CHECK(p.nobjects == 1 && !strcmp((const char *)p.data, BT_HCI_1_1));
  struct hb_flat_object flat;
  memcpy(&flat, p.data + p.offsets[0], 24);
  CHECK(flat.type == HB_TYPE_BINDER && flat.binder_or_handle == 0x1234 && p.buffers_size == 0);

  // A send parcel is what the HAL's callback gets back in the other direction: read our own.
  bt_parcel_send(&p, BT_SEND_COMMAND, reset, 3);
  hb_reader r;
  hb_reader_init(&r, p.data, p.size, p.offsets, p.nobjects * 8);
  const uint8_t *bytes; size_t length;
  CHECK(!strcmp(hb_get_token(&r), BT_HCI_1_0) && hb_get_bytes(&r, &bytes, &length) && length == 3 && !memcmp(bytes, reset, 3) && !r.bad);

  // hciEventReceived as the kernel delivers it (the same layout, the callbacks' token).
  hb_parcel_init(&p); hb_put_token(&p, BT_CALLBACKS_1_0); hb_put_bytes(&p, complete, 6);
  hb_reader_init(&r, p.data, p.size, p.offsets, p.nobjects * 8);
  uint8_t type; int32_t status;
  CHECK(bt_callback_transact(BT_CB_EVENT, &r, &reply, &type, &bytes, &length, &status) == 0 && type == 4 && length == 6 && !memcmp(bytes, complete, 6));
  CHECK(reply.size == 4 && reply.nobjects == 0);                      // Status::ok()
  hb_reader_init(&r, p.data, p.size, p.offsets, p.nobjects * 8);
  CHECK(bt_callback_transact(BT_CB_ISO, &r, &reply, &type, &bytes, &length, &status) == HB_UNKNOWN_TRANSACTION);   // 1.1's method, 1.0's token
  hb_parcel_init(&p); hb_put_token(&p, BT_CALLBACKS_1_0); hb_put_i32(&p, 0);
  hb_reader_init(&r, p.data, p.size, p.offsets, 0);
  CHECK(bt_callback_transact(BT_CB_INIT_COMPLETE, &r, &reply, &type, &bytes, &length, &status) == 0 && type == 0 && status == 0);
  // A truncated event parcel is refused, not read.
  hb_parcel_init(&p); hb_put_token(&p, BT_CALLBACKS_1_0); hb_put_bytes(&p, complete, 6);
  hb_reader_init(&r, p.data, p.size - 40, p.offsets, p.nobjects * 8);
  CHECK(bt_callback_transact(BT_CB_EVENT, &r, &reply, &type, &bytes, &length, &status) == HB_UNKNOWN_TRANSACTION);
  // interfaceChain: a vector of three strings, each embedded in the array, in rising offsets.
  hb_parcel_init(&p); hb_put_token(&p, HIDL_BASE);
  hb_reader_init(&r, p.data, p.size, p.offsets, 0);
  CHECK(bt_callback_transact(HB_INTERFACE_CHAIN, &r, &reply, &type, &bytes, &length, &status) == 0 && reply.nobjects == 5 && !reply.overflow);
  struct hb_buffer_object c1, c4;
  memcpy(&c1, reply.data + reply.offsets[1], 40); memcpy(&c4, reply.data + reply.offsets[4], 40);
  CHECK(c1.length == 48 && c1.parent == 0 && c4.parent == 1 && c4.parent_offset == 32 && !strcmp((const char *)(uintptr_t)c4.buffer, HIDL_BASE));
  hb_reader_init(&r, p.data, p.size, p.offsets, 0);
  CHECK(bt_callback_transact(0x7777, &r, &reply, &type, &bytes, &length, &status) == HB_UNKNOWN_TRANSACTION);
  // A parcel too large for its buffer says so instead of writing past it.
  static uint8_t big[9000];
  hb_parcel_init(&p);
  for (unsigned i = 0; i < 20; i++) hb_put_bytes(&p, big, 10);
  CHECK(p.overflow);
}

// ---- the virtio devices --------------------------------------------------------------------------
static fake_radio dev_radio;
static br_hci *radio_factory(br_hci_rx_fn rx, br_hci_state_fn state, void *ctx)
{
  dev_radio.hci = br_hci_create(&fake_radio_backend, &dev_radio, rx, state, ctx);
  return dev_radio.hci;
}

static void send_message(guest *g, uint16_t channel, uint16_t type, const void *payload, uint32_t length)
{
  static uint8_t message[OB_MAX_MESSAGE];
  struct ob_header header = { channel, type, length };
  memcpy(message, &header, sizeof header);
  if (length) memcpy(message + sizeof header, payload, length);
  post1(g, OB_QUEUE_TX, message, (uint32_t)sizeof header + length, false);
  CHECK(reap(g, OB_QUEUE_TX) == 0);
}

static void test_bridge_device(const char *tmp)
{
  char address_path[400];
  snprintf(address_path, sizeof address_path, "%s/bt_addr", tmp);
  FILE *f = fopen(address_path, "w"); fputs("A4:75:B9:0A:0B:0C\n", f); fclose(f);
  fake_motor motor = { 0 };
  br_haptic *haptic = br_haptic_open_backend(&fake_motor_backend, &motor);
  br_bridge_config config = { .haptic = haptic, .hci_factory = radio_factory, .bt_address_path = address_path };
  xh_virtio *dev = br_bridge_create(0, 40, &config);
  CHECK(dev != NULL);
  guest g;
  guest_up(&g, dev, 2, 0);
  CHECK(r32(&g, 0x008) == OB_VIRTIO_DEVICE_ID && r32(&g, 0x100) == OB_PROTO_VERSION);

  static uint8_t rx[4][OB_MAX_MESSAGE];
  for (unsigned i = 0; i < 2; i++) post1(&g, OB_QUEUE_RX, rx[i], OB_MAX_MESSAGE, true);
  CHECK(reap(&g, OB_QUEUE_RX) == -1);

  struct ob_ctl_hello hello = { OB_PROTO_VERSION, 0 };
  send_message(&g, OB_CH_CONTROL, OB_CTL_HELLO, &hello, sizeof hello);
  CHECK(reap(&g, OB_QUEUE_RX) == 16);
  struct ob_header header;
  memcpy(&header, rx[0], 8); memcpy(&hello, rx[0] + 8, 8);
  CHECK(header.channel == OB_CH_CONTROL && header.type == OB_CTL_HELLO && hello.channels == 7);

  struct ob_haptic_vib vib = { 250, 800, 0 };
  send_message(&g, OB_CH_HAPTIC, OB_HAPTIC_VIB, &vib, sizeof vib);
  br_haptic_flush(haptic);
  CHECK(motor.plays == 1 && motor.last_length == 250);
  send_message(&g, OB_CH_HAPTIC, OB_HAPTIC_STOP, NULL, 0);
  br_haptic_flush(haptic);
  CHECK(motor.stops == 1);

  // Bluetooth: open, the HAL becomes ready, a command goes out, its event comes back.
  static const uint8_t reset[] = { 0x03, 0x0c, 0x00 }, complete[] = { 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00 };
  send_message(&g, OB_CH_HCI, OB_HCI_COMMAND, reset, 3);              // before open: ignored
  CHECK(dev_radio.sends == 0);
  send_message(&g, OB_CH_HCI, OB_HCI_OPEN, NULL, 0);
  CHECK(dev_radio.opens == 1);
  br_hci_set_state(dev_radio.hci, OB_HCI_STATE_READY);
  CHECK(reap(&g, OB_QUEUE_RX) == 20);
  struct ob_hci_state state;
  memcpy(&header, rx[1], 8); memcpy(&state, rx[1] + 8, sizeof state);
  CHECK(header.channel == OB_CH_HCI && header.type == OB_HCI_STATE && state.state == OB_HCI_STATE_READY && !memcmp(state.bd_addr, "\xa4\x75\xb9\x0a\x0b\x0c", 6));
  send_message(&g, OB_CH_HCI, OB_HCI_COMMAND, reset, 3);
  CHECK(dev_radio.sends == 1 && dev_radio.last_type == 1 && dev_radio.last_length == 3);
  // The guest has no buffer posted: the event waits, and arrives when one is.
  br_hci_deliver(dev_radio.hci, OB_HCI_EVENT, complete, 6);
  CHECK(reap(&g, OB_QUEUE_RX) == -1);
  post1(&g, OB_QUEUE_RX, rx[2], OB_MAX_MESSAGE, true);
  CHECK(reap(&g, OB_QUEUE_RX) == 14);
  memcpy(&header, rx[2], 8);
  CHECK(header.type == OB_HCI_EVENT && header.length == 6 && !memcmp(rx[2] + 8, complete, 6));

  // A second open of a controller that is ready is answered with its state again (a new iOS client waits for it).
  post1(&g, OB_QUEUE_RX, rx[3], OB_MAX_MESSAGE, true);
  send_message(&g, OB_CH_HCI, OB_HCI_OPEN, NULL, 0);
  CHECK(dev_radio.opens == 1 && reap(&g, OB_QUEUE_RX) == 20);
  memcpy(&header, rx[3], 8); memcpy(&state, rx[3] + 8, sizeof state);
  CHECK(header.type == OB_HCI_STATE && state.state == OB_HCI_STATE_READY);

  // A controller that failed after it was opened (the HAL died, no initializationComplete) is closed and opened again.
  unsigned closes = dev_radio.closes;
  br_hci_set_state(dev_radio.hci, OB_HCI_STATE_FAILED);
  send_message(&g, OB_CH_HCI, OB_HCI_OPEN, NULL, 0);
  CHECK(dev_radio.opens == 2 && dev_radio.closes == closes + 1);
  br_hci_set_state(dev_radio.hci, OB_HCI_STATE_READY);

  // Malformed messages from the guest change nothing.
  uint8_t junk[4] = { 1, 2, 3, 4 };
  post1(&g, OB_QUEUE_TX, junk, 4, false);
  CHECK(reap(&g, OB_QUEUE_TX) == 0);
  struct ob_header lying = { OB_CH_HCI, OB_HCI_COMMAND, 4000 };
  post1(&g, OB_QUEUE_TX, &lying, sizeof lying, false);
  CHECK(reap(&g, OB_QUEUE_TX) == 0 && dev_radio.sends == 1);
  send_message(&g, 99, 1, NULL, 0);

  // A reset stops the motor and releases the controller.
  vib.on_ms = 5000;
  send_message(&g, OB_CH_HAPTIC, OB_HAPTIC_VIB, &vib, sizeof vib);
  br_haptic_flush(haptic);
  w32(&g, 0x70, 0);
  br_haptic_flush(haptic);
  CHECK(motor.stops == 2 && dev_radio.closes == closes + 2);   // the reopen above closed it once
  br_haptic_close(haptic);
}

// The battery channel: the hello's bit, the first state on the query, a change pushed by the worker, no more after a reset.
static void write_node(const char *dir, const char *name, const char *text)
{
  char path[520];
  snprintf(path, sizeof path, "%s/%s", dir, name);
  FILE *f = fopen(path, "w");
  if (f) { fputs(text, f); fclose(f); }
}

static void test_bridge_battery(const char *tmp)
{
  char root[400], dir[440], usb[440];
  snprintf(root, sizeof root, "%s/power_supply", tmp);
  snprintf(dir, sizeof dir, "%s/battery", root);
  snprintf(usb, sizeof usb, "%s/usb", root);
  mkdir(root, 0755); mkdir(dir, 0755); mkdir(usb, 0755);
  write_node(dir, "capacity", "42\n");
  write_node(dir, "status", "Discharging\n");
  write_node(dir, "present", "1\n");
  write_node(dir, "temp", "311\n");
  write_node(dir, "voltage_now", "3900000\n");
  write_node(dir, "current_now", "-500000\n");
  write_node(dir, "charge_full", "5000000\n");
  write_node(usb, "online", "0\n");
  br_battery_options options = { .dir = root, .poll_ms = 10 };
  br_battery *battery = br_battery_open(&options);
  CHECK(battery != NULL);
  br_bridge_config config = { .battery = battery };
  xh_virtio *dev = br_bridge_create(0, 42, &config);
  CHECK(dev != NULL);
  guest g;
  guest_up(&g, dev, 2, 0);
  static uint8_t rx[4][OB_MAX_MESSAGE];
  for (unsigned i = 0; i < 4; i++) post1(&g, OB_QUEUE_RX, rx[i], OB_MAX_MESSAGE, true);
  struct ob_ctl_hello hello = { OB_PROTO_VERSION, 0 };
  send_message(&g, OB_CH_CONTROL, OB_CTL_HELLO, &hello, sizeof hello);
  CHECK(reap(&g, OB_QUEUE_RX) == 16);
  memcpy(&hello, rx[0] + 8, 8);
  CHECK(hello.channels & (1u << OB_CH_BATTERY));

  send_message(&g, OB_CH_BATTERY, OB_BATTERY_QUERY, NULL, 0);
  CHECK(reap(&g, OB_QUEUE_RX) == 8 + (int)sizeof(struct ob_battery_state));
  struct ob_header header;
  struct ob_battery_state state;
  memcpy(&header, rx[1], 8); memcpy(&state, rx[1] + 8, sizeof state);
  CHECK(header.channel == OB_CH_BATTERY && header.type == OB_BATTERY_STATE && header.length == sizeof state);
  CHECK(state.flags == OB_BATTERY_PRESENT && state.percent == 42 && state.temp_deci_c == 311 && state.voltage_mv == 3900 && state.current_ma == -500);
  CHECK(state.full_mah == 5000 && state.design_mah == 5000 && state.minutes == 252);

  write_node(dir, "status", "Charging\n");
  write_node(usb, "online", "1\n");
  int got = -1;
  for (int i = 0; i < 400 && got < 0; i++) { got = reap(&g, OB_QUEUE_RX); if (got < 0) usleep(5000); }
  CHECK(got == 8 + (int)sizeof(struct ob_battery_state));
  memcpy(&state, rx[2] + 8, sizeof state);
  CHECK((state.flags & (OB_BATTERY_PLUGGED | OB_BATTERY_CHARGING)) == (OB_BATTERY_PLUGGED | OB_BATTERY_CHARGING) && state.current_ma == 500);

  // A reset stops the updates: the guest is gone, nothing queues for it.
  w32(&g, 0x70, 0);
  write_node(dir, "capacity", "43\n");
  usleep(60000);
  CHECK(reap(&g, OB_QUEUE_RX) == -1);
  br_battery_close(battery);
}

// The brightness channel: the hello's bit, the state answer, a set that reaches the panel's node.
static void test_bridge_brightness(const char *tmp)
{
  char dir[400], panel[440], path[480];
  snprintf(dir, sizeof dir, "%s/backlight", tmp);
  snprintf(panel, sizeof panel, "%s/panel", dir);
  mkdir(dir, 0755); mkdir(panel, 0755);
  snprintf(path, sizeof path, "%s/max_brightness", panel);
  FILE *f = fopen(path, "w"); fputs("510\n", f); fclose(f);
  snprintf(path, sizeof path, "%s/brightness", panel);
  f = fopen(path, "w"); fputs("100\n", f); fclose(f);
  br_bright_options options = { .backlight_dir = dir, .no_als = true, .max_nits = 500 };
  br_bright *bright = br_bright_open(&options);
  CHECK(bright != NULL);
  br_bridge_config config = { .brightness = bright };
  xh_virtio *dev = br_bridge_create(0, 41, &config);
  CHECK(dev != NULL);
  guest g;
  guest_up(&g, dev, 2, 0);
  static uint8_t rx[2][OB_MAX_MESSAGE];
  for (unsigned i = 0; i < 2; i++) post1(&g, OB_QUEUE_RX, rx[i], OB_MAX_MESSAGE, true);
  struct ob_ctl_hello hello = { OB_PROTO_VERSION, 0 };
  send_message(&g, OB_CH_CONTROL, OB_CTL_HELLO, &hello, sizeof hello);
  CHECK(reap(&g, OB_QUEUE_RX) == 16);
  memcpy(&hello, rx[0] + 8, 8);
  CHECK(hello.channels == (1u << OB_CH_CONTROL | 1u << OB_CH_BRIGHTNESS));
  send_message(&g, OB_CH_BRIGHTNESS, OB_BRIGHT_QUERY, NULL, 0);
  CHECK(reap(&g, OB_QUEUE_RX) == 8 + (int)sizeof(struct ob_bright_state));
  struct ob_header header;
  struct ob_bright_state state;
  memcpy(&header, rx[1], 8); memcpy(&state, rx[1] + 8, sizeof state);
  CHECK(header.channel == OB_CH_BRIGHTNESS && header.type == OB_BRIGHT_STATE && state.flags == OB_BRIGHT_HAS_PANEL && state.max_nits == 500);
  CHECK(state.min_millinits == 500000 / 255 && state.level > 40000 && state.level < 42000);     // 100 of 255, the square root
  struct ob_bright_set set = { 65535, 0, 0 };
  send_message(&g, OB_CH_BRIGHTNESS, OB_BRIGHT_SET, &set, sizeof set);
  struct ob_bright_set shortened = { 0, 0, 0 };
  send_message(&g, OB_CH_BRIGHTNESS, OB_BRIGHT_SET, &shortened, 4);          // too short: ignored
  usleep(100000);
  CHECK(br_bright_current(bright) == 255);
  br_bright_close(bright);
  f = fopen(path, "r");
  unsigned back = 0;
  CHECK(f && fscanf(f, "%u", &back) == 1 && back == 100);
  if (f) fclose(f);
}

// ---- the overlay mode's files for an app: br_publish, the haptic request, the brightness level -------------------
static bool read_line(const char *dir, const char *name, char *line, size_t size)
{
  char path[520];
  snprintf(path, sizeof path, "%s/%s", dir, name);
  FILE *f = fopen(path, "r");
  if (!f) return false;
  bool ok = fgets(line, (int)size, f) != NULL;
  fclose(f);
  return ok;
}

static void test_publish(const char *tmp)
{
  char dir[400], line[100], path[480];
  snprintf(dir, sizeof dir, "%s/session", tmp);
  mkdir(dir, 0700);
  // br_publish: the file is there whole, a second call replaces it, no temporary file stays, names with a slash and folders that are not there fail
  CHECK(br_publish(dir, "state", "one\n") == 0 && read_line(dir, "state", line, sizeof line) && !strcmp(line, "one\n"));
  CHECK(br_publish(dir, "state", "2\n") == 0 && read_line(dir, "state", line, sizeof line) && !strcmp(line, "2\n"));
  snprintf(path, sizeof path, "%s/state.tmp", dir);
  CHECK(access(path, F_OK) != 0);
  CHECK(br_publish(dir, "a/b", "x") == -EINVAL && br_publish(dir, "", "x") == -EINVAL && br_publish("", "x", "x") == -EINVAL);
  snprintf(path, sizeof path, "%s/missing", tmp);
  CHECK(br_publish(path, "x", "x") == -ENOENT);

  // the overlay's actuator: a line "SEQ LENGTH_MS AMPLITUDE" per request, a stop is "SEQ 0 0"
  br_haptic *h = br_haptic_open_publish(dir);
  CHECK(h && read_line(dir, "haptic", line, sizeof line) && !strcmp(line, "0 0 0\n"));
  br_haptic_vib(h, 400, 1000, 0);
  br_haptic_flush(h);
  CHECK(read_line(dir, "haptic", line, sizeof line) && !strcmp(line, "1 400 255\n"));
  br_haptic_vib(h, 60000, 500, 0);                          // longer than one effect may be: cut to 10 s, the amplitude is the map's
  br_haptic_flush(h);
  unsigned seq = 0, length = 0, amplitude = 0;
  CHECK(read_line(dir, "haptic", line, sizeof line) && sscanf(line, "%u %u %u", &seq, &length, &amplitude) == 3 && seq == 2 && length == 10000 && amplitude > 100 && amplitude < 200);
  br_haptic_stop(h);
  br_haptic_flush(h);
  CHECK(read_line(dir, "haptic", line, sizeof line) && !strcmp(line, "3 0 0\n"));
  br_haptic_stop(h);                                         // nothing playing: no new line
  br_haptic_flush(h);
  CHECK(read_line(dir, "haptic", line, sizeof line) && !strcmp(line, "3 0 0\n"));
  br_haptic_vib(h, 100, 1, 0);                               // the weakest request is still an amplitude of 1 or more
  br_haptic_flush(h);
  CHECK(read_line(dir, "haptic", line, sizeof line) && sscanf(line, "%u %u %u", &seq, &length, &amplitude) == 3 && seq == 4 && length == 100 && amplitude >= 40 && amplitude <= 255);
  br_haptic_close(h);                                        // a running effect is stopped
  CHECK(read_line(dir, "haptic", line, sizeof line) && !strcmp(line, "5 0 0\n"));
  CHECK(br_haptic_open_publish(path) == NULL && br_haptic_open_publish("") == NULL);

  // through the bridge device: the guest's haptic request lands in the file
  h = br_haptic_open_publish(dir);
  br_bridge_config config = { .haptic = h };
  xh_virtio *dev = br_bridge_create(0, 46, &config);
  guest g;
  guest_up(&g, dev, 2, 0);
  struct ob_haptic_vib vib = { 250, 800, 0 };
  send_message(&g, OB_CH_HAPTIC, OB_HAPTIC_VIB, &vib, sizeof vib);
  br_haptic_flush(h);
  CHECK(read_line(dir, "haptic", line, sizeof line) && sscanf(line, "%u %u %u", &seq, &length, &amplitude) == 3 && length == 250 && amplitude > 100);
  w32(&g, 0x70, 0);                                          // a reset stops the motor
  br_haptic_flush(h);
  CHECK(read_line(dir, "haptic", line, sizeof line) && sscanf(line, "%u %u %u", &seq, &length, &amplitude) == 3 && length == 0 && amplitude == 0);
  br_haptic_close(h);

  // the brightness level: a seed from the app is where iOS starts; each level is written whole; nothing of sysfs is needed
  CHECK(br_publish(dir, "brightness", "16384\n") == 0);
  br_bright_options options = { .panel_dir = dir, .no_als = true, .no_touch = true, .max_nits = 500 };
  br_bright *bright = br_bright_open(&options);
  CHECK(bright != NULL);
  br_bright_info info;
  br_bright_info_get(bright, &info);
  CHECK(info.panel && !info.als && info.touch_nodes == 0 && info.max_brightness == BR_BRIGHT_FULL && info.saved == 16384 && info.start == 16384);
  CHECK(br_bright_level(bright) > 32000 && br_bright_level(bright) < 33500);               // the square root of a quarter: half the slider
  br_bright_set(bright, 65535, false, 0);
  for (unsigned i = 0; i < 200 && br_bright_current(bright) != 65535; i++) usleep(1000);
  CHECK(br_bright_current(bright) == 65535 && read_line(dir, "brightness", line, sizeof line) && !strcmp(line, "65535\n"));
  br_bright_set(bright, 0, false, 0);                                                      // level 0 is the floor, never 0: the panel is not turned off from here
  for (unsigned i = 0; i < 200 && br_bright_current(bright) != 1; i++) usleep(1000);
  CHECK(br_bright_current(bright) == 1 && read_line(dir, "brightness", line, sizeof line) && !strcmp(line, "1\n"));
  br_bright_set(bright, 32768, false, 0);                                                  // the slider's half: a quarter of the light
  for (unsigned i = 0; i < 200 && br_bright_current(bright) < 16000; i++) usleep(1000);
  CHECK(br_bright_current(bright) > 16000 && br_bright_current(bright) < 16500);
  CHECK(br_bright_wake(bright) == false);                                                  // lit: nothing to wake
  br_bright_set(bright, 0, false, 0);
  for (unsigned i = 0; i < 200 && br_bright_current(bright) != 1; i++) usleep(1000);
  CHECK(br_bright_wake(bright) == true);                                                   // iOS's last lit level again, as the side key gives it
  for (unsigned i = 0; i < 200 && br_bright_current(bright) < 16000; i++) usleep(1000);
  CHECK(br_bright_current(bright) > 16000 && br_bright_current(bright) < 16500);
  br_bright_close(bright);                                                                 // the start value again: the app's seed
  CHECK(read_line(dir, "brightness", line, sizeof line) && !strcmp(line, "16384\n"));
  // no seed, or a seed of 0: iOS starts from the start level (the middle of the slider), and the file says so at once
  CHECK(br_publish(dir, "brightness", "0\n") == 0);
  bright = br_bright_open(&options);
  CHECK(bright != NULL && read_line(dir, "brightness", line, sizeof line) && !strcmp(line, "16384\n"));        // 50% on the squared curve
  br_bright_close(bright);
  snprintf(path, sizeof path, "%s/missing", tmp);
  options.panel_dir = path;                                                                // a folder that is not there: no panel, no light sensor: no bridge
  CHECK(br_bright_open(&options) == NULL);
}

static rx_record wire;
static br_net *wire_net;
static br_net_rx_fn guest_rx;
static void *guest_rx_ctx;
static int wire_pair[2];
static br_net *open_wire(const br_net_config *c, br_net_rx_fn rx, void *ctx)
{
  guest_rx = rx; guest_rx_ctx = ctx;
  if (socketpair(AF_UNIX, SOCK_DGRAM, 0, wire_pair)) return NULL;
  return wire_net = br_net_open_fd(c, wire_pair[0], rx, ctx);
}

typedef struct { guest *g; uint8_t *buffer; } late_post;
static void *post_later(void *arg)
{
  late_post *l = arg;
  usleep(10000);
  post1(l->g, 0, l->buffer, 2048, true);
  return NULL;
}

static void test_net_device(void)
{
  br_net_config c;
  br_net_config_defaults(&c);
  memcpy(c.guest_mac, "\x02\xd7\x01\x02\x03\x04", 6);
  xh_virtio *dev = br_virtio_net_create(0, 41, &c, open_wire);
  CHECK(dev != NULL && wire_net != NULL);
  guest g;
  guest_up(&g, dev, 2, 1u << 5);
  CHECK(r32(&g, 0x008) == 1 && (r32(&g, 0x100) & 0xffffff) == 0x01d702);        // the MAC in the configuration space
  static uint8_t rxbuf[2][2048], tx[12 + 64];
  post1(&g, 0, rxbuf[0], 2048, true);
  post1(&g, 0, rxbuf[1], 2048, true);
  // Guest to wire: the 12-byte header is taken off.
  for (unsigned i = 0; i < 64; i++) tx[12 + i] = (uint8_t)i;
  post1(&g, 1, tx, sizeof tx, false);
  CHECK(reap(&g, 1) == 0);
  uint8_t seen[200];
  CHECK(recv(wire_pair[1], seen, sizeof seen, 0) == 64 && seen[13] == 13);
  // Wire to guest: a header with num_buffers = 1, then the frame.
  CHECK(send(wire_pair[1], seen, 60, 0) == 60);
  for (unsigned i = 0; i < 2000 && g.q[0].used.idx == 0; i++) usleep(1000);
  CHECK(reap(&g, 0) == 72 && rxbuf[0][10] == 1 && rxbuf[0][11] == 0 && rxbuf[0][12 + 13] == 13);
  // DHCP from the guest is answered into its receive queue.
  static uint8_t dhcp[12 + 342];
  make_dhcp(dhcp + 12, 1, 5);
  post1(&g, 1, dhcp, sizeof dhcp, false);
  CHECK(reap(&g, 1) == 0 && reap(&g, 0) >= 12 + 342 && rxbuf[1][12 + 42] == 2);
  // No buffer posted: the frame is dropped, nothing breaks.
  CHECK(send(wire_pair[1], seen, 60, 0) == 60);
  usleep(20000);
  CHECK(reap(&g, 0) == -1);
  // A frame of the Wi-Fi station's own type (0x88b5) is not dropped at once: it waits for a buffer. One posted 10 ms
  // later takes it; with none, it is dropped after the wait (50 ms).
  static uint8_t control[60];
  control[12] = 0x88; control[13] = 0xb5; control[14] = 0x77;
  late_post late = { &g, rxbuf[0] };
  pthread_t poster;
  CHECK(pthread_create(&poster, NULL, post_later, &late) == 0);
  guest_rx(guest_rx_ctx, control, sizeof control);
  pthread_join(poster, NULL);
  CHECK(reap(&g, 0) == 72 && rxbuf[0][12 + 12] == 0x88 && rxbuf[0][12 + 14] == 0x77);
  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  guest_rx(guest_rx_ctx, control, sizeof control);
  clock_gettime(CLOCK_MONOTONIC, &t1);
  CHECK(reap(&g, 0) == -1 && (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000 >= 40);
  (void)wire;
  br_net_close(wire_net);
  close(wire_pair[1]);
}

typedef struct { unsigned starts[2], stops[2], frames, volumes, raw, steps; int16_t first; } fake_sound;
static int fs_start(void *ctx, bool output, unsigned rate, unsigned channels) { fake_sound *s = ctx; s->starts[output]++; return rate == 48000 && channels == (output ? 2u : 1u) ? 0 : -1; }
static int fs_stop(void *ctx, bool output) { ((fake_sound *)ctx)->stops[output]++; return 0; }
static int fs_write(void *ctx, const int16_t *pcm, unsigned frames) { fake_sound *s = ctx; if (!s->frames) s->first = pcm[0]; s->frames += frames; return (int)frames; }
static int fs_read(void *ctx, int16_t *pcm, unsigned frames) { (void)ctx; usleep(2000); for (unsigned i = 0; i < frames; i++) pcm[i] = (int16_t)(100 + i); return (int)frames; }
static void fs_volume(void *ctx, unsigned raw, unsigned steps) { fake_sound *s = ctx; s->volumes++; s->raw = raw; s->steps = steps; }
static const br_audio_backend fake_sound_backend = { fs_start, fs_stop, fs_write, fs_read, NULL, fs_volume };
static const br_audio_backend fake_sound_no_volume = { fs_start, fs_stop, fs_write, fs_read, NULL, NULL };

static uint32_t snd_control(guest *g, void *request, uint32_t request_size, void *reply, uint32_t reply_size)
{
  void *bufs[2] = { request, reply };
  uint32_t lens[2] = { request_size, reply_size };
  bool writable[2] = { false, true };
  uint32_t status = 0;
  post(g, 0, bufs, lens, writable, 2);
  CHECK(reap(g, 0) >= 4);
  memcpy(&status, reply, 4);
  return status;
}

static void test_snd_device(void)
{
  fake_sound sound = { 0 };
  xh_virtio *dev = br_virtio_snd_create(0, 42, &fake_sound_backend, &sound);
  guest g;
  guest_up(&g, dev, 4, 0);
  CHECK(r32(&g, 0x008) == 25 && r32(&g, 0x104) == 2);
  static uint8_t reply[4 + 2 * 32];
  uint32_t query[4] = { 0x0100, 0, 2, 32 };
  CHECK(snd_control(&g, query, sizeof query, reply, sizeof reply) == 0x8000);
  CHECK(reply[4 + 24] == 0 && reply[4 + 25] == 2 && reply[4 + 32 + 24] == 1 && reply[4 + 32 + 26] == 1);      // output stereo, input mono
  uint64_t formats;
  memcpy(&formats, reply + 4 + 8, 8);
  CHECK(formats == 1ull << 5);
  struct { uint32_t code, stream, buffer, period, features; uint8_t channels, format, rate, pad; } params = { 0x0101, 0, 15360, 960, 0, 2, 5, 7, 0 };
  CHECK(snd_control(&g, &params, sizeof params, reply, 4) == 0x8000);
  params.rate = 6;                                              // 44.1 kHz: not offered
  CHECK(snd_control(&g, &params, sizeof params, reply, 4) == 0x8002);
  params.rate = 7; params.stream = 1; params.channels = 1;
  CHECK(snd_control(&g, &params, sizeof params, reply, 4) == 0x8000);
  uint32_t command[2] = { 0x0102, 0 };
  CHECK(snd_control(&g, command, sizeof command, reply, 4) == 0x8000);
  command[0] = 0x0104;
  CHECK(snd_control(&g, command, sizeof command, reply, 4) == 0x8000 && sound.starts[1] == 1);
  command[1] = 7;
  CHECK(snd_control(&g, command, sizeof command, reply, 4) == 0x8001);

  // One output period.
  static uint32_t stream_id = 0, status[2];
  static int16_t period[480];
  for (unsigned i = 0; i < 480; i++) period[i] = (int16_t)(i + 1);
  void *bufs[3] = { &stream_id, period, status };
  uint32_t lens[3] = { 4, sizeof period, 8 };
  bool writable[3] = { false, false, true };
  post(&g, 2, bufs, lens, writable, 3);
  CHECK(reap(&g, 2) == 8 && status[0] == 0x8000 && sound.frames == 240 && sound.first == 1);

  // Capture: posted buffers come back holding a period each.
  static uint32_t in_stream = 1, in_status[2][2];
  static int16_t in_data[2][240];
  for (unsigned i = 0; i < 2; i++) {
    void *b[3] = { &in_stream, in_data[i], in_status[i] };
    uint32_t l[3] = { 4, 480, 8 };
    bool w[3] = { false, true, true };
    post(&g, 3, b, l, w, 3);
  }
  command[0] = 0x0104; command[1] = 1;
  CHECK(snd_control(&g, command, sizeof command, reply, 4) == 0x8000 && sound.starts[0] == 1);
  for (unsigned i = 0; i < 2000 && g.q[3].used.idx < 2; i++) usleep(1000);
  CHECK(reap(&g, 3) == 488 && in_data[0][0] == 100 && in_data[0][239] == 339 && in_status[0][0] == 0x8000);
  command[0] = 0x0105;
  CHECK(snd_control(&g, command, sizeof command, reply, 4) == 0x8000 && sound.stops[0] == 1);
  command[1] = 0;
  CHECK(snd_control(&g, command, sizeof command, reply, 4) == 0x8000 && sound.stops[1] == 1);
  // A period for a stopped stream is acknowledged and not played.
  post(&g, 2, bufs, lens, writable, 3);
  CHECK(reap(&g, 2) == 8 && sound.frames == 240);

  // The Speaker's volume: the word behind the configuration says the back end carries it; raw of steps goes to it,
  // and nothing a range cannot hold, no other offset or width.
  CHECK(r32(&g, 0x10c) == 0 && r32(&g, 0x110) == 0x314c4f56 && r32(&g, 0x114) == 0);
  w32(&g, 0x110, 58u << 16 | 29);
  CHECK(sound.volumes == 1 && sound.raw == 29 && sound.steps == 58);
  w32(&g, 0x110, 58u << 16 | 0);
  CHECK(sound.volumes == 2 && sound.raw == 0 && sound.steps == 58);
  w32(&g, 0x110, 58u << 16 | 59);                               // above its range
  w32(&g, 0x110, 29);                                           // no range
  w32(&g, 0x10c, 58u << 16 | 29);                               // not the word
  xh_virtio_mmio_write(dev, 0x110, 2, 58u << 16 | 29);          // not a whole word
  CHECK(sound.volumes == 2);
  fake_sound quiet = { 0 };                                     // a back end without a volume: the word reads 0, a write goes nowhere
  xh_virtio *plain = br_virtio_snd_create(0, 43, &fake_sound_no_volume, &quiet);
  guest g2;
  guest_up(&g2, plain, 4, 0);
  CHECK(r32(&g2, 0x104) == 2 && r32(&g2, 0x110) == 0);
  w32(&g2, 0x110, 58u << 16 | 29);
  CHECK(quiet.volumes == 0);

  void *ctx;
  const br_audio_backend *null = br_audio_null(&ctx);
  CHECK(null->start(ctx, true, 48000, 2) == 0 && null->write(ctx, period, 240) == 240 && !null->volume);
}

// The stand-in controller (bt/hci_sim.c): what bluetoothd's first commands get back.
typedef struct { unsigned packets, states, reports; int state; uint8_t last[260]; size_t length; } sim_record;
static void sr_rx(void *ctx, uint8_t type, const uint8_t *packet, size_t length)
{
  sim_record *r = ctx;
  if (type != 4) return;
  r->packets++;
  if (packet[0] == 0x3e) { r->reports++; return; }
  r->length = length < sizeof r->last ? length : sizeof r->last;
  memcpy(r->last, packet, r->length);
}
static void sr_state(void *ctx, int state) { sim_record *r = ctx; r->states++; r->state = state; }

static void test_bt_sim(void)
{
  sim_record r = { 0 };
  br_hci_sim_set_address((const uint8_t *)"\x02\x0e\x10\xaa\xbb\xcc");
  br_hci *h = br_hci_open_sim(sr_rx, sr_state, &r);
  CHECK(h != NULL);
  static const uint8_t reset[] = { 0x03, 0x0c, 0x00 }, version[] = { 0x01, 0x10, 0x00 }, addr[] = { 0x09, 0x10, 0x00 };
  static const uint8_t vendor[] = { 0x48, 0xfc, 0x01, 0x0d }, commands[] = { 0x02, 0x10, 0x00 }, inquiry[] = { 0x01, 0x04, 0x05, 0x33, 0x8b, 0x9e, 0x08, 0x00 };
  static const uint8_t scan[] = { 0x0c, 0x20, 0x02, 0x01, 0x00 }, extscan[] = { 0x42, 0x20, 0x06, 0x01, 0x00, 0, 0, 0, 0 }, ext_feat[] = { 0x04, 0x10, 0x01, 0x01 };
  CHECK(br_hci_send(h, 1, reset, 3) == -ENOTCONN);                    // not open yet
  CHECK(br_hci_open(h) == 0 && r.states == 1 && r.state == 1);       // ready at once
  CHECK(br_hci_send(h, 1, reset, 3) == 0 && r.length == 6 && !memcmp(r.last, "\x0e\x04\x01\x03\x0c\x00", 6));
  CHECK(br_hci_send(h, 1, version, 3) == 0 && r.length == 14 && r.last[1] == 12 && r.last[5] == 0 && r.last[6] == 0x0d && r.last[10] == 0x1d);
  CHECK(br_hci_send(h, 1, addr, 3) == 0 && r.length == 12 && !memcmp(r.last + 6, "\xcc\xbb\xaa\x10\x0e\x02", 6));   // little-endian
  CHECK(br_hci_send(h, 1, commands, 3) == 0 && r.length == 70 && r.last[6] == 0xff && r.last[69] == 0xff);
  CHECK(br_hci_send(h, 1, ext_feat, 4) == 0 && r.length == 16 && r.last[6] == 1 && r.last[7] == 2);
  CHECK(br_hci_send(h, 1, vendor, 4) == 0 && r.length == 6 && r.last[5] == 0x01);   // Unknown HCI Command, as a Qualcomm chip
  unsigned before = r.packets;
  CHECK(br_hci_send(h, 1, inquiry, 8) == 0 && r.packets == before + 2 && r.last[0] == 0x01);   // Command Status, Inquiry Complete
  CHECK(br_hci_send(h, 1, scan, 5) == 0 && r.reports == 1 && r.last[0] == 0x0e);     // a legacy LE scan hears one device
  CHECK(br_hci_send(h, 1, extscan, 9) == 0 && r.reports == 2);                        // and an extended one
  br_hci_close(h);
  CHECK(r.state == 0);
  br_hci_destroy(h);
}


// ---- the baseband channel: bridge device + br_baseband + the canned endpoint --------------------------------------
static void send_bb(guest *g, uint16_t type, uint32_t iface, const void *bytes, uint32_t n)
{
  uint8_t buf[600];
  memcpy(buf, &iface, 4);
  if (n) memcpy(buf + 4, bytes, n);
  send_message(g, OB_CH_BASEBAND, type, buf, 4 + n);
}

static void test_baseband(void)
{
  br_baseband_config bc = { .mode = BR_BB_SIM };
  br_bridge_config config = { .baseband = &bc };
  xh_virtio *dev = br_bridge_create(0, 43, &config);
  CHECK(dev != NULL);
  guest g;
  guest_up(&g, dev, 2, 0);
  static uint8_t rx[12][OB_MAX_MESSAGE];
  for (unsigned i = 0; i < 12; i++) post1(&g, OB_QUEUE_RX, rx[i], OB_MAX_MESSAGE, true);
  struct ob_ctl_hello hello = { OB_PROTO_VERSION, 0 };
  send_message(&g, OB_CH_CONTROL, OB_CTL_HELLO, &hello, sizeof hello);
  CHECK(reap(&g, OB_QUEUE_RX) == 16);
  memcpy(&hello, rx[0] + 8, 8);
  CHECK(hello.channels & (1u << OB_CH_BASEBAND));
  unsigned used = 1;
  struct ob_header h;
  struct ob_bb_state st;

  send_bb(&g, OB_BB_OPEN, OB_BB_IF_DIAG, NULL, 0);               // an idle interface opens and reports the link up
  CHECK(reap(&g, OB_QUEUE_RX) == 8 + (int)sizeof st);
  memcpy(&h, rx[used], 8); memcpy(&st, rx[used] + 8, sizeof st); used++;
  CHECK(h.channel == OB_CH_BASEBAND && h.type == OB_BB_STATE && st.link == OB_BB_LINK_UP && st.stage == OB_BB_STAGE_AMSS);
  send_bb(&g, OB_BB_DATA, OB_BB_IF_DIAG, "abc", 3);                // and swallows what is written
  CHECK(reap(&g, OB_QUEUE_RX) == -1);

  send_bb(&g, OB_BB_OPEN, OB_BB_IF_QMUX1, NULL, 0);
  CHECK(reap(&g, OB_QUEUE_RX) == 8 + (int)sizeof st);
  used++;
  // QMUX CTL Get Version Info (0x21): marker, length 11, control point, service 0, client 0; CTL flags 0, txn 1, msg 0x21, length 0.
  static const uint8_t version_info[] = { 0x01, 0x0b, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x21, 0x00, 0x00, 0x00 };
  send_bb(&g, OB_BB_DATA, OB_BB_IF_QMUX1, version_info, sizeof version_info);
  int got = -1;                                                    // the answer leaves from the proxy's reader thread
  for (int i = 0; i < 400 && got < 0; i++) { got = reap(&g, OB_QUEUE_RX); if (got < 0) usleep(5000); }
  CHECK(got > 8 + 4 + 12);
  memcpy(&h, rx[used], 8);
  uint32_t iface;
  memcpy(&iface, rx[used] + 8, 4);
  CHECK(h.channel == OB_CH_BASEBAND && h.type == OB_BB_DATA && iface == OB_BB_IF_QMUX1);
  CHECK(rx[used][12] == 0x01 && rx[used][15] == 0x80 && rx[used][16] == 0);      // a QMUX frame from the service side, CTL
  used++;
  send_bb(&g, OB_BB_DATA, OB_BB_IF_QMUX2, version_info, sizeof version_info);    // not open: dropped
  CHECK(reap(&g, OB_QUEUE_RX) == -1);
  send_bb(&g, OB_BB_CLOSE, OB_BB_IF_QMUX1, NULL, 0);
  send_bb(&g, OB_BB_DATA, OB_BB_IF_QMUX1, version_info, sizeof version_info);    // closed: dropped
  CHECK(reap(&g, OB_QUEUE_RX) == -1);
  send_message(&g, OB_CH_BASEBAND, OB_BB_OPEN, "x", 1);          // too short: ignored
  CHECK(reap(&g, OB_QUEUE_RX) == -1);
  send_message(&g, OB_CH_BASEBAND, OB_BB_QUERY, NULL, 0);
  CHECK(reap(&g, OB_QUEUE_RX) == 8 + (int)sizeof st);
}

static void test_baseband_off(void)
{
  br_bridge_config config = { 0 };
  xh_virtio *dev = br_bridge_create(0, 44, &config);
  guest g;
  guest_up(&g, dev, 2, 0);
  static uint8_t rx[2][OB_MAX_MESSAGE];
  post1(&g, OB_QUEUE_RX, rx[0], OB_MAX_MESSAGE, true);
  struct ob_ctl_hello hello = { OB_PROTO_VERSION, 0 };
  send_message(&g, OB_CH_CONTROL, OB_CTL_HELLO, &hello, sizeof hello);
  CHECK(reap(&g, OB_QUEUE_RX) == 16);
  memcpy(&hello, rx[0] + 8, 8);
  CHECK(!(hello.channels & (1u << OB_CH_BASEBAND)));            // no baseband configured: the guest publishes nothing
}

static int bb_frames;
static void bb_count(void *ctx, uint16_t type, const void *payload, size_t length) { (void)ctx; (void)payload; (void)length; if (type == OB_BB_DATA) bb_frames++; }

static void test_baseband_direct(void)
{
  CHECK(br_baseband_create(&(br_baseband_config){ .mode = BR_BB_OFF }, bb_count, NULL) == NULL);
  br_baseband *b = br_baseband_create(&(br_baseband_config){ .mode = BR_BB_SIM }, bb_count, NULL);
  uint32_t qmux2 = OB_BB_IF_QMUX2;
  br_baseband_from_guest(b, OB_BB_OPEN, (const uint8_t *)&qmux2, 4);
  uint8_t msg[4 + 12] = { OB_BB_IF_QMUX2, 0, 0, 0, 0x01, 0x0b, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x21, 0x00, 0x00, 0x00 };
  br_baseband_from_guest(b, OB_BB_DATA, msg, sizeof msg);
  for (int i = 0; i < 400 && !bb_frames; i++) usleep(5000);          // the answer leaves from the proxy's reader thread
  br_baseband_from_guest(b, 99, msg, sizeof msg);
  br_baseband_from_guest(b, OB_BB_DATA, msg, 2);
  br_bb_stats stats;
  br_baseband_stats(b, &stats);
  CHECK(bb_frames == 1 && stats.opens == 1 && stats.frames_to_modem == 1 && stats.frames_to_guest == 1 && stats.bad_messages == 2);
  br_baseband_reset(b);
  br_baseband_from_guest(b, OB_BB_DATA, msg, sizeof msg);        // reset closed it
  br_baseband_stats(b, &stats);
  CHECK(stats.frames_to_modem == 1 && stats.bad_messages == 3);
  usleep(50000);
  br_baseband_destroy(b);
}

// The data interfaces: a packet of the guest's pdp_ip<unit> (OB_BB_PACKET) leaves on that unit's link as it is, a packet of
// the link comes back as OB_BB_PACKET with the unit; a unit with no link and a baseband with no data link drop it.
static int data_far = -1, data_near = -1;
static int data_open(void *ctx, unsigned unit)
{
  (void)ctx;
  if (unit != 2) return -1;
  int fd = data_near;
  data_near = -1;
  return fd;
}
static struct { int count; unsigned unit; size_t length; uint8_t first; } data_got;
static void bb_packet(void *ctx, uint16_t type, const void *payload, size_t length)
{
  (void)ctx;
  if (type != OB_BB_PACKET || length < 5) return;
  struct ob_bb_packet hdr;
  memcpy(&hdr, payload, sizeof hdr);
  data_got.unit = hdr.unit;
  data_got.length = length - sizeof hdr;
  data_got.first = ((const uint8_t *)payload)[sizeof hdr];
  __atomic_add_fetch(&data_got.count, 1, __ATOMIC_RELEASE);
}

static void test_baseband_data(void)
{
  int pair[2];
  CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0);
  data_near = pair[0];
  data_far = pair[1];
  br_baseband *b = br_baseband_create(&(br_baseband_config){ .mode = BR_BB_SIM, .open_data = data_open }, bb_packet, NULL);
  CHECK(b != NULL);
  uint8_t msg[4 + 40] = { 2, 0, 0, 0, 0x45 }, in[64], back[28] = { 0x60 };
  br_baseband_from_guest(b, OB_BB_PACKET, msg, sizeof msg);
  CHECK(recv(data_far, in, sizeof in, 0) == 40 && in[0] == 0x45);
  CHECK(send(data_far, back, sizeof back, 0) == 28);
  for (int i = 0; i < 400 && !__atomic_load_n(&data_got.count, __ATOMIC_ACQUIRE); i++) usleep(5000);
  CHECK(data_got.count == 1 && data_got.unit == 2 && data_got.length == 28 && data_got.first == 0x60);
  msg[0] = 3;
  br_baseband_from_guest(b, OB_BB_PACKET, msg, sizeof msg);       // no link for this unit
  msg[0] = 99;
  br_baseband_from_guest(b, OB_BB_PACKET, msg, sizeof msg);       // no such unit
  br_bb_stats stats;
  br_baseband_stats(b, &stats);
  CHECK(stats.packets_from_guest == 3 && stats.bad_messages == 0);
  br_baseband_destroy(b);
  close(data_far);
  b = br_baseband_create(&(br_baseband_config){ .mode = BR_BB_SIM }, bb_packet, NULL);
  msg[0] = 2;
  br_baseband_from_guest(b, OB_BB_PACKET, msg, sizeof msg);       // the canned endpoint has no data link
  br_baseband_stats(b, &stats);
  CHECK(stats.packets_from_guest == 1 && data_got.count == 1);
  br_baseband_destroy(b);
}

// The checksums the data bridge completes (baseband/celldata.c). A DNS answer as the S25 Ultra's rmnet_data7 handed it over
// (2026-11-18, oneios-probe\zc\csumvec.py from cell-1150.pcap): its UDP checksum field held the pseudo-header sum 0x1c2b;
// the modem's own frame had 0xf28c. And a made-up IPv6 TCP SYN|ACK with its pseudo-header sum in the field.
static const uint8_t cd_udp4_partial[230] = {
  0x45, 0x88, 0x00, 0xe6, 0x51, 0x70, 0x40, 0x00, 0xf6, 0x11, 0x16, 0xc7, 0xc3, 0xaf, 0x27, 0x3c,
  0x0a, 0x63, 0x25, 0xf9, 0x00, 0x35, 0xe2, 0xe5, 0x00, 0xd2, 0x1c, 0x2b, 0xfd, 0x7d, 0x81, 0x80,
  0x00, 0x01, 0x00, 0x05, 0x00, 0x00, 0x00, 0x00, 0x03, 0x62, 0x61, 0x67, 0x06, 0x69, 0x74, 0x75,
  0x6e, 0x65, 0x73, 0x05, 0x61, 0x70, 0x70, 0x6c, 0x65, 0x03, 0x63, 0x6f, 0x6d, 0x00, 0x00, 0x01,
  0x00, 0x01, 0xc0, 0x0c, 0x00, 0x05, 0x00, 0x01, 0x00, 0x00, 0x24, 0xa2, 0x00, 0x25, 0x07, 0x62,
  0x61, 0x67, 0x2d, 0x63, 0x64, 0x6e, 0x0c, 0x69, 0x74, 0x75, 0x6e, 0x65, 0x73, 0x2d, 0x61, 0x70,
  0x70, 0x6c, 0x65, 0x03, 0x63, 0x6f, 0x6d, 0x06, 0x61, 0x6b, 0x61, 0x64, 0x6e, 0x73, 0x03, 0x6e,
  0x65, 0x74, 0x00, 0xc0, 0x32, 0x00, 0x05, 0x00, 0x01, 0x00, 0x00, 0x02, 0x4e, 0x00, 0x0d, 0x0a,
  0x62, 0x61, 0x67, 0x2d, 0x63, 0x64, 0x6e, 0x2d, 0x6c, 0x62, 0xc0, 0x3a, 0xc0, 0x63, 0x00, 0x05,
  0x00, 0x01, 0x00, 0x00, 0x00, 0x8f, 0x00, 0x17, 0x03, 0x62, 0x61, 0x67, 0x06, 0x69, 0x74, 0x75,
  0x6e, 0x65, 0x73, 0x01, 0x67, 0x07, 0x61, 0x61, 0x70, 0x6c, 0x69, 0x6d, 0x67, 0xc0, 0x1d, 0xc0,
  0x7c, 0x00, 0x05, 0x00, 0x01, 0x00, 0x00, 0x00, 0x07, 0x00, 0x1b, 0x02, 0x68, 0x33, 0x04, 0x61,
  0x70, 0x69, 0x73, 0x05, 0x61, 0x70, 0x70, 0x6c, 0x65, 0x03, 0x6d, 0x61, 0x70, 0x06, 0x66, 0x61,
  0x73, 0x74, 0x6c, 0x79, 0xc0, 0x52, 0xc0, 0x9f, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x3c,
  0x00, 0x04, 0x92, 0x4b, 0x7b, 0x06,
};
static const uint8_t cd_tcp6_partial[60] = {
  0x60, 0x00, 0x00, 0x00, 0x00, 0x14, 0x06, 0x40, 0x2a, 0x01, 0x02, 0xe8, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x2a, 0x00, 0x14, 0x50, 0x40, 0x01, 0x08, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x0e, 0x01, 0xbb, 0xc7, 0x38, 0x11, 0x22, 0x33, 0x44,
  0x55, 0x66, 0x77, 0x88, 0x50, 0x12, 0xff, 0xff, 0xd3, 0x63, 0x00, 0x00,
};

static void test_celldata_checksum(void)
{
  uint8_t p[256];
  memcpy(p, cd_udp4_partial, sizeof cd_udp4_partial);
  CHECK(br_cd_complete_checksum(p, sizeof cd_udp4_partial) == 1);
  CHECK(p[26] == 0xf2 && p[27] == 0x8c);                                       // the modem's own value
  CHECK(!memcmp(p, cd_udp4_partial, 26) && !memcmp(p + 28, cd_udp4_partial + 28, sizeof cd_udp4_partial - 28));
  CHECK(br_cd_complete_checksum(p, sizeof cd_udp4_partial) == 1 && p[26] == 0xf2 && p[27] == 0x8c);   // a right one stays
  memcpy(p, cd_tcp6_partial, sizeof cd_tcp6_partial);
  CHECK(br_cd_complete_checksum(p, sizeof cd_tcp6_partial) == 1 && p[56] == 0x02 && p[57] == 0x41);
  // left alone: a fragment, a truncated packet, ICMP, an IPv6 extension header, not IP
  memcpy(p, cd_udp4_partial, sizeof cd_udp4_partial);
  p[6] = 0x20;                                                                 // more fragments
  CHECK(br_cd_complete_checksum(p, sizeof cd_udp4_partial) == 0 && p[26] == 0x1c && p[27] == 0x2b);
  memcpy(p, cd_udp4_partial, sizeof cd_udp4_partial);
  CHECK(br_cd_complete_checksum(p, 100) == 0 && p[26] == 0x1c);               // shorter than its total length
  p[9] = 1;
  CHECK(br_cd_complete_checksum(p, sizeof cd_udp4_partial) == 0);
  memcpy(p, cd_tcp6_partial, sizeof cd_tcp6_partial);
  p[6] = 0;                                                                    // hop-by-hop options first
  CHECK(br_cd_complete_checksum(p, sizeof cd_tcp6_partial) == 0 && p[56] == 0xd3);
  p[0] = 0x00;
  CHECK(br_cd_complete_checksum(p, sizeof cd_tcp6_partial) == 0);
  // a UDP sum that comes out 0 is sent as 0xffff: 20 + 8 bytes, the payload chosen so the sum folds to 0xffff
  uint8_t z[28] = { 0x45, 0, 0, 28, 0, 0, 0x40, 0, 64, 17, 0, 0, 10, 0, 0, 1, 10, 0, 0, 2, 0, 1, 0, 2, 0, 8, 0, 0 };
  // pseudo header (10.0.0.1, 10.0.0.2, UDP, 8) + destination port 2 + length 8; the source port tops it up to 0xffff
  uint32_t s = 0x0a00 + 0x0001 + 0x0a00 + 0x0002 + 17 + 8 + 0x0002 + 0x0008;
  uint16_t port = (uint16_t)(0xffff - s);
  z[20] = (uint8_t)(port >> 8);
  z[21] = (uint8_t)port;
  CHECK(br_cd_complete_checksum(z, sizeof z) == 1 && z[26] == 0xff && z[27] == 0xff);
}

// Coalesced packets from the modem link cut back into the ones they were made of (celldata.c br_cd_split).
static uint8_t cd_seg[8][1500];
static size_t cd_seg_len[8];
static unsigned cd_segs;
static void cd_collect(void *ctx, const uint8_t *s, size_t n)
{
  (void)ctx;
  if (cd_segs < 8 && n <= sizeof cd_seg[0]) { memcpy(cd_seg[cd_segs], s, n); cd_seg_len[cd_segs] = n; }
  cd_segs++;
}
static uint16_t cd_fold(const uint8_t *p, size_t n, uint32_t s)
{
  for (; n > 1; p += 2, n -= 2) s += (uint32_t)p[0] << 8 | p[1];
  if (n) s += (uint32_t)p[0] << 8;
  while (s >> 16) s = (s & 0xffff) + (s >> 16);
  return (uint16_t)s;
}
// 1 when the TCP or UDP checksum of an IPv4 (20-byte header) or IPv6 packet of n bytes checks.
static int cd_l4_ok(const uint8_t *p, size_t n)
{
  size_t l3 = p[0] >> 4 == 4 ? 20 : 40;
  uint32_t s = l3 == 20 ? cd_fold(p + 12, 8, 0) : cd_fold(p + 8, 32, 0);
  s += (uint32_t)(l3 == 20 ? p[9] : p[6]) + (uint32_t)(n - l3);
  return cd_fold(p + l3, n - l3, s) == 0xffff;
}
// A UDP packet of coalesced datagrams (443 -> 64239), the length fields covering all, checksum field left 0.
static size_t cd_build_udp(uint8_t *p, int v6, size_t payload)
{
  size_t l3 = v6 ? 40 : 20, total = l3 + 8 + payload;
  memset(p, 0, l3 + 8);
  if (v6) {
    p[0] = 0x60; p[4] = (uint8_t)((total - 40) >> 8); p[5] = (uint8_t)(total - 40); p[6] = 17; p[7] = 64;
    memcpy(p + 8, cd_tcp6_partial + 8, 32);
  } else {
    const uint8_t ip[20] = { 0x45, 0, (uint8_t)(total >> 8), (uint8_t)total, 0x12, 0x34, 0x40, 0, 64, 17, 0, 0,
                             17, 253, 73, 208, 10, 1, 2, 3 };
    memcpy(p, ip, 20);
  }
  uint8_t *u = p + l3;
  u[0] = 0x01; u[1] = 0xbb; u[2] = 0xfa; u[3] = 0xef;
  u[4] = (uint8_t)((total - l3) >> 8); u[5] = (uint8_t)(total - l3);
  for (size_t i = 0; i < payload; i++) p[l3 + 8 + i] = (uint8_t)(i * 13 + i / 241);
  return total;
}
static uint32_t cd_be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
// A TCP packet as the modem link hands a coalesced one: checksum field left 0 (the reader cuts what Linux took unchecked).
static size_t cd_build_tcp(uint8_t *p, int v6, size_t opts, size_t payload, uint32_t seq, uint8_t flags)
{
  size_t l3 = v6 ? 40 : 20, hdr = l3 + 20 + opts, total = hdr + payload;
  memset(p, 0, hdr);
  if (v6) {
    p[0] = 0x60; p[4] = (uint8_t)((total - 40) >> 8); p[5] = (uint8_t)(total - 40); p[6] = 6; p[7] = 64;
    memcpy(p + 8, cd_tcp6_partial + 8, 32);
  } else {
    const uint8_t ip[20] = { 0x45, 0, (uint8_t)(total >> 8), (uint8_t)total, 0xff, 0xfe, 0x40, 0, 64, 6, 0, 0,
                             17, 253, 73, 208, 10, 1, 2, 3 };
    memcpy(p, ip, 20);
  }
  uint8_t *t = p + l3;
  t[0] = 0x01; t[1] = 0xbb; t[2] = 0xc7; t[3] = 0x38;
  t[4] = (uint8_t)(seq >> 24); t[5] = (uint8_t)(seq >> 16); t[6] = (uint8_t)(seq >> 8); t[7] = (uint8_t)seq;
  t[8] = 1; t[9] = 2; t[10] = 3; t[11] = 4;
  t[12] = (uint8_t)((20 + opts) / 4 << 4); t[13] = flags; t[14] = 0x7f; t[15] = 0xff;
  for (size_t i = 0; i < opts; i++) t[20 + i] = i < 2 ? 1 : (uint8_t)(i * 7);
  for (size_t i = 0; i < payload; i++) p[hdr + i] = (uint8_t)(i * 31 + i / 251);
  return total;
}

static void test_celldata_split(void)
{
  static uint8_t p[9000];
  // IPv4 with timestamps, 6 segments of 1388 in one (the largest the S25's IPA made, 8380 bytes), sequence and id wrapping
  size_t n = cd_build_tcp(p, 0, 12, 6 * 1388, 0xfffff000u, 0x80 | 0x10 | 0x08 | 0x01);
  CHECK(n == 8380);
  cd_segs = 0;
  CHECK(br_cd_split(p, n, BR_CD_GUEST_MTU, 0, cd_collect, NULL) == 6 && cd_segs == 6);
  for (unsigned i = 0; i < 6 && cd_segs == 6; i++) {
    const uint8_t *s = cd_seg[i];
    CHECK(cd_seg_len[i] == 1440 && (s[2] << 8 | s[3]) == 1440);
    CHECK((unsigned)(s[4] << 8 | s[5]) == ((0xfffeu + i) & 0xffffu));
    CHECK(cd_fold(s, 20, 0) == 0xffff);                                       // IPv4 header checksum
    CHECK(cd_l4_ok(s, 1440));
    CHECK(cd_be32(s + 24) == 0xfffff000u + i * 1388u);
    CHECK(s[33] == (i == 0 ? 0x90 : i == 5 ? 0x19 : 0x10));                    // CWR first, PSH and FIN last
    CHECK(!memcmp(s, p, 2) && !memcmp(s + 6, p + 6, 4) && !memcmp(s + 12, p + 12, 8));
    CHECK(!memcmp(s + 20, p + 20, 4) && !memcmp(s + 28, p + 28, 5) && !memcmp(s + 34, p + 34, 2) && !memcmp(s + 38, p + 38, 14));
    CHECK(!memcmp(s + 52, p + 52 + i * 1388, 1388));
  }
  // IPv6 without options, 3333 bytes: three of 1111
  n = cd_build_tcp(p, 1, 0, 3333, 0x10, 0x18);
  CHECK(n == 3393);
  cd_segs = 0;
  CHECK(br_cd_split(p, n, BR_CD_GUEST_MTU, 0, cd_collect, NULL) == 3 && cd_segs == 3);
  for (unsigned i = 0; i < 3 && cd_segs == 3; i++) {
    const uint8_t *s = cd_seg[i];
    CHECK(cd_seg_len[i] == 1171 && (s[4] << 8 | s[5]) == 1131);
    CHECK(!memcmp(s, p, 4) && !memcmp(s + 6, p + 6, 34));
    CHECK(cd_l4_ok(s, 1171));
    CHECK(cd_be32(s + 44) == 0x10 + i * 1111u && s[53] == (i == 2 ? 0x18 : 0x10));
    CHECK(!memcmp(s + 60, p + 60 + i * 1111, 1111));
  }
  // not whole pieces: 4001 bytes under 1448 a piece = 1334, 1334, 1333 (an odd last segment)
  n = cd_build_tcp(p, 0, 12, 4001, 7, 0x10);
  cd_segs = 0;
  CHECK(br_cd_split(p, n, BR_CD_GUEST_MTU, 0, cd_collect, NULL) == 3 && cd_segs == 3);
  if (cd_segs == 3) {
    CHECK(cd_seg_len[0] == 52 + 1334 && cd_seg_len[1] == 52 + 1334 && cd_seg_len[2] == 52 + 1333);
    CHECK(cd_l4_ok(cd_seg[2], cd_seg_len[2]) && cd_fold(cd_seg[2], 20, 0) == 0xffff);
    CHECK(cd_be32(cd_seg[2] + 24) == 7 + 2 * 1334u && !memcmp(cd_seg[2] + 52, p + 52 + 2 * 1334, 1333));
  }
  // left whole: not above the MTU, URG, a fragment, UDP, truncated, a header length below 20, an MTU above a bridge message
  cd_segs = 0;
  n = cd_build_tcp(p, 0, 12, 1448, 1, 0x10);
  CHECK(n == 1500 && br_cd_split(p, n, BR_CD_GUEST_MTU, 0, cd_collect, NULL) == 0);
  n = cd_build_tcp(p, 0, 12, 6 * 1388, 1, 0x30);
  CHECK(br_cd_split(p, n, BR_CD_GUEST_MTU, 0, cd_collect, NULL) == 0);
  p[33] = 0x10;
  p[6] = 0x20;
  CHECK(br_cd_split(p, n, BR_CD_GUEST_MTU, 0, cd_collect, NULL) == 0);
  p[6] = 0x40;
  p[9] = 17;
  CHECK(br_cd_split(p, n, BR_CD_GUEST_MTU, 0, cd_collect, NULL) == 0);
  p[9] = 6;
  CHECK(br_cd_split(p, n - 1, BR_CD_GUEST_MTU, 0, cd_collect, NULL) == 0);
  p[32] = 0x40;
  CHECK(br_cd_split(p, n, BR_CD_GUEST_MTU, 0, cd_collect, NULL) == 0);
  p[32] = 0x80;
  CHECK(br_cd_split(p, n, BR_CD_MAX_PACKET + 1, 0, cd_collect, NULL) == 0);
  CHECK(cd_segs == 0);
  CHECK(br_cd_split(p, n, BR_CD_GUEST_MTU, 0, cd_collect, NULL) == 6 && cd_segs == 6);   // and restored, cut again
}

// The same with the kernel's segment size (virtio_net_hdr.gso_size): UDP only this way, TCP in the sender's pieces.
static void test_celldata_split_gso(void)
{
  static uint8_t p[9000];
  // QUIC as the S25's IPA coalesced it: 4 datagrams of 1280 in 5148 bytes
  size_t n = cd_build_udp(p, 0, 4 * 1280);
  CHECK(n == 5148);
  cd_segs = 0;
  CHECK(br_cd_split(p, n, BR_CD_GUEST_MTU, 1280, cd_collect, NULL) == 4 && cd_segs == 4);
  for (unsigned i = 0; i < 4 && cd_segs == 4; i++) {
    const uint8_t *s = cd_seg[i];
    CHECK(cd_seg_len[i] == 1308 && (s[2] << 8 | s[3]) == 1308 && (s[24] << 8 | s[25]) == 1288);
    CHECK((unsigned)(s[4] << 8 | s[5]) == 0x1234u + i && cd_fold(s, 20, 0) == 0xffff);
    CHECK(cd_l4_ok(s, 1308));
    CHECK(!memcmp(s, p, 2) && !memcmp(s + 6, p + 6, 4) && !memcmp(s + 12, p + 12, 12));
    CHECK(!memcmp(s + 28, p + 28 + i * 1280, 1280));
  }
  // the last one shorter: 3000 = 1280 + 1280 + 440; small ones under the MTU are cut too (2 x 600 in 1228 bytes)
  n = cd_build_udp(p, 0, 3000);
  cd_segs = 0;
  CHECK(br_cd_split(p, n, BR_CD_GUEST_MTU, 1280, cd_collect, NULL) == 3 && cd_segs == 3);
  CHECK(cd_segs == 3 && cd_seg_len[2] == 28 + 440 && (cd_seg[2][24] << 8 | cd_seg[2][25]) == 448 && cd_l4_ok(cd_seg[2], 468));
  CHECK(cd_segs == 3 && !memcmp(cd_seg[2] + 28, p + 28 + 2560, 440));
  n = cd_build_udp(p, 0, 1200);
  cd_segs = 0;
  CHECK(n == 1228 && br_cd_split(p, n, BR_CD_GUEST_MTU, 600, cd_collect, NULL) == 2 && cd_segs == 2);
  CHECK(cd_segs == 2 && cd_seg_len[1] == 628 && cd_l4_ok(cd_seg[0], 628) && cd_l4_ok(cd_seg[1], 628));
  CHECK(cd_segs == 2 && !memcmp(cd_seg[1] + 28, p + 28 + 600, 600));
  // IPv6: 2 x 1280
  n = cd_build_udp(p, 1, 2560);
  cd_segs = 0;
  CHECK(br_cd_split(p, n, BR_CD_GUEST_MTU, 1280, cd_collect, NULL) == 2 && cd_segs == 2);
  CHECK(cd_segs == 2 && cd_seg_len[1] == 1328 && (cd_seg[1][4] << 8 | cd_seg[1][5]) == 1288 && (cd_seg[1][44] << 8 | cd_seg[1][45]) == 1288);
  CHECK(cd_segs == 2 && cd_l4_ok(cd_seg[0], 1328) && cd_l4_ok(cd_seg[1], 1328) && !memcmp(cd_seg[1] + 48, p + 48 + 1280, 1280));
  // UDP left whole: no segment size, one datagram's worth, a datagram above a bridge message
  cd_segs = 0;
  n = cd_build_udp(p, 0, 4 * 1280);
  CHECK(br_cd_split(p, n, BR_CD_GUEST_MTU, 0, cd_collect, NULL) == 0);
  CHECK(br_cd_split(p, n, BR_CD_GUEST_MTU, 5120, cd_collect, NULL) == 0);
  CHECK(br_cd_split(p, n, BR_CD_GUEST_MTU, 4080, cd_collect, NULL) == 0);   // 28 + 4080 above 4084
  CHECK(cd_segs == 0);
  // TCP in the kernel's pieces: 4001 -> 1388, 1388, 1225; 2 x 600 under the MTU too; a size above the MTU falls back to
  // even pieces; one segment's worth is left whole
  n = cd_build_tcp(p, 0, 12, 4001, 9, 0x18);
  cd_segs = 0;
  CHECK(br_cd_split(p, n, BR_CD_GUEST_MTU, 1388, cd_collect, NULL) == 3 && cd_segs == 3);
  CHECK(cd_segs == 3 && cd_seg_len[0] == 52 + 1388 && cd_seg_len[2] == 52 + 1225 && cd_be32(cd_seg[2] + 24) == 9 + 2 * 1388u);
  CHECK(cd_segs == 3 && cd_l4_ok(cd_seg[2], cd_seg_len[2]) && cd_seg[0][33] == 0x10 && cd_seg[2][33] == 0x18);
  n = cd_build_tcp(p, 0, 12, 1200, 9, 0x10);
  cd_segs = 0;
  CHECK(br_cd_split(p, n, BR_CD_GUEST_MTU, 600, cd_collect, NULL) == 2 && cd_segs == 2 && cd_seg_len[1] == 652);
  n = cd_build_tcp(p, 0, 12, 4001, 9, 0x10);
  cd_segs = 0;
  CHECK(br_cd_split(p, n, BR_CD_GUEST_MTU, 1460, cd_collect, NULL) == 3 && cd_segs == 3 && cd_seg_len[2] == 52 + 1333);
  n = cd_build_tcp(p, 0, 12, 1388, 9, 0x10);
  cd_segs = 0;
  CHECK(br_cd_split(p, n, BR_CD_GUEST_MTU, 1388, cd_collect, NULL) == 0 && cd_segs == 0);
}

// The sound of a call (baseband/callaudio.c) against a fake audioserver: what Telecom does in One UI, in its order.
static pthread_mutex_t ca_mu = PTHREAD_MUTEX_INITIALIZER;
static char ca_log[32][64];
static unsigned ca_n;
static int ca_fail_code;                                   // a code the fake answers with -EREMOTEIO (0: none)
static int ca_transact(void *ctx, const char *service, uint32_t code, const ab_parcel *p, int32_t *specific)
{
  (void)ctx;
  ab_reader r;
  ab_reader_init(&r, p->data, p->size, NULL, 0);
  char line[64] = "?";
  if (!strcmp(service, CA_AUDIO_FLINGER) && code == CA_CODE_SET_PARAMETERS && ab_get_token(&r, CA_FLINGER_DESCRIPTOR)) {
    int32_t io = ab_get_i32(&r);
    char kv[48];
    if (ab_get_string(&r, kv, sizeof kv) && io == 0) snprintf(line, sizeof line, "F %s", kv);
  } else if (!strcmp(service, CA_AUDIO_POLICY) && code == CA_CODE_SET_PHONE_STATE && ab_get_token(&r, CA_POLICY_DESCRIPTOR)) {
    int32_t mode = ab_get_i32(&r), uid = ab_get_i32(&r);
    snprintf(line, sizeof line, "P %d %d", (int)mode, (int)uid);
  }
  pthread_mutex_lock(&ca_mu);
  if (ca_n < 32) snprintf(ca_log[ca_n++], sizeof ca_log[0], "%s", line);
  pthread_mutex_unlock(&ca_mu);
  if (ca_fail_code && (int)code == ca_fail_code) { if (specific) *specific = -1; return -EREMOTEIO; }
  return 0;
}
// The calls made since the last look, joined with "|".
static void ca_take(char *out, size_t size)
{
  pthread_mutex_lock(&ca_mu);
  out[0] = 0;
  for (unsigned i = 0; i < ca_n; i++) { size_t l = strlen(out); snprintf(out + l, size - l, "%s%s", i ? "|" : "", ca_log[i]); }
  ca_n = 0;
  pthread_mutex_unlock(&ca_mu);
}

static void test_callaudio(void)
{
  char got[512];
  CHECK(br_callaudio_state_active(CA_STATE_ORIGINATION) && br_callaudio_state_active(CA_STATE_CONVERSATION) && br_callaudio_state_active(CA_STATE_ALERTING) &&
        br_callaudio_state_active(CA_STATE_CC_IN_PROGRESS) && br_callaudio_state_active(CA_STATE_HOLD) && br_callaudio_state_active(CA_STATE_SETUP));
  CHECK(!br_callaudio_state_active(CA_STATE_INCOMING) && !br_callaudio_state_active(CA_STATE_WAITING) && !br_callaudio_state_active(CA_STATE_END) &&
        !br_callaudio_state_active(CA_STATE_DISCONNECTING) && !br_callaudio_state_active(0));
  CHECK(br_callaudio_mode_over_ip(CA_MODE_LTE) && br_callaudio_mode_over_ip(CA_MODE_NR5G) && !br_callaudio_mode_over_ip(3) && !br_callaudio_mode_over_ip(2));

  br_callaudio *ca = br_callaudio_create(&(br_callaudio_config){ .transact = ca_transact });
  CHECK(ca != NULL);
  // Nothing until a call needs its sound; ringing does not.
  br_callaudio_set(ca, 2, false, false, 1);
  CHECK(br_callaudio_settle(ca, 2000));
  ca_take(got, sizeof got);
  CHECK(!strcmp(got, ""));
  // A CS call on subscription 1 (SIM slot 2): slot, state 2, then IN_CALL with root as the owner.
  br_callaudio_set(ca, 2, true, false, 1);
  CHECK(br_callaudio_settle(ca, 2000));
  ca_take(got, sizeof got);
  CHECK(!strcmp(got, "F g_call_sim_slot=0x02|F g_call_state=2|P 2 0"));
  // The same again: nothing. The call moving to LTE: the state only.
  br_callaudio_set(ca, 2, true, false, 1);
  br_callaudio_set(ca, 2, true, true, 1);
  CHECK(br_callaudio_settle(ca, 2000));
  ca_take(got, sizeof got);
  CHECK(!strcmp(got, "F g_call_state=514"));
  // A second source with a call: the first source still leads. The first ends: the sound follows the second (subscription 0).
  br_callaudio_set(ca, 3, true, false, 0);
  CHECK(br_callaudio_settle(ca, 2000));
  ca_take(got, sizeof got);
  CHECK(!strcmp(got, ""));
  br_callaudio_set(ca, 2, false, false, -1);
  CHECK(br_callaudio_settle(ca, 2000));
  ca_take(got, sizeof got);
  CHECK(!strcmp(got, "F g_call_sim_slot=0x01|F g_call_state=2"));
  // No call left: off, then NORMAL.
  br_callaudio_set(ca, 3, false, false, -1);
  CHECK(br_callaudio_settle(ca, 2000));
  ca_take(got, sizeof got);
  CHECK(!strcmp(got, "F g_call_state=1|P 0 0"));
  br_callaudio_stats st;
  br_callaudio_stats_get(ca, &st);
  CHECK(st.calls_on == 1 && st.calls_off == 1 && !st.on && st.transactions == 8 && st.failures == 0);
  // A refusal is counted and the rest still goes; an unknown subscription is slot 1.
  ca_fail_code = CA_CODE_SET_PHONE_STATE;
  br_callaudio_set(ca, 0, true, false, -1);
  CHECK(br_callaudio_settle(ca, 2000));
  ca_take(got, sizeof got);
  CHECK(!strcmp(got, "F g_call_sim_slot=0x01|F g_call_state=2|P 2 0"));
  br_callaudio_stats_get(ca, &st);
  CHECK(st.on && st.failures == 1);
  ca_fail_code = 0;
  // The session ends during the call: off at once, later reports ignored, nothing more at the destroy.
  CHECK(br_callaudio_end(ca, 2000));
  ca_take(got, sizeof got);
  CHECK(!strcmp(got, "F g_call_state=1|P 0 0"));
  br_callaudio_set(ca, 0, true, false, 0);
  CHECK(br_callaudio_settle(ca, 2000));
  br_callaudio_destroy(ca);
  ca_take(got, sizeof got);
  CHECK(!strcmp(got, ""));
  // Destroyed during a call: back to NORMAL first.
  ca = br_callaudio_create(&(br_callaudio_config){ .transact = ca_transact, .owner_uid = 1000 });
  br_callaudio_set(ca, 1, true, false, 1);
  CHECK(br_callaudio_settle(ca, 2000));
  br_callaudio_destroy(ca);
  ca_take(got, sizeof got);
  CHECK(!strcmp(got, "F g_call_sim_slot=0x02|F g_call_state=2|P 2 1000|F g_call_state=1|P 0 1000"));
  // The baseband with the canned endpoint makes one only when asked to; with no_call_audio never.
  br_baseband *b = br_baseband_create(&(br_baseband_config){ .mode = BR_BB_SIM }, bb_count, NULL);
  CHECK(br_baseband_callaudio(b) == NULL);
  br_baseband_destroy(b);
  b = br_baseband_create(&(br_baseband_config){ .mode = BR_BB_SIM, .call_audio = &(br_callaudio_config){ .transact = ca_transact } }, bb_count, NULL);
  CHECK(br_baseband_callaudio(b) != NULL);
  br_baseband_end_calls(b);
  br_baseband_destroy(b);
  b = br_baseband_create(&(br_baseband_config){ .mode = BR_BB_SIM, .no_call_audio = true, .call_audio = &(br_callaudio_config){ .transact = ca_transact } }, bb_count, NULL);
  CHECK(b && br_baseband_callaudio(b) == NULL);
  br_baseband_destroy(b);
  ca_take(got, sizeof got);
  CHECK(!strcmp(got, ""));
}


// ---- the port file's keys at the bridges' own sites ---------------------------------------------------
static char port_said[2048];
static void port_sink(int level, const char *line) { (void)level; size_t n = strlen(port_said); snprintf(port_said + n, sizeof port_said - n, "%s\n", line); }

static void port_text(const char *text)
{
  char why[160];
  if (br_port_load_text(text, strlen(text), why, sizeof why)) { printf("port text refused: %s\n", why); exit(2); }
}

static void port_golden(void)
{
  static const char *const where[] = { "tests/golden-s25.port.conf", "../tests/golden-s25.port.conf", "../bridges/tests/golden-s25.port.conf" };
  char why[160];
  for (unsigned i = 0; i < 3; i++) if (access(where[i], R_OK) == 0) { if (br_port_load(where[i], why, sizeof why)) { printf("golden: %s\n", why); exit(2); } return; }
  printf("no golden port file\n");
  exit(2);
}

static void test_port_haptic_and_bt(void)
{
  br_log_sink = port_sink;
  // haptics.device_name: Samsung's wrapper by default, the golden file's name is the same, another name, none preferred, a bad one
  br_port_clear();
  CHECK(br_haptic_is_wrapper("sec_vibrator_inputff") && !br_haptic_is_wrapper("other") && !br_haptic_is_wrapper(""));
  port_golden();
  CHECK(br_haptic_is_wrapper("sec_vibrator_inputff") && !br_haptic_is_wrapper("other"));
  port_text("port.id=x/y\n");
  CHECK(br_haptic_is_wrapper("sec_vibrator_inputff"));
  port_text("haptics.device_name=my_vibrator\n");
  CHECK(br_haptic_is_wrapper("my_vibrator") && !br_haptic_is_wrapper("sec_vibrator_inputff"));
  port_text("haptics.device_name=\n");
  CHECK(!br_haptic_is_wrapper("sec_vibrator_inputff") && !br_haptic_is_wrapper("") && !br_haptic_is_wrapper("my_vibrator"));
  port_text("haptics.device_name=a\n");                                                  // too short to be a name: the code's own
  port_said[0] = 0;
  CHECK(br_haptic_is_wrapper("sec_vibrator_inputff") && strstr(port_said, "haptics.device_name"));
  char node[64];
  char empty_dir[] = "/tmp/asoft-hport-XXXXXX";
  CHECK(mkdtemp(empty_dir) != NULL && br_haptic_find(empty_dir, node, sizeof node) != 0);
  rmdir(empty_dir);

  // bluetooth.address_file
  br_port_clear();
  CHECK(!strcmp(br_bt_address_file(), "/mnt/vendor/efs/bluetooth/bt_addr"));
  port_golden();
  CHECK(!strcmp(br_bt_address_file(), "/mnt/vendor/efs/bluetooth/bt_addr"));
  port_text("port.id=x/y\n");
  CHECK(!strcmp(br_bt_address_file(), "/mnt/vendor/efs/bluetooth/bt_addr"));
  port_text("bluetooth.address_file=/data/misc/bluedroid/bt_addr\n");
  CHECK(!strcmp(br_bt_address_file(), "/data/misc/bluedroid/bt_addr"));
  port_text("bluetooth.address_file=\n");
  CHECK(br_bt_address_file() == NULL);                                                   // none on this phone
  port_text("bluetooth.address_file=/etc/bt_addr\n");                                    // not under the places a phone keeps it
  CHECK(!strcmp(br_bt_address_file(), "/mnt/vendor/efs/bluetooth/bt_addr"));

  // the HAL's names: 1.1 then 1.0 of the instance "default", as the code asked before
  const char *names[2] = { NULL, NULL }, *instance = NULL;
  br_port_clear();
  CHECK(br_hci_hidl_names(names, &instance) == 2 && !strcmp(names[0], "android.hardware.bluetooth@1.1::IBluetoothHci") &&
        !strcmp(names[1], "android.hardware.bluetooth@1.0::IBluetoothHci") && !strcmp(instance, "default"));
  port_golden();
  CHECK(br_hci_hidl_names(names, &instance) == 2 && !strcmp(names[0], "android.hardware.bluetooth@1.1::IBluetoothHci") &&
        !strcmp(names[1], "android.hardware.bluetooth@1.0::IBluetoothHci") && !strcmp(instance, "default"));
  port_text("bluetooth.hidl_max=1.0\n");
  CHECK(br_hci_hidl_names(names, &instance) == 1 && !strcmp(names[0], "android.hardware.bluetooth@1.0::IBluetoothHci") && !strcmp(instance, "default"));
  port_text("bluetooth.hidl_max=1.1\nbluetooth.hal_instance=slot2\n");
  CHECK(br_hci_hidl_names(names, &instance) == 2 && !strcmp(names[0], "android.hardware.bluetooth@1.1::IBluetoothHci") && !strcmp(instance, "slot2"));
  port_text("bluetooth.hidl_max=2.0\n");
  port_said[0] = 0;
  CHECK(br_hci_hidl_names(names, &instance) == 2 && strstr(port_said, "bluetooth.hidl_max"));            // not a version: 1.1 first
  port_text("bluetooth.hal_instance=\n");
  port_said[0] = 0;
  CHECK(br_hci_hidl_names(names, &instance) == 0 && strstr(port_said, "no HAL instance"));
  port_text("bluetooth.hal=aidl\n");
  port_said[0] = 0;
  CHECK(br_hci_hidl_names(names, &instance) == 0 && !port_said[0]);              // the AIDL HAL's: not HIDL's to ask for
  char aidl_name[128];
  CHECK(br_hci_aidl_name(aidl_name, sizeof aidl_name) && !strcmp(aidl_name, "android.hardware.bluetooth.IBluetoothHci/default"));
  port_text("bluetooth.hal=usb\n");
  port_said[0] = 0;
  CHECK(br_hci_hidl_names(names, &instance) == 0 && strstr(port_said, "only aidl and hidl"));
  port_text("bluetooth.hal=auto\nbluetooth.hal_instance=slot2\n");
  CHECK(br_hci_hidl_names(names, &instance) == 2 && !strcmp(instance, "slot2"));
  CHECK(br_hci_aidl_name(aidl_name, sizeof aidl_name) && !strcmp(aidl_name, "android.hardware.bluetooth.IBluetoothHci/slot2"));
  port_text("bluetooth.hal=\n");
  CHECK(br_hci_hidl_names(names, &instance) == 0);
  port_text("bluetooth.hal=hidl\nbluetooth.hal_instance=Default\n");                      // a bad instance name: the code's own
  CHECK(br_hci_hidl_names(names, &instance) == 2 && !strcmp(instance, "default"));
  br_port_clear();
  br_log_sink = NULL;
}

static void test_port_wifi(void)
{
  br_log_sink = port_sink;
  char name[96];
  br_port_clear();
  CHECK(!strcmp(br_wifi_ifname(NULL), "wlan0") && !strcmp(br_wifi_ifname(""), "wlan0") && !strcmp(br_wifi_ifname("x0"), "x0"));
  CHECK(br_supplicant_service_name(name, sizeof name) == 0 && !strcmp(name, "android.hardware.wifi.supplicant.ISupplicant/default") && !strcmp(name, SUP_SERVICE));
  port_golden();
  CHECK(!strcmp(br_wifi_ifname(NULL), "wlan0") && !strcmp(br_wifi_ifname("x0"), "x0"));
  CHECK(br_supplicant_service_name(name, sizeof name) == 0 && !strcmp(name, SUP_SERVICE));
  port_text("port.id=x/y\n");
  CHECK(!strcmp(br_wifi_ifname(NULL), "wlan0") && br_supplicant_service_name(name, sizeof name) == 0 && !strcmp(name, SUP_SERVICE));
  port_text("wifi.interface=wlan1\nwifi.supplicant_instance=slot1\n");
  CHECK(!strcmp(br_wifi_ifname(NULL), "wlan1") && !strcmp(br_wifi_ifname(""), "wlan1") && !strcmp(br_wifi_ifname("x0"), "x0"));       // a given name wins
  CHECK(br_supplicant_service_name(name, sizeof name) == 0 && !strcmp(name, "android.hardware.wifi.supplicant.ISupplicant/slot1"));
  port_text("wifi.interface=\n");
  CHECK(!strcmp(br_wifi_ifname(NULL), "") && !strcmp(br_wifi_ifname("x0"), "x0"));                                                 // none on this phone
  port_text("wifi.interface=Wlan0\n");                                                                                            // a bad name: the code's own
  port_said[0] = 0;
  CHECK(!strcmp(br_wifi_ifname(NULL), "wlan0") && strstr(port_said, "wifi.interface"));
  port_said[0] = 0;
  port_text("wifi.supplicant=hidl\n");
  CHECK(br_supplicant_service_name(name, sizeof name) == -ENOTSUP && strstr(port_said, "AIDL supplicant only"));
  port_text("wifi.supplicant=\n");
  CHECK(br_supplicant_service_name(name, sizeof name) == -ENOTSUP);
  port_text("wifi.supplicant_instance=\n");
  port_said[0] = 0;
  CHECK(br_supplicant_service_name(name, sizeof name) == -ENOTSUP && strstr(port_said, "no instance"));
  CHECK(br_supplicant_open("wlan0", 0, NULL, NULL) == NULL);                                // refused before it touches the binder
  // br_wlan_prepare takes the port's interface when it is given none: a name no host has is "off", said with that name
  mkdir("/tmp", 0755);
  uint8_t mac[6];
  port_text("wifi.interface=zz9nowlan\n");
  port_said[0] = 0;
  CHECK(br_wlan_prepare(NULL, NULL, mac) == NULL && strstr(port_said, "no zz9nowlan"));
  port_said[0] = 0;
  CHECK(br_wlan_prepare("zz8nowlan", NULL, mac) == NULL && strstr(port_said, "no zz8nowlan"));
  br_port_clear();
  br_log_sink = NULL;
}

static void test_port_modem(void)
{
  qmux_proxy_config pc;
  br_port_clear();
  qmux_proxy_config_default(&pc);
  br_baseband_bind_ids(&pc);
  CHECK(!pc.bind_ids_set);                                                                  // no port: the proxy's own ids
  port_text("port.id=x/y\n");
  qmux_proxy_config_default(&pc);
  br_baseband_bind_ids(&pc);
  CHECK(!pc.bind_ids_set);
  // the golden file: the five ids the proxy had in its code (NAS 0x45, Voice 0x44, WMS 0x4c, PBM 0x1a, WDS 0xaf)
  port_golden();
  qmux_proxy_config_default(&pc);
  br_baseband_bind_ids(&pc);
  CHECK(pc.bind_ids_set && pc.bind_id[0] == 0x45 && pc.bind_id[1] == 0x44 && pc.bind_id[2] == 0x4c && pc.bind_id[3] == 0x1a && pc.bind_id[4] == 0xaf);
  // one id changed, the others the code's; one empty = no bind for that service; one bad = the code's
  port_text("modem.bind_nas=70\nmodem.bind_wds=\nmodem.bind_pbm=0\nmodem.bind_voice=256\n");
  br_log_sink = port_sink;
  qmux_proxy_config_default(&pc);
  br_baseband_bind_ids(&pc);
  CHECK(pc.bind_ids_set && pc.bind_id[0] == 70 && pc.bind_id[1] == 0x44 && pc.bind_id[2] == 0x4c && pc.bind_id[3] == 0 && pc.bind_id[4] == -1);
  br_log_sink = NULL;
  port_text("modem.bind_voice=256\n");                                                      // only a bad one: nothing is taken from the port
  br_log_sink = port_sink;
  qmux_proxy_config_default(&pc);
  br_baseband_bind_ids(&pc);
  CHECK(!pc.bind_ids_set);
  br_log_sink = NULL;
  port_text("modem.bind_nas=255\nmodem.bind_voice=0\n");
  qmux_proxy_config_default(&pc);
  br_baseband_bind_ids(&pc);
  CHECK(pc.bind_ids_set && pc.bind_id[0] == 255 && pc.bind_id[1] == 0 && pc.bind_id[2] == 0x4c);
  br_port_clear();
}

int main(void)
{
  char tmp[] = "/tmp/oneios-bridges-XXXXXX";
  if (!mkdtemp(tmp)) return 2;
  test_cpu(tmp);
  test_haptic();
  test_net();
  test_bt(tmp);
  test_bt_sim();
  test_bridge_device(tmp);
  test_bridge_brightness(tmp);
  test_bridge_battery(tmp);
  test_publish(tmp);
  test_baseband();
  test_baseband_off();
  test_baseband_direct();
  test_baseband_data();
  test_celldata_checksum();
  test_celldata_split();
  test_celldata_split_gso();
  test_callaudio();
  test_net_device();
  test_snd_device();
  test_port_haptic_and_bt();
  test_port_wifi();
  test_port_modem();
  char cmd[300];
  snprintf(cmd, sizeof cmd, "rm -rf '%s'", tmp);
  (void)!system(cmd);
  printf("bridges: %d checks, %d failed\n", checks, failures);
  return failures ? 1 : 0;
}
