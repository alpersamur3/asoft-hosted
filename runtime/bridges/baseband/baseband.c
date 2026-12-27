// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include "baseband.h"
#include "bridges/bridges.h"
#include "bridges/port.h"
#include "../qmi/modem_state.h"
#include "oneios_bridge_proto.h"
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define NPROXY 2     // qmux1, qmux2

struct br_baseband;
struct slot { qmux_proxy *proxy; struct br_baseband *owner; uint32_t iface; unsigned index; };
struct br_baseband {
  br_baseband_config cfg;
  FILE *logf;                     // cfg.log, or a stream whose lines go to br_log ("baseband: ...")
  bool own_log, have_log_thread;
  pthread_t log_thread;
  unsigned reapers;               // detached reset threads still running
  br_bb_send_fn send;
  void *ctx;
  pthread_mutex_t lock;
  struct slot slot[NPROXY];
  uint32_t open_other;            // bit per interface number < 32 opened and idle
  br_celldata *cell;              // the data interfaces' packets (OB_BB_PACKET); NULL: none
  br_callaudio *call;             // the sound of the guest's calls; NULL: none
  bool said_no_data;
  br_modem_state *modem;          // the modem as it was before the guest
  bool stopping;                  // br_baseband_restore_modem ran: no proxy is made any more
  br_bb_stats stats;
};

#define LOG(b, ...) do { if ((b)->cfg.log) { fprintf((b)->cfg.log, "baseband: " __VA_ARGS__); fputc('\n', (b)->cfg.log); fflush((b)->cfg.log); } } while (0)

static const char *if_name(uint32_t i)
{
  static const char *const names[] = { "pbl", "sahara", "diag", "refs", "qmux1", "qmux2", "rom", "boot", "ari", "trace", "at", "dpl", "mediactl",
                                       "vcom", "gnss", "qdss", "?16", "timesync", "?18", "?19", "?20", "?21", "boot_logger" };
  return i < sizeof names / sizeof *names ? names[i] : "?";
}

static void send_state(br_baseband *b, bool up)
{
  struct ob_bb_state st = { up ? OB_BB_LINK_UP : OB_BB_LINK_DOWN, up ? OB_BB_STAGE_AMSS : OB_BB_STAGE_DOWN };
  b->send(b->ctx, OB_BB_STATE, &st, sizeof st);
}

// qmux_proxy's to_guest: called with the proxy's lock held, possibly from its reader thread. The slot's interface never changes.
static void proxy_to_guest(void *ctx, const uint8_t *frame, size_t len)
{
  struct slot *s = ctx;
  br_baseband *b = s->owner;
  if (len > OB_BB_MAX_FRAME) { __atomic_add_fetch(&b->stats.bad_messages, 1, __ATOMIC_RELAXED); return; }
  uint8_t msg[sizeof(struct ob_bb_if) + OB_BB_MAX_FRAME];
  struct ob_bb_if hdr = { s->iface };
  memcpy(msg, &hdr, sizeof hdr);
  memcpy(msg + sizeof hdr, frame, len);
  __atomic_add_fetch(&b->stats.frames_to_guest, 1, __ATOMIC_RELAXED);
  __atomic_add_fetch(&b->stats.bytes_to_guest, len, __ATOMIC_RELAXED);
  b->send(b->ctx, OB_BB_DATA, msg, sizeof hdr + len);
}

_Static_assert(BR_CD_MAX_PACKET == OB_BB_MAX_PACKET, "a packet of the modem link must fit a bridge message");

// celldata's send: a packet of the modem link for the guest's pdp_ip<unit>. From its reader thread, no lock held.
static void cell_to_guest(void *ctx, unsigned unit, const uint8_t *packet, size_t length)
{
  br_baseband *b = ctx;
  uint8_t msg[sizeof(struct ob_bb_packet) + OB_BB_MAX_PACKET];
  struct ob_bb_packet hdr = { unit };
  if (length > OB_BB_MAX_PACKET) return;
  memcpy(msg, &hdr, sizeof hdr);
  memcpy(msg + sizeof hdr, packet, length);
  b->send(b->ctx, OB_BB_PACKET, msg, sizeof hdr + length);
}

// qmux_proxy's calls: the modem's list for one subscription of a slot (proxy lock held, reader thread). Source = slot * 2 +
// subscription: qmux1's calls lead (callaudio follows the first source with a call that needs its sound).
static void slot_calls(void *ctx, const qmux_calls *calls)
{
  struct slot *s = ctx;
  br_baseband *b = s->owner;
  if (!b->call) return;
  bool active = false, over_ip = false;
  for (unsigned i = 0; i < calls->n && !active; i++) {
    if (!br_callaudio_state_active(calls->call[i].state)) continue;
    active = true;
    over_ip = br_callaudio_mode_over_ip(calls->call[i].mode);
  }
  unsigned sub = calls->subscription == 1 ? 1 : 0;
  br_callaudio_set(b->call, s->index * 2 + sub, active, over_ip, calls->subscription);
}

