// SPDX-License-Identifier: MIT
// Snapshot and restore of the modem's settings (modem_state.h). TLV ids from libqmi's data/qmi-service-{nas,dms}.json.
#define _GNU_SOURCE
#include "modem_state.h"
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { NAS_GET_SSP = 0x34, NAS_SET_SSP = 0x33, DMS_GET_MODE = 0x2d, DMS_SET_MODE = 0x2e, SET_DURATION = 0x17 };
enum { GET_NET_SELECTION = 0x16, GET_MANUAL_PLMN = 0x1b, SET_NET_SELECTION = 0x16, SET_PCS_DIGIT = 0x1a };
// Milliseconds: one read at start and at stop, one write, and all of the snapshot or restore together (xnuhost has 20 s
// to end after SIGTERM, and the call path takes up to 6 of them).
enum { SNAP_CALL = 1000, SNAP_TOTAL = 4000, REST_CALL = 1500, SET_CALL = 3000, REST_TOTAL = 8000 };
#define SSP_MAX 2048

// Get TLV id -> Set TLV id and the value's length (0: a count byte and that many bytes).
static const struct field { uint8_t get, set, len; const char *name; } fields[] = {
  { 0x10, 0x10, 1,  "emergency-mode" },
  { 0x11, 0x11, 2,  "mode-preference" },
  { 0x12, 0x12, 8,  "band-preference" },
  { 0x14, 0x14, 2,  "roaming-preference" },
  { 0x15, 0x15, 8,  "lte-band-preference" },
  { 0x18, 0x18, 4,  "service-domain-preference" },
  { 0x19, 0x19, 4,  "gsm-wcdma-acquisition-order" },
  { 0x1a, 0x1d, 8,  "tdscdma-band-preference" },
  { 0x1c, 0x1e, 0,  "acquisition-order" },
  { 0x1d, 0x1f, 4,  "registration-restriction" },
  { 0x1f, 0x21, 4,  "usage-preference" },
  { 0x20, 0x23, 4,  "voice-domain-preference" },
  { 0x23, 0x24, 32, "extended-lte-bands" },
  { 0x2c, 0x2f, 64, "nr5g-sa-bands" },
  { 0x2d, 0x30, 64, "nr5g-nsa-bands" },
};
#define NFIELDS (sizeof fields / sizeof *fields)

typedef struct { bool have; size_t n; uint8_t tlvs[SSP_MAX]; } ssp;

struct br_modem_state {
  br_modem_state_config cfg;
  ssp sub[3];                    // 0, 1: the subscriptions; 2: unbound, when the client cannot be bound
  bool have_mode;
  uint8_t mode;
};

// One snapshot or restore: the time it may still take, and whether the modem has stopped answering.
typedef struct {
  br_modem_state *s;
  int64_t end;
  int per_call;
  bool dead;
  unsigned differ, written, failed, unread;
} run;

static int64_t now_ms(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

__attribute__((format(printf, 2, 3))) static void say(const br_modem_state *s, const char *fmt, ...)
{
  if (!s->cfg.log) return;
  char line[480];
  int n = snprintf(line, sizeof line, "modem state: ");
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line + n, sizeof line - (size_t)n, fmt, ap);
  va_end(ap);
  s->cfg.log(s->cfg.log_ctx, line);
}

static void hex(const uint8_t *v, size_t n, char *out, size_t size)
{
  if (!v) { snprintf(out, size, "absent"); return; }
  if (size) out[0] = 0;
  for (size_t i = 0, o = 0; i < n && o + 3 <= size; i++, o += 2) snprintf(out + o, size - o, "%02x", v[i]);
}

static const char *why(int rc, uint16_t qe, char *buf, size_t n)
{
  if (rc == -EREMOTEIO) snprintf(buf, n, "modem error 0x%04x %s", qe, qmi_error_name(qe));
  else if (rc == -ETIMEDOUT) snprintf(buf, n, "no answer");
  else snprintf(buf, n, "%s", strerror(-rc));
  return buf;
}

