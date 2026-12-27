// SPDX-License-Identifier: MIT
// QMUX proxy: iOS's CommCenter on one side (QMUX frames), the real modem on the other (QMI over QRTR). See qmux_proxy.h.
#define _GNU_SOURCE
#include "qmux_proxy.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_SERVERS 512
#define MAX_PENDING 64
#define MAX_CLIENTS 1000
#define MAX_FRAME (QMI_BUF + 16u)
#define CTL_VERSION_MAJOR 1
#define CTL_VERSION_MINOR 5          // a guess (Qualcomm's CTL is 1.x): what CTL itself is announced as in Get Version Info

// CTL message ids: 0x20-0x23, 0x26, 0x27 from libqmi's qmi-service-ctl.json. 0x24/0x25 (revoke / invalid client id) and the
// power save ids 0x28-0x2a are NOT in libqmi's JSON: written from memory and from the task's brief.
enum { CTL_SET_INSTANCE = 0x20, CTL_VERSION = 0x21, CTL_GET_CID = 0x22, CTL_RELEASE_CID = 0x23, CTL_REVOKE = 0x24, CTL_INVALID_CID = 0x25,
       CTL_DATA_FORMAT = 0x26, CTL_SYNC = 0x27, CTL_PS_CONFIG = 0x28, CTL_PS_SET = 0x29, CTL_PS_GET = 0x2a };

// Apple's own service 0xe2 ("BSP": baseband settings and the baseband's activation). No modem but Apple's builds has it, so the
// proxy answers it itself (bsp_handle).
#define SVC_BSP 0xe2
enum { BSP_SEND_FILE = 0xa000, BSP_FILE_STATUS = 0xa001, BSP_CHIP_ID = 0xb001, BSP_ACTIVATION_REGISTER = 0xb00c, BSP_SET_CONFIG = 0xe00d };
enum { SVC_PDC = 0x24, PDC_ACTIVATE_CONFIG = 0x27 };
#define WMS_SEND_ACK 0x37
#define WMS_ERR_ACK_NOT_SENT 0x54    // the modem already has the acknowledgement of that message
// UIM's card and slot status, which the guest gets without the cards Android has turned off (uim_for_guest).
enum { SVC_UIM = 11, UIM_GET_CARD_STATUS = 0x2f, UIM_STATUS_CHANGE = 0x32, UIM_GET_SLOT_STATUS = 0x47, UIM_SLOT_STATUS_CHANGE = 0x48 };
#define MAX_CARDS 4
// The data path's settings (wda_handle, wds_bind_for_modem).
#define SVC_WDA 0x1a
enum { WDA_SET_DATA_FORMAT = 0x20, WDA_SET_QMAP_SETTINGS = 0x2b, WDS_BIND_MUX_DATA_PORT = 0xa2 };
enum { DATA_EP_EMBEDDED = 4, DATA_EP_IFACE = 1, DATA_MUX_BASE = QMUX_DATA_MUX_BASE, DATA_MUX_LAST = QMUX_DATA_MUX_LAST };
// Apple's service 0x2c: the baseband's file system kept on the application processor ("RFS"). Answered here too (rfs_handle).
#define SVC_RFS 0x2c
enum { RFS_SYNC = 0x20, RFS_ENABLE_INDICATIONS = 0x800, RFS_NOTHING_TO_SYNC = 0x1f };
// A card as the BSP activation indication tells it: the bytes of its EF ICCID (2fe2) and of EF IMSI (6f07) without the length.
typedef struct { bool have_iccid, have_imsi; uint8_t iccid[10], imsi[8]; } bsp_card;

typedef struct { uint16_t txn, msg; } pend;
typedef struct client {
  uint8_t service, cid;
  bool fake, up;
  qmi_transport *t;
  qrtr_server srv;
  pend pending[MAX_PENDING];
  unsigned npending;
  // Sharing (NAS): the modem takes only a few clients of a service (the S25, 2026-11-15: the fifth NAS client got "client ids
  // exhausted" on every request, and CommCenter opens nine and more). A client with `via` has no socket of its own and talks
  // through that client's; the socket's owner renumbers every transaction (map) and hands responses back by it; indications go
  // to the owner and to all that share it. Clients are grouped by the subscription they are bound to (bindval, -1: not set).
  struct client *via;
  int bindval;
  struct { uint16_t up, guest; struct client *c; } map[4 * MAX_PENDING];
  unsigned nmap;
  uint16_t next_txn;
  struct client *next;
} client;
#define NAS_UPSTREAMS 3          // sockets to the modem's NAS at most: the proxy's own subscription and the guest's two

struct qmux_proxy {
  qmux_proxy_config cfg;
  char name[32];
  void (*to_guest)(void *ctx, const uint8_t *frame, size_t len);
  void *ctx;
  pthread_mutex_t mu;
  pthread_t thr;
  bool started, stop;
  bool halted;                    // qmux_proxy_halt
  int wake[2];
  qmi_transport *ctrl;
  qrtr_server servers[MAX_SERVERS];
  unsigned nservers;
  client *clients;
  unsigned nclients;
  int bind;                       // resolved: -1 none, 0, 1
  uint8_t rx[2 * MAX_FRAME];
  size_t rxn;
  unsigned dropped;
  uint8_t ctl_txn;
  FILE *trace;
  uint8_t mbuf[QMI_BUF];
  // Frames for the guest wait here and leave from the reader thread with `mu` released. to_guest takes the bridge device's
  // lock, and the guest's writes arrive with that lock held and then take `mu`: sending under `mu` deadlocked the two as soon
  // as a packet of the modem's met a write of the guest's (the S25, 2026-11-15: the channel froze within two seconds of
  // CommCenter's start, and SpringBoard never left the Apple logo waiting for it).
  uint8_t *out;
  size_t outn, outcap;
  bsp_card cards[2];              // by the card index of UIM's card status: CommCenter's SIM slot 1 and 2
  bool card_off[MAX_CARDS];       // by the same index: a card Android has turned off, an empty slot to the guest
};

// ---- the default policy ----
// Ids are libqmi's (data/qmi-service-{dms,uim,nas,pdc}.json at the commit named in README.md); the reasons are ours.
#define RULE(s, lo, hi, act, err, why) { s, lo, hi, 0, 0, act, err, NULL, 0, why }
static const qmux_rule default_rules[] = {
  // DMS (2)
  { 2, 0x2e, 0x2e, 0x01, 0x3, QMUX_DENY, QMUX_ERR_NOT_SUPPORTED, NULL, 0, "Set Operating Mode: only online (0) and low power (1); offline, factory test, reset, shutdown deny" },
  RULE(2, 0x27, 0x2a, QMUX_DENY, 0, "UIM Set PIN Protection / Verify / Unblock / Change PIN through DMS: a wrong PIN burns attempts, a change locks the SIM"),
  RULE(2, 0x32, 0x33, QMUX_DENY, 0, "Activate Automatic / Manual: carrier activation writes"),
  RULE(2, 0x35, 0x36, QMUX_DENY, 0, "Set User Lock State / Code"),
  RULE(2, 0x38, 0x38, QMUX_DENY, 0, "Write User Data: NV write"),
  RULE(2, 0x3a, 0x3a, QMUX_DENY, 0, "Restore Factory Defaults"),
  RULE(2, 0x3b, 0x3b, QMUX_DENY, 0, "Validate Service Programming Code"),
  RULE(2, 0x3e, 0x3e, QMUX_DENY, 0, "Set Firmware ID"),
  RULE(2, 0x41, 0x42, QMUX_DENY, 0, "UIM Set CK Protection / Unblock CK: network-lock keys"),
  RULE(2, 0x48, 0x48, QMUX_DENY, 0, "Set Firmware Preference: modem image selection"),
  RULE(2, 0x4a, 0x4a, QMUX_DENY, 0, "Delete Stored Image"),
  RULE(2, 0x4e, 0x4e, QMUX_DENY, 0, "Set Alt Net Config"),
  RULE(2, 0x50, 0x50, QMUX_DENY, 0, "Set Boot Image Download Mode: boot loader"),
  RULE(2, 0x52, 0x52, QMUX_DENY, 0, "Set Service Programming Code"),
  RULE(2, 0x5000, 0x5fff, QMUX_DENY, 0, "vendor ids (Sierra, Foxconn, HP): device mode and FCC unlock"),
  // UIM (11)
  RULE(11, 0x22, 0x23, QMUX_DENY, 0, "Write Transparent / Write Record: writes to SIM files"),
  RULE(11, 0x25, 0x28, QMUX_DENY, 0, "Set PIN Protection / Verify / Unblock / Change PIN"),
  RULE(11, 0x29, 0x29, QMUX_DENY, 0, "Depersonalization"),
  RULE(11, 0x30, 0x31, QMUX_DENY, 0, "Power Off / On SIM"),
  RULE(11, 0x38, 0x38, QMUX_DENY, 0, "Change Provisioning Session: moves the subscription's card"),
  RULE(11, 0x46, 0x46, QMUX_DENY, 0, "Switch Slot"),
  RULE(11, 0x5d, 0x5d, QMUX_DENY, 0, "Remote Unlock"),
  RULE(11, 0x6e, 0x6e, QMUX_FAKE, 0, "Map Provisioning Session To Slot (0x10 primary, 0x11 secondary: the slot): CommCenter sends it at start and when a line is turned on or off in Settings; which card a subscription uses stays as Android left it, the answer is success"),
  RULE(11, 0x3b, 0x3b, QMUX_LOG, 0, "Send APDU: raw card commands (eSIM, IMS authentication); allowed but logged"),
  RULE(11, 0x3f, 0x3f, QMUX_LOG, 0, "Logical Channel: allowed but logged"),
  RULE(11, 0x42, 0x42, QMUX_LOG, 0, "Open Logical Channel: allowed but logged"),
  // NAS (3)
  RULE(3, 0x22, 0x23, QMUX_DENY, 0, "Initiate Network Register / Attach Detach: drop and redo the registration"),
  RULE(3, 0x27, 0x27, QMUX_DENY, 0, "Set Preferred Networks: writes the SIM's/NV PLMN list"),
  RULE(3, 0x67, 0x67, QMUX_DENY, 0, "Force Network Search: libqmi has no NAS network reset; this is the closest, it drops the registration"),
  RULE(3, 0x2a, 0x2a, QMUX_LOG, 0, "Set Technology Preference: changes the modem for the whole phone; allowed but logged"),
  RULE(3, 0x33, 0x33, QMUX_LOG, 0, "Set System Selection Preference: changes the modem for the whole phone; allowed but logged"),
  // PDC (0x24): reads only
  RULE(0x24, 0x0000, 0x0000, QMUX_ALLOW, 0, "Reset (this client)"),
  RULE(0x24, 0x1e, 0x1e, QMUX_ALLOW, 0, "Get Supported Messages"),
  RULE(0x24, 0x20, 0x20, QMUX_ALLOW, 0, "Register (this client)"),
  RULE(0x24, 0x22, 0x22, QMUX_ALLOW, 0, "Get Selected Config"),
  RULE(0x24, 0x24, 0x24, QMUX_ALLOW, 0, "List Configs"),
  RULE(0x24, 0x28, 0x2a, QMUX_ALLOW, 0, "Get Config Info / Limits / Default Config Info"),
  RULE(0x24, 0x27, 0x27, QMUX_FAKE, 0, "Activate Config: CommCenter's \"PDC refresh\" after its file push; never sent, answered with the indication (pdc_activated)"),
  RULE(0x24, 0x0000, 0xffff, QMUX_DENY, 0, "every other PDC message: Set Selected, Delete, Load, Deactivate Config"),
};

