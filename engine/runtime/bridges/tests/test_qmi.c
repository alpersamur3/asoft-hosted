// SPDX-License-Identifier: MIT
// The QMI client (qmi/): the framing byte for byte, the QRTR name service's packets, and the client with its typed
// GET messages against a fake QRTR endpoint: a server thread on one end of a socketpair that plays the name service
// (control port) and DMS, NAS, UIM, WDS, WMS and Voice with canned answers. The PC kernel may have no AF_QIPCRTR; the
// real socket is only opened here to see that it fails cleanly.
#define _GNU_SOURCE
#include "../qmi/qmi.h"
#include "../qmi/sms_pdu.h"
#include "../qmi/netcfg.h"
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); fflush(stdout); } } while (0)

// ---- the fake endpoint: frames [node u32][port u32][packet]; client to server the frame names the destination,
// server to client the source ----
static void w32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static uint32_t r32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

typedef struct { qmi_transport t; int fd; uint32_t port; } fake_t;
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
static int f_local(qmi_transport *t, uint32_t *node, uint32_t *port) { fake_t *f = (fake_t *)t; *node = 1; *port = f->port; return 0; }
static int f_fd(qmi_transport *t) { return ((fake_t *)t)->fd; }
static void f_close(qmi_transport *t) { fake_t *f = (fake_t *)t; close(f->fd); free(f); }

static qmi_transport *fake_open(int fd) { fake_t *f = calloc(1, sizeof *f); f->t = (qmi_transport){ f_send, f_recv, f_local, f_fd, f_close }; f->fd = fd; f->port = 0x4000; return &f->t; }

// ---- the server side ----
enum { P_DMS = 110, P_NAS = 89, P_UIM = 98, P_WDS = 102, P_WMS = 106, P_VOICE = 87 };
static const struct { unsigned service, port, version; } table[] = {
  { 2, P_DMS, 1 }, { 3, P_NAS, 1 }, { 11, P_UIM, 1 }, { 1, P_WDS, 1 }, { 5, P_WMS, 1 }, { 9, P_VOICE, 2 }, { 15, 21, 1 },
};
static unsigned lookups;
static uint8_t cap_pdu[256];
static size_t cap_pdu_len;
static unsigned cap_routes;
static uint32_t cap_ep_type, cap_ep_iface;
static int cap_mux, cap_mode, cap_dur = -1;
static uint32_t cap_ack_txn, cap_stop_handle;
static int cap_ack_ok = -1, cap_dtmf_digit, cap_call_id;
static volatile int stop;

static void send_frame(int fd, uint32_t node, uint32_t port, const void *data, size_t n)
{
  uint8_t frame[QMI_BUF + 8];
  w32(frame, node); w32(frame + 4, port); memcpy(frame + 8, data, n);
  (void)!write(fd, frame, n + 8);
}

static void ctrl(int fd, const uint8_t *pkt)
{
  uint32_t service = r32(pkt + 4);
  lookups++;
  for (unsigned i = 0; i < sizeof table / sizeof *table; i++) {
    if (lookups == 1 && service == 5) break;                    // the first lookup of WMS finds nothing: not registered yet
    if (service && service != table[i].service) continue;
    uint8_t e[20] = { 0 };
    w32(e, 4); w32(e + 4, table[i].service); w32(e + 8, table[i].version | 0u << 8); w32(e + 12, 0); w32(e + 16, table[i].port);
    send_frame(fd, 0, QRTR_PORT_CTRL, e, 20);
  }
  uint8_t end[20] = { 0 };
  w32(end, 4);
  send_frame(fd, 0, QRTR_PORT_CTRL, end, 20);
}

static void result(qmi_buf *b, uint16_t res, uint16_t err)
{
  uint8_t v[4] = { (uint8_t)res, (uint8_t)(res >> 8), (uint8_t)err, (uint8_t)(err >> 8) };
  qmi_tlv(b, 0x02, v, 4);
}
static void tlv_u16s(qmi_buf *b, uint8_t id, unsigned count, const uint16_t *v)
{
  uint8_t x[32];
  for (unsigned i = 0; i < count; i++) { x[2 * i] = (uint8_t)v[i]; x[2 * i + 1] = (uint8_t)(v[i] >> 8); }
  qmi_tlv(b, id, x, 2 * count);
}

