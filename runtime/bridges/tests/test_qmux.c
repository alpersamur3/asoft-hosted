// SPDX-License-Identifier: MIT
// The QMUX proxy (qmi/qmux_proxy.c) against a fake QRTR modem: a server thread that plays the name service (control port, with
// NEW_SERVER / DEL_SERVER announcements to listeners) and a handful of services, every client socket one socketpair. The guest is the
// test itself: QMUX frames in through qmux_proxy_from_guest, frames out of the to_guest callback into a queue.
#define _GNU_SOURCE
#include "../qmi/modem_state.h"
#include "../qmi/qmux_proxy.h"
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); fflush(stdout); } } while (0)

static void w32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static uint32_t r32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void msleep(int ms) { struct timespec t = { ms / 1000, (ms % 1000) * 1000000L }; nanosleep(&t, NULL); }

// ---- the fake endpoint, as in test_qmi.c: frames [node u32][port u32][packet] ----
typedef struct { qmi_transport t; int fd; } fake_t;
static int f_send(qmi_transport *t, uint32_t node, uint32_t port, const void *data, size_t length)
{
  fake_t *f = (fake_t *)t;
  uint8_t frame[QMI_BUF + 8];
  if (length > QMI_BUF) return -EMSGSIZE;
  w32(frame, node); w32(frame + 4, port); memcpy(frame + 8, data, length);
  return write(f->fd, frame, length + 8) < 0 ? -errno : (int)length;
}
static int f_recv(qmi_transport *t, void *buf, size_t cap, uint32_t *node, uint32_t *port, int timeout_ms)
{
  fake_t *f = (fake_t *)t;
  struct pollfd p = { .fd = f->fd, .events = POLLIN };
  int rc = poll(&p, 1, timeout_ms);
  if (rc < 0) return -errno;
  if (!rc) return -ETIMEDOUT;
  uint8_t frame[QMI_BUF + 8];
  ssize_t n = read(f->fd, frame, sizeof frame);
  if (n < 8) return n < 0 ? -errno : -EIO;
  *node = r32(frame); *port = r32(frame + 4);
  size_t len = (size_t)n - 8 > cap ? cap : (size_t)n - 8;
  memcpy(buf, frame + 8, len);
  return (int)len;
}
static int f_local(qmi_transport *t, uint32_t *node, uint32_t *port) { (void)t; *node = 1; *port = 0x4000; return 0; }
static int f_fd(qmi_transport *t) { return ((fake_t *)t)->fd; }
static void f_close(qmi_transport *t) { fake_t *f = (fake_t *)t; close(f->fd); free(f); }

// ---- the modem ----
#define MAXF 512
static struct { int fd; bool used, listener; } mf[MAXF];
static int nmf;
static pthread_mutex_t mm = PTHREAD_MUTEX_INITIALIZER;
static struct { unsigned service, port, version; bool present; } msvc[] = {
  { 2, 110, 1, true }, { 3, 89, 1, true }, { 11, 98, 1, true }, { 1, 102, 1, true }, { 5, 106, 1, true }, { 9, 87, 2, true }, { 0x24, 120, 1, true }, { 0x1a, 121, 1, true },
};
#define NSVC (sizeof msvc / sizeof *msvc)
typedef struct { int fdi; unsigned service; uint8_t type; uint16_t txn, msg; uint8_t tlv1[8], tlv10[8], tlv11; size_t n10, n11; } req_t;
static req_t reqlog[512];
static int nreq;
static uint16_t wms_ack_err = 0x54;  // the error the fake modem answers WMS Send Ack with
static bool hold;                    // requests are logged but not answered
static bool uim_secondary = true;    // UIM Get Card Status: the ready USIM is the secondary subscription (else the primary)
static int uim_cards = 1;            // 2: two cards, the ready USIM (secondary subscription) on the second; the USIM of the first
static int uim_first_state = 1;      // is in this state (1 detected, 2 waits for its PIN) and no provisioning session is on it
static volatile bool mstop;
// The modem's settings (test_modem_state): TLVs of NAS Get System Selection Preference per subscription, the operating mode,
// and what was set.
static struct { uint8_t t[512]; size_t n; } ssp_of[2];
static uint8_t op_mode;
static int bound_of[512];
typedef struct { unsigned service, msg; int sub; uint8_t t[128]; size_t n; } set_t;
static set_t sets[32];
static int nsets;
static unsigned opens;

static void send_frame(int fd, uint32_t node, uint32_t port, const void *data, size_t n)
{
  uint8_t frame[QMI_BUF + 8];
  w32(frame, node); w32(frame + 4, port); memcpy(frame + 8, data, n);
  (void)!write(fd, frame, n + 8);
}
static void announce(int fd, unsigned i, uint32_t cmd)
{
  uint8_t e[20] = { 0 };
  w32(e, cmd); w32(e + 4, msvc[i].service); w32(e + 8, msvc[i].version); w32(e + 12, 0); w32(e + 16, msvc[i].port);
  send_frame(fd, 0, QRTR_PORT_CTRL, e, 20);
}
static void result_tlv(qmi_buf *b, uint16_t res, uint16_t err)
{
  uint8_t v[4] = { (uint8_t)res, (uint8_t)(res >> 8), (uint8_t)err, (uint8_t)(err >> 8) };
  qmi_tlv(b, 0x02, v, 4);
}

// The two cards of uim_cards == 2, as TLV `legacy_id` (four index words) and TLV `ext_id` (two counted index lists).
static void two_cards(qmi_buf *b, uint8_t legacy_id, uint8_t ext_id)
{
  uint8_t cards[] = { 2,
                      1, 0, 0, 0, 0, 1,   2, (uint8_t)uim_first_state, 0, 0, 0, 0,   2, 0xaa, 0xbb,   0, 0, 3, 3, 0, 10, 10,
                      1, 0, 0, 0, 0, 1,   2, 7, 0, 0, 0, 0,   0,   0, 0, 3, 3, 0, 10, 10 };
  uint8_t legacy[8 + sizeof cards] = { 0xff, 0xff, 0xff, 0xff, 0x00, 0x01, 0xff, 0xff };
  uint8_t ext[10 + sizeof cards] = { 2, 0xff, 0xff, 0x00, 0x01, 2, 0xff, 0xff, 0xff, 0xff };
  memcpy(legacy + 8, cards, sizeof cards);
  memcpy(ext + 10, cards, sizeof cards);
  qmi_tlv(b, legacy_id, legacy, sizeof legacy);
  qmi_tlv(b, ext_id, ext, sizeof ext);
}

// Their two physical slots: card state, slot state, logical slot, ICCID; then card protocol, applications, ATR, eUICC flag.
static void two_slots(qmi_buf *b)
{
  static const uint8_t status[] = { 2,   2, 0, 0, 0, 1, 0, 0, 0, 1, 2, 0x98, 0x10,   2, 0, 0, 0, 1, 0, 0, 0, 2, 2, 0x98, 0x20 };
  static const uint8_t info[] = { 2,   2, 0, 0, 0, 1, 3, 0x3b, 0x9f, 0x96, 0,   2, 0, 0, 0, 1, 3, 0x3b, 0x9f, 0x97, 1 };
  qmi_tlv(b, 0x11, info, sizeof info);
  qmi_tlv(b, 0x10, status, sizeof status);
}

static void modem_request(int fdi, int fd, uint32_t port, const qmi_msg *q)
{
  unsigned service = 0;
  for (unsigned i = 0; i < NSVC; i++) if (msvc[i].port == port && msvc[i].present) service = msvc[i].service;
  if (!service) return;
  req_t *r = &reqlog[nreq < 512 ? nreq : 511];
  r->fdi = fdi; r->service = service; r->type = q->type; r->txn = q->txn; r->msg = q->msg;
  size_t n = 0;
  const uint8_t *v = qmi_find(q, 0x01, &n);
  memset(r->tlv1, 0, sizeof r->tlv1);
  if (v) memcpy(r->tlv1, v, n < 8 ? n : 8);
  memset(r->tlv10, 0, sizeof r->tlv10);
  r->n10 = r->n11 = 0;
  r->tlv11 = 0;
  if ((v = qmi_find(q, 0x10, &n)) != NULL) { memcpy(r->tlv10, v, n < 8 ? n : 8); r->n10 = n; }
  if ((v = qmi_find(q, 0x11, &n)) != NULL && n) { r->tlv11 = v[0]; r->n11 = n; }
  nreq++;
  if (hold) return;
  if (service == 3 && q->msg == 0x45) bound_of[fdi] = r->tlv1[0];
  if (((service == 3 && q->msg == 0x33) || (service == 2 && q->msg == 0x2e)) && nsets < 32 && q->length <= sizeof sets[0].t) {
    set_t *x = &sets[nsets++];
    x->service = service; x->msg = q->msg; x->sub = bound_of[fdi]; x->n = q->length;
    memcpy(x->t, q->tlvs, q->length);
  }
  qmi_buf b;
  if (q->msg == 0x7777) {                       // an indication ahead of the response
    qmi_msg_begin(&b, QMI_INDICATION, 0, 0x0051);
    qmi_tlv_u8(&b, 0x12, 0xb0);
    qmi_msg_end(&b);
    send_frame(fd, 0, port, b.data, b.size);
  }
  if (service == 11 && q->msg == 0x7778) {      // the slot status and the card status change, as indications
    qmi_msg_begin(&b, QMI_INDICATION, 0, 0x0048);
    two_slots(&b);
    qmi_msg_end(&b);
    send_frame(fd, 0, port, b.data, b.size);
    qmi_msg_begin(&b, QMI_INDICATION, 0, 0x0032);
    two_cards(&b, 0x10, 0x12);
    qmi_msg_end(&b);
    send_frame(fd, 0, port, b.data, b.size);
  }
  qmi_msg_begin(&b, QMI_RESPONSE, q->txn, q->msg);
  if (service == 5 && q->msg == 0x37) result_tlv(&b, 1, wms_ack_err); else
  result_tlv(&b, 0, 0);
  if (service == 2 && q->msg == 0x2d) qmi_tlv_u8(&b, 0x01, op_mode);
  if (service == 3 && q->msg == 0x34 && ssp_of[bound_of[fdi] & 1].n) {
    memcpy(b.data + b.size, ssp_of[bound_of[fdi] & 1].t, ssp_of[bound_of[fdi] & 1].n);
    b.size += ssp_of[bound_of[fdi] & 1].n;
  }
  if (service == 2 && q->msg == 0x23) qmi_tlv(&b, 0x01, "S938BXXU1AYK1", 13);
  if (service == 11 && q->msg == 0x47 && uim_cards == 2) two_slots(&b);
  if (service == 11 && q->msg == 0x2f && uim_cards == 2) {
    static const uint8_t swap[] = { 2, 2, 2 }, busy[] = { 2, 0, 0 };
    static const uint8_t ids[] = { 2,   2, 0x98, 0x10, 3, 0x3b, 0x9f, 0x96, 0,   2, 0x98, 0x20, 3, 0x3b, 0x9f, 0x97, 1 };
    qmi_tlv(&b, 0x17, ids, sizeof ids);
    qmi_tlv(&b, 0x15, busy, sizeof busy);
    qmi_tlv(&b, 0x14, swap, sizeof swap);
    two_cards(&b, 0x10, 0x13);
  } else if (service == 11 && q->msg == 0x2f) {
    uint8_t cs[] = { 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0xff, 0xff,       // GW primary: none; secondary: card 0, application 0
                     1,                                                    // one card
                     1, 0, 0, 0, 0, 1,                                     // present, one application
                     2, 7, 0, 0, 0, 0, 0, 0, 3, 3, 10, 0, 0, 0 };          // USIM, ready, no AID, ...
    if (!uim_secondary) { cs[0] = 0; cs[1] = 0; cs[4] = 0xff; cs[5] = 0xff; }
    qmi_tlv(&b, 0x10, cs, sizeof cs);
  }
  if (service == 11 && q->msg == 0x20) {          // Read Transparent: the card is in the session of the ready subscription only
    size_t sn = 0, fn = 0;
    const uint8_t *se = qmi_find(q, 0x01, &sn), *fi = qmi_find(q, 0x02, &fn);
    unsigned file = fi && fn >= 2 ? (unsigned)(fi[0] | fi[1] << 8) : 0;
    if (se && sn >= 1 && se[0] == (uim_secondary ? 2 : 0) && (file == 0x2fe2 || file == 0x6f07)) {
      static const uint8_t iccid[] = { 10, 0, 0x98, 0x09, 0x82, 0x10, 0x32, 0x54, 0x76, 0x98, 0x10, 0xf2 };
      static const uint8_t imsi[] = { 9, 0, 0x08, 0x29, 0x68, 0x30, 0x21, 0x43, 0x65, 0x87, 0x09 };
      uint8_t sw[2] = { 0x90, 0x00 };
      qmi_tlv(&b, 0x10, sw, 2);
      if (file == 0x2fe2) qmi_tlv(&b, 0x11, iccid, sizeof iccid); else qmi_tlv(&b, 0x11, imsi, sizeof imsi);
    }
  }
  qmi_msg_end(&b);
  send_frame(fd, 0, port, b.data, b.size);
}