const qmux_rule *qmux_default_policy(size_t *n) { if (n) *n = sizeof default_rules / sizeof *default_rules; return default_rules; }

static const qmux_rule *match_in(const qmux_rule *t, size_t n, unsigned service, uint16_t msg, const qmi_msg *m)
{
  for (size_t i = 0; i < n; i++) {
    if (t[i].service != service || msg < t[i].msg_lo || msg > t[i].msg_hi) continue;
    if (t[i].unless_tlv) {
      size_t len = 0;
      const uint8_t *v = qmi_find(m, t[i].unless_tlv, &len);
      if (v && len >= 1 && v[0] < 64 && (t[i].unless_mask >> v[0] & 1)) continue;
    }
    return &t[i];
  }
  return NULL;
}
static const qmux_rule *find_rule(qmux_proxy *p, unsigned service, uint16_t msg, const qmi_msg *m)
{
  const qmux_rule *r = match_in(p->cfg.policy, p->cfg.policy ? p->cfg.npolicy : 0, service, msg, m);
  if (!r && !p->cfg.no_default_policy) r = match_in(default_rules, sizeof default_rules / sizeof *default_rules, service, msg, m);
  return r;
}

void qmux_proxy_config_default(qmux_proxy_config *cfg) { memset(cfg, 0, sizeof *cfg); cfg->bind_subscription = QMUX_BIND_NONE; }

// ---- tracing ----
static const char *svc_name(unsigned s, char *buf, size_t n)
{
  if (s == 0) return "CTL";
  const char *q = qmi_service_name(s);
  if (strcmp(q, "?")) return q;
  snprintf(buf, n, "svc0x%02x", s);
  return buf;
}

static void trace_frame(qmux_proxy *p, char dir, const uint8_t *f, size_t n, const char *note)
{
  if (!p->cfg.log && !p->trace) return;
  if (n < 6) return;
  unsigned svc = f[4], cid = f[5];
  const uint8_t *sdu = f + 6;
  size_t sn = n - 6;
  if (p->trace) {
    fprintf(p->trace, "%s %c svc=%u cid=%u ", p->name, dir, svc, cid);
    for (size_t i = 0; i < n; i++) fprintf(p->trace, "%02x", f[i]);
    fputc('\n', p->trace);
    fflush(p->trace);
  }
  if (!p->cfg.log) return;
  char nb[16];
  unsigned flags, txn, msg, len;
  const char *kind;
  qmi_msg m = { 0 };
  if (svc == 0) {
    if (sn < 6) { fprintf(p->cfg.log, "%s %c CTL c%u short sdu (%zu bytes)\n", p->name, dir, cid, sn); fflush(p->cfg.log); return; }
    flags = sdu[0]; txn = sdu[1]; msg = (unsigned)(sdu[2] | sdu[3] << 8); len = (unsigned)(sdu[4] | sdu[5] << 8);
    kind = flags == 0 ? "req" : flags == 1 ? "resp" : flags == 2 ? "ind" : "?";
    m.type = flags == 1 ? QMI_RESPONSE : 0; m.tlvs = sdu + 6; m.length = len > sn - 6 ? sn - 6 : len;
  } else {
    if (sn < QMI_HEADER) { fprintf(p->cfg.log, "%s %c %s c%u short sdu (%zu bytes)\n", p->name, dir, svc_name(svc, nb, sizeof nb), cid, sn); fflush(p->cfg.log); return; }
    flags = sdu[0]; txn = (unsigned)(sdu[1] | sdu[2] << 8); msg = (unsigned)(sdu[3] | sdu[4] << 8); len = (unsigned)(sdu[5] | sdu[6] << 8);
    kind = flags == 0 ? "req" : flags == 2 ? "resp" : flags == 4 ? "ind" : "?";
    m.type = (uint8_t)flags; m.tlvs = sdu + 7; m.length = len > sn - 7 ? sn - 7 : len;
  }
  fprintf(p->cfg.log, "%s %c %s c%u %s txn=0x%04x msg=0x%04x len=%u", p->name, dir, svc_name(svc, nb, sizeof nb), cid, kind, txn, msg, len);
  if (!strcmp(kind, "resp")) {
    uint16_t res, err;
    if (qmi_result(&m, &res, &err)) fprintf(p->cfg.log, " result=%u error=0x%04x (%s)", res, err, qmi_error_name(err));
    else fprintf(p->cfg.log, " result=none");
  }
  if (note) fprintf(p->cfg.log, " [%s]", note);
  fputc('\n', p->cfg.log);
  fflush(p->cfg.log);
}

static void note_line(qmux_proxy *p, unsigned service, unsigned cid, const char *what, int msg, const char *why)
{
  if (!p->cfg.log) return;
  char nb[16];
  fprintf(p->cfg.log, "%s * %s c%u %s", p->name, svc_name(service, nb, sizeof nb), cid, what);
  if (msg >= 0) fprintf(p->cfg.log, " msg=0x%04x", msg);
  if (why) fprintf(p->cfg.log, " %s", why);
  fputc('\n', p->cfg.log);
  fflush(p->cfg.log);
}

// ---- frames to the guest ----
static void emit(qmux_proxy *p, unsigned service, unsigned cid, const uint8_t *sdu, size_t n, const char *note)
{
  uint8_t f[QMI_BUF + 16];
  if (n > QMI_BUF || p->halted) return;
  size_t len = 5 + n;
  f[0] = 0x01; f[1] = (uint8_t)len; f[2] = (uint8_t)(len >> 8); f[3] = 0x80; f[4] = (uint8_t)service; f[5] = (uint8_t)cid;
  memcpy(f + 6, sdu, n);
  trace_frame(p, '<', f, n + 6, note);
  size_t need = p->outn + 4 + n + 6;
  if (need > p->outcap) {
    size_t cap = p->outcap ? p->outcap : 4096;
    while (cap < need) cap *= 2;
    uint8_t *nb = cap <= (8u << 20) ? realloc(p->out, cap) : NULL;
    if (!nb) { p->dropped += (unsigned)(n + 6); return; }
    p->out = nb; p->outcap = cap;
  }
  uint32_t fl = (uint32_t)(n + 6);
  memcpy(p->out + p->outn, &fl, 4);
  memcpy(p->out + p->outn + 4, f, n + 6);
  p->outn += 4 + n + 6;
}
// The reader thread only, without `mu`.
static void flush_out(qmux_proxy *p)
{
  for (;;) {
    pthread_mutex_lock(&p->mu);
    uint8_t *b = p->out;
    size_t n = p->outn;
    p->out = NULL; p->outn = p->outcap = 0;
    pthread_mutex_unlock(&p->mu);
    if (!b) return;
    for (size_t o = 0; o + 4 <= n;) {
      uint32_t fl;
      memcpy(&fl, b + o, 4);
      p->to_guest(p->ctx, b + o + 4, fl);
      o += 4 + fl;
    }
    free(b);
  }
}

static bool append_tlvs(qmi_buf *b, const uint8_t *tlvs, size_t n)
{
  if (!n) return true;
  if (b->overflow || n > sizeof b->data - b->size) { b->overflow = true; return false; }
  memcpy(b->data + b->size, tlvs, n);
  b->size += n;
  return true;
}

// A service response: result TLV first, then the canned TLVs.
static void reply_svc(qmux_proxy *p, unsigned service, unsigned cid, uint16_t txn, uint16_t msg, uint16_t result, uint16_t err, const uint8_t *tlvs, size_t tlvs_len, const char *note)
{
  qmi_buf b;
  uint8_t r[4] = { (uint8_t)result, (uint8_t)(result >> 8), (uint8_t)err, (uint8_t)(err >> 8) };
  qmi_msg_begin(&b, QMI_RESPONSE, txn, msg);
  qmi_tlv(&b, 0x02, r, 4);
  append_tlvs(&b, tlvs, tlvs_len);
  qmi_msg_end(&b);
  if (!b.overflow) emit(p, service, cid, b.data, b.size, note ? note : "proxy");
}

// A CTL message: flags(1) txn(1) msg(2) length(2) TLVs. kind 1 response, 2 indication.
static void ctl_send(qmux_proxy *p, uint8_t kind, uint8_t txn, uint16_t msg, bool with_result, uint16_t result, uint16_t err, const uint8_t *tlvs, size_t tlvs_len)
{
  uint8_t sdu[6 + 7 + 1400];
  size_t n = 6;
  if (with_result) { sdu[n++] = 0x02; sdu[n++] = 4; sdu[n++] = 0; sdu[n++] = (uint8_t)result; sdu[n++] = (uint8_t)(result >> 8); sdu[n++] = (uint8_t)err; sdu[n++] = (uint8_t)(err >> 8); }
  if (tlvs_len > sizeof sdu - n) return;
  if (tlvs_len) memcpy(sdu + n, tlvs, tlvs_len);
  n += tlvs_len;
  sdu[0] = kind; sdu[1] = txn; sdu[2] = (uint8_t)msg; sdu[3] = (uint8_t)(msg >> 8);
  sdu[4] = (uint8_t)(n - 6); sdu[5] = (uint8_t)((n - 6) >> 8);
  emit(p, 0, 0, sdu, n, "proxy");
}
static void ctl_reply(qmux_proxy *p, uint8_t txn, uint16_t msg, uint16_t err, const uint8_t *tlvs, size_t tlvs_len)
{
  ctl_send(p, 1, txn, msg, true, err ? 1 : 0, err, tlvs, tlvs_len);
}

