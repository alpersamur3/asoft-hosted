// SPDX-License-Identifier: MIT
// qmuxctl: the QMUX proxy (qmi/qmux_proxy.c) against the phone's real modem, without xnuhost or a guest. Run as root (su).
//   qmuxctl selftest [--sub N]   a tiny built-in QMUX control point talks to the proxy and does READ-ONLY things only:
//                                CTL Get Version Info; Get Client ID for DMS, NAS, UIM, WDS, WMS and Voice; DMS Get Operating Mode and
//                                Get Revision; NAS Get System Info and Get Signal Info; UIM Get Card Status; Release Client ID for each.
//                                Every frame in both directions is printed as one trace line (no TLV payloads). The clients are bound to
//                                the subscription with the ready USIM (--sub N forces one, 0 or 1) before the first request, per client
//                                only: what rild and One UI see does not change. Safe beside One UI (QMI is multi-client).
// Ends with "ok" or "failed".
#define _GNU_SOURCE
#include "../qmi/qmux_proxy.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct { uint8_t svc, cid, ctl; uint8_t sdu[QMI_BUF + 16]; size_t n; } rframe;
static rframe q[64];
static unsigned qhead, qtail;
static pthread_mutex_t qm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t qc = PTHREAD_COND_INITIALIZER;

static void to_guest(void *ctx, const uint8_t *f, size_t n)
{
  (void)ctx;
  if (n < 6 || n - 6 > QMI_BUF) return;
  pthread_mutex_lock(&qm);
  if (qtail - qhead < 64) {
    rframe *r = &q[qtail++ % 64];
    r->ctl = f[3]; r->svc = f[4]; r->cid = f[5]; r->n = n - 6;
    memcpy(r->sdu, f + 6, n - 6);
  }
  pthread_cond_signal(&qc);
  pthread_mutex_unlock(&qm);
}

static bool pop(rframe *r, int ms)
{
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  ts.tv_sec += ms / 1000; ts.tv_nsec += (ms % 1000) * 1000000L;
  if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
  pthread_mutex_lock(&qm);
  while (qhead == qtail) if (pthread_cond_timedwait(&qc, &qm, &ts)) break;
  bool got = qhead != qtail;
  if (got) *r = q[qhead++ % 64];
  pthread_mutex_unlock(&qm);
  return got;
}

static size_t frame(uint8_t *f, uint8_t svc, uint8_t cid, const uint8_t *sdu, size_t n)
{
  size_t len = 5 + n;
  f[0] = 1; f[1] = (uint8_t)len; f[2] = (uint8_t)(len >> 8); f[3] = 0; f[4] = svc; f[5] = cid;
  memcpy(f + 6, sdu, n);
  return n + 6;
}

static uint8_t ctl_txn;
static uint16_t svc_txn = 0x100;

// A CTL request with one TLV 0x01 value (may be empty); the response in *r.
static bool ctl(qmux_proxy *p, uint16_t msg, const uint8_t *v, size_t vn, rframe *r, uint16_t *err)
{
  uint8_t sdu[32] = { 0, ++ctl_txn, (uint8_t)msg, (uint8_t)(msg >> 8), 0, 0 }, f[64];
  size_t n = 6;
  if (vn) { sdu[n++] = 0x01; sdu[n++] = (uint8_t)vn; sdu[n++] = 0; memcpy(sdu + n, v, vn); n += vn; sdu[4] = (uint8_t)(n - 6); }
  size_t fn = frame(f, 0, 0, sdu, n);
  qmux_proxy_from_guest(p, f, fn);
  for (;;) {
    if (!pop(r, 5000)) { *err = 0xffff; return false; }
    if (r->svc == 0 && r->sdu[0] == 1 && r->sdu[1] == ctl_txn) break;          // skip indications (Sync)
  }
  qmi_msg m = { .tlvs = r->sdu + 6, .length = (size_t)(r->sdu[4] | r->sdu[5] << 8) };
  uint16_t res = 1;
  *err = 0xfffe;
  if (!qmi_result(&m, &res, err)) return false;
  if (res) return false;
  *err = 0;
  return true;
}

static bool svc_call(qmux_proxy *p, uint8_t svc, uint8_t cid, uint16_t msg, rframe *r, uint16_t *err)
{
  uint16_t txn = svc_txn++;
  uint8_t sdu[7] = { 0, (uint8_t)txn, (uint8_t)(txn >> 8), (uint8_t)msg, (uint8_t)(msg >> 8), 0, 0 }, f[64];
  size_t fn = frame(f, svc, cid, sdu, 7);
  qmux_proxy_from_guest(p, f, fn);
  for (;;) {
    if (!pop(r, 8000)) { *err = 0xffff; return false; }
    qmi_msg m;
    if (r->svc == svc && r->cid == cid && qmi_parse(r->sdu, r->n, &m) && m.type == QMI_RESPONSE && m.txn == txn) {
      uint16_t res = 1;
      *err = 0xfffe;
      if (!qmi_result(&m, &res, err)) return false;
      if (res) return false;
      *err = 0;
      return true;
    }
  }
}