// The answer to one request; false: none (the request is ignored, for the timeout test).
static bool answer(int fd, uint32_t port, const qmi_msg *q)
{
  qmi_buf b;
  qmi_msg_begin(&b, QMI_RESPONSE, q->txn, q->msg);
  uint32_t service = 0;
  for (unsigned i = 0; i < sizeof table / sizeof *table; i++) if (table[i].port == port) service = table[i].service;
  bool fail = false;
  uint16_t err = 0;
  if (service == 2) {                                           // DMS
    if (q->msg == 0x2d) qmi_tlv_u8(&b, 0x01, 0);
    else if (q->msg == 0x23) qmi_tlv(&b, 0x01, "S938BXXU1AYK1", 13);
    else if (q->msg == 0x25) { qmi_tlv(&b, 0x11, "356938350123456", 15); qmi_tlv(&b, 0x13, "01", 2); }
    else if (q->msg == 0x24) { fail = true; err = 16; }
    else if (q->msg == 0x59) { fail = true; err = 0x3a; }
    else if (q->msg == 0x43) { uint8_t s[16] = { 15 }; memcpy(s + 1, "286019876543210", 15); qmi_tlv(&b, 0x01, s, 16); }   // length-prefixed
    else return false;
  } else if (service == 3) {                                    // NAS
    if (q->msg == 0x24) {
      uint8_t ss[] = { 1, 1, 1, 0, 2, 12, 8 };                  // registered, CS attached, PS attached, network 0, interfaces 12 (5G NR) and 8 (LTE)
      qmi_tlv(&b, 0x01, ss, sizeof ss);
      uint8_t plmn[] = { 0x86, 0x02, 0x03, 0x00, 'T', 'u', 'r', 'k' };    // 646 and 3 (little endian), name to the end
      plmn[0] = 0x86; plmn[1] = 0x02;
      qmi_tlv(&b, 0x12, plmn, sizeof plmn);
      qmi_tlv_u16(&b, 0x1c, 0x1234);
      qmi_tlv_u32(&b, 0x1d, 0x0abcdef1);
    } else if (q->msg == 0x4d) {
      uint8_t st[] = { 2, 2, 1 };
      qmi_tlv(&b, 0x14, st, 3);
      st[0] = 2;
      qmi_tlv(&b, 0x4a, st, 3);
      qmi_tlv_u8(&b, 0x29, 1);
    } else if (q->msg == 0x4f) {
      // An indication first (signal info, 0x51), then a response with another transaction id, then the answer.
      qmi_buf ind;
      qmi_msg_begin(&ind, QMI_INDICATION, 0, 0x51);
      qmi_tlv_u8(&ind, 0x12, 0xb0);
      qmi_msg_end(&ind);
      send_frame(fd, 0, port, ind.data, ind.size);
      qmi_buf wrong;
      qmi_msg_begin(&wrong, QMI_RESPONSE, (uint16_t)(q->txn + 7), q->msg);
      result(&wrong, 0, 0);
      qmi_msg_end(&wrong);
      send_frame(fd, 0, port, wrong.data, wrong.size);
      uint8_t lte[] = { 0xb4, 0xf2, 0x9c, 0xff, 0x37, 0x00 };  // rssi -76, rsrq -14, rsrp -100 (0xff9c), snr 55 (5.5 dB)
      lte[0] = (uint8_t)-76; lte[1] = (uint8_t)-14; lte[2] = (uint8_t)(-100 & 0xff); lte[3] = (uint8_t)((-100 >> 8) & 0xff); lte[4] = 55; lte[5] = 0;
      qmi_tlv(&b, 0x14, lte, 6);
      uint16_t nr[2] = { (uint16_t)(int16_t)-95, 120 };
      tlv_u16s(&b, 0x17, 2, nr);
    } else if (q->msg == 0x39) {
      uint8_t sp[] = { 1, 'T', 'T', ' ', 'M', 'o', 'b' };
      qmi_tlv(&b, 0x10, sp, sizeof sp);
      qmi_tlv(&b, 0x13, "28603", 5);
    } else if (q->msg == 0x25) {
      uint8_t h[] = { 0x86, 0x02, 0x03, 0x00, 'T', 'T' };
      qmi_tlv(&b, 0x01, h, sizeof h);
    } else if (q->msg == 0x34) { qmi_tlv_u16(&b, 0x11, 0x5c); qmi_tlv_u8(&b, 0x16, 0); }
    else if (q->msg == 0x33) { size_t n; const uint8_t *mk = qmi_find(q, 0x11, &n), *du = qmi_find(q, 0x17, NULL); if (mk && n == 2 && du) { cap_mode = mk[0] | mk[1] << 8; cap_dur = du[0]; } else { fail = true; err = 17; } }
    else if (q->msg == 0x03 || q->msg == 0x45) { /* register, bind: success */ }
    else return false;
  } else if (service == 11) {                                   // UIM
    if (q->msg == 0x2f) {
      uint8_t cs[] = { 0x01, 0x00, 0xff, 0xff, 0x00, 0x01, 0xff, 0xff,       // GW primary: card 0 app 1; secondary: card 0 app 1 (word: card in the high byte, application in the low)
                       2,                                                      // two cards
                       0, 0, 0, 0, 0, 0,                                       // absent
                       1, 0, 0, 0, 0, 1,                                       // present, one application
                       2, 7, 0, 0, 0, 0, 2, 0xa0, 0x00, 1, 3, 3, 10, 0, 0, 10 };   // USIM, ready, AID a0 00, UPIN replaces 1? pin1 state 3, retries 3/10, pin2 ...
      qmi_tlv(&b, 0x10, cs, sizeof cs);
    } else if (q->msg == 0x47) {
      uint8_t sl[] = { 2,
                       0, 0, 0, 0, 0, 0, 0, 0, 0, 0,                          // physical slot 1: card absent (0), slot inactive (0), logical 0? iccid len 0
                       1, 0, 0, 0, 1, 0, 0, 0, 1, 3, 0x98, 0x68, 0x10 };       // slot 2: present, active, logical 1, ICCID bytes 98 68 10
      qmi_tlv(&b, 0x10, sl, sizeof sl);
    } else return false;
  } else if (service == 1) {                                    // WDS
    if (q->msg == 0x22) qmi_tlv_u8(&b, 0x01, 2);
    else if (q->msg == 0x2d) {
      qmi_tlv(&b, 0x14, "internet", 8);
      qmi_tlv_u32(&b, 0x1e, 0x0a7554f3);
      qmi_tlv_u32(&b, 0x20, 0x0a7554f1);
      qmi_tlv_u32(&b, 0x21, 0xfffffff8);
      qmi_tlv_u32(&b, 0x15, 0x08080808);
      qmi_tlv_u32(&b, 0x29, 1500);
    } else if (q->msg == 0x2a) { uint8_t pl[] = { 1, 0, 1, 8, 'i', 'n', 't', 'e', 'r', 'n', 'e', 't' }; qmi_tlv(&b, 0x01, pl, sizeof pl); }
    else if (q->msg == 0xaf || q->msg == 0x4d) { /* bind, family: success */ }
    else if (q->msg == 0xa2) {                                    // Bind Mux Data Port: keep endpoint and mux id
      size_t n; const uint8_t *e = qmi_find(q, 0x10, &n), *mx = qmi_find(q, 0x11, NULL);
      if (e && n == 8 && mx) { cap_ep_type = r32(e); cap_ep_iface = r32(e + 4); cap_mux = mx[0]; } else { fail = true; err = 17; }
    }
    else if (q->msg == 0x20) {                                    // Start Network: profile 7 works, an APN named bad does not
      size_t n;
      const uint8_t *apn = qmi_find(q, 0x14, &n);
      if (apn && n == 3 && !memcmp(apn, "bad", 3)) { fail = true; err = 14; qmi_tlv_u16(&b, 0x10, 0x1d); uint8_t vr[4] = { 2, 0, 0x1a, 0 }; qmi_tlv(&b, 0x11, vr, 4); }
      else { const uint8_t *pi = qmi_find(q, 0x31, &n); if (pi && n == 1 && pi[0] == 7) qmi_tlv_u32(&b, 0x01, 0xdeadbeef); else { fail = true; err = 0x30; } }
    } else if (q->msg == 0x21) { size_t n; const uint8_t *v = qmi_find(q, 0x01, &n); if (v && n == 4) cap_stop_handle = r32(v); }
    else return false;
  } else if (service == 5) {                                    // WMS
    if (q->msg == 0x34) { uint8_t s[] = { '1', '4', '5', 13, '+', '9', '0', '5', '3', '2', '1', '1', '1', '1', '1', '1', '1' }; qmi_tlv(&b, 0x01, s, sizeof s); }
    else if (q->msg == 0x33) { uint8_t rt[] = { 1, 0, 0, 0, 0, 3 }; qmi_tlv(&b, 0x01, rt, sizeof rt); }
    else if (q->msg == 0x31) { uint8_t ls[] = { 2, 0, 0, 0, 5, 0, 0, 0, 0, 9, 0, 0, 0, 1 }; qmi_tlv(&b, 0x01, ls, sizeof ls); }
    else if (q->msg == 0x01 || q->msg == 0x4c) { /* event report registration, bind: success */ }
    else if (q->msg == 0x20) {                                    // Raw Send: keep the PDU; a 5-byte PDU is refused by the network
      size_t n;
      const uint8_t *v = qmi_find(q, 0x01, &n);
      if (v && n >= 3 && v[0] == 6) { cap_pdu_len = (size_t)(v[1] | v[2] << 8); memcpy(cap_pdu, v + 3, cap_pdu_len); }
      if (cap_pdu_len == 5) { fail = true; err = 0x2f; uint8_t cause[3] = { 0x1e, 0x00, 0x20 }; qmi_tlv(&b, 0x12, cause, 3); }
      else qmi_tlv_u16(&b, 0x01, 0x1234);
    } else if (q->msg == 0x32) { size_t n; const uint8_t *v = qmi_find(q, 0x01, &n); cap_routes = v && n >= 2 ? v[0] : 0xffff; }
    else if (q->msg == 0x37) {
      size_t n;
      const uint8_t *v = qmi_find(q, 0x01, &n);
      if (v && n == 6) { cap_ack_txn = r32(v); cap_ack_ok = v[5]; }
    }
    else return false;
  } else if (service == 9) {                                    // Voice
    if (q->msg == 0x44) { /* bind: success */ }
    else if (q->msg == 0x20) { size_t n; const uint8_t *v = qmi_find(q, 0x01, &n); if (v && n == 5 && !memcmp(v, "12345", 5)) qmi_tlv_u8(&b, 0x10, 3); else { fail = true; err = 0x30; } }
    else if (q->msg == 0x21 || q->msg == 0x22 || q->msg == 0x29 || q->msg == 0x2a) {
      size_t n; const uint8_t *v = qmi_find(q, 0x01, &n);
      cap_call_id = v ? v[0] : -1;
      if (q->msg == 0x29 && v && n == 2) cap_dtmf_digit = v[1];
    }
    else if (q->msg == 0x2f) {
      uint8_t calls[8] = { 1, 1, 3, 1, 1, 1, 0, 0 };            // one call: id 1, state 3, type 1, direction 1, mode 1, no multiparty, ALS 0
      calls[1] = 1; calls[2] = 3; calls[3] = 1; calls[4] = 1; calls[5] = 1; calls[6] = 0; calls[7] = 0;
      qmi_tlv(&b, 0x10, calls, 8);
      uint8_t nums[16] = { 1, 1, 0, 11 };                       // one number: call id 1, presentation 0, 11 characters
      memcpy(nums + 4, "05321234567", 11);
      qmi_tlv(&b, 0x11, nums, 15);
    } else return false;
  } else return false;
  result(&b, fail, err);
  qmi_msg_end(&b);
  send_frame(fd, 0, port, b.data, b.size);
  return true;
}