// ---- clients and the name service's table ----
static client *find_client(qmux_proxy *p, unsigned service, unsigned cid)
{
  for (client *c = p->clients; c; c = c->next) if (c->service == service && c->cid == cid) return c;
  return NULL;
}
static const qrtr_server *find_server(qmux_proxy *p, unsigned service)
{
  const qrtr_server *pick = NULL;
  for (unsigned i = 0; i < p->nservers; i++) {
    if (p->servers[i].service != service) continue;
    if (p->servers[i].node == 0) return &p->servers[i];
    if (!pick) pick = &p->servers[i];
  }
  return pick;
}
static bool is_fake(const qmux_proxy *p, unsigned service)
{
  if (service == SVC_BSP || service == SVC_RFS) return true;
  for (size_t i = 0; i < p->cfg.nfake_services; i++) if (p->cfg.fake_services[i] == service) return true;
  return false;
}
static void wake(qmux_proxy *p) { char x = 'w'; (void)!write(p->wake[1], &x, 1); }

// The bind-subscription message of a service (ids found on the modem, see README.md): NAS 0x45, Voice 0x44, WMS 0x4c, PBM 0x1a
// (TLV 0x01 one byte), WDS 0xaf (libqmi; TLV 0x01 four bytes). Sent by the proxy itself before anything of the guest's is forwarded:
// the socket keeps order, so the modem sees the bind first. Its response (QMUX_BIND_TXN) is swallowed.
static int bind_msg(const qmux_proxy *p, unsigned service)
{
  static const int builtin[5] = { 0x45, 0x44, 0x4c, 0x1a, 0xaf };
  int at;
  switch (service) { case QMI_SVC_NAS: at = 0; break; case QMI_SVC_VOICE: at = 1; break; case QMI_SVC_WMS: at = 2; break; case QMI_SVC_PBM: at = 3; break; case QMI_SVC_WDS: at = 4; break; default: return -1; }
  return p->cfg.bind_ids_set ? p->cfg.bind_id[at] : builtin[at];
}
static void send_bind(qmux_proxy *p, client *c)
{
  int msg = bind_msg(p, c->service);
  if (p->halted || p->bind < 0 || msg < 0 || c->fake || !c->up || c->via) return;
  qmi_buf b;
  qmi_msg_begin(&b, QMI_REQUEST, QMUX_BIND_TXN, (uint16_t)msg);
  if (c->service == QMI_SVC_WDS) qmi_tlv_u32(&b, 0x01, (uint32_t)p->bind); else qmi_tlv_u8(&b, 0x01, (uint8_t)p->bind);
  qmi_msg_end(&b);
  c->t->send(c->t, c->srv.node, c->srv.port, b.data, b.size);
  uint8_t f[QMI_BUF + 16];
  size_t len = 5 + b.size;
  f[0] = 1; f[1] = (uint8_t)len; f[2] = (uint8_t)(len >> 8); f[3] = 0; f[4] = c->service; f[5] = c->cid;
  memcpy(f + 6, b.data, b.size);
  trace_frame(p, '>', f, b.size + 6, "proxy bind");
}

static void fail_one(qmux_proxy *p, client *c)
{
  for (unsigned i = 0; i < c->npending; i++) reply_svc(p, c->service, c->cid, c->pending[i].txn, c->pending[i].msg, 1, QMUX_ERR_INTERNAL, NULL, 0, "modem endpoint lost");
  c->npending = 0;
}
// The socket's owner and everything that shares it.
static void fail_pending(qmux_proxy *p, client *c)
{
  fail_one(p, c);
  c->nmap = 0;
  for (client *s = p->clients; s; s = s->next) if (s->via == c) fail_one(p, s);
}
static void map_forget(client *o, const client *c)
{
  for (unsigned i = 0; i < o->nmap;) if (o->map[i].c == c) o->map[i] = o->map[--o->nmap]; else i++;
}
// The owner gives its socket to the first client that shares it (the owner is released, or binds to another subscription).
// False: nobody shares it.
static bool hand_over(qmux_proxy *p, client *o)
{
  client *n = NULL;
  for (client *s = p->clients; s && !n; s = s->next) if (s->via == o) n = s;
  if (!n) return false;
  map_forget(o, o);
  n->t = o->t; n->srv = o->srv; n->up = o->up; n->via = NULL; n->bindval = o->bindval; n->next_txn = o->next_txn;
  memcpy(n->map, o->map, sizeof n->map); n->nmap = o->nmap;
  for (client *s = p->clients; s; s = s->next) if (s->via == o) s->via = n;
  o->t = NULL; o->up = false; o->nmap = 0;
  note_line(p, n->service, n->cid, "now holds the shared endpoint", -1, NULL);
  return true;
}
static void pend_add(client *c, uint16_t txn, uint16_t msg) { if (c->npending < MAX_PENDING) c->pending[c->npending++] = (pend){ txn, msg }; }
static void pend_del(client *c, uint16_t txn, uint16_t msg)
{
  for (unsigned i = 0; i < c->npending; i++)
    if (c->pending[i].txn == txn && c->pending[i].msg == msg) { c->pending[i] = c->pending[--c->npending]; return; }
}

static void server_add(qmux_proxy *p, const qrtr_server *s)
{
  unsigned i;
  for (i = 0; i < p->nservers; i++) if (p->servers[i].service == s->service && p->servers[i].node == s->node && p->servers[i].port == s->port) break;
  if (i == p->nservers) { if (p->nservers == MAX_SERVERS) return; p->nservers++; }
  p->servers[i] = *s;
  for (client *c = p->clients; c; c = c->next) {
    if (c->service != s->service || c->fake || c->up || c->via) continue;
    c->srv = *s;
    c->up = true;
    note_line(p, c->service, c->cid, "endpoint back", -1, NULL);
    send_bind(p, c);
  }
}
static void server_del(qmux_proxy *p, const qrtr_server *s)
{
  for (unsigned i = 0; i < p->nservers;)
    if (p->servers[i].service == s->service && p->servers[i].node == s->node && p->servers[i].port == s->port) p->servers[i] = p->servers[--p->nservers];
    else i++;
  for (client *c = p->clients; c; c = c->next) {
    if (c->service != s->service || c->fake || !c->up || c->srv.node != s->node || c->srv.port != s->port) continue;
    fail_pending(p, c);
    const qrtr_server *alt = find_server(p, s->service);
    if (alt) { c->srv = *alt; note_line(p, c->service, c->cid, "endpoint moved", -1, NULL); send_bind(p, c); }
    else { c->up = false; note_line(p, c->service, c->cid, "endpoint lost", -1, NULL); }
  }
}

static uint32_t le32(const uint8_t *d) { return (uint32_t)d[0] | (uint32_t)d[1] << 8 | (uint32_t)d[2] << 16 | (uint32_t)d[3] << 24; }
static void ctrl_packet(qmux_proxy *p, const uint8_t *d, size_t n)
{
  if (n < 20) return;
  uint32_t cmd = le32(d);
  if (cmd != 4 && cmd != 5) return;          // NEW_SERVER, DEL_SERVER
  qrtr_server s = { le32(d + 4), le32(d + 8) & 0xff, le32(d + 8) >> 8, le32(d + 12), le32(d + 16) };
  if (!s.service && !s.node && !s.port) return;
  if (cmd == 4) server_add(p, &s); else server_del(p, &s);
}

// ---- a card Android has turned off ----
// One UI's "SIM off" leaves the card present, its application only "detected" and no provisioning session on it. iOS takes
// such a card for a line of its own: it became the primary line (searching for ever in the status bar) and stayed the data
// line after the user had turned it off in iOS's Settings ("kCellularPlan available: 0" for every pdp_ip, the Internet
// connection "context is not assigned"; the S25, 2026-11-16). To iOS the slot of such a card is empty: the card status, the
// slot status and their indications are written again on the way to the guest.
typedef struct { size_t head; unsigned ncards; struct { size_t at, len; bool off; } cards[MAX_CARDS]; } card_map;

// Where the cards of a card status are and which of them are turned off. `ext`: the extended form (two counted lists of
// index words) instead of the four index words. False when the value does not parse to its end.
static bool card_status_map(const uint8_t *v, size_t n, bool ext, card_map *m)
{
  qmi_rd r;
  qmi_rd_init(&r, v, n);
  bool used[MAX_CARDS] = { false };
  for (int list = 0; list < (ext ? 2 : 4); list++) {
    unsigned k = ext ? qmi_rd_u8(&r) : 1;
    for (unsigned i = 0; i < k && !r.bad; i++) {
      uint16_t w = qmi_rd_u16(&r);               // the card in the high byte, the application in the low one; ffff: none
      if ((w >> 8) < MAX_CARDS) used[w >> 8] = true;
    }
  }
  unsigned nc = qmi_rd_u8(&r);
  if (r.bad || nc > MAX_CARDS) return false;
  m->head = n - r.n;
  m->ncards = nc;
  for (unsigned c = 0; c < nc; c++) {
    m->cards[c].at = n - r.n;
    unsigned state = qmi_rd_u8(&r);              // 0 absent, 1 present, 2 error
    (void)qmi_rd_bytes(&r, 4);                   // universal PIN state and retries, error code
    unsigned napps = qmi_rd_u8(&r);
    bool live = false;
    for (unsigned a = 0; a < napps && !r.bad; a++) {
      (void)qmi_rd_u8(&r);                       // type
      if (qmi_rd_u8(&r) > 1) live = true;        // state: 1 is "detected", a PIN wait or "ready" is more
      (void)qmi_rd_bytes(&r, 4);                 // personalization
      (void)qmi_rd_bytes(&r, qmi_rd_u8(&r));     // application id
      (void)qmi_rd_bytes(&r, 7);                 // universal PIN flag, PIN1 and PIN2 states and retries
    }
    m->cards[c].len = n - r.n - m->cards[c].at;
    m->cards[c].off = state == 1 && napps && !live && !used[c];
  }
  return !r.bad && !r.n;
}

static void card_status_write(qmi_buf *b, uint8_t id, const uint8_t *v, const card_map *m)
{
  uint8_t o[QMI_BUF];
  size_t k = m->head;
  memcpy(o, v, k);
  for (unsigned c = 0; c < m->ncards; c++) {
    if (m->cards[c].off) { memset(o + k, 0, 6); k += 6; }        // absent, no application
    else { memcpy(o + k, v + m->cards[c].at, m->cards[c].len); k += m->cards[c].len; }
  }
  qmi_tlv(b, id, o, k);
}