// A slot's proxy is gone (closed, or the guest restarted): its calls are over as far as the sound goes.
static void slot_calls_gone(br_baseband *b, unsigned index)
{
  if (!b->call) return;
  br_callaudio_set(b->call, index * 2, false, false, -1);
  br_callaudio_set(b->call, index * 2 + 1, false, false, -1);
}

// The bind-subscription message ids of this modem: the port's modem.bind_* (an empty one: that service has no bind request), else the proxy's own.
void br_baseband_bind_ids(qmux_proxy_config *pc)
{
  static const struct { const char *key; int16_t builtin; } ids[5] = {
    { "modem.bind_nas", 0x45 }, { "modem.bind_voice", 0x44 }, { "modem.bind_wms", 0x4c }, { "modem.bind_pbm", 0x1a }, { "modem.bind_wds", 0xaf } };
  for (unsigned i = 0; i < 5; i++) {
    long v;
    br_port_state st = br_port_int(ids[i].key, 0, 255, &v);
    pc->bind_id[i] = st == BR_PORT_SET ? (int16_t)v : st == BR_PORT_EMPTY ? -1 : ids[i].builtin;
    if (st == BR_PORT_SET || st == BR_PORT_EMPTY) pc->bind_ids_set = true;
  }
  if (!pc->bind_ids_set) pc->bind_id[0] = pc->bind_id[1] = pc->bind_id[2] = pc->bind_id[3] = pc->bind_id[4] = 0;
}

static qmi_transport *open_one(void *ctx)
{
  br_baseband *b = ctx;
  if (b->cfg.open_transport) return b->cfg.open_transport(b->cfg.transport_ctx);
  return b->cfg.mode == BR_BB_SIM ? br_bb_sim_open(NULL) : qmi_qrtr_open();
}

static struct slot *slot_for(br_baseband *b, uint32_t iface)
{
  if (iface == OB_BB_IF_QMUX1) return &b->slot[0];
  if (iface == OB_BB_IF_QMUX2) return &b->slot[1];
  return NULL;
}

// Called with the lock held.
static void do_open(br_baseband *b, uint32_t iface)
{
  b->stats.opens++;
  struct slot *s = slot_for(b, iface);
  if (s && b->stopping) { LOG(b, "open %s: stopping, the link stays down", if_name(iface)); send_state(b, false); return; }
  if (!s) {
    if (iface < 32) b->open_other |= 1u << iface;
    LOG(b, "open %s (%u): idle interface", if_name(iface), iface);
    send_state(b, true);
    return;
  }
  if (s->proxy) { LOG(b, "open %s: already open", if_name(iface)); send_state(b, true); return; }
  qmux_proxy_config pc;
  qmux_proxy_config_default(&pc);
  // qmux1 = the subscription whose USIM is ready, qmux2 = the other one (a config choice, not verified against CommCenter).
  pc.bind_subscription = iface == OB_BB_IF_QMUX1 ? QMUX_BIND_AUTO : QMUX_BIND_OTHER;
  br_baseband_bind_ids(&pc);
  pc.open_transport = open_one;
  pc.transport_ctx = b;
  pc.name = iface == OB_BB_IF_QMUX1 ? "qmux1" : "qmux2";
  pc.log = b->logf;
  pc.trace_path = b->cfg.trace_path;
  pc.calls = slot_calls;
  pc.calls_ctx = s;
  s->owner = b;
  s->iface = iface;
  s->index = (unsigned)(s - b->slot);
  s->proxy = qmux_proxy_create(&pc, proxy_to_guest, s);
  if (!s->proxy) {
    LOG(b, "open %s: the proxy could not start (errno %d): the link stays down", if_name(iface), errno);
    send_state(b, false);
    return;
  }
  LOG(b, "open %s (%u): proxy up, %s", if_name(iface), iface, b->cfg.mode == BR_BB_SIM ? "canned endpoint" : "the modem over QRTR");
  send_state(b, true);
}