static void *modem(void *arg)
{
  (void)arg;
  while (!mstop) {
    struct pollfd pf[MAXF];
    int idx[MAXF], n = 0;
    pthread_mutex_lock(&mm);
    for (int i = 0; i < nmf; i++) if (mf[i].used) { pf[n] = (struct pollfd){ .fd = mf[i].fd, .events = POLLIN }; idx[n++] = i; }
    pthread_mutex_unlock(&mm);
    if (poll(pf, (nfds_t)n, 20) <= 0) continue;
    for (int k = 0; k < n; k++) {
      if (!(pf[k].revents & (POLLIN | POLLHUP))) continue;
      uint8_t frame[QMI_BUF + 8];
      ssize_t len = read(pf[k].fd, frame, sizeof frame);
      pthread_mutex_lock(&mm);
      int i = idx[k];
      if (len <= 0) { close(mf[i].fd); mf[i].used = false; pthread_mutex_unlock(&mm); continue; }
      if (len >= 8) {
        uint32_t port = r32(frame + 4);
        if (port == QRTR_PORT_CTRL) {
          if (len >= 28 && r32(frame + 8) == 10) {
            mf[i].listener = true;
            uint32_t want = r32(frame + 12);
            for (unsigned s = 0; s < NSVC; s++) if (msvc[s].present && (!want || want == msvc[s].service)) announce(mf[i].fd, s, 4);
            uint8_t end[20] = { 0 };
            w32(end, 4);
            send_frame(mf[i].fd, 0, QRTR_PORT_CTRL, end, 20);
          }
        } else {
          qmi_msg q;
          if (qmi_parse(frame + 8, (size_t)len - 8, &q)) modem_request(i, mf[i].fd, port, &q);
        }
      }
      pthread_mutex_unlock(&mm);
    }
  }
  return NULL;
}

static qmi_transport *open_fake(void *ctx)
{
  (void)ctx;
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) < 0) return NULL;
  pthread_mutex_lock(&mm);
  mf[nmf].fd = sv[1]; mf[nmf].used = true; mf[nmf].listener = false;
  bound_of[nmf] = 0;
  nmf++;
  opens++;
  pthread_mutex_unlock(&mm);
  fake_t *f = calloc(1, sizeof *f);
  f->t = (qmi_transport){ f_send, f_recv, f_local, f_fd, f_close };
  f->fd = sv[0];
  return &f->t;
}

// The service appears (announced to every listener, on the given port) or goes away.
static void modem_service(unsigned service, bool present, unsigned port)
{
  pthread_mutex_lock(&mm);
  for (unsigned s = 0; s < NSVC; s++) {
    if (msvc[s].service != service) continue;
    if (present) msvc[s].port = port;
    bool was = msvc[s].present;
    if (!present && !was) break;
    for (int i = 0; i < nmf; i++) if (mf[i].used && mf[i].listener) announce(mf[i].fd, s, present ? 4 : 5);
    msvc[s].present = present;
  }
  pthread_mutex_unlock(&mm);
}
static void modem_indicate(int fdi, unsigned service, uint16_t msg)
{
  pthread_mutex_lock(&mm);
  for (unsigned s = 0; s < NSVC; s++) {
    if (msvc[s].service != service) continue;
    qmi_buf b;
    qmi_msg_begin(&b, QMI_INDICATION, 0, msg);
    qmi_tlv_u8(&b, 0x10, 7);
    qmi_msg_end(&b);
    send_frame(mf[fdi].fd, 0, msvc[s].port, b.data, b.size);
  }
  pthread_mutex_unlock(&mm);
}
// An indication with these TLVs (encoded: id, u16 length, value) on the modem socket fdi of service.
static void modem_indicate_tlvs(int fdi, unsigned service, uint16_t msg, const uint8_t *tlvs, size_t n)
{
  pthread_mutex_lock(&mm);
  for (unsigned s = 0; s < NSVC; s++) {
    if (msvc[s].service != service) continue;
    qmi_buf b;
    qmi_msg_begin(&b, QMI_INDICATION, 0, msg);
    memcpy(b.data + b.size, tlvs, n);
    b.size += n;
    qmi_msg_end(&b);
    send_frame(mf[fdi].fd, 0, msvc[s].port, b.data, b.size);
  }
  pthread_mutex_unlock(&mm);
}
static int req_count(void) { pthread_mutex_lock(&mm); int n = nreq; pthread_mutex_unlock(&mm); return n; }
static bool wait_req(int n, int ms)
{
  for (int t = 0; t < ms; t += 5) { if (req_count() >= n) return true; msleep(5); }
  return req_count() >= n;
}

// ---- the guest ----
typedef struct { uint8_t svc, cid, ctl; uint8_t sdu[QMI_BUF + 16]; size_t n; } rf;
static rf queue[256];
static unsigned qhead, qtail;
static pthread_mutex_t qm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t qc = PTHREAD_COND_INITIALIZER;

static void to_guest(void *ctx, const uint8_t *f, size_t n)
{
  (void)ctx;
  pthread_mutex_lock(&qm);
  bool good = n >= 6 && f[0] == 1 && (size_t)(f[1] | f[2] << 8) + 1 == n;
  if (!good) { failures++; checks++; printf("FAIL: malformed frame to the guest\n"); }
  else if (qtail - qhead < 256) {
    rf *r = &queue[qtail++ % 256];
    r->ctl = f[3]; r->svc = f[4]; r->cid = f[5]; r->n = n - 6;
    memcpy(r->sdu, f + 6, n - 6);
  }
  pthread_cond_signal(&qc);
  pthread_mutex_unlock(&qm);
}
static bool pop(rf *r, int ms)
{
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  ts.tv_sec += ms / 1000; ts.tv_nsec += (ms % 1000) * 1000000L;
  if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
  pthread_mutex_lock(&qm);
  while (qhead == qtail) if (pthread_cond_timedwait(&qc, &qm, &ts)) break;
  bool got = qhead != qtail;
  if (got) *r = queue[qhead++ % 256];
  pthread_mutex_unlock(&qm);
  return got;
}
static void flush_queue(void) { pthread_mutex_lock(&qm); qhead = qtail; pthread_mutex_unlock(&qm); }
static unsigned queued(void) { pthread_mutex_lock(&qm); unsigned n = qtail - qhead; pthread_mutex_unlock(&qm); return n; }

static size_t mkframe(uint8_t *f, uint8_t svc, uint8_t cid, const uint8_t *sdu, size_t n)
{
  size_t len = 5 + n;
  f[0] = 1; f[1] = (uint8_t)len; f[2] = (uint8_t)(len >> 8); f[3] = 0; f[4] = svc; f[5] = cid;
  memcpy(f + 6, sdu, n);
  return n + 6;
}
static size_t ctl_frame(uint8_t *f, uint8_t txn, uint16_t msg, const uint8_t *tlvs, size_t tn)
{
  uint8_t sdu[256] = { 0, txn, (uint8_t)msg, (uint8_t)(msg >> 8), (uint8_t)tn, (uint8_t)(tn >> 8) };
  if (tn) memcpy(sdu + 6, tlvs, tn);
  return mkframe(f, 0, 0, sdu, 6 + tn);
}
static size_t svc_frame(uint8_t *f, uint8_t svc, uint8_t cid, uint16_t txn, uint16_t msg, const uint8_t *tlvs, size_t tn)
{
  uint8_t sdu[256] = { 0, (uint8_t)txn, (uint8_t)(txn >> 8), (uint8_t)msg, (uint8_t)(msg >> 8), (uint8_t)tn, (uint8_t)(tn >> 8) };
  if (tn) memcpy(sdu + 7, tlvs, tn);
  return mkframe(f, svc, cid, sdu, 7 + tn);
}
static void send_ctl(qmux_proxy *p, uint8_t txn, uint16_t msg, const uint8_t *tlvs, size_t tn)
{
  uint8_t f[300];
  size_t n = ctl_frame(f, txn, msg, tlvs, tn);
  qmux_proxy_from_guest(p, f, n);
}
static void send_svc(qmux_proxy *p, uint8_t svc, uint8_t cid, uint16_t txn, uint16_t msg, const uint8_t *tlvs, size_t tn)
{
  uint8_t f[300];
  size_t n = svc_frame(f, svc, cid, txn, msg, tlvs, tn);
  qmux_proxy_from_guest(p, f, n);
}
static bool result_of(const rf *r, uint16_t *res, uint16_t *err)
{
  qmi_msg m;
  if (r->svc == 0) {
    if (r->n < 6) return false;
    m = (qmi_msg){ .type = r->sdu[0], .tlvs = r->sdu + 6, .length = (size_t)(r->sdu[4] | r->sdu[5] << 8) };
    return qmi_result(&m, res, err);
  }
  return qmi_parse(r->sdu, r->n, &m) && qmi_result(&m, res, err);
}
static uint16_t txn_of(const rf *r) { return r->svc == 0 ? r->sdu[1] : (uint16_t)(r->sdu[1] | r->sdu[2] << 8); }
static uint16_t msg_of(const rf *r) { return r->svc == 0 ? (uint16_t)(r->sdu[2] | r->sdu[3] << 8) : (uint16_t)(r->sdu[3] | r->sdu[4] << 8); }
static const uint8_t *tlv_of(const rf *r, uint8_t id, size_t *n)
{
  qmi_msg m;
  if (r->svc == 0) m = (qmi_msg){ .tlvs = r->sdu + 6, .length = (size_t)(r->sdu[4] | r->sdu[5] << 8) };
  else if (!qmi_parse(r->sdu, r->n, &m)) return NULL;
  return qmi_find(&m, id, n);
}

// CTL Get Client ID: the client id, or 0 with *err.
static unsigned get_cid(qmux_proxy *p, unsigned service, uint16_t *err)
{
  static uint8_t txn;
  uint8_t t[4] = { 0x01, 1, 0, (uint8_t)service };
  send_ctl(p, ++txn, 0x22, t, 4);
  rf r;
  uint16_t res = 9, e = 9;
  if (!pop(&r, 2000) || !result_of(&r, &res, &e) || r.svc != 0 || r.sdu[0] != 1 || r.sdu[1] != txn || msg_of(&r) != 0x22) { if (err) *err = 0xffff; return 0; }
  if (err) *err = e;
  if (res) return 0;
  size_t n;
  const uint8_t *v = tlv_of(&r, 0x01, &n);
  return v && n == 2 && v[0] == service ? v[1] : 0;
}
static uint16_t release_cid(qmux_proxy *p, unsigned service, unsigned cid)
{
  uint8_t t[5] = { 0x01, 2, 0, (uint8_t)service, (uint8_t)cid };
  send_ctl(p, 9, 0x23, t, 5);
  rf r;
  uint16_t res = 9, e = 9;
  if (!pop(&r, 2000) || !result_of(&r, &res, &e)) return 0xffff;
  return e;
}
// One service request and its (single) answer: the error code, 0xffff when there is none.
static uint16_t call(qmux_proxy *p, unsigned service, unsigned cid, uint16_t txn, uint16_t msg, const uint8_t *tlvs, size_t tn, int ms, rf *out)
{
  rf r;
  send_svc(p, (uint8_t)service, (uint8_t)cid, txn, msg, tlvs, tn);
  uint16_t res = 9, e = 9;
  if (!pop(&r, ms) || !result_of(&r, &res, &e)) return 0xffff;
  if (out) *out = r;
  return res ? e : 0;
}