// One byte per card (the hot swap switch: 3 is "no card").
static bool per_card_write(qmi_buf *b, uint8_t id, const uint8_t *v, size_t n, const bool *off, uint8_t value)
{
  uint8_t o[1 + MAX_CARDS];
  if (!n || v[0] > MAX_CARDS || n != 1u + v[0]) return false;
  memcpy(o, v, n);
  for (unsigned c = 0; c < v[0]; c++) if (off[c]) o[1 + c] = value;
  qmi_tlv(b, id, o, n);
  return true;
}

// Per card or slot: counted bytes (the ICCID), counted bytes (the answer to reset) and a flag, with `lead` fixed bytes ahead
// (none for the card status' TLV 0x17; the slot information's u32 card protocol and its application count).
static bool card_ids_write(qmi_buf *b, uint8_t id, const uint8_t *v, size_t n, const bool *off, unsigned lead, unsigned counted)
{
  qmi_rd r;
  qmi_rd_init(&r, v, n);
  uint8_t o[QMI_BUF];
  size_t k = 0;
  unsigned nc = qmi_rd_u8(&r);
  if (r.bad || nc > MAX_CARDS) return false;
  o[k++] = (uint8_t)nc;
  for (unsigned c = 0; c < nc; c++) {
    const uint8_t *at = r.p;
    (void)qmi_rd_bytes(&r, lead);
    for (unsigned i = 0; i < counted; i++) (void)qmi_rd_bytes(&r, qmi_rd_u8(&r));
    unsigned flag = qmi_rd_u8(&r);
    if (r.bad) return false;
    if (off[c]) { memset(o + k, 0, lead + counted); k += lead + counted; o[k++] = (uint8_t)flag; }
    else { size_t len = (size_t)(r.p - at); memcpy(o + k, at, len); k += len; }
  }
  if (r.n) return false;
  qmi_tlv(b, id, o, k);
  return true;
}

// The physical slots (TLV 0x10 of the slot status): card state (1 absent, 2 present), slot state, logical slot, ICCID.
// off[i]: slot i holds a card that is turned off (its logical slot is that card's place in the card status, counted from 1).
static bool slot_status_map(const uint8_t *v, size_t n, const bool *hide, bool off[MAX_CARDS], qmi_buf *b)
{
  qmi_rd r;
  qmi_rd_init(&r, v, n);
  uint8_t o[QMI_BUF];
  size_t k = 0;
  unsigned ns = qmi_rd_u8(&r);
  if (r.bad || ns > MAX_CARDS) return false;
  o[k++] = (uint8_t)ns;
  for (unsigned i = 0; i < ns; i++) {
    const uint8_t *at = r.p;
    uint32_t card = qmi_rd_u32(&r);
    (void)qmi_rd_u32(&r);
    unsigned logical = qmi_rd_u8(&r), il = qmi_rd_u8(&r);
    (void)qmi_rd_bytes(&r, il);
    if (r.bad) return false;
    off[i] = card == 2 && logical >= 1 && logical <= MAX_CARDS && hide[logical - 1];
    size_t len = (size_t)(r.p - at) - (off[i] ? il : 0);
    memcpy(o + k, at, len);
    if (off[i]) { o[k] = 1; o[k + 9] = 0; }                      // absent, no ICCID
    k += len;
  }
  if (r.n) return false;
  if (b) qmi_tlv(b, 0x10, o, k);
  return true;
}

// A UIM message of the modem's for the guest, written again in place when it shows a card that is turned off (it only gets
// shorter); the new size. Each card status seen says which cards those are.
static size_t uim_for_guest(qmux_proxy *p, uint8_t *d, size_t n)
{
  qmi_msg m;
  if (!qmi_parse(d, n, &m)) return n;
  bool cards = (m.type == QMI_RESPONSE && m.msg == UIM_GET_CARD_STATUS) || (m.type == QMI_INDICATION && m.msg == UIM_STATUS_CHANGE);
  bool slots = (m.type == QMI_RESPONSE && m.msg == UIM_GET_SLOT_STATUS) || (m.type == QMI_INDICATION && m.msg == UIM_SLOT_STATUS_CHANGE);
  if (!cards && !slots) return n;
  uint8_t ext_id = m.msg == UIM_GET_CARD_STATUS ? 0x13 : 0x12;
  card_map legacy = { 0 }, ext = { 0 };
  bool have_legacy = false, have_ext = false, off[MAX_CARDS] = { false };
  size_t len = 0;
  const uint8_t *v;
  if (cards) {
    if ((v = qmi_find(&m, 0x10, &len)) != NULL) have_legacy = card_status_map(v, len, false, &legacy);
    if ((v = qmi_find(&m, ext_id, &len)) != NULL) have_ext = card_status_map(v, len, true, &ext);
    if (!have_legacy && !have_ext) return n;
    const card_map *say = have_ext ? &ext : &legacy;
    for (unsigned c = 0; c < MAX_CARDS; c++) p->card_off[c] = c < say->ncards && say->cards[c].off;
    memcpy(off, p->card_off, sizeof off);
  } else if ((v = qmi_find(&m, 0x10, &len)) == NULL || !slot_status_map(v, len, p->card_off, off, NULL)) return n;
  bool any = false;
  for (unsigned c = 0; c < MAX_CARDS; c++) any |= off[c];
  if (!any) return n;
  qmi_buf b;
  qmi_msg_begin(&b, m.type, m.txn, m.msg);
  for (size_t at = 0; at + 3 <= m.length; ) {
    uint8_t id = m.tlvs[at];
    len = (size_t)(m.tlvs[at + 1] | m.tlvs[at + 2] << 8);
    v = m.tlvs + at + 3;
    if (at + 3 + len > m.length) return n;
    at += 3 + len;
    bool done = false;
    if (cards) {
      if (id == 0x10 && have_legacy) {
        for (unsigned c = 0; c < legacy.ncards; c++) legacy.cards[c].off = off[c];
        card_status_write(&b, id, v, &legacy);
        done = true;
      } else if (id == ext_id && have_ext) {
        card_status_write(&b, id, v, &ext);
        done = true;
      } else if (m.msg == UIM_GET_CARD_STATUS && (id == 0x11 || id == 0x14)) done = per_card_write(&b, id, v, len, off, 3);
      else if (m.msg == UIM_GET_CARD_STATUS && id == 0x17) done = card_ids_write(&b, id, v, len, off, 0, 2);
    } else if (id == 0x10) done = slot_status_map(v, len, p->card_off, off, &b);
    else if (id == 0x11) done = card_ids_write(&b, id, v, len, off, 5, 1);
    if (!done) qmi_tlv(&b, id, v, len);
  }
  qmi_msg_end(&b);
  if (b.overflow || b.size > n) return n;
  memcpy(d, b.data, b.size);
  return b.size;
}

// ---- the modem's side ----
// VOICE All Call Status (0x2e), TLV 0x01: u8 count, then per call u8 id, state, type, direction, mode, is multiparty, ALS.
static void report_calls(qmux_proxy *p, const client *c, const qmi_msg *m)
{
  size_t n;
  const uint8_t *v = qmi_find(m, 0x01, &n);
  if (!v) return;
  qmi_rd r;
  qmi_rd_init(&r, v, n);
  qmux_calls calls = { .subscription = c->bindval >= 0 ? c->bindval : p->bind };
  unsigned count = qmi_rd_u8(&r);
  for (unsigned i = 0; i < count && !r.bad; i++) {
    const uint8_t *e = qmi_rd_bytes(&r, 7);
    if (!e || calls.n == QMUX_CALLS_MAX) break;
    calls.call[calls.n++] = (qmux_call){ e[0], e[1], e[2], e[3], e[4] };
  }
  if (r.bad) return;
  p->cfg.calls(p->cfg.calls_ctx, &calls);
}

// WMS Send Ack (0x37) answered "ack not sent" (0x54): the phone's own radio daemon is also a WMS client and has acknowledged the
// message the moment it arrived, so the guest's ack comes second. In the guest's eyes the ack is done; a failure makes CommCenter
// drop the message. Rewrites the response (in place, same size) to success; no other error of any message is touched.
static bool ack_already_sent(unsigned service, uint8_t *d, size_t n)
{
  qmi_msg m;
  if (service != QMI_SVC_WMS || !qmi_parse(d, n, &m) || m.type != QMI_RESPONSE || m.msg != WMS_SEND_ACK) return false;
  size_t len;
  const uint8_t *v = qmi_find(&m, 0x02, &len);
  uint16_t res, err;
  if (!v || !qmi_result(&m, &res, &err) || res == 0 || err != WMS_ERR_ACK_NOT_SENT) return false;
  memset((uint8_t *)v, 0, 4);                  // result 0, error 0
  return true;
}

static void modem_packet(qmux_proxy *p, client *c, const uint8_t *d, size_t n)
{
  qmi_msg m;
  if (!qmi_parse(d, n, &m)) return;
  size_t sdu = QMI_HEADER + m.length;
  if (m.type == QMI_RESPONSE) {
    if (m.txn == QMUX_BIND_TXN && (int)m.msg == bind_msg(p, c->service)) {
      uint8_t f[QMI_BUF + 16];
      size_t len = 5 + sdu;
      f[0] = 1; f[1] = (uint8_t)len; f[2] = (uint8_t)(len >> 8); f[3] = 0x80; f[4] = c->service; f[5] = c->cid;
      memcpy(f + 6, d, sdu);
      trace_frame(p, '<', f, sdu + 6, "proxy bind, not forwarded");
      return;
    }
    for (unsigned i = 0; i < c->nmap; i++) {
      if (c->map[i].up != m.txn) continue;
      client *to = c->map[i].c;
      uint16_t guest = c->map[i].guest;
      c->map[i] = c->map[--c->nmap];
      uint8_t out[QMI_BUF];
      if (sdu > sizeof out) return;
      memcpy(out, d, sdu);
      out[1] = (uint8_t)guest; out[2] = (uint8_t)(guest >> 8);
      pend_del(to, guest, m.msg);
      const char *note = to == c ? NULL : "shared endpoint";
      if (c->service == SVC_UIM) sdu = uim_for_guest(p, out, sdu);
      if (ack_already_sent(c->service, out, sdu)) note = "already acknowledged by the phone's radio daemon: answered as success";
      emit(p, to->service, to->cid, out, sdu, note);
      return;
    }
    return;                                    // nobody asked (a client released meanwhile)
  } else if (m.type != QMI_INDICATION) return;
  if (c->service == QMI_SVC_VOICE && m.msg == QMUX_VOICE_ALL_CALL_STATUS && p->cfg.calls) report_calls(p, c, &m);
  uint8_t ind[QMI_BUF];
  if (c->service == SVC_UIM && sdu <= sizeof ind) {
    memcpy(ind, d, sdu);
    sdu = uim_for_guest(p, ind, sdu);
    d = ind;
  }
  emit(p, c->service, c->cid, d, sdu, NULL);
  for (client *s = p->clients; s; s = s->next) if (s->via == c) emit(p, s->service, s->cid, d, sdu, "shared endpoint");
}

