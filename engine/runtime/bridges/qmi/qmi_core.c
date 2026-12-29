// SPDX-License-Identifier: MIT
// QMI framing, the QRTR name service, the AF_QIPCRTR transport and the client (qmi.h).
#define _GNU_SOURCE
#include "qmi.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// ---- framing ----
static void put(qmi_buf *b, const void *p, size_t n)
{
  if (b->overflow || n > sizeof b->data - b->size) { b->overflow = true; return; }
  if (n) memcpy(b->data + b->size, p, n);
  b->size += n;
}
static void put16(qmi_buf *b, uint16_t v) { uint8_t x[2] = { (uint8_t)v, (uint8_t)(v >> 8) }; put(b, x, 2); }

void qmi_msg_begin(qmi_buf *b, uint8_t type, uint16_t txn, uint16_t msg)
{
  b->size = 0;
  b->overflow = false;
  put(b, &type, 1);
  put16(b, txn);
  put16(b, msg);
  put16(b, 0);
}

void qmi_tlv(qmi_buf *b, uint8_t id, const void *value, size_t length)
{
  if (length > 0xffff) { b->overflow = true; return; }
  put(b, &id, 1);
  put16(b, (uint16_t)length);
  put(b, value, length);
}
void qmi_tlv_u8(qmi_buf *b, uint8_t id, uint8_t v) { qmi_tlv(b, id, &v, 1); }
void qmi_tlv_u16(qmi_buf *b, uint8_t id, uint16_t v) { uint8_t x[2] = { (uint8_t)v, (uint8_t)(v >> 8) }; qmi_tlv(b, id, x, 2); }
void qmi_tlv_u32(qmi_buf *b, uint8_t id, uint32_t v)
{
  uint8_t x[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
  qmi_tlv(b, id, x, 4);
}

void qmi_msg_end(qmi_buf *b)
{
  if (b->overflow || b->size < QMI_HEADER) return;
  size_t n = b->size - QMI_HEADER;
  b->data[5] = (uint8_t)n;
  b->data[6] = (uint8_t)(n >> 8);
}

bool qmi_parse(const void *data, size_t size, qmi_msg *m)
{
  const uint8_t *d = data;
  if (size < QMI_HEADER) return false;
  size_t length = (size_t)(d[5] | d[6] << 8);
  if (length > size - QMI_HEADER) return false;
  m->type = d[0];
  m->txn = (uint16_t)(d[1] | d[2] << 8);
  m->msg = (uint16_t)(d[3] | d[4] << 8);
  m->tlvs = d + QMI_HEADER;
  m->length = length;
  return true;
}

const uint8_t *qmi_find(const qmi_msg *m, uint8_t id, size_t *length)
{
  for (size_t i = 0; i + 3 <= m->length;) {
    size_t n = (size_t)(m->tlvs[i + 1] | m->tlvs[i + 2] << 8);
    if (n > m->length - i - 3) return NULL;
    if (m->tlvs[i] == id) { if (length) *length = n; return m->tlvs + i + 3; }
    i += 3 + n;
  }
  return NULL;
}

bool qmi_result(const qmi_msg *m, uint16_t *result, uint16_t *error)
{
  size_t n;
  const uint8_t *v = qmi_find(m, 0x02, &n);
  if (!v || n < 4) return false;
  if (result) *result = (uint16_t)(v[0] | v[1] << 8);
  if (error) *error = (uint16_t)(v[2] | v[3] << 8);
  return true;
}

const char *qmi_error_name(uint16_t e)
{
  static const struct { uint16_t code; const char *name; } names[] = {
    { 0, "none" }, { 1, "malformed message" }, { 2, "no memory" }, { 3, "internal" }, { 4, "aborted" }, { 5, "client ids exhausted" },
    { 7, "invalid client id" }, { 9, "invalid handle" }, { 10, "invalid profile" }, { 12, "incorrect PIN" }, { 13, "no network found" },
    { 14, "call failed" }, { 15, "out of call" }, { 16, "not provisioned" }, { 17, "missing argument" }, { 19, "argument too long" },
    { 22, "invalid transaction id" }, { 23, "device in use" }, { 24, "network unsupported" }, { 25, "device unsupported" }, { 26, "no effect" },
    { 27, "no free profile" }, { 28, "invalid PDP type" }, { 30, "invalid profile type" }, { 31, "invalid service type" },
    { 34, "authentication failed" }, { 35, "PIN blocked" }, { 37, "SIM not initialized" }, { 43, "interface not found" }, { 46, "general error" },
    { 47, "invalid index" },
    { 52, "device not ready" }, { 53, "network not ready" }, { 54, "cause code" }, { 55, "message not supported" }, { 56, "message delayed" }, { 71, "invalid QMI command" }, { 70, "invalid operation" }, { 74, "information unavailable" }, { 84, "ack not sent" }, { 94, "not supported" },
  };
  for (unsigned i = 0; i < sizeof names / sizeof *names; i++) if (names[i].code == e) return names[i].name;
  return "?";
}

void qmi_rd_init(qmi_rd *r, const uint8_t *p, size_t n) { r->p = p; r->n = p ? n : 0; r->bad = !p; }
const uint8_t *qmi_rd_bytes(qmi_rd *r, size_t n)
{
  if (r->bad || n > r->n) { r->bad = true; return NULL; }
  const uint8_t *at = r->p;
  r->p += n;
  r->n -= n;
  return at;
}
uint8_t qmi_rd_u8(qmi_rd *r) { const uint8_t *p = qmi_rd_bytes(r, 1); return p ? p[0] : 0; }
uint16_t qmi_rd_u16(qmi_rd *r) { const uint8_t *p = qmi_rd_bytes(r, 2); return p ? (uint16_t)(p[0] | p[1] << 8) : 0; }
uint32_t qmi_rd_u32(qmi_rd *r)
{
  const uint8_t *p = qmi_rd_bytes(r, 4);
  return p ? (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24 : 0;
}
void qmi_rd_string(qmi_rd *r, char *out, size_t size)
{
  if (size) out[0] = 0;
  if (r->bad) return;
  size_t n = r->n;
  const uint8_t *p = r->p;
  if (n >= 1 && p[0] == n - 1) { p++; n--; }       // a length prefix
  size_t o = 0;
  for (size_t i = 0; i < n && o + 1 < size; i++) out[o++] = p[i] >= 0x20 && p[i] < 0x7f ? (char)p[i] : '?';
  if (size) out[o] = 0;
  r->p += r->n;
  r->n = 0;
}

// ---- QRTR control packets ----
#define QRTR_NEW_SERVER 4u
#define QRTR_NEW_LOOKUP 10u
static void le32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

size_t qrtr_lookup_packet(uint8_t out[20], uint32_t service)
{
  memset(out, 0, 20);
  le32(out, QRTR_NEW_LOOKUP);
  le32(out + 4, service);
  return 20;
}

int qrtr_parse_server(const void *data, size_t size, qrtr_server *s)
{
  const uint8_t *d = data;
  if (size < 20 || rd32(d) != QRTR_NEW_SERVER) return 0;
  uint32_t instance = rd32(d + 8);
  s->service = rd32(d + 4);
  s->version = instance & 0xff;
  s->instance = instance >> 8;
  s->node = rd32(d + 12);
  s->port = rd32(d + 16);
  return 1;
}

static int64_t now_ms(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int qrtr_lookup(qmi_transport *t, uint32_t service, qrtr_server *out, unsigned max, int timeout_ms)
{
  uint32_t node, port;
  uint8_t pkt[20], buf[256];
  int rc = t->local(t, &node, &port);
  if (rc) return rc;
  size_t n = qrtr_lookup_packet(pkt, service);
  rc = t->send(t, node, QRTR_PORT_CTRL, pkt, n);
  if (rc < 0) return rc;
  unsigned count = 0;
  int64_t end = now_ms() + timeout_ms;
  for (;;) {
    int64_t left = end - now_ms();
    uint32_t from_node, from_port;
    rc = t->recv(t, buf, sizeof buf, &from_node, &from_port, left > 0 ? (int)left : 0);
    if (rc == -ETIMEDOUT) return (int)count;
    if (rc < 0) return rc;
    qrtr_server s;
    if (from_port != QRTR_PORT_CTRL || !qrtr_parse_server(buf, (size_t)rc, &s)) continue;
    if (!s.service && !s.version && !s.instance && !s.node && !s.port) return (int)count;   // the end of the list
    if (count < max) out[count] = s;
    count++;
  }
}

// ---- the AF_QIPCRTR transport ----
#ifdef __linux__
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif
struct sockaddr_qrtr_ { sa_family_t sq_family; uint32_t sq_node; uint32_t sq_port; };

typedef struct { qmi_transport t; int fd; } qrtr_sock;

static int q_send(qmi_transport *t, uint32_t node, uint32_t port, const void *data, size_t length)
{
  qrtr_sock *s = (qrtr_sock *)t;
  struct sockaddr_qrtr_ to = { AF_QIPCRTR, node, port };
  ssize_t n = sendto(s->fd, data, length, 0, (struct sockaddr *)&to, sizeof to);
  return n < 0 ? -errno : (int)n;
}
static int q_recv(qmi_transport *t, void *buf, size_t cap, uint32_t *node, uint32_t *port, int timeout_ms)
{
  qrtr_sock *s = (qrtr_sock *)t;
  struct pollfd p = { .fd = s->fd, .events = POLLIN };
  int rc = poll(&p, 1, timeout_ms);
  if (rc < 0) return -errno;
  if (rc == 0) return -ETIMEDOUT;
  struct sockaddr_qrtr_ from;
  socklen_t len = sizeof from;
  ssize_t n = recvfrom(s->fd, buf, cap, 0, (struct sockaddr *)&from, &len);
  if (n < 0) return -errno;
  *node = from.sq_node;
  *port = from.sq_port;
  return (int)n;
}
static int q_local(qmi_transport *t, uint32_t *node, uint32_t *port)
{
  qrtr_sock *s = (qrtr_sock *)t;
  struct sockaddr_qrtr_ a;
  socklen_t len = sizeof a;
  if (getsockname(s->fd, (struct sockaddr *)&a, &len) < 0) return -errno;
  *node = a.sq_node;
  *port = a.sq_port;
  return 0;
}
static int q_fd(qmi_transport *t) { return ((qrtr_sock *)t)->fd; }
static void q_close(qmi_transport *t) { qrtr_sock *s = (qrtr_sock *)t; close(s->fd); free(s); }

qmi_transport *qmi_qrtr_open(void)
{
  int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return NULL;
  qrtr_sock *s = calloc(1, sizeof *s);
  if (!s) { close(fd); errno = ENOMEM; return NULL; }
  s->fd = fd;
  s->t = (qmi_transport){ q_send, q_recv, q_local, q_fd, q_close };
  return &s->t;
}
#else
qmi_transport *qmi_qrtr_open(void) { errno = EAFNOSUPPORT; return NULL; }
#endif

// ---- the client ----
struct qmi_client {
  qmi_transport *t;
  unsigned service;
  qrtr_server server;
  uint16_t txn;
  qmi_ind_fn on_ind;
  void *ind_ctx;
  uint8_t rx[QMI_BUF];
};

qmi_client *qmi_client_open(qmi_transport *t, unsigned service, unsigned wait_ms, int *err)
{
  qrtr_server found[16];
  int n = 0, rc = 0;
  int64_t end = now_ms() + wait_ms;
  for (;;) {
    n = qrtr_lookup(t, service, found, 16, 1000);
    if (n != 0 || now_ms() >= end) break;
    struct timespec nap = { 0, 200000000 };           // the name service answered with an empty list: not registered yet
    nanosleep(&nap, NULL);
  }
  if (n < 0) rc = n;
  else if (n == 0) rc = -ENOENT;
  if (rc) { t->close(t); if (err) *err = rc; return NULL; }
  unsigned pick = 0;
  for (unsigned i = 0; i < (unsigned)n && i < 16; i++) if (found[i].node == 0) { pick = i; break; }
  qmi_client *c = calloc(1, sizeof *c);
  if (!c) { t->close(t); if (err) *err = -ENOMEM; return NULL; }
  c->t = t;
  c->service = service;
  c->server = found[pick];
  return c;
}

void qmi_client_close(qmi_client *c) { if (c) { c->t->close(c->t); free(c); } }
void qmi_client_on_indication(qmi_client *c, qmi_ind_fn fn, void *ctx) { c->on_ind = fn; c->ind_ctx = ctx; }
unsigned qmi_client_service(const qmi_client *c) { return c->service; }
const qrtr_server *qmi_client_server(const qmi_client *c) { return &c->server; }
int qmi_client_fd(const qmi_client *c) { return c->t->fd(c->t); }

int qmi_call(qmi_client *c, qmi_buf *req, qmi_buf *rbuf, qmi_msg *resp, int timeout_ms)
{
  qmi_msg sent;
  if (req->overflow || !qmi_parse(req->data, req->size, &sent)) return -EINVAL;
  if (++c->txn == 0) c->txn = 1;
  req->data[1] = (uint8_t)c->txn;
  req->data[2] = (uint8_t)(c->txn >> 8);
  int rc = c->t->send(c->t, c->server.node, c->server.port, req->data, req->size);
  if (rc < 0) return rc;
  int64_t end = now_ms() + timeout_ms;
  for (;;) {
    int64_t left = end - now_ms();
    uint32_t node, port;
    rc = c->t->recv(c->t, rbuf->data, sizeof rbuf->data, &node, &port, left > 0 ? (int)left : 0);
    if (rc < 0) return rc;
    rbuf->size = (size_t)rc;
    qmi_msg m;
    if (node != c->server.node || port != c->server.port || !qmi_parse(rbuf->data, rbuf->size, &m)) continue;
    if (m.type == QMI_INDICATION) { if (c->on_ind) c->on_ind(c->ind_ctx, c->service, &m); continue; }
    if (m.type == QMI_RESPONSE && m.txn == c->txn && m.msg == sent.msg) { *resp = m; return 0; }
  }
}

int qmi_call_ok(qmi_client *c, qmi_buf *req, qmi_buf *rbuf, qmi_msg *resp, int timeout_ms, uint16_t *qmi_err)
{
  uint16_t result = 0, error = 0;
  int rc = qmi_call(c, req, rbuf, resp, timeout_ms);
  if (qmi_err) *qmi_err = 0;
  if (rc) return rc;
  if (!qmi_result(resp, &result, &error)) return -EPROTO;
  if (result) { if (qmi_err) *qmi_err = error; return -EREMOTEIO; }
  return 0;
}

int qmi_client_pump(qmi_client *c, int timeout_ms)
{
  uint32_t node, port;
  int rc = c->t->recv(c->t, c->rx, sizeof c->rx, &node, &port, timeout_ms);
  if (rc == -ETIMEDOUT) return 0;
  if (rc < 0) return rc;
  qmi_msg m;
  if (node != c->server.node || port != c->server.port || !qmi_parse(c->rx, (size_t)rc, &m) || m.type != QMI_INDICATION) return 2;
  if (c->on_ind) c->on_ind(c->ind_ctx, c->service, &m);
  return 1;
}