static qmux_proxy *mk(qmux_proxy_config *cfg)
{
  cfg->open_transport = open_fake;
  qmux_proxy *p = qmux_proxy_create(cfg, to_guest, NULL);
  CHECK(p != NULL);
  flush_queue();
  return p;
}

// ---- tests ----
static void test_framing(void)
{
  qmux_proxy_config cfg;
  qmux_proxy_config_default(&cfg);
  qmux_proxy *p = mk(&cfg);
  uint8_t f[300], two[600];
  size_t n = ctl_frame(f, 7, 0x21, NULL, 0);
  rf r;
  // One byte at a time: one answer, with the transaction id kept.
  for (size_t i = 0; i < n; i++) { CHECK(queued() == 0); qmux_proxy_from_guest(p, f + i, 1); }
  CHECK(pop(&r, 1000) && r.svc == 0 && r.cid == 0 && r.ctl == 0x80 && r.sdu[0] == 1 && r.sdu[1] == 7 && msg_of(&r) == 0x21 && !queued());
  // Two frames in one write, and one split mid-header: three answers.
  memcpy(two, f, n); memcpy(two + n, f, n);
  qmux_proxy_from_guest(p, two, 2 * n);
  qmux_proxy_from_guest(p, f, 4);
  qmux_proxy_from_guest(p, f + 4, n - 4);
  for (int i = 0; i < 3; i++) CHECK(pop(&r, 1000) && msg_of(&r) == 0x21);
  CHECK(!pop(&r, 50));
  // Garbage before, a marker with an impossible length, one too large: resynchronised, the frame behind is still answered.
  unsigned before = qmux_proxy_dropped_bytes(p);
  uint8_t junk[] = { 0x55, 0x00, 0x01, 0x03, 0x00, 0x01, 0xff, 0xff, 0x00, 0x00 };
  uint8_t mix[320];
  memcpy(mix, junk, sizeof junk); memcpy(mix + sizeof junk, f, n);
  qmux_proxy_from_guest(p, mix, sizeof junk + n);
  CHECK(pop(&r, 1000) && msg_of(&r) == 0x21 && !pop(&r, 50));
  CHECK(qmux_proxy_dropped_bytes(p) > before);
  // A frame with the service flag from the guest is dropped; a CTL frame claiming more than it holds is answered "malformed".
  uint8_t bad[300];
  memcpy(bad, f, n);
  bad[3] = 0x80;
  qmux_proxy_from_guest(p, bad, n);
  CHECK(!pop(&r, 50));
  uint8_t sdu[6] = { 0, 3, 0x22, 0, 40, 0 };
  size_t bn = mkframe(bad, 0, 0, sdu, 6);
  qmux_proxy_from_guest(p, bad, bn);
  uint16_t res = 0, err = 0;
  CHECK(pop(&r, 1000) && result_of(&r, &res, &err) && res == 1 && err == QMUX_ERR_MALFORMED && r.sdu[1] == 3);
  // A service frame whose QMI length is beyond its bytes: malformed, with its transaction id; one with no client: invalid client id.
  uint8_t s2[7] = { 0, 0x34, 0x12, 0x2d, 0, 99, 0 };
  bn = mkframe(bad, 2, 1, s2, 7);
  qmux_proxy_from_guest(p, bad, bn);
  CHECK(pop(&r, 1000) && result_of(&r, &res, &err) && err == QMUX_ERR_MALFORMED && txn_of(&r) == 0x1234 && msg_of(&r) == 0x2d && r.sdu[0] == 2);
  CHECK(call(p, 2, 1, 0x55, 0x2d, NULL, 0, 1000, NULL) == QMUX_ERR_INVALID_CLIENT_ID);
  qmux_proxy_destroy(p);
}

static void test_ctl(void)
{
  uint8_t fake[] = { 0xe5, 0xe6 };
  qmux_proxy_config cfg;
  qmux_proxy_config_default(&cfg);
  cfg.fake_services = fake; cfg.nfake_services = 2;
  cfg.max_clients_per_service = 3;
  qmux_proxy *p = mk(&cfg);
  rf r;
  // Get Version Info: CTL, the modem's services with the name service's version, the fake ones, Apple's BSP (the proxy's own).
  send_ctl(p, 1, 0x21, NULL, 0);
  CHECK(pop(&r, 1000));
  size_t n = 0;
  const uint8_t *v = tlv_of(&r, 0x01, &n);
  CHECK(v && n >= 1 && n == 1 + 5u * v[0]);
  unsigned count = v ? v[0] : 0, found = 0, ver9 = 99, minor_bad = 0;
  for (unsigned i = 0; v && i < count; i++) {
    const uint8_t *e = v + 1 + 5 * i;
    unsigned svc = e[0], maj = (unsigned)(e[1] | e[2] << 8), min = (unsigned)(e[3] | e[4] << 8);
    if (svc == 9) ver9 = maj;
    if (svc != 0 && min != 0) minor_bad++;
    if (svc == 0 || svc == 1 || svc == 2 || svc == 3 || svc == 5 || svc == 9 || svc == 11 || svc == 0x1a || svc == 0x24 || svc == 0x2c || svc == 0xe2 || svc == 0xe5 || svc == 0xe6) found++;
  }
  CHECK(count == 13 && found == 13 && ver9 == 2 && !minor_bad);
  // Get Client ID: lowest free id, per service; release; invalid release; a service the modem lacks; exhaustion (3 per service here).
  uint16_t err;
  CHECK(get_cid(p, 2, &err) == 1 && err == 0);
  CHECK(get_cid(p, 2, &err) == 2);
  CHECK(get_cid(p, 3, &err) == 1);
  CHECK(release_cid(p, 2, 1) == 0);
  CHECK(get_cid(p, 2, &err) == 1);
  CHECK(get_cid(p, 2, &err) == 3);
  CHECK(get_cid(p, 2, &err) == 0 && err == QMUX_ERR_CLIENT_IDS_EXHAUSTED);
  CHECK(release_cid(p, 2, 2) == 0 && release_cid(p, 2, 2) == QMUX_ERR_INVALID_CLIENT_ID && release_cid(p, 4, 1) == QMUX_ERR_INVALID_CLIENT_ID);
  CHECK(get_cid(p, 2, &err) == 2);
  CHECK(get_cid(p, 0x30, &err) == 0 && err == QMUX_ERR_INVALID_SERVICE_TYPE);
  CHECK(get_cid(p, 0xe0, &err) == 0 && err == QMUX_ERR_INVALID_SERVICE_TYPE);
  CHECK(get_cid(p, 0, &err) == 0 && err == QMUX_ERR_INVALID_SERVICE_TYPE);
  unsigned fc = get_cid(p, 0xe5, &err);
  CHECK(fc == 1 && qmux_proxy_client_count(p) == 5);
  // A fake service answers every request "not supported"; nothing reaches the modem.
  int before = req_count();
  CHECK(call(p, 0xe5, fc, 0x77, 0x0020, NULL, 0, 1000, NULL) == QMUX_ERR_NOT_SUPPORTED);
  CHECK(req_count() == before);
  // A request without the service TLV: malformed.
  send_ctl(p, 4, 0x22, NULL, 0);
  uint16_t res = 0;
  CHECK(pop(&r, 1000) && result_of(&r, &res, &err) && res == 1 && err == QMUX_ERR_MALFORMED);
  // The rest of CTL: set instance, data format (echoed protocol), sync (response, no indication), no-ops, unknown.
  uint8_t id[4] = { 0x01, 1, 0, 1 };
  send_ctl(p, 5, 0x20, id, 4);
  CHECK(pop(&r, 1000) && result_of(&r, &res, &err) && res == 0 && msg_of(&r) == 0x20 && r.sdu[0] == 1);
  uint8_t fmt[] = { 0x01, 1, 0, 0, 0x10, 2, 0, 2, 0 };
  send_ctl(p, 6, 0x26, fmt, sizeof fmt);
  CHECK(pop(&r, 1000) && result_of(&r, &res, &err) && res == 0);
  v = tlv_of(&r, 0x10, &n);
  CHECK(v && n == 2 && v[0] == 2 && v[1] == 0);
  send_ctl(p, 8, 0x27, NULL, 0);
  CHECK(pop(&r, 1000) && r.sdu[0] == 1 && r.sdu[1] == 8 && msg_of(&r) == 0x27 && result_of(&r, &res, &err) && res == 0);
  CHECK(!queued());      // no sync indication behind the response
  static const uint16_t noops[] = { 0x24, 0x25, 0x28, 0x29, 0x2a };
  for (unsigned i = 0; i < 5; i++) { send_ctl(p, (uint8_t)(20 + i), noops[i], NULL, 0); CHECK(pop(&r, 1000) && result_of(&r, &res, &err) && res == 0 && msg_of(&r) == noops[i]); }
  send_ctl(p, 30, 0x99, NULL, 0);
  CHECK(pop(&r, 1000) && result_of(&r, &res, &err) && res == 1 && err == QMUX_ERR_NOT_SUPPORTED && r.sdu[0] == 1 && r.sdu[1] == 30);
  qmux_proxy_destroy(p);
}

static void test_forwarding(void)
{
  qmux_proxy_config cfg;
  qmux_proxy_config_default(&cfg);
  qmux_proxy *p = mk(&cfg);
  uint16_t err;
  unsigned dms = get_cid(p, 2, &err), nas = get_cid(p, 3, &err);
  CHECK(dms == 1 && nas == 1);
  int start = req_count();
  rf r;
  // The SDU comes through unchanged but for the transaction id, which the proxy numbers itself on the modem's side (clients
  // may share a socket); the answer carries the guest's id, the service and the client id.
  CHECK(call(p, 2, dms, 0xbeef, 0x2d, NULL, 0, 2000, &r) == 0);
  CHECK(r.svc == 2 && r.cid == dms && r.sdu[0] == 2 && txn_of(&r) == 0xbeef && msg_of(&r) == 0x2d);
  size_t n;
  const uint8_t *v = tlv_of(&r, 0x01, &n);
  CHECK(v && n == 1 && v[0] == 0);
  CHECK(req_count() == start + 1);
  pthread_mutex_lock(&mm);
  CHECK(reqlog[start].service == 2 && reqlog[start].txn == 1 && reqlog[start].msg == 0x2d && reqlog[start].type == 0);
  int dms_fd = reqlog[start].fdi;
  pthread_mutex_unlock(&mm);
  // A TLV payload goes through too (the first TLV is logged by the fake).
  uint8_t t[] = { 0x01, 2, 0, 0xab, 0xcd };
  CHECK(call(p, 3, nas, 0x0102, 0x24, t, sizeof t, 2000, &r) == 0 && r.svc == 3 && r.cid == nas);
  pthread_mutex_lock(&mm);
  CHECK(reqlog[start + 1].service == 3 && reqlog[start + 1].tlv1[0] == 0xab && reqlog[start + 1].tlv1[1] == 0xcd && reqlog[start + 1].fdi != dms_fd);
  pthread_mutex_unlock(&mm);
  // Two clients of one service are two sockets: each answer goes to its own client id.
  unsigned dms2 = get_cid(p, 2, &err);
  CHECK(dms2 == 2);
  CHECK(call(p, 2, dms2, 0x0009, 0x23, NULL, 0, 2000, &r) == 0 && r.cid == 2 && txn_of(&r) == 9);
  int last = req_count() - 1;
  pthread_mutex_lock(&mm);
  CHECK(reqlog[last].fdi != dms_fd);
  pthread_mutex_unlock(&mm);
  // Indications: the modem sends them to one client's socket; they come back as service indications of that client id, even when
  // one comes ahead of a response.
  modem_indicate(dms_fd, 2, 0x0001);
  CHECK(pop(&r, 1000) && r.svc == 2 && r.cid == dms && r.ctl == 0x80 && r.sdu[0] == 4 && msg_of(&r) == 0x0001 && !queued());
  send_svc(p, 3, (uint8_t)nas, 0x0200, 0x7777, NULL, 0);
  CHECK(pop(&r, 1000) && r.svc == 3 && r.sdu[0] == 4 && msg_of(&r) == 0x51);
  CHECK(pop(&r, 1000) && r.svc == 3 && r.sdu[0] == 2 && txn_of(&r) == 0x0200);
  // After a release the id is gone.
  CHECK(release_cid(p, 2, dms2) == 0);
  CHECK(call(p, 2, dms2, 5, 0x2d, NULL, 0, 1000, NULL) == QMUX_ERR_INVALID_CLIENT_ID);
  CHECK(qmux_proxy_client_count(p) == 2);
  qmux_proxy_destroy(p);
}