static void drain(qmux_proxy *p, qmi_transport *t, client *c)
{
  for (int k = 0; k < 64; k++) {
    uint32_t node, port;
    int n = t->recv(t, p->mbuf, sizeof p->mbuf, &node, &port, 0);
    if (n <= 0) return;
    if (!c) { if (port == QRTR_PORT_CTRL) ctrl_packet(p, p->mbuf, (size_t)n); }
    else if (c->up && node == c->srv.node && port == c->srv.port) modem_packet(p, c, p->mbuf, (size_t)n);
  }
}

static void *reader(void *arg)
{
  qmux_proxy *p = arg;
  for (;;) {
    struct pollfd pf[2 + MAX_CLIENTS];
    unsigned n = 0;
    pthread_mutex_lock(&p->mu);
    if (p->stop) { pthread_mutex_unlock(&p->mu); return NULL; }
    pf[n++] = (struct pollfd){ .fd = p->wake[0], .events = POLLIN };
    pf[n++] = (struct pollfd){ .fd = p->ctrl->fd(p->ctrl), .events = POLLIN };
    for (client *c = p->clients; c && n < 2 + MAX_CLIENTS; c = c->next) if (c->t) pf[n++] = (struct pollfd){ .fd = c->t->fd(c->t), .events = POLLIN };
    pthread_mutex_unlock(&p->mu);
    int rc = poll(pf, n, 500);
    if (rc < 0 && errno != EINTR) usleep(10000);
    pthread_mutex_lock(&p->mu);
    if (p->stop) { pthread_mutex_unlock(&p->mu); return NULL; }
    char junk[64];
    while (read(p->wake[0], junk, sizeof junk) > 0) {}
    if (rc > 0) {
      drain(p, p->ctrl, NULL);
      for (client *c = p->clients; c; c = c->next) if (c->t) drain(p, c->t, c);
    }
    pthread_mutex_unlock(&p->mu);
    flush_out(p);
  }
}

// ---- the guest's side: CTL ----
static void ctl_handle(qmux_proxy *p, const uint8_t *sdu, size_t n)
{
  if (n < 6) return;
  uint8_t flags = sdu[0], txn = sdu[1];
  uint16_t msg = (uint16_t)(sdu[2] | sdu[3] << 8), len = (uint16_t)(sdu[4] | sdu[5] << 8);
  if (flags != 0) return;                    // not a request
  if ((size_t)len > n - 6) { ctl_reply(p, txn, msg, QMUX_ERR_MALFORMED, NULL, 0); return; }
  qmi_msg m = { .type = 0, .tlvs = sdu + 6, .length = len };
  size_t tl;
  const uint8_t *v;
  switch (msg) {
  case CTL_VERSION: {
    uint8_t body[3 + 1 + 5 * 256];
    unsigned count = 0;
    size_t o = 4;
    uint8_t seen[256] = { 0 };
    #define ADD(svc, maj, min) do { body[o++] = (uint8_t)(svc); body[o++] = (uint8_t)(maj); body[o++] = (uint8_t)((maj) >> 8); body[o++] = (uint8_t)(min); body[o++] = (uint8_t)((min) >> 8); count++; seen[(uint8_t)(svc)] = 1; } while (0)
    ADD(0, CTL_VERSION_MAJOR, CTL_VERSION_MINOR);
    for (unsigned i = 0; i < p->nservers; i++) if (p->servers[i].service < 256 && !seen[p->servers[i].service]) ADD(p->servers[i].service, p->servers[i].version, 0);
    for (size_t i = 0; i < p->cfg.nfake_services; i++) if (!seen[p->cfg.fake_services[i]]) ADD(p->cfg.fake_services[i], 1, 0);
    if (!seen[SVC_BSP]) ADD(SVC_BSP, 1, 0);
    if (!seen[SVC_RFS]) ADD(SVC_RFS, 1, 0);
    body[0] = 0x01; body[1] = (uint8_t)(1 + 5 * count); body[2] = (uint8_t)((1 + 5 * count) >> 8); body[3] = (uint8_t)count;
    ctl_reply(p, txn, msg, 0, body, o);
    break;
  }
  case CTL_GET_CID: {
    v = qmi_find(&m, 0x01, &tl);
    if (!v || tl < 1) { ctl_reply(p, txn, msg, QMUX_ERR_MALFORMED, NULL, 0); break; }
    unsigned svc = v[0];
    bool fake = svc != 0 && is_fake(p, svc);
    const qrtr_server *srv = fake ? NULL : find_server(p, svc);
    if (svc == 0 || (!fake && !srv)) { ctl_reply(p, txn, msg, QMUX_ERR_INVALID_SERVICE_TYPE, NULL, 0); break; }
    unsigned limit = p->cfg.max_clients_per_service ? p->cfg.max_clients_per_service : 254, used = 0;
    if (limit > 254) limit = 254;
    bool taken[256] = { false };
    for (client *c = p->clients; c; c = c->next) if (c->service == svc) { taken[c->cid] = true; used++; }
    if (used >= limit || p->nclients >= MAX_CLIENTS) { ctl_reply(p, txn, msg, QMUX_ERR_CLIENT_IDS_EXHAUSTED, NULL, 0); break; }
    unsigned cid = 1;
    while (taken[cid]) cid++;
    client *c = calloc(1, sizeof *c);
    if (!c) { ctl_reply(p, txn, msg, 2, NULL, 0); break; }
    c->service = (uint8_t)svc; c->cid = (uint8_t)cid; c->fake = fake;
    c->bindval = p->bind;
    if (!fake && svc == QMI_SVC_NAS) {
      unsigned owners = 0;
      client *o = NULL;
      for (client *k = p->clients; k; k = k->next) {
        if (k->service != svc || k->fake || k->via || !k->t) continue;
        owners++;
        if (!o || (k->bindval == p->bind && o->bindval != p->bind)) o = k;
      }
      if (owners >= NAS_UPSTREAMS && o) { c->via = o; c->bindval = o->bindval; }
    }
    if (c->via) note_line(p, svc, cid, "shares an endpoint", -1, NULL);
    else if (!fake) {
      c->t = p->cfg.open_transport ? p->cfg.open_transport(p->cfg.transport_ctx) : qmi_qrtr_open();
      if (!c->t) { free(c); ctl_reply(p, txn, msg, QMUX_ERR_INTERNAL, NULL, 0); break; }
      c->srv = *srv;
      c->up = true;
    }
    c->next = p->clients; p->clients = c; p->nclients++;
    send_bind(p, c);
    wake(p);
    uint8_t body[5] = { 0x01, 2, 0, (uint8_t)svc, (uint8_t)cid };
    ctl_reply(p, txn, msg, 0, body, sizeof body);
    break;
  }
  case CTL_RELEASE_CID: {
    v = qmi_find(&m, 0x01, &tl);
    if (!v || tl < 2) { ctl_reply(p, txn, msg, QMUX_ERR_MALFORMED, NULL, 0); break; }
    client **pp = &p->clients;
    while (*pp && !((*pp)->service == v[0] && (*pp)->cid == v[1])) pp = &(*pp)->next;
    if (!*pp) { ctl_reply(p, txn, msg, QMUX_ERR_INVALID_CLIENT_ID, NULL, 0); break; }
    client *c = *pp;
    *pp = c->next;
    p->nclients--;
    if (c->via) map_forget(c->via, c);
    else if (c->t && hand_over(p, c)) {}
    if (c->t) c->t->close(c->t);
    free(c);
    wake(p);
    uint8_t body[5] = { 0x01, 2, 0, v[0], v[1] };
    ctl_reply(p, txn, msg, 0, body, sizeof body);
    break;
  }
  case CTL_SET_INSTANCE: {                    // the link id answered is the instance id asked for: a guess (libqmi: u16 link id)
    v = qmi_find(&m, 0x01, &tl);
    uint8_t body[5] = { 0x01, 2, 0, v && tl ? v[0] : 0, 0 };
    ctl_reply(p, txn, msg, 0, body, sizeof body);
    break;
  }
  case CTL_DATA_FORMAT: {                     // link protocol (TLV 0x10): echoed, 1 (802.3) when absent; the modem is not touched
    v = qmi_find(&m, 0x10, &tl);
    uint8_t body[5] = { 0x10, 2, 0, v && tl >= 2 ? v[0] : 1, v && tl >= 2 ? v[1] : 0 };
    ctl_reply(p, txn, msg, 0, body, sizeof body);
    break;
  }
  case CTL_SYNC:
    // The response only. A sync indication is what the modem sends by itself after a restart: CommCenter's QMux takes one as
    // "the modem lost its clients", disconnects every client and syncs again (PC boot of 2026-11-15: 17271 rounds).
    ctl_reply(p, txn, msg, 0, NULL, 0);
    break;
  case CTL_REVOKE: case CTL_INVALID_CID: case CTL_PS_CONFIG: case CTL_PS_SET: case CTL_PS_GET:
    ctl_reply(p, txn, msg, 0, NULL, 0);
    break;
  default:
    ctl_reply(p, txn, msg, QMUX_ERR_NOT_SUPPORTED, NULL, 0);
  }
}

// ---- the guest's side: services ----
static qmi_transport *open_t(qmux_proxy *p);
static bool dead_errno(int e) { return e == -ECONNRESET || e == -EHOSTUNREACH || e == -ENETRESET || e == -ENOTCONN || e == -ENETUNREACH || e == -ECONNREFUSED; }