// The request, within what is left of the run's time. A request without an answer ends the run.
static int ask(run *r, qmi_client *c, qmi_buf *req, qmi_buf *rb, qmi_msg *m, int per_call, uint16_t *qe)
{
  *qe = 0;
  int64_t left = r->end - now_ms();
  if (r->dead || left <= 0) return -ETIMEDOUT;
  qmi_msg_end(req);
  int rc = qmi_call_ok(c, req, rb, m, left < per_call ? (int)left : per_call, qe);
  if (rc == -ETIMEDOUT) r->dead = true;
  return rc;
}

static qmi_client *open_client(run *r, unsigned service)
{
  const br_modem_state_config *cfg = &r->s->cfg;
  if (r->dead || now_ms() >= r->end) return NULL;
  qmi_transport *t = cfg->open_transport ? cfg->open_transport(cfg->transport_ctx) : qmi_qrtr_open();
  if (!t) { say(r->s, "no QRTR socket: %s", strerror(errno)); return NULL; }
  int err = 0;
  qmi_client *c = qmi_client_open(t, service, 0, &err);
  if (!c) say(r->s, "no %s service: %s", qmi_service_name(service), strerror(-err));
  return c;
}

static const char *sub_name(int i) { return i == 0 ? "sub 0" : i == 1 ? "sub 1" : "unbound"; }

// A NAS client, bound to subscription i (2: not bound). NULL: no client, or the bind was refused.
static qmi_client *open_nas(run *r, int i)
{
  qmi_client *c = open_client(r, QMI_SVC_NAS);
  if (!c || i == 2) return c;
  qmi_buf req, rb;
  qmi_msg m;
  uint16_t qe;
  char w[80];
  qmi_msg_begin(&req, QMI_REQUEST, 0, (uint16_t)r->s->cfg.nas_bind_msg);
  qmi_tlv_u8(&req, 0x01, (uint8_t)i);
  int rc = ask(r, c, &req, &rb, &m, r->per_call, &qe);
  if (!rc) return c;
  say(r->s, "%s: NAS bind failed: %s", sub_name(i), why(rc, qe, w, sizeof w));
  qmi_client_close(c);
  return NULL;
}

static bool read_ssp(run *r, qmi_client *c, int i, ssp *out)
{
  qmi_buf req, rb;
  qmi_msg m;
  uint16_t qe;
  char w[80];
  qmi_msg_begin(&req, QMI_REQUEST, 0, NAS_GET_SSP);
  int rc = ask(r, c, &req, &rb, &m, r->per_call, &qe);
  if (!rc && m.length > sizeof out->tlvs) rc = -EMSGSIZE;
  if (rc) { say(r->s, "%s: reading the system selection preference failed: %s", sub_name(i), why(rc, qe, w, sizeof w)); return false; }
  memcpy(out->tlvs, m.tlvs, m.length);
  out->n = m.length;
  out->have = true;
  return true;
}

static bool read_mode(run *r, qmi_client *c, uint8_t *mode)
{
  qmi_buf req, rb;
  qmi_msg m;
  uint16_t qe;
  char w[80];
  qmi_msg_begin(&req, QMI_REQUEST, 0, DMS_GET_MODE);
  int rc = ask(r, c, &req, &rb, &m, r->per_call, &qe);
  size_t n = 0;
  const uint8_t *v = rc ? NULL : qmi_find(&m, 0x01, &n);
  if (!rc && (!v || !n)) rc = -EPROTO;
  if (rc) { say(r->s, "reading the operating mode failed: %s", why(rc, qe, w, sizeof w)); return false; }
  *mode = v[0];
  return true;
}

static const uint8_t *tlv(const ssp *p, uint8_t id, size_t *n)
{
  qmi_msg m = { .tlvs = p->tlvs, .length = p->n };
  *n = 0;
  return qmi_find(&m, id, n);
}