static void *server(void *arg)
{
  int fd = *(int *)arg;
  while (!stop) {
    struct pollfd p = { .fd = fd, .events = POLLIN };
    if (poll(&p, 1, 100) <= 0) continue;
    uint8_t frame[QMI_BUF + 8];
    ssize_t n = read(fd, frame, sizeof frame);
    if (n < 8) break;
    uint32_t port = r32(frame + 4);
    if (port == QRTR_PORT_CTRL) { ctrl(fd, frame + 8); continue; }
    qmi_msg q;
    if (!qmi_parse(frame + 8, (size_t)n - 8, &q)) continue;
    if (answer(fd, port, &q) == false) continue;
  }
  return NULL;
}

static int indications;
static uint16_t last_ind;
static void on_ind(void *ctx, unsigned service, const qmi_msg *m) { (void)ctx; (void)service; indications++; last_ind = m->msg; }

// ---- the pure parts ----
static void test_pure(void)
{
  qmi_buf b;
  qmi_msg_begin(&b, QMI_REQUEST, 0x1234, 0x002d);
  qmi_tlv_u8(&b, 0x10, 5);
  qmi_msg_end(&b);
  static const uint8_t want[] = { 0x00, 0x34, 0x12, 0x2d, 0x00, 0x04, 0x00, 0x10, 0x01, 0x00, 0x05 };
  CHECK(b.size == sizeof want && !memcmp(b.data, want, sizeof want));
  qmi_msg m;
  CHECK(qmi_parse(b.data, b.size, &m) && m.type == 0 && m.txn == 0x1234 && m.msg == 0x2d && m.length == 4);
  size_t n = 0;
  const uint8_t *v = qmi_find(&m, 0x10, &n);
  CHECK(v && n == 1 && v[0] == 5 && !qmi_find(&m, 0x11, NULL));
  // u16 and u32 TLVs, a result TLV.
  qmi_msg_begin(&b, QMI_RESPONSE, 1, 0x24);
  qmi_tlv_u16(&b, 0x01, 0xbeef);
  qmi_tlv_u32(&b, 0x02, 0x00050001);                              // result 1 (failure), error 5
  qmi_msg_end(&b);
  CHECK(qmi_parse(b.data, b.size, &m));
  uint16_t res = 9, err = 9;
  CHECK(qmi_result(&m, &res, &err) && res == 1 && err == 5);
  qmi_rd r;
  v = qmi_find(&m, 0x01, &n);
  qmi_rd_init(&r, v, n);
  CHECK(qmi_rd_u16(&r) == 0xbeef && !r.bad && qmi_rd_u8(&r) == 0 && r.bad);
  // Malformed: a length beyond the data; a TLV beyond the message; too short.
  uint8_t bad[] = { 0x02, 1, 0, 0x24, 0, 0x20, 0x00, 0x01 };
  CHECK(!qmi_parse(bad, sizeof bad, &m) && !qmi_parse(bad, 3, &m));
  uint8_t bad2[] = { 0x02, 1, 0, 0x24, 0, 0x04, 0x00, 0x01, 0x09, 0x00, 0x00 };
  CHECK(qmi_parse(bad2, sizeof bad2, &m) && !qmi_find(&m, 0x01, NULL) && !qmi_result(&m, NULL, NULL));
  // An overflow is kept.
  qmi_msg_begin(&b, QMI_REQUEST, 0, 1);
  static uint8_t big[QMI_BUF];
  qmi_tlv(&b, 1, big, sizeof big);
  CHECK(b.overflow);
  // Strings: to the end, with a length prefix, unprintable bytes.
  qmi_rd_init(&r, (const uint8_t *)"abc", 3);
  char s[8];
  qmi_rd_string(&r, s, sizeof s);
  CHECK(!strcmp(s, "abc"));
  qmi_rd_init(&r, (const uint8_t *)"\x03" "xyz", 4);
  qmi_rd_string(&r, s, sizeof s);
  CHECK(!strcmp(s, "xyz"));
  qmi_rd_init(&r, (const uint8_t *)"a\x01" "b", 3);
  qmi_rd_string(&r, s, 3);
  CHECK(!strcmp(s, "a?"));
  // The name service's packets.
  uint8_t pkt[20];
  CHECK(qrtr_lookup_packet(pkt, 3) == 20 && r32(pkt) == 10 && r32(pkt + 4) == 3 && !r32(pkt + 8) && !r32(pkt + 16));
  uint8_t ns[20] = { 4, 0, 0, 0, 3, 0, 0, 0, 0x01, 0x02, 0, 0, 0, 0, 0, 0, 89, 0, 0, 0 };   // service 3, instance word 0x0201: version 1, instance 2
  qrtr_server sv;
  CHECK(qrtr_parse_server(ns, 20, &sv) == 1 && sv.service == 3 && sv.version == 1 && sv.instance == 2 && sv.node == 0 && sv.port == 89);
  ns[0] = 9;
  CHECK(qrtr_parse_server(ns, 20, &sv) == 0 && qrtr_parse_server(ns, 8, &sv) == 0);
  // Masks and the read-only list.
  char mk[16];
  qmi_mask("356938350123456", mk, sizeof mk);
  CHECK(!strcmp(mk, "***********3456"));
  qmi_mask("123", mk, sizeof mk);
  CHECK(!strcmp(mk, "***"));
  CHECK(qmi_is_readonly(QMI_SVC_NAS, 0x4f) && qmi_is_readonly(QMI_SVC_UIM, 0x2f) && qmi_is_readonly(QMI_SVC_WDS, 0xaf) && qmi_is_readonly(QMI_SVC_WMS, 0x31));
  CHECK(!qmi_is_readonly(QMI_SVC_DMS, 0x2e) && !qmi_is_readonly(QMI_SVC_WMS, 0x20) && !qmi_is_readonly(QMI_SVC_WDS, 0x20) && !qmi_is_readonly(QMI_SVC_NAS, 0x21) &&
        !qmi_is_readonly(QMI_SVC_VOICE, 0x20) && !qmi_is_readonly(QMI_SVC_UIM, 0x26) && !qmi_is_readonly(99, 0x1e));
  CHECK(!strcmp(qmi_error_name(16), "not provisioned") && !strcmp(qmi_error_name(9999), "?"));
  // SIM files: ICCID (BCD, low nibble first), IMSI (parity nibble), MSISDN record.
  char sim[32];
  static const uint8_t iccid[] = { 0x98, 0x68, 0x10, 0x32, 0x54, 0x76, 0x98, 0x10, 0x32, 0x54 };
  qmi_sim_decode_iccid(iccid, sizeof iccid, sim, sizeof sim);
  CHECK(!strcmp(sim, "89860123456789012345"));
  static const uint8_t imsi[] = { 0x08, 0x29, 0x68, 0x10, 0x89, 0x67, 0x45, 0x23, 0x01 };
  qmi_sim_decode_imsi(imsi, sizeof imsi, sim, sizeof sim);
  CHECK(!strcmp(sim, "286019876543210"));
  static const uint8_t msisdn[] = { 'a', 'b', 'c', 0x07, 0x91, 0x09, 0x35, 0x12, 0x32, 0x54, 0x76, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
  qmi_sim_decode_msisdn(msisdn, sizeof msisdn, sim, sizeof sim);
  CHECK(!strcmp(sim, "+905321234567"));
  static const uint8_t empty[] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
  qmi_sim_decode_msisdn(empty, sizeof empty, sim, sizeof sim);
  CHECK(!*sim);
  // The rmnet mux id out of an RTM_NEWLINK message: nlmsghdr, ifinfomsg, IFLA_IFNAME, IFLA_LINKINFO{ KIND "rmnet", INFO_DATA{ MUX_ID 8, FLAGS } }.
  {
    uint8_t nl[128] = { 0 };
    size_t o = 32;
    static const uint8_t name[8] = { 8, 0, 3, 0, 'r', 'm', 'n', 0 };
    memcpy(nl + o, name, 8); o += 8;
    size_t li = o;
    o += 4;
    static const uint8_t kind[12] = { 10, 0, 1, 0, 'r', 'm', 'n', 'e', 't', 0, 0, 0 };
    memcpy(nl + o, kind, 12); o += 12;
    size_t di = o;
    o += 4;
    static const uint8_t mux[8] = { 6, 0, 1, 0, 8, 0, 0, 0 };
    memcpy(nl + o, mux, 8); o += 8;
    static const uint8_t flags[8] = { 8, 0, 2, 0, 1, 0, 0, 0 };
    memcpy(nl + o, flags, 8); o += 8;
    nl[di] = (uint8_t)(o - di); nl[di + 2] = 2;
    nl[li] = (uint8_t)(o - li); nl[li + 2] = 18;
    nl[0] = (uint8_t)o;
    CHECK(nc_parse_mux_id(nl, o) == 8 && nc_parse_mux_id(nl, 40) == -1 && nc_parse_mux_id(nl, 10) == -1);
  }
  // The real socket: opens or fails cleanly (a PC kernel without QRTR).
  qmi_transport *t = qmi_qrtr_open();
  if (t) t->close(t);
}

// ---- the client against the fake endpoint ----
static void test_client(void)
{
  int err = 0, rc;
  uint16_t qerr = 0;
  pthread_t th;

  // The table.
  int sp[2];
  CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, sp) == 0);
  stop = 0;
  pthread_create(&th, NULL, server, &sp[1]);
  qmi_transport *t = fake_open(sp[0]);
  qrtr_server all[16];
  int n = qrtr_lookup(t, 0, all, 16, 1000);
  CHECK(n == 7 && all[5].service == 9 && all[5].version == 2 && all[5].port == P_VOICE);
  n = qrtr_lookup(t, 3, all, 16, 1000);
  CHECK(n == 1 && all[0].service == 3 && all[0].port == P_NAS);
  t->close(t);
  stop = 1;
  pthread_join(th, NULL);
  close(sp[1]);

  // One server thread per client below (each client has its own socket, as a real one has its own port).