// BSP (0xe2), answered here. CommCenter's activation driver (iOS 27.0.1, libCommCenterMCommandDrivers,
// QMIMav13ActivationCommandDriver) registers with 0xb00c (TLV 0x01, one byte) and takes the baseband's activation from the
// indication of the same id:
//   0x01         the state: 0 activated, 1 ready for a ticket, 2 not ready (it then waits for another indication)
//   0x52         the result of the last ticket: with "activated" CommCenter expects 0 or 2 ("activation result is unexpected")
//   0x50 / 0x51  the card of slot 1 / 2, one byte: 3 is what CommCenter turns into "service provisioned", 2 into "not
//                provisioned", 0 into "unavailable" (sent for a slot whose card no subscription of the modem uses: an empty
//                slot, or a SIM turned off in Android)
//   0x42 / 0x46  the ICCID of the card in slot 1 / 2 (ten bytes), 0x43 / 0x47 its IMSI (eight bytes): digits in reading
//                order (bsp_digits)
// While a slot is not "provisioned" CommCenter shows its line as emergency only and keeps SMS "not ready - BB not activated",
// whatever the registration says (the S25, 2026-11-15: line 2 registered at home on LTE and four empty signal dots, because the
// request for a BSP client got "invalid service type"). And an activation without the ICCID of any slot is "BB activated, but
// there is no SIM": the slots' states went back to "unknown" at once and the line stayed emergency only, the bars searching.
// 0xb001 asks for the chip id and serial number that go into an activation request (TLV 0x01: u32 chip id, u32 serial); this
// device is never activated through Apple with them, and the values are made up: 0xe1 is Qualcomm's JTAG manufacturer id with
// no part number.
//
// The file push (QMIBasebandSettingsDriver). Once a slot is provisioned CommCenter sends the carrier bundle's baseband files
// (PRI, GRI: DER, for Apple's baseband) in segments of 1024 bytes with 0xa000:
//   0x01  u8 file type, u8, u16 segment, u16 segments in all, the bytes; 0x10 the signature (last segment); 0x11 u8 subscription
// and wants in the response TLV 0x40 = u16 the segment expected next (anything else: "Next segment numbers are not matching"),
// then, after the last segment, the indication 0xa001 (0x01: u8 file type, u8 result, 0 = accepted; 0x10: u8 subscription).
// 0xe00d (SetConfig: 0x10 IMSI switch, 0x11 several PDNs to one APN) ends the push. A push that fails ("not supported") is
// followed by a baseband reset and tried again after it, for ever (the S25, 2026-11-15: a reset every 20 s, the status bar
// four dim dots). No modem but Apple's reads these files, so they are taken and dropped: the modem keeps the configuration
// its own firmware chose for the card.
// False: not a message answered here (the caller says "not supported", as the modem does to Apple's ids on its own services).

// The digits of an identity TLV: in reading order, two to a byte, the first in the high half. CommCenter prints the bytes as hex
// and takes the first characters of the IMSI as the subscriber's own MCC and MNC, which decide "home" or "roaming": with the
// card file's bytes as they are (each byte's halves the other way round, and EF IMSI starting with a parity half that is no
// digit) a Turkish card's 286 03 was read as 296 83 and the line was roaming in its own network (the S25, 2026-11-16).
// `skip` halves are dropped at the front, the end is filled with F.
static void bsp_digits(uint8_t *out, const uint8_t *ef, size_t n, unsigned skip)
{
  for (size_t i = 0; i < 2 * n; i++) {
    size_t s = i + skip;                      // the half of the file this digit is in: the low half of a byte comes first
    unsigned d = s < 2 * n ? (s & 1 ? ef[s / 2] >> 4 : ef[s / 2] & 0xfu) : 0xfu;
    if (i & 1) out[i / 2] |= (uint8_t)d; else out[i / 2] = (uint8_t)(d << 4);
  }
}

static bool bsp_handle(qmux_proxy *p, client *c, const qmi_msg *m)
{
  qmi_buf b;
  switch (m->msg) {
  case BSP_ACTIVATION_REGISTER:
    reply_svc(p, c->service, c->cid, m->txn, m->msg, 0, 0, NULL, 0, "bsp");
    qmi_msg_begin(&b, QMI_INDICATION, 0, BSP_ACTIVATION_REGISTER);
    qmi_tlv_u8(&b, 0x01, 0);
    qmi_tlv_u8(&b, 0x52, 0);
    for (int i = 0; i < 2; i++) {
      const bsp_card *k = &p->cards[i];
      uint8_t d[sizeof k->iccid];
      if (k->have_iccid) { bsp_digits(d, k->iccid, sizeof k->iccid, 0); qmi_tlv(&b, i ? 0x46 : 0x42, d, sizeof k->iccid); }
      if (k->have_imsi) { bsp_digits(d, k->imsi, sizeof k->imsi, 1); qmi_tlv(&b, i ? 0x47 : 0x43, d, sizeof k->imsi); }
      qmi_tlv_u8(&b, i ? 0x51 : 0x50, k->have_iccid ? 3 : 0);
    }
    qmi_msg_end(&b);
    if (!b.overflow) emit(p, c->service, c->cid, b.data, b.size, "bsp");
    return true;
  case BSP_CHIP_ID: {
    uint8_t chip[11] = { 0x01, 8, 0, 0xe1, 0, 0, 0, 1, 0, 0, 0 };
    reply_svc(p, c->service, c->cid, m->txn, m->msg, 0, 0, chip, sizeof chip, "bsp");
    return true;
  }
  case BSP_SEND_FILE: {
    size_t n = 0, sn = 0;
    const uint8_t *v = qmi_find(m, 0x01, &n), *sub = qmi_find(m, 0x11, &sn);
    if (!v || n < 6) { reply_svc(p, c->service, c->cid, m->txn, m->msg, 1, QMUX_ERR_MALFORMED, NULL, 0, "bsp file segment"); return true; }
    unsigned segment = v[2] | v[3] << 8, total = v[4] | v[5] << 8, next = segment + 1;
    uint8_t expect[5] = { 0x40, 2, 0, (uint8_t)next, (uint8_t)(next >> 8) };
    reply_svc(p, c->service, c->cid, m->txn, m->msg, 0, 0, expect, sizeof expect, "bsp file segment");
    if (next >= total) {
      uint8_t status[2] = { v[0], 0 };
      qmi_msg_begin(&b, QMI_INDICATION, 0, BSP_FILE_STATUS);
      qmi_tlv(&b, 0x01, status, sizeof status);
      if (sub && sn >= 1) qmi_tlv_u8(&b, 0x10, sub[0]);
      qmi_msg_end(&b);
      if (!b.overflow) emit(p, c->service, c->cid, b.data, b.size, "bsp file taken");
    }
    return true;
  }
  case BSP_SET_CONFIG:
    reply_svc(p, c->service, c->cid, m->txn, m->msg, 0, 0, NULL, 0, "bsp");
    return true;
  }
  return false;
}

// PDC Activate Config is how CommCenter makes the baseband read the files it pushed (activation type 1, "refresh"). The files
// went nowhere (bsp_handle) and the modem's own configuration must stay as it is, so the request is not sent: the rule answers
// it and this is the indication a modem sends when the activation is done (0x01: u16 error, 0x10: the request's token).
static void pdc_activated(qmux_proxy *p, client *c, const qmi_msg *m)
{
  qmi_buf b;
  size_t n = 0;
  const uint8_t *token = qmi_find(m, 0x10, &n);
  qmi_msg_begin(&b, QMI_INDICATION, 0, PDC_ACTIVATE_CONFIG);
  qmi_tlv_u16(&b, 0x01, 0);
  if (token && n) qmi_tlv(&b, 0x10, token, n);
  qmi_msg_end(&b);
  if (!b.overflow) emit(p, c->service, c->cid, b.data, b.size, "pdc refresh");
}

// RFS (0x2c), answered here. Apple's baseband keeps its file system on the application processor; ABM (libBasebandManager's
// FSModule over QMIRFSCommandDriver, iOS 27.0.1) turns the baseband's "sync wanted" indication on with 0x0800 and, when the
// baseband is ready and every two hours after, asks it with 0x20 (TLV 0x01: u32 0) to write out what changed. It then waits
// 9 s for that sync to arrive at its file server and resets the baseband when it does not ("RFS sync watchdog timer expired"),
// unless the answer says there is nothing to write: a response with an error and TLV 0x11 = u32 0x1f ("Nothing to sync"; a
// success, with or without the sync token of TLV 0x10, means "sync started"). This modem keeps its own file system, so that is
// the answer. Without the service the client never came up, the request was never sent and the watchdog fired 9 s after every
// start (the S25, 2026-11-15).
// False: not a message answered here.
static bool rfs_handle(qmux_proxy *p, client *c, const qmi_msg *m)
{
  static const uint8_t nothing[7] = { 0x11, 4, 0, RFS_NOTHING_TO_SYNC, 0, 0, 0 };
  switch (m->msg) {
  case RFS_ENABLE_INDICATIONS:
    reply_svc(p, c->service, c->cid, m->txn, m->msg, 0, 0, NULL, 0, "rfs");
    return true;
  case RFS_SYNC:
    reply_svc(p, c->service, c->cid, m->txn, m->msg, 1, QMUX_ERR_NO_EFFECT, nothing, sizeof nothing, "rfs: nothing to sync");
    return true;
  }
  return false;
}

// ---- the data path's settings ----
// CommCenter sets up the data link of its own baseband: WDA Set Data Format and Set QMAP Settings for an endpoint of PCIe
// type (3, interface 4), and it binds each context's WDS clients to a mux id of that link without naming an endpoint
// (context N's clients: mux id N + 1, its packets on pdp_ipN). This modem's packets run over the phone's own link (rmnet
// over IPA, set up by the phone's kernel and by rild): its answers were "invalid data format" and "invalid argument" (the
// S25, 2026-11-16). So the two format requests are answered here with what was asked for and never sent, and a bind goes
// to the modem with the phone's endpoint (embedded, interface 1) and a mux id of the range Android's own calls use:
// rmnet_dataN is mux id N + 1, and CommCenter's mux id m becomes m + DATA_MUX_BASE (pdp_ip0 on rmnet_data7).
static void echo_tlv(qmi_buf *b, const qmi_msg *m, uint8_t from, uint8_t as)
{
  size_t n = 0;
  const uint8_t *v = qmi_find(m, from, &n);
  if (v) qmi_tlv(b, as, v, n);
}

// False: not a message answered here.
static bool wda_handle(qmux_proxy *p, client *c, const qmi_msg *m)
{
  // request TLV -> response TLV: the response counts the uplink limits where the request has the endpoint
  static const uint8_t format[][2] = { { 0x10, 0x10 }, { 0x11, 0x11 }, { 0x12, 0x12 }, { 0x13, 0x13 }, { 0x14, 0x14 }, { 0x15, 0x15 }, { 0x16, 0x16 },
                                       { 0x1b, 0x17 }, { 0x1c, 0x18 }, { 0x18, 0x19 }, { 0x19, 0x1a }, { 0x1a, 0x1b } };
  if (m->msg != WDA_SET_DATA_FORMAT && m->msg != WDA_SET_QMAP_SETTINGS) return false;
  qmi_buf b;
  qmi_msg_begin(&b, QMI_RESPONSE, 0, 0);             // for its TLVs only
  if (m->msg == WDA_SET_DATA_FORMAT) for (unsigned i = 0; i < sizeof format / sizeof *format; i++) echo_tlv(&b, m, format[i][0], format[i][1]);
  else echo_tlv(&b, m, 0x10, 0x10);                  // in-band flow control
  if (b.overflow) return false;
  reply_svc(p, c->service, c->cid, m->txn, m->msg, 0, 0, b.data + QMI_HEADER, b.size - QMI_HEADER, "wda: the phone's link stays as it is");
  return true;
}