static int cmd_selftest(int sub)
{
  qmux_proxy_config cfg;
  qmux_proxy_config_default(&cfg);
  cfg.bind_subscription = sub >= 0 ? sub : QMUX_BIND_AUTO;
  cfg.name = "qmux1";
  cfg.log = stdout;
  qmux_proxy *p = qmux_proxy_create(&cfg, to_guest, NULL);
  if (!p) { printf("error: proxy: %s%s\n", strerror(errno), errno == EAFNOSUPPORT || errno == EACCES || errno == EPERM ? " (no QRTR, SELinux or not root?)" : ""); return 1; }
  int bad = 0;
  rframe r;
  uint16_t err;
  if (!ctl(p, 0x21, NULL, 0, &r, &err)) { printf("  Get Version Info failed (0x%04x)\n", err); bad++; }
  else { qmi_msg m = { .tlvs = r.sdu + 6, .length = (size_t)(r.sdu[4] | r.sdu[5] << 8) }; size_t n; const uint8_t *v = qmi_find(&m, 0x01, &n); printf("  version info: %u services\n", v ? v[0] : 0); }
  static const uint8_t services[] = { QMI_SVC_DMS, QMI_SVC_NAS, QMI_SVC_UIM, QMI_SVC_WDS, QMI_SVC_WMS, QMI_SVC_VOICE };
  uint8_t cid[sizeof services] = { 0 };
  for (unsigned i = 0; i < sizeof services; i++) {
    uint8_t s = services[i];
    if (!ctl(p, 0x22, &s, 1, &r, &err)) { printf("  Get Client ID %s failed (0x%04x %s)\n", qmi_service_name(s), err, qmi_error_name(err)); bad++; continue; }
    qmi_msg m = { .tlvs = r.sdu + 6, .length = (size_t)(r.sdu[4] | r.sdu[5] << 8) };
    size_t n;
    const uint8_t *v = qmi_find(&m, 0x01, &n);
    if (v && n == 2) cid[i] = v[1];
  }
  // The read-only requests (qmi_is_readonly names the same ones).
  static const struct { unsigned idx; uint16_t msg; const char *what; } reads[] = {
    { 0, 0x2d, "DMS Get Operating Mode" }, { 0, 0x23, "DMS Get Revision" }, { 1, 0x4d, "NAS Get System Info" }, { 1, 0x4f, "NAS Get Signal Info" }, { 2, 0x2f, "UIM Get Card Status" },
  };
  for (unsigned i = 0; i < sizeof reads / sizeof *reads; i++) {
    uint8_t s = services[reads[i].idx];
    if (!cid[reads[i].idx] || !qmi_is_readonly(s, reads[i].msg)) { bad++; continue; }
    if (!svc_call(p, s, cid[reads[i].idx], reads[i].msg, &r, &err)) { printf("  %s: failed (0x%04x %s)\n", reads[i].what, err, err == 0xffff ? "no answer" : qmi_error_name(err)); bad++; continue; }
    qmi_msg m;
    qmi_parse(r.sdu, r.n, &m);
    size_t n;
    const uint8_t *v = qmi_find(&m, 0x01, &n);
    if (reads[i].msg == 0x2d && v && n == 1) printf("  operating mode: %u\n", v[0]);
    if (reads[i].msg == 0x23 && v) { qmi_rd rd; char text[64]; qmi_rd_init(&rd, v, n); qmi_rd_string(&rd, text, sizeof text); printf("  revision: %s\n", text); }
  }
  for (unsigned i = 0; i < sizeof services; i++) {
    if (!cid[i]) continue;
    uint8_t v[2] = { services[i], cid[i] };
    if (!ctl(p, 0x23, v, 2, &r, &err)) { printf("  Release Client ID %s failed (0x%04x)\n", qmi_service_name(services[i]), err); bad++; }
  }
  qmux_proxy_destroy(p);
  return bad ? 1 : 0;
}

int main(int argc, char **argv)
{
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc >= 2 && !strcmp(argv[1], "selftest")) {
    int sub = -1;
    if (argc >= 4 && !strcmp(argv[2], "--sub")) sub = atoi(argv[3]) ? 1 : 0;
    int rc = cmd_selftest(sub);
    printf("%s\n", rc ? "failed" : "ok");
    return rc;
  }
  printf("usage: qmuxctl selftest [--sub N]\n");
  return 2;
}