br_modem_state *br_modem_state_snapshot(const br_modem_state_config *cfg)
{
  br_modem_state *s = calloc(1, sizeof *s);
  if (!s) return NULL;
  s->cfg = *cfg;
  run r = { .s = s, .end = now_ms() + SNAP_TOTAL, .per_call = SNAP_CALL };
  bool bound = false;
  for (int i = 0; i < 3 && !r.dead; i++) {
    if (i < 2 && cfg->nas_bind_msg < 0) continue;
    if (i == 2 && bound) break;
    qmi_client *c = open_nas(&r, i);
    if (!c) continue;
    if (i < 2) bound = true;
    if (read_ssp(&r, c, i, &s->sub[i])) {
      size_t n, sn;
      const uint8_t *v = tlv(&s->sub[i], 0x11, &n), *sel = tlv(&s->sub[i], GET_NET_SELECTION, &sn);
      char mode[16], net[8];
      hex(v, n < 4 ? n : 4, mode, sizeof mode);
      hex(sel, sn < 2 ? sn : 2, net, sizeof net);
      say(s, "snapshot %s: %zu bytes of preferences, mode-preference %s, network-selection %s", sub_name(i), s->sub[i].n, mode, net);
    }
    qmi_client_close(c);
  }
  qmi_client *d = r.dead ? NULL : open_client(&r, QMI_SVC_DMS);
  if (d) {
    s->have_mode = read_mode(&r, d, &s->mode);
    if (s->have_mode) say(s, "snapshot operating mode %02x", s->mode);
    qmi_client_close(d);
  }
  if (r.dead) say(s, "the modem does not answer: snapshot given up");
  return s;
}

// The result of one write, for the line about its difference.
static const char *write_req(run *r, qmi_client *c, qmi_buf *req, char *buf, size_t n)
{
  qmi_buf rb;
  qmi_msg m;
  uint16_t qe;
  char w[80];
  if (r->dead || now_ms() >= r->end) { r->failed++; snprintf(buf, n, "not written (the modem does not answer)"); return buf; }
  int rc = ask(r, c, req, &rb, &m, SET_CALL, &qe);
  if (!rc) { r->written++; snprintf(buf, n, "written back"); }
  else { r->failed++; snprintf(buf, n, "write failed (%s)", why(rc, qe, w, sizeof w)); }
  return buf;
}

// Mode (automatic or manual) and, in manual mode, the network: one Set TLV made of two Get TLVs.
static void restore_selection(run *r, qmi_client *c, int i, const ssp *was, const ssp *is)
{
  size_t wn, in, wpn, ipn;
  const uint8_t *wm = tlv(was, GET_NET_SELECTION, &wn), *im = tlv(is, GET_NET_SELECTION, &in);
  const uint8_t *wp = tlv(was, GET_MANUAL_PLMN, &wpn), *ip = tlv(is, GET_MANUAL_PLMN, &ipn);
  if (!wm || !wn) return;
  bool manual = wm[0] == 1;
  if (im && in && im[0] == wm[0] && (!manual || (wpn == ipn && (!wpn || !memcmp(wp, ip, wpn))))) return;
  r->differ++;
  char a[8], b[8], ap[16], bp[16], res[128];
  hex(wm, 1, a, sizeof a);
  hex(im, in ? 1 : 0, b, sizeof b);
  hex(wp, wpn < 5 ? wpn : 5, ap, sizeof ap);
  hex(ip, ipn < 5 ? ipn : 5, bp, sizeof bp);
  if (manual && (!wp || wpn < 5)) {
    r->failed++;
    snprintf(res, sizeof res, "not written (the snapshot has no network for manual selection)");
  } else {
    qmi_buf req;
    uint8_t v[5] = { wm[0], 0, 0, 0, 0 };
    if (manual) memcpy(v + 1, wp, 4);                  // MCC, MNC
    qmi_msg_begin(&req, QMI_REQUEST, 0, NAS_SET_SSP);
    qmi_tlv(&req, SET_NET_SELECTION, v, sizeof v);
    if (manual) qmi_tlv_u8(&req, SET_PCS_DIGIT, wp[4]);
    qmi_tlv_u8(&req, SET_DURATION, 1);
    write_req(r, c, &req, res, sizeof res);
  }
  say(r->s, "%s tlv 0x16 network-selection: %s plmn %s -> %s plmn %s: %s", sub_name(i), a, ap, b, bp, res);
}

static const struct field *field_of(uint8_t get)
{
  for (size_t k = 0; k < NFIELDS; k++) if (fields[k].get == get) return &fields[k];
  return NULL;
}