// A WDS Bind Mux Data Port request for the modem, in place (`cap` bytes of room): the new size. A request that names its
// endpoint, or a mux id past the phone's range, goes as it is.
static size_t wds_bind_for_modem(uint8_t *d, size_t n, size_t cap)
{
  static const uint8_t ep[8] = { DATA_EP_EMBEDDED, 0, 0, 0, DATA_EP_IFACE, 0, 0, 0 };
  qmi_msg m;
  size_t len = 0;
  if (!qmi_parse(d, n, &m) || qmi_find(&m, 0x10, &len)) return n;
  const uint8_t *mux = qmi_find(&m, 0x11, &len);
  if (!mux || len != 1 || !mux[0] || mux[0] + DATA_MUX_BASE > DATA_MUX_LAST) return n;
  qmi_buf b;
  qmi_msg_begin(&b, m.type, m.txn, m.msg);
  qmi_tlv(&b, 0x10, ep, sizeof ep);
  qmi_tlv_u8(&b, 0x11, (uint8_t)(mux[0] + DATA_MUX_BASE));
  for (size_t at = 0; at + 3 <= m.length; ) {
    len = (size_t)(m.tlvs[at + 1] | m.tlvs[at + 2] << 8);
    if (at + 3 + len > m.length) return n;
    if (m.tlvs[at] != 0x11) qmi_tlv(&b, m.tlvs[at], m.tlvs + at + 3, len);
    at += 3 + len;
  }
  qmi_msg_end(&b);
  if (b.overflow || b.size > cap) return n;
  memcpy(d, b.data, b.size);
  return b.size;
}

// ---- what the guest changes in the modem ----
// The requests that change the modem for the whole phone, every TLV of theirs, for the engine log: NAS Set System
// Selection Preference (0x33) and Set Technology Preference (0x2a), DMS Set Operating Mode (0x2e). Only these: every
// other payload can hold personal data and is never logged. Names: libqmi's.
typedef struct { uint8_t id; const char *name; char as; } set_tlv;      // as: n number, l PLMN selection, b bytes
static const set_tlv ssp_tlvs[] = {
  { 0x10, "emergency-mode", 'n' }, { 0x11, "mode-preference", 'n' }, { 0x12, "band-preference", 'n' }, { 0x13, "cdma-prl-preference", 'n' },
  { 0x14, "roaming-preference", 'n' }, { 0x15, "lte-band-preference", 'n' }, { 0x16, "network-selection", 'l' }, { 0x17, "change-duration", 'n' },
  { 0x18, "service-domain-preference", 'n' }, { 0x19, "gsm-wcdma-acquisition-order", 'n' }, { 0x1a, "mnc-pcs-digit", 'n' },
  { 0x1d, "tdscdma-band-preference", 'n' }, { 0x1e, "acquisition-order", 'b' }, { 0x1f, "registration-restriction", 'n' },
  { 0x21, "usage-preference", 'n' }, { 0x23, "voice-domain-preference", 'n' }, { 0x24, "extended-lte-bands", 'b' },
  { 0x2f, "nr5g-sa-bands", 'b' }, { 0x30, "nr5g-nsa-bands", 'b' },
};
static const set_tlv technology_tlvs[] = { { 0x01, "technology-preference", 'b' } };
static const set_tlv mode_tlvs[] = { { 0x01, "operating-mode", 'n' } };
#define SET_TLV_BYTES 24          // of one value, at most
#define SET_LINE 380              // one line of the engine log (baseband.c's stream cuts longer ones anywhere)

static void set_value(char *out, size_t size, char as, const uint8_t *v, size_t n)
{
  if (as == 'n' && (n == 1 || n == 2 || n == 4 || n == 8)) {
    uint64_t x = 0;
    for (size_t i = n; i-- > 0;) x = x << 8 | v[i];
    snprintf(out, size, "0x%0*llx", (int)(2 * n), (unsigned long long)x);
    return;
  }
  if (as == 'l' && n == 5) {
    snprintf(out, size, "mode=0x%02x,mcc=%u,mnc=%u", v[0], (unsigned)(v[1] | v[2] << 8), (unsigned)(v[3] | v[4] << 8));
    return;
  }
  size_t o = 0, k = n < SET_TLV_BYTES ? n : SET_TLV_BYTES;
  if (size) out[0] = 0;
  for (size_t i = 0; i < k && o + 3 <= size; i++, o += 2) snprintf(out + o, size - o, "%02x", v[i]);
  if (n > k) snprintf(out + o, size - o, "..(%zu bytes)", n);
}

static void log_change(qmux_proxy *p, unsigned service, unsigned cid, const qmi_msg *m)
{
  const set_tlv *t;
  size_t nt;
  const char *what;
  if (service == QMI_SVC_NAS && m->msg == 0x33) { t = ssp_tlvs; nt = sizeof ssp_tlvs / sizeof *ssp_tlvs; what = "set system selection preference"; }
  else if (service == QMI_SVC_NAS && m->msg == 0x2a) { t = technology_tlvs; nt = 1; what = "set technology preference"; }
  else if (service == QMI_SVC_DMS && m->msg == 0x2e) { t = mode_tlvs; nt = 1; what = "set operating mode"; }
  else return;
  if (!p->cfg.log) return;
  char nb[16], line[SET_LINE + 128];
  int head = snprintf(line, sizeof line, "%s * %s c%u %s:", p->name, svc_name(service, nb, sizeof nb), cid, what);
  size_t o = (size_t)head;
  for (size_t at = 0; at + 3 <= m->length;) {
    uint8_t id = m->tlvs[at];
    size_t n = (size_t)(m->tlvs[at + 1] | m->tlvs[at + 2] << 8);
    if (n > m->length - at - 3) break;
    const set_tlv *k = NULL;
    for (size_t i = 0; i < nt; i++) if (t[i].id == id) k = &t[i];
    char value[2 * SET_TLV_BYTES + 32], item[128];
    set_value(value, sizeof value, k ? k->as : 'b', m->tlvs + at + 3, n);
    int len = k ? snprintf(item, sizeof item, " %s(0x%02x)=%s", k->name, id, value) : snprintf(item, sizeof item, " 0x%02x=%s", id, value);
    if (o + (size_t)len > SET_LINE) {
      fprintf(p->cfg.log, "%s\n", line);
      o = (size_t)snprintf(line, sizeof line, "%s * %s c%u %s (more):", p->name, svc_name(service, nb, sizeof nb), cid, what);
    }
    o += (size_t)snprintf(line + o, sizeof line - o, "%s", item);
    at += 3 + n;
  }
  fprintf(p->cfg.log, "%s\n", line);
  fflush(p->cfg.log);
}

static void service_handle(qmux_proxy *p, unsigned service, unsigned cid, const uint8_t *sdu, size_t n)
{
  qmi_msg m;
  if (!qmi_parse(sdu, n, &m)) {
    if (n >= 5) reply_svc(p, service, cid, (uint16_t)(sdu[1] | sdu[2] << 8), (uint16_t)(sdu[3] | sdu[4] << 8), 1, QMUX_ERR_MALFORMED, NULL, 0, "malformed request");
    return;
  }
  if (m.type != QMI_REQUEST) return;
  size_t sn = QMI_HEADER + m.length;          // bytes past the declared length are not forwarded
  client *c = find_client(p, service, cid);
  if (!c) { reply_svc(p, service, cid, m.txn, m.msg, 1, QMUX_ERR_INVALID_CLIENT_ID, NULL, 0, "no such client"); return; }
  if (c->fake) {
    if (service == SVC_BSP && bsp_handle(p, c, &m)) return;
    if (service == SVC_RFS && rfs_handle(p, c, &m)) return;
    reply_svc(p, service, cid, m.txn, m.msg, 1, QMUX_ERR_NOT_SUPPORTED, NULL, 0, "fake service");
    return;
  }
  log_change(p, service, cid, &m);              // ahead of the policy: a refused request is shown too
  const qmux_rule *r = find_rule(p, service, m.msg, &m);
  if (r) {
    if (r->action == QMUX_DENY) {
      note_line(p, service, cid, "policy deny", m.msg, r->why);
      reply_svc(p, service, cid, m.txn, m.msg, 1, r->error ? r->error : QMUX_ERR_NOT_SUPPORTED, NULL, 0, "policy deny");
      return;
    }
    if (r->action == QMUX_FAKE) {
      note_line(p, service, cid, "policy fake", m.msg, r->why);
      reply_svc(p, service, cid, m.txn, m.msg, 0, 0, r->tlvs, r->tlvs_len, "policy fake");
      if (service == SVC_PDC && m.msg == PDC_ACTIVATE_CONFIG) pdc_activated(p, c, &m);
      return;
    }
    if (r->action == QMUX_LOG) note_line(p, service, cid, "policy log", m.msg, r->why);
  }
  if (service == SVC_WDA && wda_handle(p, c, &m)) return;
  if (service == QMI_SVC_VOICE && (int)m.msg == bind_msg(p, service)) {
    // Which subscription this client's calls are on (report_calls); the bind itself goes to the modem as it is.
    size_t tl;
    const uint8_t *v = qmi_find(&m, 0x01, &tl);
    if (v && tl >= 1) c->bindval = v[0];
  }
  if (service == QMI_SVC_NAS && (int)m.msg == bind_msg(p, service)) {
    // The guest binds this client to a subscription: it must talk through a socket bound to the same one.
    size_t tl;
    const uint8_t *v = qmi_find(&m, 0x01, &tl);
    int val = v && tl >= 1 ? v[0] : -1;
    bool shared = c->via != NULL;
    if (!shared) for (client *s = p->clients; s && !shared; s = s->next) shared = s->via == c;
    if (val >= 0 && shared && val != c->bindval) {
      if (c->via) { map_forget(c->via, c); fail_one(p, c); c->via = NULL; }
      else { fail_one(p, c); hand_over(p, c); }
      client *o = NULL;
      for (client *k = p->clients; k && !o; k = k->next) if (k != c && k->service == service && !k->fake && !k->via && k->t && k->bindval == val) o = k;
      c->bindval = val;
      if (o) c->via = o;
      else {
        const qrtr_server *srv = find_server(p, service);
        c->t = srv ? open_t(p) : NULL;
        if (!c->t) { reply_svc(p, service, cid, m.txn, m.msg, 1, QMUX_ERR_INTERNAL, NULL, 0, "no endpoint for this subscription"); return; }
        c->srv = *srv; c->up = true; c->nmap = 0;
        wake(p);
      }
    } else if (val >= 0 && !shared) c->bindval = val;
    if (c->via) { reply_svc(p, service, cid, m.txn, m.msg, 0, 0, NULL, 0, "shared endpoint, already bound"); return; }
  }
  client *o = c->via ? c->via : c;
  if (!o->up) { reply_svc(p, service, cid, m.txn, m.msg, 1, QMUX_ERR_INTERNAL, NULL, 0, "modem endpoint down"); return; }
  if (o->nmap == sizeof o->map / sizeof *o->map) { reply_svc(p, service, cid, m.txn, m.msg, 1, 2, NULL, 0, "too many requests in flight"); return; }
  uint8_t out[QMI_BUF];
  if (sn > sizeof out) return;
  memcpy(out, sdu, sn);
  if (service == QMI_SVC_WDS && m.msg == WDS_BIND_MUX_DATA_PORT) sn = wds_bind_for_modem(out, sn, sizeof out);
  uint16_t up = ++o->next_txn;
  if (up == 0 || up >= 0xfff0) up = o->next_txn = 1;      // QMUX_BIND_TXN is above
  out[1] = (uint8_t)up; out[2] = (uint8_t)(up >> 8);
  int rc = o->t->send(o->t, o->srv.node, o->srv.port, out, sn);
  if (rc < 0) {
    if (dead_errno(rc)) { fail_pending(p, o); o->up = false; }
    reply_svc(p, service, cid, m.txn, m.msg, 1, QMUX_ERR_INTERNAL, NULL, 0, "send to the modem failed");
    return;
  }
  o->map[o->nmap].up = up; o->map[o->nmap].guest = m.txn; o->map[o->nmap].c = c; o->nmap++;
  pend_add(c, m.txn, m.msg);
}