void br_baseband_from_guest(br_baseband *b, uint16_t type, const uint8_t *payload, uint32_t length)
{
  struct ob_bb_if hdr;
  pthread_mutex_lock(&b->lock);
  if (type == OB_BB_QUERY) { send_state(b, true); goto out; }
  if (length < sizeof hdr) { b->stats.bad_messages++; LOG(b, "message type %u too short (%u bytes)", type, length); goto out; }
  memcpy(&hdr, payload, sizeof hdr);
  switch (type) {
  case OB_BB_OPEN: do_open(b, hdr.iface); break;
  case OB_BB_CLOSE: {
    b->stats.closes++;
    struct slot *s = slot_for(b, hdr.iface);
    LOG(b, "close %s (%u)", if_name(hdr.iface), hdr.iface);
    if (!s) { if (hdr.iface < 32) b->open_other &= ~(1u << hdr.iface); break; }
    qmux_proxy *p = s->proxy;
    s->proxy = NULL;
    slot_calls_gone(b, (unsigned)(s - b->slot));
    // Destroying joins the proxy's reader, which may be inside send(): not under our lock.
    pthread_mutex_unlock(&b->lock);
    if (p) qmux_proxy_destroy(p);
    return;
  }
  case OB_BB_DATA: {
    struct slot *s = slot_for(b, hdr.iface);
    uint32_t n = length - (uint32_t)sizeof hdr;
    if (!s) { b->stats.other_if_bytes += n; LOG(b, "%u bytes for idle interface %s dropped", n, if_name(hdr.iface)); break; }
    if (!s->proxy) { b->stats.bad_messages++; LOG(b, "%u bytes for %s, which is not open: dropped", n, if_name(hdr.iface)); break; }
    b->stats.frames_to_modem++;
    b->stats.bytes_to_modem += n;
    qmux_proxy *p = s->proxy;
    pthread_mutex_unlock(&b->lock);
    qmux_proxy_from_guest(p, payload + sizeof hdr, n);
    return;
  }
  case OB_BB_PACKET: {                  // the same header shape: the unit in place of the interface
    b->stats.packets_from_guest++;
    br_celldata *cd = b->cell;
    if (!cd && !b->said_no_data) { b->said_no_data = true; LOG(b, "a packet of pdp_ip%u and no data link here: dropped (said once)", hdr.iface); }
    pthread_mutex_unlock(&b->lock);
    if (cd) br_celldata_from_guest(cd, hdr.iface, payload + sizeof hdr, length - (uint32_t)sizeof hdr);
    return;
  }
  default: b->stats.bad_messages++; LOG(b, "unknown message type %u", type); break;
  }
out:
  pthread_mutex_unlock(&b->lock);
}

// A stream for the proxy's lines and ours: a pipe whose reader thread makes each line one br_log call, "baseband: " in front
// (xnuhost's log adds its own prefix). (Not fopencookie: bionic has none.)
static void *log_reader(void *arg)
{
  int fd = (int)(intptr_t)arg;
  char line[400];
  size_t n = 0;
  char c;
  while (read(fd, &c, 1) == 1) {
    const char nl = 10;
    if (c == nl || n == sizeof line - 1) { line[n] = 0; br_log(1, "baseband: %s", line); n = 0; if (c == nl) continue; }
    line[n++] = c;
  }
  close(fd);
  return NULL;
}

static FILE *log_stream(br_baseband *b)
{
  int fds[2];
  if (pipe2(fds, O_CLOEXEC)) return NULL;
  FILE *f = fdopen(fds[1], "w");
  if (!f) { close(fds[0]); close(fds[1]); return NULL; }
  if (pthread_create(&b->log_thread, NULL, log_reader, (void *)(intptr_t)fds[0])) { fclose(f); close(fds[0]); return NULL; }
  setvbuf(f, NULL, _IOLBF, 0);
  b->have_log_thread = true;
  return f;
}

// modem_state's lines: the log stream of the config, else br_log itself (not through the pipe: the process ends soon
// after the restore and the pipe's reader may not have got there).
static void modem_line(void *ctx, const char *line)
{
  br_baseband *b = ctx;
  if (b->cfg.log) LOG(b, "%s", line);
  else br_log(1, "baseband: %s", line);
}

static void modem_snapshot(br_baseband *b)
{
  qmux_proxy_config pc;
  qmux_proxy_config_default(&pc);
  br_baseband_bind_ids(&pc);
  br_modem_state_config mc = { .open_transport = open_one, .transport_ctx = b, .nas_bind_msg = pc.bind_ids_set ? pc.bind_id[0] : 0x45,
                               .log = modem_line, .log_ctx = b };
  b->modem = br_modem_state_snapshot(&mc);
}