// What the snapshot has and the modem no longer says the same, then what only the modem says (nothing to write).
static void restore_ssp(run *r, qmi_client *c, int i, const ssp *was, const ssp *is)
{
  char a[132], b[132], res[128];
  for (size_t at = 0; at + 3 <= was->n;) {
    uint8_t id = was->tlvs[at];
    size_t n = (size_t)(was->tlvs[at + 1] | was->tlvs[at + 2] << 8);
    if (n > was->n - at - 3) break;
    const uint8_t *v = was->tlvs + at + 3;
    at += 3 + n;
    if (id == 0x02 || id == GET_NET_SELECTION) continue;
    size_t cn;
    const uint8_t *cur = tlv(is, id, &cn);
    if (cur && cn == n && !memcmp(cur, v, n)) continue;
    const struct field *f = field_of(id);
    hex(v, n, a, sizeof a);
    hex(cur, cn, b, sizeof b);
    // The manual network counts only with manual selection, which restore_selection sees to.
    if (id == GET_MANUAL_PLMN) { say(r->s, "%s tlv 0x1b manual-network: %s -> %s: only logged", sub_name(i), a, b); continue; }
    r->differ++;
    if (!f) { say(r->s, "%s tlv 0x%02x: %s -> %s: only logged", sub_name(i), id, a, b); continue; }
    if (f->len ? n != f->len : !n || n != 1u + v[0]) {
      r->failed++;
      snprintf(res, sizeof res, "not written (unexpected length %zu)", n);
    } else {
      qmi_buf req;
      qmi_msg_begin(&req, QMI_REQUEST, 0, NAS_SET_SSP);
      qmi_tlv(&req, f->set, v, n);
      qmi_tlv_u8(&req, SET_DURATION, 1);
      write_req(r, c, &req, res, sizeof res);
    }
    say(r->s, "%s tlv 0x%02x %s: %s -> %s: %s", sub_name(i), id, f->name, a, b, res);
  }
  restore_selection(r, c, i, was, is);
  for (size_t at = 0; at + 3 <= is->n;) {
    uint8_t id = is->tlvs[at];
    size_t n = (size_t)(is->tlvs[at + 1] | is->tlvs[at + 2] << 8), wn;
    if (n > is->n - at - 3) break;
    const uint8_t *v = is->tlvs + at + 3;
    at += 3 + n;
    if (id == 0x02 || tlv(was, id, &wn)) continue;
    hex(v, n, b, sizeof b);
    say(r->s, "%s tlv 0x%02x: absent -> %s: only logged", sub_name(i), id, b);
  }
}

void br_modem_state_restore(br_modem_state *s)
{
  if (!s) return;
  if (!s->have_mode && !s->sub[0].have && !s->sub[1].have && !s->sub[2].have) { say(s, "no snapshot, nothing compared"); return; }
  run r = { .s = s, .end = now_ms() + REST_TOTAL, .per_call = REST_CALL };
  unsigned got = 0;
  // The operating mode first: it is what leaves a phone without any network.
  if (s->have_mode) {
    qmi_client *d = open_client(&r, QMI_SVC_DMS);
    uint8_t mode = 0;
    if (d && read_mode(&r, d, &mode)) {
      got++;
      if (mode != s->mode) {
        r.differ++;
        char res[128];
        if (s->mode > 1) snprintf(res, sizeof res, "only logged");
        else {
          qmi_buf req;
          qmi_msg_begin(&req, QMI_REQUEST, 0, DMS_SET_MODE);
          qmi_tlv_u8(&req, 0x01, s->mode);
          write_req(&r, d, &req, res, sizeof res);
        }
        say(s, "operating mode: %02x -> %02x: %s", s->mode, mode, res);
      }
    } else r.unread++;
    qmi_client_close(d);
  }
  for (int i = 0; i < 3; i++) {
    if (!s->sub[i].have) continue;
    qmi_client *c = open_nas(&r, i);
    ssp now = { 0 };
    if (c && read_ssp(&r, c, i, &now)) { got++; restore_ssp(&r, c, i, &s->sub[i], &now); }
    else r.unread++;
    qmi_client_close(c);
  }
  if (!got) say(s, "unreadable at stop, nothing compared");
  else {
    char more[64] = "";
    if (r.unread) snprintf(more, sizeof more, " (incomplete: %u of %u reads failed)", r.unread, got + r.unread);
    if (!r.differ) say(s, "unchanged%s", more);
    else say(s, "%u fields differ, %u written back, %u failed%s", r.differ, r.written, r.failed, more);
  }
}

void br_modem_state_free(br_modem_state *s) { free(s); }