static void test_policy(void)
{
  qmux_proxy_config cfg;
  qmux_proxy_config_default(&cfg);
  qmux_proxy *p = mk(&cfg);
  uint16_t err;
  unsigned dms = get_cid(p, 2, &err), nas = get_cid(p, 3, &err), uim = get_cid(p, 11, &err), pdc = get_cid(p, 0x24, &err);
  CHECK(dms && nas && uim && pdc);
  int base = req_count();
  uint8_t mode0[] = { 0x01, 1, 0, 0 }, mode1[] = { 0x01, 1, 0, 1 }, mode2[] = { 0x01, 1, 0, 2 }, mode5[] = { 0x01, 1, 0, 5 };
  // DMS Set Operating Mode: online and low power go through, the rest is denied by the proxy (not forwarded); no TLV is denied too.
  CHECK(call(p, 2, dms, 1, 0x2e, mode0, 4, 2000, NULL) == 0);
  CHECK(call(p, 2, dms, 2, 0x2e, mode1, 4, 2000, NULL) == 0);
  CHECK(req_count() == base + 2);
  CHECK(call(p, 2, dms, 3, 0x2e, mode2, 4, 2000, NULL) == QMUX_ERR_NOT_SUPPORTED);
  CHECK(call(p, 2, dms, 4, 0x2e, mode5, 4, 2000, NULL) == QMUX_ERR_NOT_SUPPORTED);
  CHECK(call(p, 2, dms, 5, 0x2e, NULL, 0, 2000, NULL) == QMUX_ERR_NOT_SUPPORTED);
  rf r;
  CHECK(call(p, 2, dms, 6, 0x3a, NULL, 0, 2000, &r) == QMUX_ERR_NOT_SUPPORTED && txn_of(&r) == 6 && msg_of(&r) == 0x3a && r.cid == dms);
  CHECK(call(p, 2, dms, 7, 0x5556, NULL, 0, 2000, NULL) == QMUX_ERR_NOT_SUPPORTED);
  CHECK(call(p, 2, dms, 8, 0x23, NULL, 0, 2000, NULL) == 0 && call(p, 2, dms, 9, 0x25, NULL, 0, 2000, NULL) == 0);
  // UIM: read allowed; PIN, write, power down, depersonalisation denied. NAS: reads allowed, network search / register denied.
  CHECK(call(p, 11, uim, 1, 0x2f, NULL, 0, 2000, NULL) == 0);
  static const uint16_t uim_denied[] = { 0x22, 0x23, 0x25, 0x26, 0x27, 0x28, 0x29, 0x30, 0x31, 0x38, 0x46, 0x5d };
  for (unsigned i = 0; i < sizeof uim_denied / sizeof *uim_denied; i++) CHECK(call(p, 11, uim, (uint16_t)(10 + i), uim_denied[i], NULL, 0, 2000, NULL) == QMUX_ERR_NOT_SUPPORTED);
  CHECK(call(p, 11, uim, 30, 0x3b, NULL, 0, 2000, NULL) == 0);                    // Send APDU: logged, allowed
  {
    static const uint8_t map[] = { 0x10, 1, 0, 1, 0x11, 1, 0, 2 };                // Map Provisioning Session To Slot: answered, not sent
    int sent = req_count();
    CHECK(call(p, 11, uim, 31, 0x6e, map, sizeof map, 2000, NULL) == 0 && req_count() == sent);
  }
  CHECK(call(p, 3, nas, 1, 0x4f, NULL, 0, 2000, NULL) == 0 && call(p, 3, nas, 2, 0x33, NULL, 0, 2000, NULL) == 0);
  CHECK(call(p, 3, nas, 3, 0x67, NULL, 0, 2000, NULL) == QMUX_ERR_NOT_SUPPORTED && call(p, 3, nas, 4, 0x22, NULL, 0, 2000, NULL) == QMUX_ERR_NOT_SUPPORTED &&
        call(p, 3, nas, 5, 0x23, NULL, 0, 2000, NULL) == QMUX_ERR_NOT_SUPPORTED && call(p, 3, nas, 6, 0x27, NULL, 0, 2000, NULL) == QMUX_ERR_NOT_SUPPORTED);
  // PDC: reads and registration allowed, every other message denied. Activate Config (CommCenter's "PDC refresh") is answered
  // here and followed by the indication with the request's token; it does not reach the modem either.
  static const uint16_t pdc_ok[] = { 0x00, 0x1e, 0x20, 0x22, 0x24, 0x28, 0x29, 0x2a }, pdc_no[] = { 0x23, 0x25, 0x26, 0x2b, 0x30 };
  for (unsigned i = 0; i < 8; i++) CHECK(call(p, 0x24, pdc, (uint16_t)(1 + i), pdc_ok[i], NULL, 0, 2000, NULL) == 0);
  for (unsigned i = 0; i < 5; i++) CHECK(call(p, 0x24, pdc, (uint16_t)(20 + i), pdc_no[i], NULL, 0, 2000, NULL) == QMUX_ERR_NOT_SUPPORTED);
  {
    static const uint8_t act[] = { 0x01, 1, 0, 1, 0x10, 4, 0, 0x78, 0x56, 0x34, 0x12, 0x11, 1, 0, 1 };
    rf pr;
    size_t pn;
    const uint8_t *pv;
    CHECK(call(p, 0x24, pdc, 40, 0x27, act, sizeof act, 2000, &pr) == 0);
    CHECK(pop(&pr, 2000) && pr.svc == 0x24 && pr.cid == pdc && pr.sdu[0] == 4 && msg_of(&pr) == 0x27);
    pv = tlv_of(&pr, 0x01, &pn); CHECK(pv && pn == 2 && pv[0] == 0 && pv[1] == 0);
    pv = tlv_of(&pr, 0x10, &pn); CHECK(pv && pn == 4 && pv[0] == 0x78 && pv[3] == 0x12);
  }
  // Something with no rule: forwarded (WMS here is not in the table).
  unsigned wms = get_cid(p, 5, &err);
  CHECK(call(p, 5, wms, 1, 0x20, NULL, 0, 2000, NULL) == 0);
  msleep(30);
  // The denied ones never reached the modem: the modem saw 2 + 2 + 1 + 1 + 2 + 8 + 1 allowed requests, nothing else.
  CHECK(req_count() == base + 2 + 2 + 1 + 1 + 2 + 8 + 1);
  qmux_proxy_destroy(p);

  // Own rules come before the default table: allow DMS 0x3a, deny NAS 0x4f with its own error, fake NAS 0x24 with a canned TLV.
  static const uint8_t canned[] = { 0x10, 1, 0, 0x2a };
  static const qmux_rule mine[] = {
    { 2, 0x3a, 0x3a, 0, 0, QMUX_ALLOW, 0, NULL, 0, "test: allow" },
    { 3, 0x4f, 0x4f, 0, 0, QMUX_DENY, 0x0011, NULL, 0, "test: deny" },
    { 3, 0x24, 0x24, 0, 0, QMUX_FAKE, 0, canned, sizeof canned, "test: fake" },
  };
  qmux_proxy_config c2;
  qmux_proxy_config_default(&c2);
  c2.policy = mine; c2.npolicy = 3;
  p = mk(&c2);
  dms = get_cid(p, 2, &err); nas = get_cid(p, 3, &err);
  base = req_count();
  CHECK(call(p, 2, dms, 1, 0x3a, NULL, 0, 2000, NULL) == 0);
  CHECK(call(p, 2, dms, 2, 0x3b, NULL, 0, 2000, NULL) == QMUX_ERR_NOT_SUPPORTED);          // the default table still applies to the rest
  CHECK(call(p, 3, nas, 3, 0x4f, NULL, 0, 2000, NULL) == 0x0011);
  CHECK(call(p, 3, nas, 4, 0x24, NULL, 0, 2000, &r) == 0);
  size_t n;
  const uint8_t *v = tlv_of(&r, 0x10, &n);
  CHECK(v && n == 1 && v[0] == 0x2a);
  msleep(30);
  CHECK(req_count() == base + 1);
  qmux_proxy_destroy(p);
  // No default table: the mode 2 request goes to the modem.
  qmux_proxy_config c3;
  qmux_proxy_config_default(&c3);
  c3.no_default_policy = true;
  p = mk(&c3);
  dms = get_cid(p, 2, &err);
  CHECK(call(p, 2, dms, 1, 0x2e, mode2, 4, 2000, NULL) == 0);
  qmux_proxy_destroy(p);
  size_t nd;
  const qmux_rule *d = qmux_default_policy(&nd);
  CHECK(d && nd > 20);
}

static const char *slurp(FILE *f, char *buf, size_t cap)
{
  fflush(f);
  rewind(f);
  size_t n = fread(buf, 1, cap - 1, f);
  buf[n] = 0;
  return buf;
}

static void test_bind_and_trace(void)
{
  char path[64], text[8192];
  snprintf(path, sizeof path, "/tmp/test_qmux_trace.%d", (int)getpid());
  unlink(path);
  FILE *log = tmpfile();
  qmux_proxy_config cfg;
  qmux_proxy_config_default(&cfg);
  cfg.bind_subscription = 1;
  cfg.log = log;
  cfg.trace_path = path;
  cfg.name = "qmux2";
  qmux_proxy *p = mk(&cfg);
  uint16_t err;
  int base = req_count();
  unsigned nas = get_cid(p, 3, &err), wds = get_cid(p, 1, &err), dms = get_cid(p, 2, &err), wms = get_cid(p, 5, &err), voice = get_cid(p, 9, &err), pbm = 0;
  CHECK(nas && wds && dms && wms && voice);
  // The bind goes out right after the open, before anything of the guest's, with the proxy's own transaction id; its answer is not forwarded.
  CHECK(wait_req(base + 4, 2000));
  static const struct { unsigned service; uint16_t msg; uint8_t value; } expect[] = { { 3, 0x45, 1 }, { 1, 0xaf, 1 }, { 5, 0x4c, 1 }, { 9, 0x44, 1 } };
  pthread_mutex_lock(&mm);
  for (int i = 0; i < 4; i++) CHECK(reqlog[base + i].service == expect[i].service && reqlog[base + i].msg == expect[i].msg && reqlog[base + i].txn == QMUX_BIND_TXN && reqlog[base + i].tlv1[0] == expect[i].value);
  CHECK(reqlog[base + 1].tlv1[1] == 0 && reqlog[base + 1].tlv1[3] == 0);                // WDS: a u32
  pthread_mutex_unlock(&mm);
  (void)pbm;
  CHECK(req_count() == base + 4);                                                        // DMS has no bind
  msleep(50);
  CHECK(queued() == 0);
  // The guest's own request is forwarded after the bind, and the log line names everything but no payload.
  uint8_t secret[] = { 0x10, 8, 0, 0x5a, 0x5a, 0x5a, 0x5a, 0x6b, 0x6b, 0x6b, 0x6b };
  rf r;
  CHECK(call(p, 3, nas, 0x0042, 0x24, secret, sizeof secret, 2000, &r) == 0);
  pthread_mutex_lock(&mm);
  CHECK(reqlog[base + 4].msg == 0x24 && reqlog[base + 4].txn == 1);
  pthread_mutex_unlock(&mm);
  send_svc(p, 3, (uint8_t)nas, 0x0043, 0x7777, NULL, 0);
  CHECK(pop(&r, 1000) && pop(&r, 1000));
  qmux_proxy_destroy(p);
  slurp(log, text, sizeof text);
  CHECK(strstr(text, "qmux2 > NAS c1 req txn=0x0042 msg=0x0024 len=11"));
  CHECK(strstr(text, "qmux2 < NAS c1 resp txn=0x0042 msg=0x0024 len=7 result=0 error=0x0000 (none)"));
  CHECK(strstr(text, "qmux2 < NAS c1 ind txn=0x0000 msg=0x0051"));
  CHECK(strstr(text, "qmux2 > CTL c0 req txn=0x") && strstr(text, "msg=0x0022 len=4"));
  CHECK(strstr(text, "proxy bind"));
  CHECK(!strstr(text, "5a5a5a5a") && !strstr(text, "6b6b6b6b") && !strstr(text, "ZZZZ"));
  // The hex dump file has the whole frame, payload included, and is private.
  FILE *tf = fopen(path, "r");
  CHECK(tf != NULL);
  if (tf) { slurp(tf, text, sizeof text); fclose(tf); CHECK(strstr(text, "5a5a5a5a6b6b6b6b")); }
  unlink(path);
  fclose(log);

  // Subscription AUTO: the ready USIM is on the secondary (1) here; OTHER then is 0. The primary case: AUTO 0, OTHER 1.
  for (int mode = 0; mode < 4; mode++) {
    uim_secondary = mode < 2;
    qmux_proxy_config c;
    qmux_proxy_config_default(&c);
    c.bind_subscription = (mode & 1) ? QMUX_BIND_OTHER : QMUX_BIND_AUTO;
    p = mk(&c);
    base = req_count();
    unsigned n2 = get_cid(p, 3, &err);
    CHECK(n2 && wait_req(base + 1, 2000));
    int want = (mode & 1) ? (mode < 2 ? 0 : 1) : (mode < 2 ? 1 : 0);
    pthread_mutex_lock(&mm);
    CHECK(reqlog[base].msg == 0x45 && reqlog[base].tlv1[0] == want);
    pthread_mutex_unlock(&mm);
    qmux_proxy_destroy(p);
  }
  uim_secondary = true;
}