br_baseband *br_baseband_create(const br_baseband_config *cfg, br_bb_send_fn send, void *ctx)
{
  if (!cfg || cfg->mode == BR_BB_OFF) return NULL;
  br_baseband *b = calloc(1, sizeof *b);
  if (!b) return NULL;
  b->cfg = *cfg;
  b->send = send;
  b->ctx = ctx;
  pthread_mutex_init(&b->lock, NULL);
  b->logf = cfg->log;
  if (!b->logf) {
    b->logf = log_stream(b);
    b->own_log = b->logf != NULL;
  }
  LOG(b, "on (%s)%s", cfg->mode == BR_BB_SIM ? "sim: canned endpoint, no modem" : "auto: the modem over QRTR", cfg->trace_path ? ", trace to file" : "");
  modem_snapshot(b);                      // before the guest can send anything
  if (cfg->mode == BR_BB_AUTO || cfg->open_data) {
    br_celldata_config cc = { .first_netdev = QMUX_DATA_MUX_BASE, .log = b->logf, .open_unit = cfg->open_data, .open_ctx = cfg->data_ctx };
    b->cell = br_celldata_create(&cc, cell_to_guest, b);
    if (!b->cell) LOG(b, "the data link could not start: pdp_ip packets will be dropped");
  }
  if (!cfg->no_call_audio && (cfg->mode == BR_BB_AUTO || cfg->call_audio)) {
    br_callaudio_config ac = cfg->call_audio ? *cfg->call_audio : (br_callaudio_config){ 0 };
    if (!ac.log) ac.log = b->logf;
    b->call = br_callaudio_create(&ac);
    if (b->logf) {
      fputs(b->call ? "calls: Android's call path follows the guest's calls (callaudio)" : "calls: the call path could not start: calls will have no sound", b->logf);
      fputc(10, b->logf);
      fflush(b->logf);
    }
  }
  return b;
}

struct reap { br_baseband *b; qmux_proxy *p[NPROXY]; };
static void *reaper(void *arg)
{
  struct reap *r = arg;
  for (unsigned i = 0; i < NPROXY; i++) if (r->p[i]) qmux_proxy_destroy(r->p[i]);
  __atomic_sub_fetch(&r->b->reapers, 1, __ATOMIC_ACQ_REL);
  free(r);
  return NULL;
}

void br_baseband_reset(br_baseband *b)
{
  // Called with the bridge device's lock held, which the proxies' reader threads take through send(): so the proxies
  // are taken out here and destroyed (joined) by a thread of their own.
  struct reap *r = calloc(1, sizeof *r);
  pthread_mutex_lock(&b->lock);
  for (unsigned i = 0; i < NPROXY; i++) { if (r) r->p[i] = b->slot[i].proxy; b->slot[i].proxy = NULL; slot_calls_gone(b, i); }
  b->open_other = 0;
  LOG(b, "reset: the guest restarted, interfaces closed");
  pthread_mutex_unlock(&b->lock);
  if (!r) return;
  r->b = b;
  __atomic_add_fetch(&b->reapers, 1, __ATOMIC_ACQ_REL);
  pthread_t t;
  if (pthread_create(&t, NULL, reaper, r) == 0) pthread_detach(t);
  else reaper(r);
}

br_callaudio *br_baseband_callaudio(br_baseband *b) { return b ? b->call : NULL; }
void br_baseband_end_calls(br_baseband *b) { if (b && b->call) br_callaudio_end(b->call, 6000); }

void br_baseband_restore_modem(br_baseband *b)
{
  if (!b) return;
  pthread_mutex_lock(&b->lock);
  bool again = b->stopping;
  b->stopping = true;
  // Halt, not destroy: a thread of the guest's may be about to use a proxy (it takes the pointer under this lock and
  // calls without it), and destroying would join a reader that may wait for the bridge device's lock.
  if (!again) for (unsigned i = 0; i < NPROXY; i++) if (b->slot[i].proxy) qmux_proxy_halt(b->slot[i].proxy);
  pthread_mutex_unlock(&b->lock);
  if (!again) br_modem_state_restore(b->modem);
}

void br_baseband_stats(br_baseband *b, br_bb_stats *out)
{
  pthread_mutex_lock(&b->lock);
  *out = b->stats;
  pthread_mutex_unlock(&b->lock);
}

void br_baseband_destroy(br_baseband *b)
{
  if (!b) return;
  for (unsigned i = 0; i < NPROXY; i++) {
    qmux_proxy *p = b->slot[i].proxy;
    b->slot[i].proxy = NULL;
    if (p) qmux_proxy_destroy(p);
  }
  br_modem_state_free(b->modem);
  br_celldata_destroy(b->cell);          // before the log goes: it says its counts
  while (__atomic_load_n(&b->reapers, __ATOMIC_ACQUIRE)) usleep(1000);
  br_callaudio_destroy(b->call);         // after the proxies (their readers report calls): MODE_NORMAL if a call was on
  if (b->own_log) fclose(b->logf);                    // the log reader sees the end and returns
  if (b->have_log_thread) pthread_join(b->log_thread, NULL);
  pthread_mutex_destroy(&b->lock);
  free(b);
}