static void handle_frame(qmux_proxy *p, const uint8_t *f, size_t n)
{
  trace_frame(p, '>', f, n, NULL);
  if (p->halted) return;
  if (f[3] & 0x80) { note_line(p, f[4], f[5], "frame with the service flag from the guest, dropped", -1, NULL); return; }
  if (f[4] == 0) ctl_handle(p, f + 6, n - 6);
  else service_handle(p, f[4], f[5], f + 6, n - 6);
}

static void drain_rx(qmux_proxy *p)
{
  size_t pos = 0;
  for (;;) {
    while (pos < p->rxn && p->rx[pos] != 0x01) { pos++; p->dropped++; }
    if (p->rxn - pos < 3) break;
    size_t len = (size_t)(p->rx[pos + 1] | p->rx[pos + 2] << 8), total = len + 1;
    if (len < 5 || total > MAX_FRAME) { pos++; p->dropped++; continue; }      // not a frame start: resynchronise
    if (p->rxn - pos < total) break;
    handle_frame(p, p->rx + pos, total);
    pos += total;
  }
  memmove(p->rx, p->rx + pos, p->rxn - pos);
  p->rxn -= pos;
}

void qmux_proxy_from_guest(qmux_proxy *p, const uint8_t *bytes, size_t len)
{
  pthread_mutex_lock(&p->mu);
  while (len) {
    size_t room = sizeof p->rx - p->rxn, k = len < room ? len : room;
    memcpy(p->rx + p->rxn, bytes, k);
    p->rxn += k; bytes += k; len -= k;
    drain_rx(p);
  }
  bool out = p->outn != 0;
  pthread_mutex_unlock(&p->mu);
  if (out) wake(p);                           // the answers leave from the reader thread
}

// ---- create, destroy ----
static qmi_transport *open_t(qmux_proxy *p) { return p->cfg.open_transport ? p->cfg.open_transport(p->cfg.transport_ctx) : qmi_qrtr_open(); }

// The card status: the subscription whose GW application is ready (-1: none, or no answer), and the ICCID and IMSI of each
// subscription's card for the BSP indication (read through that subscription's provisioning session: nothing is bound).
static int read_cards(qmux_proxy *p)
{
  qmi_transport *t = open_t(p);
  if (!t) return -1;
  int err = 0;
  qmi_client *c = qmi_client_open(t, QMI_SVC_UIM, 1000, &err);
  if (!c) return -1;
  qmi_uim_status st;
  uint16_t qe = 0;
  int rc = qmi_uim_get_card_status(c, &st, &qe);
  if (!rc) {
    for (int i = 0; i < st.ncards && i < MAX_CARDS; i++) {       // as card_status_map says it: a slot status can come ahead of the guest's first card status
      const qmi_uim_card *k = &st.cards[i];
      bool live = false;
      for (int a = 0; a < k->napps; a++) if (k->apps[a].state > 1) live = true;
      p->card_off[i] = k->card_state == 1 && k->napps && !live && i != st.gw_primary_card && i != st.gw_secondary_card;
    }
    static const uint8_t mf[] = { 0x00, 0x3f }, adf[] = { 0x00, 0x3f, 0xff, 0x7f };      // little-endian words, as qmictl sends them
    for (int sub = 0; sub < 2; sub++) {
      int card = sub ? st.gw_secondary_card : st.gw_primary_card, session = sub ? 2 : 0, sw = 0;
      if (card < 0 || card > 1) continue;
      bsp_card *k = &p->cards[card];
      uint8_t ef[32];
      size_t n = 0;
      if (!qmi_uim_read_transparent(c, session, 0x2fe2, mf, sizeof mf, ef, sizeof ef, &n, &sw, &qe) && n >= sizeof k->iccid) { memcpy(k->iccid, ef, sizeof k->iccid); k->have_iccid = true; }
      n = 0;
      if (!qmi_uim_read_transparent(c, session, 0x6f07, adf, sizeof adf, ef, sizeof ef, &n, &sw, &qe) && n >= 1 + sizeof k->imsi) { memcpy(k->imsi, ef + 1, sizeof k->imsi); k->have_imsi = true; }
    }
  }
  qmi_client_close(c);
  return rc ? -1 : qmi_uim_ready_subscription(&st);
}

qmux_proxy *qmux_proxy_create(const qmux_proxy_config *cfg, void (*to_guest)(void *ctx, const uint8_t *frame, size_t len), void *ctx)
{
  if (!cfg || !to_guest) { errno = EINVAL; return NULL; }
  qmux_proxy *p = calloc(1, sizeof *p);
  if (!p) return NULL;
  p->cfg = *cfg;
  p->to_guest = to_guest;
  p->ctx = ctx;
  snprintf(p->name, sizeof p->name, "%s", cfg->name ? cfg->name : "qmux");
  p->wake[0] = p->wake[1] = -1;
  pthread_mutex_init(&p->mu, NULL);
  if (pipe2(p->wake, O_CLOEXEC | O_NONBLOCK) < 0) goto fail;
  p->ctrl = open_t(p);
  if (!p->ctrl) goto fail;
  qrtr_server tmp[MAX_SERVERS];
  int n = qrtr_lookup(p->ctrl, 0, tmp, MAX_SERVERS, 2000);
  if (n < 0) { errno = -n; goto fail; }
  for (int i = 0; i < n && i < MAX_SERVERS; i++) p->servers[p->nservers++] = tmp[i];
  p->bind = cfg->bind_subscription >= 0 ? cfg->bind_subscription : -1;
  int ready = read_cards(p);
  if (cfg->bind_subscription == QMUX_BIND_AUTO || cfg->bind_subscription == QMUX_BIND_OTHER) p->bind = ready < 0 ? -1 : cfg->bind_subscription == QMUX_BIND_AUTO ? ready : 1 - ready;
  if (cfg->trace_path) {
    int fd = open(cfg->trace_path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0) { fchmod(fd, 0600); p->trace = fdopen(fd, "a"); if (!p->trace) close(fd); }
  }
  if (cfg->log) fprintf(cfg->log, "%s * up: %u name service entries, subscription binding %d, cards for BSP: slot 1 %s%s%s, slot 2 %s%s%s\n", p->name, p->nservers, p->bind,
                        p->cards[0].have_iccid ? "ICCID" : "none", p->cards[0].have_imsi ? " IMSI" : "", p->card_off[0] ? " (turned off in Android: an empty slot to the guest)" : "",
                        p->cards[1].have_iccid ? "ICCID" : "none", p->cards[1].have_imsi ? " IMSI" : "", p->card_off[1] ? " (turned off in Android: an empty slot to the guest)" : "");
  if (pthread_create(&p->thr, NULL, reader, p)) goto fail;
  p->started = true;
  return p;
fail:;
  int e = errno;
  if (p->ctrl) p->ctrl->close(p->ctrl);
  if (p->wake[0] >= 0) { close(p->wake[0]); close(p->wake[1]); }
  if (p->trace) fclose(p->trace);
  free(p);
  errno = e;
  return NULL;
}

void qmux_proxy_halt(qmux_proxy *p)
{
  pthread_mutex_lock(&p->mu);
  p->halted = true;
  pthread_mutex_unlock(&p->mu);
}

void qmux_proxy_destroy(qmux_proxy *p)
{
  if (!p) return;
  pthread_mutex_lock(&p->mu);
  p->stop = true;
  pthread_mutex_unlock(&p->mu);
  wake(p);
  if (p->started) pthread_join(p->thr, NULL);
  while (p->clients) { client *c = p->clients; p->clients = c->next; if (c->t) c->t->close(c->t); free(c); }
  p->ctrl->close(p->ctrl);
  close(p->wake[0]); close(p->wake[1]);
  if (p->trace) fclose(p->trace);
  free(p->out);
  pthread_mutex_destroy(&p->mu);
  free(p);
}

unsigned qmux_proxy_client_count(qmux_proxy *p) { pthread_mutex_lock(&p->mu); unsigned n = p->nclients; pthread_mutex_unlock(&p->mu); return n; }
unsigned qmux_proxy_dropped_bytes(qmux_proxy *p) { pthread_mutex_lock(&p->mu); unsigned n = p->dropped; pthread_mutex_unlock(&p->mu); return n; }