// The bind requests' message ids from the config (a port's modem.bind_*): the proxy sends those, and none for a service whose id is -1.
static void test_bind_ids(void)
{
  qmux_proxy_config cfg;
  qmux_proxy_config_default(&cfg);
  cfg.bind_subscription = 1;
  CHECK(!cfg.bind_ids_set);                                        // the built-in ids unless a caller says
  cfg.bind_ids_set = true;
  cfg.bind_id[0] = 0x50; cfg.bind_id[1] = 0x51; cfg.bind_id[2] = -1; cfg.bind_id[3] = 0x1a; cfg.bind_id[4] = 0x54;     // NAS, Voice, WMS (none), PBM, WDS
  qmux_proxy *p = mk(&cfg);
  uint16_t err;
  int base = req_count();
  unsigned nas = get_cid(p, 3, &err), wds = get_cid(p, 1, &err), wms = get_cid(p, 5, &err), voice = get_cid(p, 9, &err);
  CHECK(nas && wds && wms && voice);
  CHECK(wait_req(base + 3, 2000));
  static const struct { unsigned service; uint16_t msg; } expect[] = { { 3, 0x50 }, { 1, 0x54 }, { 9, 0x51 } };
  pthread_mutex_lock(&mm);
  for (int i = 0; i < 3; i++) CHECK(reqlog[base + i].service == expect[i].service && reqlog[base + i].msg == expect[i].msg && reqlog[base + i].txn == QMUX_BIND_TXN && reqlog[base + i].tlv1[0] == 1);
  pthread_mutex_unlock(&mm);
  msleep(50);
  CHECK(req_count() == base + 3);                                  // WMS has none
  // the built-in id of a service is an ordinary message now: it goes to the modem as the guest sent it, with the guest's transaction id
  rf r;
  static const uint8_t sub[] = { 0x01, 1, 0, 0 };
  CHECK(call(p, 3, nas, 0x0042, 0x45, sub, sizeof sub, 2000, &r) == 0);
  pthread_mutex_lock(&mm);
  CHECK(reqlog[base + 3].msg == 0x45 && reqlog[base + 3].txn == 1);
  pthread_mutex_unlock(&mm);
  qmux_proxy_destroy(p);
  // ids that were not asked for are the ones of the code
  qmux_proxy_config c2;
  qmux_proxy_config_default(&c2);
  c2.bind_subscription = 1;
  c2.bind_id[0] = 0x77;                                            // bind_ids_set is false: not read
  p = mk(&c2);
  base = req_count();
  CHECK(get_cid(p, 3, &err) && wait_req(base + 1, 2000));
  pthread_mutex_lock(&mm);
  CHECK(reqlog[base].msg == 0x45);
  pthread_mutex_unlock(&mm);
  qmux_proxy_destroy(p);
}

static void test_endpoint_loss(void)
{
  qmux_proxy_config cfg;
  qmux_proxy_config_default(&cfg);
  qmux_proxy *p = mk(&cfg);
  uint16_t err;
  unsigned nas = get_cid(p, 3, &err), dms = get_cid(p, 2, &err);
  CHECK(nas && dms);
  rf r;
  // Pending requests are answered with an internal error when the service leaves the name service; ids are kept.
  pthread_mutex_lock(&mm); hold = true; pthread_mutex_unlock(&mm);
  int base = req_count();
  send_svc(p, 3, (uint8_t)nas, 0x0a01, 0x4d, NULL, 0);
  send_svc(p, 3, (uint8_t)nas, 0x0a02, 0x4f, NULL, 0);
  CHECK(wait_req(base + 2, 2000) && !queued());
  modem_service(3, false, 0);
  uint16_t res = 0;
  int seen = 0;
  for (int i = 0; i < 2; i++) {
    CHECK(pop(&r, 2000) && r.svc == 3 && r.cid == nas && result_of(&r, &res, &err) && res == 1 && err == QMUX_ERR_INTERNAL);
    seen |= txn_of(&r) == 0x0a01 ? 1 : txn_of(&r) == 0x0a02 ? 2 : 0;
  }
  CHECK(seen == 3);
  CHECK(qmux_proxy_client_count(p) == 2);
  // While it is gone: requests fail at once (and are not forwarded), a new client of it cannot be had, the others are unaffected.
  CHECK(call(p, 3, nas, 0x0a03, 0x4f, NULL, 0, 2000, NULL) == QMUX_ERR_INTERNAL);
  CHECK(get_cid(p, 3, &err) == 0 && err == QMUX_ERR_INVALID_SERVICE_TYPE);
  pthread_mutex_lock(&mm); hold = false; pthread_mutex_unlock(&mm);
  CHECK(call(p, 2, dms, 1, 0x2d, NULL, 0, 2000, NULL) == 0);
  send_svc(p, 3, (uint8_t)nas, 0x0a04, 0x4f, NULL, 0);
  CHECK(pop(&r, 2000) && result_of(&r, &res, &err) && err == QMUX_ERR_INTERNAL);
  // It returns on another port: the same client id works again, the requests go to the new port.
  modem_service(3, true, 189);
  uint16_t e = 0xffff;
  for (int i = 0; i < 100 && e != 0; i++) { e = call(p, 3, nas, 0x0a05, 0x4f, NULL, 0, 200, NULL); if (e) msleep(10); }
  CHECK(e == 0);
  CHECK(qmux_proxy_client_count(p) == 2);
  CHECK(get_cid(p, 3, &err) == 2);
  qmux_proxy_destroy(p);
  // Back to the old port for the following tests.
  modem_service(3, true, 89);

  // The bound subscription is sent again when the endpoint comes back.
  qmux_proxy_config c2;
  qmux_proxy_config_default(&c2);
  c2.bind_subscription = 0;
  p = mk(&c2);
  nas = get_cid(p, 3, &err);
  base = req_count();
  CHECK(nas && wait_req(base + 1, 2000));
  modem_service(3, false, 0);
  msleep(50);
  modem_service(3, true, 89);
  CHECK(wait_req(base + 2, 2000));
  pthread_mutex_lock(&mm);
  CHECK(reqlog[base + 1].msg == 0x45 && reqlog[base + 1].txn == QMUX_BIND_TXN);
  pthread_mutex_unlock(&mm);
  qmux_proxy_destroy(p);
}

static void test_create_and_destroy(void)
{
  // No transport for the control socket: a clean failure. With clients open: destroy releases everything (ASan checks the rest).
  qmux_proxy_config cfg;
  qmux_proxy_config_default(&cfg);
  cfg.open_transport = NULL;
  qmux_proxy_config c2 = cfg;
  c2.open_transport = NULL;
  qmux_proxy *p = qmux_proxy_create(&cfg, NULL, NULL);
  CHECK(p == NULL && errno == EINVAL);
  p = mk(&c2);
  uint16_t err;
  for (int i = 0; i < 5; i++) CHECK(get_cid(p, 2, &err) == (unsigned)i + 1);
  qmux_proxy_destroy(p);
  qmux_proxy_destroy(NULL);
}

// The modem takes only a few NAS clients: past three sockets the proxy's NAS clients share one.
static void test_sharing(void)
{
  qmux_proxy_config cfg;
  qmux_proxy_config_default(&cfg);
  qmux_proxy *p = mk(&cfg);
  uint16_t err;
  unsigned before = opens, c[6];
  for (int i = 0; i < 6; i++) { c[i] = get_cid(p, 3, &err); CHECK(c[i] == (unsigned)i + 1); }
  CHECK(opens == before + 3);
  int start = req_count();
  rf r;
  // The same guest transaction id on two clients of one socket: each gets its own answer.
  send_svc(p, 3, (uint8_t)c[0], 0x0007, 0x24, NULL, 0);
  send_svc(p, 3, (uint8_t)c[4], 0x0007, 0x24, NULL, 0);
  send_svc(p, 3, (uint8_t)c[5], 0x0009, 0x24, NULL, 0);
  bool got[7] = { false };
  for (int i = 0; i < 3; i++) { CHECK(pop(&r, 2000)); if (r.svc == 3 && r.cid < 7 && r.sdu[0] == 2) got[r.cid] = txn_of(&r) == (r.cid == c[5] ? 9 : 7); }
  CHECK(got[c[0]] && got[c[4]] && got[c[5]]);
  CHECK(wait_req(start + 3, 2000));
  pthread_mutex_lock(&mm);
  int f4 = reqlog[start + 1].fdi, f5 = reqlog[start + 2].fdi;
  CHECK(f4 == f5 && reqlog[start + 1].txn != reqlog[start + 2].txn);
  pthread_mutex_unlock(&mm);
  // An indication on the shared socket reaches its owner and the three that share it.
  flush_queue();
  modem_indicate(f4, 3, 0x0024);
  unsigned n = 0;
  while (pop(&r, 500)) if (r.svc == 3 && r.sdu[0] == 4 && msg_of(&r) == 0x24) n++;
  CHECK(n == 4);
  // A sharer that binds to another subscription leaves for a socket of its own (none is bound to it yet).
  uint8_t sub[4] = { 0x01, 1, 0, 1 };
  before = opens;
  CHECK(call(p, 3, c[5], 0x0010, 0x45, sub, 4, 2000, &r) == 0);
  CHECK(opens == before + 1);
  CHECK(call(p, 3, c[4], 0x0011, 0x45, sub, 4, 2000, &r) == 0);          // and the next one joins it
  CHECK(opens == before + 1);
  // The owner is released: its sharers keep working.
  unsigned owner = 0;
  start = req_count();
  CHECK(call(p, 3, c[3], 0x0012, 0x24, NULL, 0, 2000, &r) == 0);
  pthread_mutex_lock(&mm);
  int fs = reqlog[start].fdi;
  pthread_mutex_unlock(&mm);
  for (int i = 0; i < 3 && !owner; i++) {
    start = req_count();
    CHECK(call(p, 3, c[i], 0x0013, 0x24, NULL, 0, 2000, &r) == 0);
    pthread_mutex_lock(&mm);
    if (reqlog[start].fdi == fs) owner = c[i];
    pthread_mutex_unlock(&mm);
  }
  CHECK(owner != 0);
  CHECK(release_cid(p, 3, owner) == 0);
  CHECK(call(p, 3, c[3], 0x0014, 0x24, NULL, 0, 2000, &r) == 0 && txn_of(&r) == 0x14);
  qmux_proxy_destroy(p);
}