#define START(var, svc, wait) \
  int sp_##var[2]; CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, sp_##var) == 0); stop = 0; \
  pthread_create(&th, NULL, server, &sp_##var[1]); \
  qmi_client *var = qmi_client_open(fake_open(sp_##var[0]), svc, wait, &err); CHECK(var != NULL)
#define STOP(var) do { qmi_client_close(var); stop = 1; pthread_join(th, NULL); close(sp_##var[1]); } while (0)

  { // DMS
    START(c, QMI_SVC_DMS, 0);
    qmi_dms_mode mode; char text[32]; qmi_dms_ids ids;
    CHECK(qmi_dms_get_operating_mode(c, &mode, &qerr) == 0 && mode.mode == 0);
    CHECK(qmi_dms_get_revision(c, text, sizeof text, &qerr) == 0 && !strcmp(text, "S938BXXU1AYK1"));
    CHECK(qmi_dms_get_ids(c, &ids, &qerr) == 0 && !strcmp(ids.imei, "356938350123456") && !strcmp(ids.imeisv, "01"));
    CHECK(qmi_dms_get_string(c, 0x43, text, sizeof text, &qerr) == 0 && !strcmp(text, "286019876543210"));
    rc = qmi_dms_get_string(c, 0x24, text, sizeof text, &qerr);
    CHECK(rc == -EREMOTEIO && qerr == 16);
    CHECK(qmi_bind_subscription(c, 1, &qerr) == -EREMOTEIO && qerr == 0x3a);
    // A request the server ignores: the timeout, and the client still works after it.
    qmi_buf req, rb; qmi_msg m;
    qmi_msg_begin(&req, QMI_REQUEST, 0, 0x7777);
    qmi_msg_end(&req);
    CHECK(qmi_call(c, &req, &rb, &m, 150) == -ETIMEDOUT);
    CHECK(qmi_dms_get_operating_mode(c, &mode, &qerr) == 0);
    STOP(c);
  }
  { // NAS: an indication and a response of another transaction come before the answer
    START(c, QMI_SVC_NAS, 0);
    indications = 0;
    qmi_client_on_indication(c, on_ind, NULL);
    qmi_nas_serving s; qmi_nas_sysinfo si; qmi_nas_signal sg; qmi_nas_operator op; qmi_nas_home h;
    CHECK(qmi_nas_get_serving_system(c, &s, &qerr) == 0 && s.reg_state == 1 && s.ps_attach == 1 && s.nifaces == 2 && s.ifaces[0] == 12 && s.ifaces[1] == 8);
    CHECK(s.have_plmn && s.mcc == 0x286 && s.mnc == 3 && !strcmp(s.plmn_name, "Turk") && s.lac == 0x1234 && s.cid == 0x0abcdef1 && s.roaming == -1 && s.tac == -1);
    CHECK(qmi_nas_get_system_info(c, &si, &qerr) == 0 && si.lte.have && si.lte.status == 2 && si.nr5g.have && !si.gsm.have && si.ims_voice == 1 && si.lte_voice == -1);
    CHECK(qmi_nas_get_signal_info(c, &sg, &qerr) == 0 && sg.have_lte && sg.lte_rssi == -76 && sg.lte_rsrq == -14 && sg.lte_rsrp == -100 && sg.lte_snr == 55);
    CHECK(sg.have_nr && sg.nr_rsrp == -95 && sg.nr_snr == 120 && !sg.have_gsm && indications == 1 && last_ind == 0x51);
    CHECK(qmi_nas_get_operator_name(c, &op, &qerr) == 0 && !strcmp(op.provider, "TT Mob") && !strcmp(op.plmn_string, "28603"));
    CHECK(qmi_nas_get_home_network(c, &h, &qerr) == 0 && h.mcc == 0x286 && h.mnc == 3 && !strcmp(h.name, "TT"));
    CHECK(qmi_register_indications(c, &qerr) == 0);
    CHECK(qmi_bind_subscription(c, 1, &qerr) == 0);
    qmi_nas_ssp ssp;
    CHECK(qmi_nas_get_ssp(c, &ssp, &qerr) == 0 && ssp.have_mode && ssp.mode == 0x5c && ssp.raw_length > 0);
    CHECK(qmi_nas_set_mode(c, 0x1c, false, &qerr) == 0 && cap_mode == 0x1c && cap_dur == 0);
    CHECK(qmi_nas_set_mode(c, 0x5c, true, &qerr) == 0 && cap_mode == 0x5c && cap_dur == 1);
    STOP(c);
  }
  { // UIM
    START(c, QMI_SVC_UIM, 0);
    qmi_uim_status st; qmi_uim_slots sl;
    rc = qmi_uim_get_card_status(c, &st, &qerr);
    CHECK(rc == 0 && st.ncards == 2 && st.cards[0].card_state == 0 && st.cards[1].card_state == 1 && st.cards[1].napps == 1);
    CHECK(st.cards[1].apps[0].type == 2 && st.cards[1].apps[0].state == 7 && !strcmp(st.cards[1].apps[0].aid, "a000"));
    CHECK(st.gw_primary_card == 0 && st.gw_primary_app == 1 && st.gw_secondary_card == 1 && st.gw_secondary_app == 0 && qmi_uim_ready_subscription(&st) == 1);
    rc = qmi_uim_get_slot_status(c, &sl, &qerr);
    CHECK(rc == 0 && sl.nslots == 2 && sl.slots[0].card_state == 0 && sl.slots[1].card_state == 1 && sl.slots[1].logical == 1 && !strcmp(sl.slots[1].iccid, "898601"));
    STOP(c);
  }
  { // WDS
    START(c, QMI_SVC_WDS, 0);
    int status; qmi_wds_settings s; qmi_wds_profiles p;
    CHECK(qmi_wds_get_packet_status(c, &status, &qerr) == 0 && status == 2);
    CHECK(qmi_wds_get_current_settings(c, &s, &qerr) == 0 && s.have_ipv4 && !strcmp(s.ipv4, "10.117.84.243") && !strcmp(s.gateway, "10.117.84.241") &&
          !strcmp(s.mask, "255.255.255.248") && !strcmp(s.dns1, "8.8.8.8") && s.mtu == 1500 && !strcmp(s.apn, "internet"));
    CHECK(qmi_wds_get_profile_list(c, &p, &qerr) == 0 && p.n == 1 && p.p[0].index == 1 && !strcmp(p.p[0].name, "internet"));
    CHECK(qmi_wds_bind_subscription(c, 1, &qerr) == 0);
    STOP(c);
  }
  { // WMS: the first lookup finds nothing (the wait retries), then the messages
    lookups = 0;
    START(c, QMI_SVC_WMS, 3000);
    char smsc[48]; qmi_wms_routes r; qmi_wms_list l;
    CHECK(qmi_wms_get_smsc(c, smsc, sizeof smsc, &qerr) == 0 && !strcmp(smsc, "+905321111111"));
    CHECK(qmi_wms_get_routes(c, &r, &qerr) == 0 && r.n == 1 && r.r[0].action == 3);
    CHECK(qmi_wms_list_messages(c, 0, 1, &l, &qerr) == 0 && l.n == 2 && l.m[0].index == 5 && l.m[1].index == 9 && l.m[1].tag == 1);
    CHECK(qmi_register_indications(c, &qerr) == 0);
    STOP(c);
  }
  { // Voice
    START(c, QMI_SVC_VOICE, 0);
    qmi_voice_calls v;
    CHECK(qmi_voice_get_all_call_info(c, &v, &qerr) == 0 && v.n == 1 && v.c[0].state == 3 && v.c[0].direction == 1 && !strcmp(v.c[0].number, "05321234567"));
    STOP(c);
  }
  { // WMS actions
    lookups = 0;
    START(c, QMI_SVC_WMS, 3000);
    qmi_wms_sent sent;
    sms_part parts[4];
    bool ucs2;
    CHECK(sms_encode_submit(NULL, "+46708251358", "hellohello", 1, parts, 4, &ucs2) == 1);
    CHECK(qmi_wms_raw_send(c, parts[0].pdu, parts[0].length, &sent, &qerr) == 0 && sent.message_id == 0x1234 && cap_pdu_len == parts[0].length && !memcmp(cap_pdu, parts[0].pdu, cap_pdu_len));
    static const uint8_t five[5] = { 0, 1, 2, 3, 4 };
    rc = qmi_wms_raw_send(c, five, 5, &sent, &qerr);
    CHECK(rc == -EREMOTEIO && qerr == 0x2f && sent.have_cause && sent.rp_cause == 0x1e && sent.tp_cause == 0x20);
    qmi_wms_route routes[2] = { { 0, 0, 0xff, 2 }, { 0, 1, 0xff, 2 } };
    CHECK(qmi_wms_set_routes(c, routes, 2, &qerr) == 0 && cap_routes == 2);
    CHECK(qmi_wms_send_ack(c, 0x01020304, true, &qerr) == 0 && cap_ack_txn == 0x01020304 && cap_ack_ok == 1);
    CHECK(qmi_wms_send_ack(c, 9, false, &qerr) == 0 && cap_ack_txn == 9 && cap_ack_ok == 0);
    STOP(c);
  }
  { // Voice actions
    START(c, QMI_SVC_VOICE, 0);
    int id = 0;
    CHECK(qmi_voice_dial(c, "12345", &id, &qerr) == 0 && id == 3);
    CHECK(qmi_voice_dial(c, "999", &id, &qerr) == -EREMOTEIO && qerr == 0x30);
    CHECK(qmi_voice_answer(c, 3, &qerr) == 0 && cap_call_id == 3);
    CHECK(qmi_voice_end(c, 4, &qerr) == 0 && cap_call_id == 4);
    CHECK(qmi_voice_dtmf(c, 3, '5', true, &qerr) == 0 && cap_dtmf_digit == '5' && qmi_voice_dtmf(c, 3, '5', false, &qerr) == 0);
    STOP(c);
  }
  { // WDS actions
    START(c, QMI_SVC_WDS, 0);
    qmi_wds_started st;
    CHECK(qmi_wds_start_network(c, 7, NULL, 4, &st, &qerr) == 0 && st.handle == 0xdeadbeef);
    CHECK(qmi_wds_start_network(c, 0, "bad", 0, &st, &qerr) == -EREMOTEIO && qerr == 14 && st.have_reason && st.end_reason == 0x1d && st.verbose_type == 2 && st.verbose_reason == 0x1a);
    CHECK(qmi_wds_start_network(c, 3, NULL, 0, &st, &qerr) == -EREMOTEIO && qerr == 0x30);
    CHECK(qmi_wds_stop_network(c, 0xdeadbeef, &qerr) == 0 && cap_stop_handle == 0xdeadbeef);
    CHECK(qmi_wds_bind_mux_data_port(c, 4, 1, 8, &qerr) == 0 && cap_ep_type == 4 && cap_ep_iface == 1 && cap_mux == 8 && qmi_wds_set_ip_family(c, 4, &qerr) == 0);
    STOP(c);
  }
  { // The indications, decoded from built packets
    qmi_buf b;
    qmi_msg m;
    qmi_wms_event ev;
    uint8_t te[1 + 4 + 1 + 2 + 3] = { 0, 9, 0, 0, 0, 6, 3, 0, 0xaa, 0xbb, 0xcc };         // ack 0 (send one), transaction 9, format 6, 3 bytes
    qmi_msg_begin(&b, QMI_INDICATION, 0, 0x01);
    qmi_tlv(&b, 0x11, te, sizeof te);
    qmi_tlv_u8(&b, 0x12, 1);
    qmi_msg_end(&b);
    CHECK(qmi_parse(b.data, b.size, &m) && qmi_wms_decode_event(&m, &ev) == 0 && ev.transfer && !ev.stored && ev.ack_indicator == 0 && ev.transaction == 9 &&
          ev.format == 6 && ev.raw_length == 3 && ev.raw[2] == 0xcc && ev.mode == 1);
    uint8_t stored[5] = { 1, 4, 0, 0, 0 };
    qmi_msg_begin(&b, QMI_INDICATION, 0, 0x01);
    qmi_tlv(&b, 0x10, stored, 5);
    qmi_msg_end(&b);
    CHECK(qmi_parse(b.data, b.size, &m) && qmi_wms_decode_event(&m, &ev) == 0 && ev.stored && ev.storage == 1 && ev.index == 4 && !ev.transfer);
    qmi_msg_begin(&b, QMI_INDICATION, 0, 0x01);
    qmi_tlv(&b, 0x11, te, 4);                                                              // cut inside the TLV's fields
    qmi_msg_end(&b);
    CHECK(qmi_parse(b.data, b.size, &m) && qmi_wms_decode_event(&m, &ev) == -EPROTO);
    qmi_wds_status_ind ws;
    uint8_t cs[2] = { 2, 0 };
    qmi_msg_begin(&b, QMI_INDICATION, 0, 0x22);
    qmi_tlv(&b, 0x01, cs, 2);
    qmi_tlv_u8(&b, 0x12, 4);
    qmi_msg_end(&b);
    CHECK(qmi_parse(b.data, b.size, &m) && qmi_wds_decode_status_ind(&m, &ws) == 0 && ws.status == 2 && !ws.reconfiguration && ws.ip_family == 4);
    qmi_voice_calls vc;
    uint8_t call[] = { 1, 7, 4, 1, 0, 1, 0, 0 };                                           // one call: id 7, state 4 (incoming), type 1, direction 0, mode 1
    qmi_msg_begin(&b, QMI_INDICATION, 0, 0x2e);
    qmi_tlv(&b, 0x01, call, 8);
    uint8_t num[] = { 1, 7, 0, 3, '1', '2', '3' };
    qmi_tlv(&b, 0x10, num, sizeof num);
    qmi_msg_end(&b);
    CHECK(qmi_parse(b.data, b.size, &m) && qmi_voice_decode_calls(&m, &vc) == 0 && vc.n == 1 && vc.c[0].id == 7 && vc.c[0].state == 4 && !strcmp(vc.c[0].number, "123"));
  }
  { // A service the table does not list: -ENOENT, without waiting long
    lookups = 0;
    int sp_c[2];
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, sp_c) == 0);
    stop = 0;
    pthread_create(&th, NULL, server, &sp_c[1]);
    qmi_client *c = qmi_client_open(fake_open(sp_c[0]), 99, 0, &err);
    CHECK(c == NULL && err == -ENOENT);
    stop = 1; pthread_join(th, NULL); close(sp_c[1]);
  }
}

int main(void)
{
  setvbuf(stdout, NULL, _IOLBF, 0);
  test_pure();
  test_client();
  printf("qmi: %d checks, %d failed\n", checks, failures);
  return failures ? 1 : 0;
}