// Apple's BSP service (0xe2) is the proxy's own: the activation register answers and is followed by the indication that says
// "activated, the slot with a card provisioned" with the ICCID and IMSI of the card (the fake modem's is card 0, in the secondary
// subscription's session); nothing of it reaches the modem.
static void test_bsp(void)
{
  qmux_proxy_config cfg;
  qmux_proxy_config_default(&cfg);
  qmux_proxy *p = mk(&cfg);
  uint16_t err;
  unsigned before = opens;
  int start = req_count();
  unsigned a = get_cid(p, 0xe2, &err), b = get_cid(p, 0xe2, &err);
  CHECK(a == 1 && b == 2 && opens == before);
  rf r;
  size_t n;
  const uint8_t *v;
  uint8_t reg[4] = { 0x01, 1, 0, 1 };
  // The card's files hold 98 09 82 10 32 54 76 98 10 f2 and (08) 29 68 30 21 43 65 87 09: the indication has the digits in
  // reading order, the IMSI without its parity half and filled with F.
  static const uint8_t iccid[] = { 0x89, 0x90, 0x28, 0x01, 0x23, 0x45, 0x67, 0x89, 0x01, 0x2f }, imsi[] = { 0x28, 0x60, 0x31, 0x23, 0x45, 0x67, 0x89, 0x0f };
  CHECK(call(p, 0xe2, b, 0x0021, 0xb00c, reg, 4, 2000, &r) == 0 && r.cid == b && txn_of(&r) == 0x21 && r.sdu[0] == 2);
  CHECK(pop(&r, 2000) && r.svc == 0xe2 && r.cid == b && r.sdu[0] == 4 && msg_of(&r) == 0xb00c);
  v = tlv_of(&r, 0x01, &n); CHECK(v && n == 1 && v[0] == 0);
  v = tlv_of(&r, 0x52, &n); CHECK(v && n == 1 && v[0] == 0);
  v = tlv_of(&r, 0x50, &n); CHECK(v && n == 1 && v[0] == 3);
  v = tlv_of(&r, 0x51, &n); CHECK(v && n == 1 && v[0] == 0);                // no card in slot 2: unavailable
  v = tlv_of(&r, 0x42, &n); CHECK(v && n == 10 && !memcmp(v, iccid, 10));
  v = tlv_of(&r, 0x43, &n); CHECK(v && n == 8 && !memcmp(v, imsi, 8));
  CHECK(!tlv_of(&r, 0x46, &n) && !tlv_of(&r, 0x47, &n));
  CHECK(!pop(&r, 200));                                                    // the other client did not register
  CHECK(call(p, 0xe2, a, 0x0022, 0xb001, NULL, 0, 2000, &r) == 0);
  v = tlv_of(&r, 0x01, &n); CHECK(v && n == 8);
  CHECK(call(p, 0xe2, a, 0x0023, 0x0042, NULL, 0, 2000, &r) == QMUX_ERR_NOT_SUPPORTED);
  // A file of two segments: each is acknowledged with the segment expected next, the last one is followed by "taken" for the
  // file type and the subscription of the request. SetConfig is acknowledged. A segment without its header is malformed.
  uint8_t seg[3 + 6 + 4 + 4] = { 0x01, 10, 0, 9, 0, 0, 0, 2, 0, 0xde, 0xad, 0xbe, 0xef, 0x11, 1, 0, 1 }, shortseg[6] = { 0x01, 3, 0, 9, 0, 0 };
  CHECK(call(p, 0xe2, a, 0x0024, 0xa000, seg, sizeof seg, 2000, &r) == 0);
  v = tlv_of(&r, 0x40, &n); CHECK(v && n == 2 && v[0] == 1 && v[1] == 0);
  CHECK(!pop(&r, 200));
  seg[5] = 1;
  CHECK(call(p, 0xe2, a, 0x0025, 0xa000, seg, sizeof seg, 2000, &r) == 0);
  v = tlv_of(&r, 0x40, &n); CHECK(v && n == 2 && v[0] == 2 && v[1] == 0);
  CHECK(pop(&r, 2000) && r.svc == 0xe2 && r.cid == a && r.sdu[0] == 4 && msg_of(&r) == 0xa001);
  v = tlv_of(&r, 0x01, &n); CHECK(v && n == 2 && v[0] == 9 && v[1] == 0);
  v = tlv_of(&r, 0x10, &n); CHECK(v && n == 1 && v[0] == 1);
  CHECK(call(p, 0xe2, a, 0x0026, 0xa000, shortseg, sizeof shortseg, 2000, &r) == QMUX_ERR_MALFORMED);
  static const uint8_t cfg2[] = { 0x10, 1, 0, 0, 0x11, 1, 0, 1 };
  CHECK(call(p, 0xe2, a, 0x0027, 0xe00d, cfg2, sizeof cfg2, 2000, &r) == 0);
  CHECK(req_count() == start);
  CHECK(release_cid(p, 0xe2, a) == 0);
  qmux_proxy_destroy(p);
}

// Apple's RFS service (0x2c) is the proxy's own too: its clients get ids without a socket, the indication switch is
// acknowledged, and a sync request is answered "nothing to sync" (an error with TLV 0x11 = 0x1f), which is what keeps ABM from
// waiting for a sync and resetting the baseband. Nothing of it reaches the modem.
static void test_rfs(void)
{
  qmux_proxy_config cfg;
  qmux_proxy_config_default(&cfg);
  qmux_proxy *p = mk(&cfg);
  uint16_t err;
  unsigned before = opens;
  int start = req_count();
  unsigned a = get_cid(p, 0x2c, &err);
  CHECK(a == 1 && opens == before);
  rf r;
  size_t n;
  const uint8_t *v;
  static const uint8_t on[] = { 0x01, 1, 0, 1 }, sync[] = { 0x01, 4, 0, 0, 0, 0, 0 };
  CHECK(call(p, 0x2c, a, 0x0031, 0x0800, on, sizeof on, 2000, &r) == 0);
  CHECK(call(p, 0x2c, a, 0x0032, 0x0020, sync, sizeof sync, 2000, &r) == QMUX_ERR_NO_EFFECT);
  v = tlv_of(&r, 0x11, &n); CHECK(v && n == 4 && v[0] == 0x1f && !v[1] && !v[2] && !v[3]);
  CHECK(!tlv_of(&r, 0x10, &n));
  CHECK(call(p, 0x2c, a, 0x0033, 0x0021, NULL, 0, 2000, &r) == QMUX_ERR_NOT_SUPPORTED);
  CHECK(!pop(&r, 200));
  CHECK(req_count() == start);
  CHECK(release_cid(p, 0x2c, a) == 0);
  qmux_proxy_destroy(p);
}

// A card Android has turned off (present, its USIM only "detected", no provisioning session on it) is an empty slot to the
// guest: the card status in both forms, the hot swap bytes, the ICCID and ATR of each card, the slot status, both
// indications, and the BSP indication. A card whose USIM waits for its PIN stays as it is.
static void test_card_off(void)
{
  static const uint8_t none[6] = { 0 }, ready[] = { 1, 0, 0, 0, 0, 1,   2, 7, 0, 0, 0, 0,   0,   0, 0, 3, 3, 0, 10, 10 };
  static const uint8_t ids[] = { 2,   0, 0, 0,   2, 0x98, 0x20, 3, 0x3b, 0x9f, 0x97, 1 };
  static const uint8_t slots[] = { 2,   1, 0, 0, 0, 1, 0, 0, 0, 1, 0,   2, 0, 0, 0, 1, 0, 0, 0, 2, 2, 0x98, 0x20 };
  static const uint8_t info[] = { 2,   0, 0, 0, 0, 0, 0, 0,   2, 0, 0, 0, 1, 3, 0x3b, 0x9f, 0x97, 1 };
  uim_cards = 2;
  qmux_proxy_config cfg;
  qmux_proxy_config_default(&cfg);
  qmux_proxy *p = mk(&cfg);
  uint16_t err;
  rf r;
  size_t n;
  const uint8_t *v;
  unsigned uim = get_cid(p, 11, &err), bsp = get_cid(p, 0xe2, &err);
  CHECK(uim && bsp);
  CHECK(call(p, 11, uim, 0x41, 0x2f, NULL, 0, 2000, &r) == 0);
  v = tlv_of(&r, 0x10, &n);
  CHECK(v && n == 8 + 1 + 6 + sizeof ready && v[8] == 2 && !memcmp(v + 9, none, 6) && !memcmp(v + 15, ready, sizeof ready));
  v = tlv_of(&r, 0x13, &n);
  CHECK(v && n == 10 + 1 + 6 + sizeof ready && v[10] == 2 && !memcmp(v + 11, none, 6) && !memcmp(v + 17, ready, sizeof ready));
  v = tlv_of(&r, 0x14, &n); CHECK(v && n == 3 && v[0] == 2 && v[1] == 3 && v[2] == 2);
  v = tlv_of(&r, 0x17, &n); CHECK(v && n == sizeof ids && !memcmp(v, ids, n));
  v = tlv_of(&r, 0x15, &n); CHECK(v && n == 3 && v[0] == 2 && !v[1] && !v[2]);
  CHECK(call(p, 11, uim, 0x42, 0x47, NULL, 0, 2000, &r) == 0);
  v = tlv_of(&r, 0x10, &n); CHECK(v && n == sizeof slots && !memcmp(v, slots, n));
  v = tlv_of(&r, 0x11, &n); CHECK(v && n == sizeof info && !memcmp(v, info, n));
  send_svc(p, 11, (uint8_t)uim, 0x43, 0x7778, NULL, 0);
  CHECK(pop(&r, 2000) && r.svc == 11 && r.sdu[0] == 4 && msg_of(&r) == 0x48);
  v = tlv_of(&r, 0x10, &n); CHECK(v && n == sizeof slots && !memcmp(v, slots, n));
  v = tlv_of(&r, 0x11, &n); CHECK(v && n == sizeof info && !memcmp(v, info, n));
  CHECK(pop(&r, 2000) && r.svc == 11 && r.sdu[0] == 4 && msg_of(&r) == 0x32);
  v = tlv_of(&r, 0x12, &n);
  CHECK(v && n == 10 + 1 + 6 + sizeof ready && !memcmp(v + 11, none, 6) && !memcmp(v + 17, ready, sizeof ready));
  v = tlv_of(&r, 0x10, &n);
  CHECK(v && n == 8 + 1 + 6 + sizeof ready && !memcmp(v + 9, none, 6) && !memcmp(v + 15, ready, sizeof ready));
  CHECK(pop(&r, 2000) && r.svc == 11 && r.sdu[0] == 2 && txn_of(&r) == 0x43);
  uint8_t reg[4] = { 0x01, 1, 0, 1 };
  CHECK(call(p, 0xe2, bsp, 0x21, 0xb00c, reg, 4, 2000, &r) == 0);
  CHECK(pop(&r, 2000) && r.svc == 0xe2 && msg_of(&r) == 0xb00c);
  v = tlv_of(&r, 0x50, &n); CHECK(v && n == 1 && v[0] == 0);
  v = tlv_of(&r, 0x51, &n); CHECK(v && n == 1 && v[0] == 3);
  CHECK(!tlv_of(&r, 0x42, &n) && tlv_of(&r, 0x46, &n));
  qmux_proxy_destroy(p);

  uim_first_state = 2;
  p = mk(&cfg);
  uim = get_cid(p, 11, &err);
  CHECK(call(p, 11, uim, 0x44, 0x2f, NULL, 0, 2000, &r) == 0);
  v = tlv_of(&r, 0x13, &n); CHECK(v && n == 10 + 1 + 22 + sizeof ready && v[11] == 1 && v[16] == 1 && v[18] == 2);
  v = tlv_of(&r, 0x14, &n); CHECK(v && n == 3 && v[1] == 2);
  CHECK(call(p, 11, uim, 0x45, 0x47, NULL, 0, 2000, &r) == 0);
  v = tlv_of(&r, 0x10, &n); CHECK(v && n == 1 + 12 + 12 && v[1] == 2 && v[10] == 2);
  qmux_proxy_destroy(p);
  uim_cards = 1;
  uim_first_state = 1;
}

// The data link is the phone's own. WDA Set Data Format and Set QMAP Settings are answered with what was asked for (the
// uplink limits under the response's ids) and never sent; a WDS bind without an endpoint goes to the modem with the phone's
// endpoint (embedded, interface 1) and the mux id moved into Android's range; one that names its endpoint goes as it is.
static void test_data_settings(void)
{
  qmux_proxy_config cfg;
  qmux_proxy_config_default(&cfg);
  qmux_proxy *p = mk(&cfg);
  uint16_t err;
  rf r;
  size_t n;
  const uint8_t *v;
  unsigned wda = get_cid(p, 0x1a, &err), wds = get_cid(p, 1, &err);
  CHECK(wda && wds);
  int start = req_count();
  static const uint8_t format[] = { 0x13, 4, 0, 9, 0, 0, 0,   0x15, 4, 0, 0x20, 0, 0, 0,   0x16, 4, 0, 0, 0x80, 0, 0,   0x12, 4, 0, 9, 0, 0, 0,
                                    0x1b, 4, 0, 1, 0, 0, 0,   0x1c, 4, 0, 0, 8, 0, 0,   0x11, 4, 0, 2, 0, 0, 0,   0x17, 8, 0, 3, 0, 0, 0, 4, 0, 0, 0,   0x1d, 2, 0, 1, 1 };
  CHECK(call(p, 0x1a, wda, 0x51, 0x20, format, sizeof format, 2000, &r) == 0);
  v = tlv_of(&r, 0x11, &n); CHECK(v && n == 4 && v[0] == 2);
  v = tlv_of(&r, 0x12, &n); CHECK(v && n == 4 && v[0] == 9);
  v = tlv_of(&r, 0x13, &n); CHECK(v && n == 4 && v[0] == 9);
  v = tlv_of(&r, 0x15, &n); CHECK(v && n == 4 && v[0] == 0x20);
  v = tlv_of(&r, 0x16, &n); CHECK(v && n == 4 && v[1] == 0x80);
  v = tlv_of(&r, 0x17, &n); CHECK(v && n == 4 && v[0] == 1);                // uplink datagrams, not the endpoint
  v = tlv_of(&r, 0x18, &n); CHECK(v && n == 4 && v[1] == 8);
  CHECK(!tlv_of(&r, 0x1d, &n) && !tlv_of(&r, 0x1b, &n));
  static const uint8_t qmap[] = { 0x12, 1, 0, 1,   0x10, 1, 0, 0,   0x11, 8, 0, 3, 0, 0, 0, 4, 0, 0, 0 };
  CHECK(call(p, 0x1a, wda, 0x52, 0x2b, qmap, sizeof qmap, 2000, &r) == 0);
  v = tlv_of(&r, 0x10, &n); CHECK(v && n == 1 && v[0] == 0);
  CHECK(!tlv_of(&r, 0x11, &n));
  CHECK(req_count() == start);
  CHECK(call(p, 0x1a, wda, 0x53, 0x2d, NULL, 0, 2000, &r) == 0 && req_count() == start + 1);      // the others go to the modem

  static const uint8_t bind[] = { 0x11, 1, 0, 1 }, far[] = { 0x11, 1, 0, 8 }, named[] = { 0x10, 8, 0, 4, 0, 0, 0, 1, 0, 0, 0,   0x11, 1, 0, 3 };
  int base = req_count();
  CHECK(call(p, 1, wds, 0x61, 0xa2, bind, sizeof bind, 2000, &r) == 0 && wait_req(base + 1, 2000));
  pthread_mutex_lock(&mm);
  CHECK(reqlog[base].service == 1 && reqlog[base].msg == 0xa2 && reqlog[base].n10 == 8 && reqlog[base].tlv10[0] == 4 && reqlog[base].tlv10[4] == 1);
  CHECK(reqlog[base].n11 == 1 && reqlog[base].tlv11 == 8);
  pthread_mutex_unlock(&mm);
  CHECK(call(p, 1, wds, 0x62, 0xa2, far, sizeof far, 2000, &r) == 0 && wait_req(base + 2, 2000));
  pthread_mutex_lock(&mm);
  CHECK(reqlog[base + 1].n10 == 0 && reqlog[base + 1].tlv11 == 8);
  pthread_mutex_unlock(&mm);
  CHECK(call(p, 1, wds, 0x63, 0xa2, named, sizeof named, 2000, &r) == 0 && wait_req(base + 3, 2000));
  pthread_mutex_lock(&mm);
  CHECK(reqlog[base + 2].n10 == 8 && reqlog[base + 2].tlv11 == 3);
  pthread_mutex_unlock(&mm);
  qmux_proxy_destroy(p);
}

// The modem's call list (VOICE All Call Status) reaches the calls callback with the subscription the guest bound the
// VOICE client to, and the guest as before.
static pthread_mutex_t calls_mu = PTHREAD_MUTEX_INITIALIZER;
static qmux_calls last_calls;
static int ncalls_seen;
static void on_calls(void *ctx, const qmux_calls *c)
{
  (void)ctx;
  pthread_mutex_lock(&calls_mu);
  last_calls = *c;
  ncalls_seen++;
  pthread_mutex_unlock(&calls_mu);
}
static int calls_seen(qmux_calls *out)
{
  pthread_mutex_lock(&calls_mu);
  int n = ncalls_seen;
  if (out) *out = last_calls;
  pthread_mutex_unlock(&calls_mu);
  return n;
}

static void test_calls(void)
{
  qmux_proxy_config cfg;
  qmux_proxy_config_default(&cfg);
  cfg.calls = on_calls;
  qmux_proxy *p = mk(&cfg);
  uint16_t err;
  unsigned voice = get_cid(p, 9, &err);
  CHECK(voice >= 1);
  rf r;
  static const uint8_t bind1[] = { 0x01, 1, 0, 1 };              // the guest binds its client to subscription 1
  CHECK(call(p, 9, voice, 0x0011, 0x44, bind1, sizeof bind1, 2000, &r) == 0);
  int last = req_count() - 1;
  pthread_mutex_lock(&mm);
  int fd = reqlog[last].fdi;
  CHECK(reqlog[last].service == 9 && reqlog[last].msg == 0x44);
  pthread_mutex_unlock(&mm);
  // One call in conversation, UMTS, mobile originated (the S25's trace, 2026-11-17 10:2x).
  static const uint8_t one[] = { 0x01, 8, 0, 1,   1, 3, 0, 1, 3, 0, 0,   0x10, 3, 0, 1, 1, 0 };
  int before = calls_seen(NULL);
  modem_indicate_tlvs(fd, 9, 0x2e, one, sizeof one);
  CHECK(pop(&r, 1000) && r.svc == 9 && r.cid == voice && r.sdu[0] == 4 && msg_of(&r) == 0x2e);
  qmux_calls c;
  CHECK(calls_seen(&c) == before + 1);
  CHECK(c.subscription == 1 && c.n == 1 && c.call[0].id == 1 && c.call[0].state == 3 && c.call[0].direction == 1 && c.call[0].mode == 3);
  // Two calls: one held, one incoming.
  static const uint8_t two[] = { 0x01, 15, 0, 2,   1, 6, 0, 1, 4, 0, 0,   2, 2, 0, 2, 4, 0, 0 };
  modem_indicate_tlvs(fd, 9, 0x2e, two, sizeof two);
  CHECK(pop(&r, 1000) && msg_of(&r) == 0x2e);
  CHECK(calls_seen(&c) == before + 2 && c.n == 2 && c.call[0].state == 6 && c.call[1].state == 2 && c.call[1].direction == 2 && c.call[1].mode == 4);
  // A list shorter than its count is not reported (the guest still gets the frame); other VOICE indications are not lists.
  static const uint8_t bad[] = { 0x01, 8, 0, 2,   1, 3, 0, 1, 3, 0, 0 };
  modem_indicate_tlvs(fd, 9, 0x2e, bad, sizeof bad);
  CHECK(pop(&r, 1000) && msg_of(&r) == 0x2e);
  static const uint8_t ussd[] = { 0x01, 1, 0, 2 };
  modem_indicate_tlvs(fd, 9, 0x3e, ussd, sizeof ussd);
  CHECK(pop(&r, 1000) && msg_of(&r) == 0x3e);
  CHECK(calls_seen(NULL) == before + 2);
  // An empty list: the calls are over.
  static const uint8_t none[] = { 0x01, 1, 0, 0 };
  modem_indicate_tlvs(fd, 9, 0x2e, none, sizeof none);
  CHECK(pop(&r, 1000) && msg_of(&r) == 0x2e);
  CHECK(calls_seen(&c) == before + 3 && c.n == 0 && c.subscription == 1);
  qmux_proxy_destroy(p);
}

// WMS Send Ack that the modem refuses with 0x54 (the phone's radio daemon acked first) reaches the guest as success; other errors stay.
static void test_wms_ack(void)
{
  qmux_proxy_config cfg;
  qmux_proxy_config_default(&cfg);
  FILE *log = tmpfile();
  cfg.log = log;
  qmux_proxy *p = mk(&cfg);
  uint16_t err;
  unsigned wms = get_cid(p, 5, &err);
  CHECK(wms == 1);
  const uint8_t ack[] = { 0x01, 6, 0, 0x2a, 0, 0, 0, 0x01, 0x00, 0x12, 1, 0, 0 };
  rf r;
  wms_ack_err = 0x54;
  CHECK(call(p, 5, wms, 0x001a, 0x37, ack, sizeof ack, 2000, &r) == 0 && r.svc == 5 && r.cid == wms);
  CHECK(r.sdu[0] == 2 && txn_of(&r) == 0x001a && msg_of(&r) == 0x37 && r.n == 7 + 7);
  static const uint8_t ok[] = { 0x02, 4, 0, 0, 0, 0, 0 };
  CHECK(!memcmp(r.sdu + 7, ok, sizeof ok));
  wms_ack_err = 0x30;
  CHECK(call(p, 5, wms, 0x001b, 0x37, ack, sizeof ack, 2000, &r) == 0x30 && txn_of(&r) == 0x001b);
  static const uint8_t bad[] = { 0x02, 4, 0, 1, 0, 0x30, 0 };
  CHECK(!memcmp(r.sdu + 7, bad, sizeof bad));
  wms_ack_err = 0x54;
  qmux_proxy_destroy(p);
  char text[16384];
  slurp(log, text, sizeof text);
  CHECK(strstr(text, "msg=0x0037 len=7 result=0 error=0x0000 (none) [already acknowledged by the phone's radio daemon: answered as success]"));
  CHECK(strstr(text, "msg=0x0037 len=7 result=1 error=0x0030") && !strstr(strstr(text, "error=0x0030"), "already acknowledged"));
  fclose(log);
}

// ---- the modem's settings: snapshot, restore, the line about a change ----
static char state_log[8192];
static void state_line(void *ctx, const char *line)
{
  (void)ctx;
  size_t o = strlen(state_log);
  snprintf(state_log + o, sizeof state_log - o, "%s\n", line);
}
static void ssp_put(int sub, uint8_t id, const void *v, size_t n)
{
  uint8_t *t = ssp_of[sub].t;
  size_t o = 0;
  while (o < ssp_of[sub].n && t[o] != id) o += 3 + (size_t)(t[o + 1] | t[o + 2] << 8);
  if (o < ssp_of[sub].n) {                       // replaced: taken out, then appended
    size_t len = 3 + (size_t)(t[o + 1] | t[o + 2] << 8);
    memmove(t + o, t + o + len, ssp_of[sub].n - o - len);
    ssp_of[sub].n -= len;
  }
  o = ssp_of[sub].n;
  t[o] = id; t[o + 1] = (uint8_t)n; t[o + 2] = (uint8_t)(n >> 8);
  memcpy(t + o + 3, v, n);
  ssp_of[sub].n += 3 + n;
}
static void ssp_base(int sub)
{
  static const uint8_t mode[] = { 0x5c, 0 }, lte[8] = { 0x45, 0, 0, 0, 0, 0, 0, 0 }, dom[] = { 2, 0, 0, 0 }, acq[] = { 2, 8, 5 };
  static const uint8_t sel[] = { 0 }, plmn[] = { 0, 0, 0, 0, 0 }, sa[64] = { 0x11 }, emerg[] = { 0 };
  ssp_of[sub].n = 0;
  ssp_put(sub, 0x10, emerg, 1);
  ssp_put(sub, 0x11, mode, 2);
  ssp_put(sub, 0x15, lte, 8);
  ssp_put(sub, 0x16, sel, 1);
  ssp_put(sub, 0x18, dom, 4);
  ssp_put(sub, 0x1b, plmn, 5);
  ssp_put(sub, 0x1c, acq, 3);
  ssp_put(sub, 0x2c, sa, 64);
}
// The set request's TLV id (NULL when absent).
static const uint8_t *set_tlv_of(const set_t *x, uint8_t id, size_t *n)
{
  qmi_msg m = { .tlvs = x->t, .length = x->n };
  return qmi_find(&m, id, n);
}
static const set_t *set_with(int sub, uint8_t id)
{
  size_t n;
  for (int i = 0; i < nsets; i++) if (sets[i].msg == 0x33 && sets[i].sub == sub && set_tlv_of(&sets[i], id, &n)) return &sets[i];
  return NULL;
}
static bool set_is(int sub, uint8_t id, const void *v, size_t n)
{
  const set_t *x = set_with(sub, id);
  size_t len, dl;
  if (!x) return false;
  const uint8_t *got = set_tlv_of(x, id, &len), *dur = set_tlv_of(x, 0x17, &dl);
  return len == n && !memcmp(got, v, n) && dur && dl == 1 && dur[0] == 1;
}
static int64_t mono_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000; }

static void test_modem_state(void)
{
  br_modem_state_config cfg = { .open_transport = open_fake, .nas_bind_msg = 0x45, .log = state_line };
  ssp_base(0); ssp_base(1); op_mode = 0; nsets = 0; state_log[0] = 0;
  br_modem_state *s = br_modem_state_snapshot(&cfg);
  CHECK(s != NULL);
  CHECK(strstr(state_log, "modem state: snapshot sub 0:") && strstr(state_log, "modem state: snapshot sub 1:") && strstr(state_log, "snapshot operating mode 00"));
  CHECK(nsets == 0);

  state_log[0] = 0;
  br_modem_state_restore(s);
  CHECK(nsets == 0);
  CHECK(!strcmp(state_log, "modem state: unchanged\n"));

  // sub 0: mode preference, service domain, acquisition order, the NR bands, manual selection; an unknown TLV; sub 1: LTE bands.
  static const uint8_t mode[] = { 0x10, 0 }, dom[] = { 0, 0, 0, 0 }, acq[] = { 1, 8 }, sa[64] = { 0 }, manual[] = { 1 };
  static const uint8_t plmn[] = { 0x1e, 0x01, 0x03, 0x00, 0 }, odd[] = { 1 }, lte[8] = { 4 };
  ssp_put(0, 0x11, mode, 2);
  ssp_put(0, 0x18, dom, 4);
  ssp_put(0, 0x1c, acq, 2);
  ssp_put(0, 0x2c, sa, 64);
  ssp_put(0, 0x16, manual, 1);
  ssp_put(0, 0x1b, plmn, 5);
  ssp_put(0, 0x77, odd, 1);
  ssp_put(1, 0x15, lte, 8);
  state_log[0] = 0;
  br_modem_state_restore(s);
  static const uint8_t wmode[] = { 0x5c, 0 }, wdom[] = { 2, 0, 0, 0 }, wacq[] = { 2, 8, 5 }, wsa[64] = { 0x11 }, wsel[] = { 0, 0, 0, 0, 0 };
  static const uint8_t wlte[8] = { 0x45 };
  CHECK(nsets == 6);
  CHECK(set_is(0, 0x11, wmode, 2));
  CHECK(set_is(0, 0x18, wdom, 4));
  CHECK(set_is(0, 0x1e, wacq, 3));
  CHECK(set_is(0, 0x2f, wsa, 64));
  CHECK(set_is(0, 0x16, wsel, 5));
  CHECK(set_is(1, 0x15, wlte, 8));
  CHECK(!set_with(1, 0x11));
  CHECK(strstr(state_log, "modem state: sub 0 tlv 0x11 mode-preference: 5c00 -> 1000: written back\n") != NULL);
  CHECK(strstr(state_log, "modem state: sub 0 tlv 0x77: absent -> 01: only logged\n") != NULL);
  CHECK(strstr(state_log, "modem state: 6 fields differ, 6 written back, 0 failed\n") != NULL);
  br_modem_state_free(s);

  // Manual selection in the snapshot: the network and the PCS digit flag go back with it.
  static const uint8_t mine[] = { 0x1e, 0x01, 0x02, 0x00, 1 }, other[] = { 0x1e, 0x01, 0x03, 0x00, 0 };
  ssp_base(0); ssp_base(1);
  ssp_put(0, 0x16, manual, 1);
  ssp_put(0, 0x1b, mine, 5);
  s = br_modem_state_snapshot(&cfg);
  ssp_put(0, 0x1b, other, 5);
  nsets = 0; state_log[0] = 0;
  br_modem_state_restore(s);
  static const uint8_t wman[] = { 1, 0x1e, 0x01, 0x02, 0x00 }, pcs[] = { 1 };
  CHECK(nsets == 1 && set_is(0, 0x16, wman, 5) && set_is(0, 0x1a, pcs, 1));
  br_modem_state_free(s);

  // The operating mode: back to online or low power; a snapshot of anything else is left alone.
  ssp_base(0); ssp_base(1); op_mode = 0;
  s = br_modem_state_snapshot(&cfg);
  op_mode = 1; nsets = 0; state_log[0] = 0;
  br_modem_state_restore(s);
  size_t n = 0;
  CHECK(nsets == 1 && sets[0].service == 2 && sets[0].msg == 0x2e);
  const uint8_t *v = set_tlv_of(&sets[0], 0x01, &n);
  CHECK(v && n == 1 && v[0] == 0);
  CHECK(strstr(state_log, "modem state: operating mode: 00 -> 01: written back\n") != NULL);
  CHECK(strstr(state_log, "modem state: 1 fields differ, 1 written back, 0 failed\n") != NULL);
  br_modem_state_free(s);
  op_mode = 3;
  s = br_modem_state_snapshot(&cfg);
  op_mode = 0; nsets = 0;
  br_modem_state_restore(s);
  CHECK(nsets == 0);
  br_modem_state_free(s);

  // A modem without the bind: one snapshot.
  br_modem_state_config unbound = cfg;
  unbound.nas_bind_msg = -1;
  op_mode = 0; state_log[0] = 0;
  s = br_modem_state_snapshot(&unbound);
  CHECK(strstr(state_log, "snapshot unbound:") && !strstr(state_log, "sub 0"));
  br_modem_state_free(s);

  // The modem stops answering after the snapshot: the restore gives up after one request.
  s = br_modem_state_snapshot(&cfg);
  hold = true; state_log[0] = 0;
  int before = req_count();
  int64_t t0 = mono_ms();
  br_modem_state_restore(s);
  CHECK(mono_ms() - t0 < 3000);
  CHECK(req_count() == before + 1);
  CHECK(strstr(state_log, "modem state: unreadable at stop, nothing compared\n") != NULL);
  br_modem_state_free(s);
  // Silent from the start.
  state_log[0] = 0;
  t0 = mono_ms();
  s = br_modem_state_snapshot(&cfg);
  br_modem_state_restore(s);
  CHECK(mono_ms() - t0 < 3000);
  CHECK(strstr(state_log, "modem state: no snapshot, nothing compared\n") != NULL);
  br_modem_state_free(s);
  hold = false;
  msleep(50);
  ssp_of[0].n = ssp_of[1].n = 0;
  op_mode = 0;
}

static void test_change_lines(void)
{
  qmux_proxy_config cfg;
  qmux_proxy_config_default(&cfg);
  FILE *log = tmpfile();
  cfg.log = log;
  cfg.name = "qmux1";
  qmux_proxy *p = mk(&cfg);
  uint16_t err = 0;
  unsigned nas = get_cid(p, 3, &err), dms = get_cid(p, 2, &err);
  CHECK(nas && dms);
  static const uint8_t set[] = { 0x11, 2, 0, 0x10, 0x00,   0x17, 1, 0, 0,   0x16, 5, 0, 1, 0x1e, 0x01, 0x03, 0x00,
                                 0xa4, 2, 0, 0xbe, 0xef,   0x18, 4, 0, 2, 0, 0, 0 };
  CHECK(call(p, 3, nas, 5, 0x33, set, sizeof set, 2000, NULL) == 0);
  static const uint8_t low[] = { 0x01, 1, 0, 1 }, off[] = { 0x01, 1, 0, 3 };
  CHECK(call(p, 2, dms, 6, 0x2e, low, sizeof low, 2000, NULL) == 0);
  CHECK(call(p, 2, dms, 7, 0x2e, off, sizeof off, 2000, NULL) != 0);          // denied, and still shown
  static const uint8_t secret[] = { 0x10, 2, 0, 0xfe, 0xed };
  CHECK(call(p, 3, nas, 8, 0x24, secret, sizeof secret, 2000, NULL) == 0);
  // Long ones go on a second line.
  uint8_t wide[3 * 67];
  for (int i = 0; i < 3; i++) { memset(wide + 67 * i, 0xab, 67); wide[67 * i] = (uint8_t)(0x2f + (i > 0)); wide[67 * i + 1] = 64; wide[67 * i + 2] = 0; }
  static const uint8_t many[] = { 0xa5, 30, 0, 1,1,1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,1,1 };
  uint8_t longer[sizeof wide + 2 * sizeof many];
  memcpy(longer, wide, sizeof wide);
  memcpy(longer + sizeof wide, many, sizeof many);
  memcpy(longer + sizeof wide + sizeof many, many, sizeof many);
  uint8_t f[600], sdu[560] = { 0, 9, 0, 0x33, 0, (uint8_t)sizeof longer, (uint8_t)(sizeof longer >> 8) };
  memcpy(sdu + 7, longer, sizeof longer);
  qmux_proxy_from_guest(p, f, mkframe(f, 3, (uint8_t)nas, sdu, 7 + sizeof longer));
  rf r;
  CHECK(pop(&r, 2000));
  // Halted: nothing of the guest's reaches the modem, nothing comes back.
  qmux_proxy_halt(p);
  int before = req_count();
  send_svc(p, 3, (uint8_t)nas, 10, 0x33, set, sizeof set);
  send_svc(p, 2, (uint8_t)dms, 11, 0x2e, low, sizeof low);
  CHECK(!pop(&r, 100));
  CHECK(req_count() == before);
  static char buf[32768];
  const char *text = slurp(log, buf, sizeof buf);
  CHECK(strstr(text, "qmux1 * NAS c1 set system selection preference: mode-preference(0x11)=0x0010 change-duration(0x17)=0x00 "
                     "network-selection(0x16)=mode=0x01,mcc=286,mnc=3 0xa4=beef service-domain-preference(0x18)=0x00000002\n") != NULL);
  CHECK(strstr(text, "qmux1 * DMS c1 set operating mode: operating-mode(0x01)=0x01\n") != NULL);
  CHECK(strstr(text, "set operating mode: operating-mode(0x01)=0x03\n") != NULL);
  CHECK(strstr(text, "set system selection preference (more):") != NULL);
  CHECK(strstr(text, "nr5g-sa-bands(0x2f)=abababababababababababababababababababababababab..(64 bytes)") != NULL);
  CHECK(!strstr(text, "feed"));
  for (const char *l = text; *l;) { const char *e = strchr(l, '\n'); size_t len = e ? (size_t)(e - l) : strlen(l); CHECK(len <= 390); l += len + (e != NULL); }
  qmux_proxy_destroy(p);
  fclose(log);
}

int main(void)
{
  setvbuf(stdout, NULL, _IOLBF, 0);
  pthread_t th;
  pthread_create(&th, NULL, modem, NULL);
  test_framing();
  test_ctl();
  test_forwarding();
  test_policy();
  test_bind_and_trace();
  test_bind_ids();
  test_endpoint_loss();
  test_create_and_destroy();
  test_sharing();
  test_bsp();
  test_rfs();
  test_card_off();
  test_data_settings();
  test_calls();
  test_wms_ack();
  test_change_lines();
  test_modem_state();
  mstop = true;
  pthread_join(th, NULL);
  printf("qmux: %d checks, %d failed\n", checks, failures);
  return failures ? 1 : 0;
}
