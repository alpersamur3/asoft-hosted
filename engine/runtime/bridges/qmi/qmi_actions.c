// SPDX-License-Identifier: MIT
// The action half of the QMI messages (qmi.h): SMS send and receive, voice calls, data calls. These change the modem's
// state: nothing here is on qmi_is_readonly, and qmictl refuses them while system_server runs. Tested only against the
// fake endpoint (tests/test_qmi.c); message ids and TLVs are from libqmi's JSON (qmi/README.md).
#include "qmi.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

static int act(qmi_client *c, qmi_buf *req, qmi_buf *rb, qmi_msg *m, uint16_t *qmi_err)
{
  qmi_msg_end(req);
  if (req->overflow) return -E2BIG;
  return qmi_call_ok(c, req, rb, m, 10000, qmi_err);
}

#define TLV(rd, m, id) qmi_rd rd; { size_t n_; const uint8_t *p_ = qmi_find(m, id, &n_); qmi_rd_init(&rd, p_, n_); }

// ---- WMS ----
int qmi_wms_raw_send(qmi_client *c, const uint8_t *pdu, size_t length, qmi_wms_sent *out, uint16_t *qmi_err)
{
  qmi_buf req, rb;
  qmi_msg m;
  uint8_t tlv[3 + 256];
  memset(out, 0, sizeof *out);
  if (length > 256) return -EMSGSIZE;
  tlv[0] = 6;                                          // GSM/WCDMA point to point
  tlv[1] = (uint8_t)length;
  tlv[2] = (uint8_t)(length >> 8);
  memcpy(tlv + 3, pdu, length);
  qmi_msg_begin(&req, QMI_REQUEST, 0, 0x20);
  qmi_tlv(&req, 0x01, tlv, 3 + length);
  int rc = act(c, &req, &rb, &m, qmi_err);
  if (rc == -EREMOTEIO) {                              // the network's refusal: RP and TP causes
    TLV(r, &m, 0x12);
    out->rp_cause = qmi_rd_u16(&r); out->tp_cause = qmi_rd_u8(&r);
    out->have_cause = !r.bad;
  }
  if (rc) return rc;
  TLV(r, &m, 0x01);
  out->message_id = qmi_rd_u16(&r);
  return r.bad ? -EPROTO : 0;
}

int qmi_wms_set_routes(qmi_client *c, const qmi_wms_route *routes, unsigned n, uint16_t *qmi_err)
{
  qmi_buf req, rb;
  qmi_msg m;
  uint8_t tlv[2 + 4 * 16];
  if (n > 16) return -EINVAL;
  tlv[0] = (uint8_t)n;
  tlv[1] = 0;
  for (unsigned i = 0; i < n; i++) { tlv[2 + 4 * i] = routes[i].type; tlv[3 + 4 * i] = routes[i].cls; tlv[4 + 4 * i] = routes[i].storage; tlv[5 + 4 * i] = routes[i].action; }
  qmi_msg_begin(&req, QMI_REQUEST, 0, 0x32);
  qmi_tlv(&req, 0x01, tlv, 2 + 4 * n);
  return act(c, &req, &rb, &m, qmi_err);
}

int qmi_wms_send_ack(qmi_client *c, uint32_t transaction, bool success, uint16_t *qmi_err)
{
  qmi_buf req, rb;
  qmi_msg m;
  uint8_t tlv[6] = { (uint8_t)transaction, (uint8_t)(transaction >> 8), (uint8_t)(transaction >> 16), (uint8_t)(transaction >> 24), 1 /* 3GPP */, success ? 1 : 0 };
  qmi_msg_begin(&req, QMI_REQUEST, 0, 0x37);
  qmi_tlv(&req, 0x01, tlv, 6);
  return act(c, &req, &rb, &m, qmi_err);
}

int qmi_wms_decode_event(const qmi_msg *m, qmi_wms_event *e)
{
  memset(e, 0, sizeof *e);
  if (m->type != QMI_INDICATION || m->msg != 0x0001) return -EINVAL;
  size_t n;
  if (qmi_find(m, 0x10, &n)) {
    TLV(r, m, 0x10);
    e->stored = true; e->storage = qmi_rd_u8(&r); e->index = qmi_rd_u32(&r);
    if (r.bad) return -EPROTO;
  }
  if (qmi_find(m, 0x11, &n)) {
    TLV(r, m, 0x11);
    e->transfer = true;
    e->ack_indicator = qmi_rd_u8(&r); e->transaction = qmi_rd_u32(&r); e->format = qmi_rd_u8(&r);
    unsigned len = qmi_rd_u16(&r);
    const uint8_t *raw = qmi_rd_bytes(&r, len);
    if (r.bad) return -EPROTO;
    e->raw_length = len > sizeof e->raw ? sizeof e->raw : len;
    memcpy(e->raw, raw, e->raw_length);
  }
  if (qmi_find(m, 0x12, &n)) { TLV(r, m, 0x12); e->mode = qmi_rd_u8(&r); }
  return 0;
}

// ---- Voice ----
int qmi_voice_dial(qmi_client *c, const char *number, int *call_id, uint16_t *qmi_err)
{
  qmi_buf req, rb;
  qmi_msg m;
  qmi_msg_begin(&req, QMI_REQUEST, 0, 0x20);
  qmi_tlv(&req, 0x01, number, strlen(number));
  int rc = act(c, &req, &rb, &m, qmi_err);
  if (rc) return rc;
  TLV(r, &m, 0x10);
  *call_id = qmi_rd_u8(&r);
  return r.bad ? -EPROTO : 0;
}

static int voice_call_id(qmi_client *c, uint16_t msg, int call_id, uint16_t *qmi_err)
{
  qmi_buf req, rb;
  qmi_msg m;
  qmi_msg_begin(&req, QMI_REQUEST, 0, msg);
  qmi_tlv_u8(&req, 0x01, (uint8_t)call_id);
  return act(c, &req, &rb, &m, qmi_err);
}
int qmi_voice_end(qmi_client *c, int call_id, uint16_t *qmi_err) { return voice_call_id(c, 0x21, call_id, qmi_err); }
int qmi_voice_answer(qmi_client *c, int call_id, uint16_t *qmi_err) { return voice_call_id(c, 0x22, call_id, qmi_err); }

int qmi_voice_dtmf(qmi_client *c, int call_id, char digit, bool start, uint16_t *qmi_err)
{
  qmi_buf req, rb;
  qmi_msg m;
  qmi_msg_begin(&req, QMI_REQUEST, 0, start ? 0x29 : 0x2a);
  uint8_t tlv[2] = { (uint8_t)call_id, (uint8_t)digit };
  qmi_tlv(&req, 0x01, tlv, start ? 2 : 1);
  return act(c, &req, &rb, &m, qmi_err);
}

// The call list of an All Call Status indication (0x2e: TLVs 0x01 and 0x10) or Get All Call Info (TLVs 0x10 and 0x11).
int qmi_voice_decode_calls(const qmi_msg *m, qmi_voice_calls *out)
{
  memset(out, 0, sizeof *out);
  bool ind = m->type == QMI_INDICATION;
  if (ind && m->msg != 0x2e) return -EINVAL;
  uint8_t info = ind ? 0x01 : 0x10, nums = ind ? 0x10 : 0x11;
  size_t sz;
  if (qmi_find(m, info, &sz)) {
    TLV(r, m, info);
    unsigned n = qmi_rd_u8(&r);
    for (unsigned i = 0; i < n && !r.bad; i++) {
      int id = qmi_rd_u8(&r), st = qmi_rd_u8(&r), ty = qmi_rd_u8(&r), di = qmi_rd_u8(&r), mo = qmi_rd_u8(&r), mp = qmi_rd_u8(&r);
      (void)qmi_rd_u8(&r);                                                // ALS
      if (r.bad || out->n >= 8) break;
      int j = out->n++;
      out->c[j].id = id; out->c[j].state = st; out->c[j].type = ty; out->c[j].direction = di; out->c[j].mode = mo; out->c[j].multiparty = mp != 0;
    }
    if (r.bad) return -EPROTO;
  }
  if (qmi_find(m, nums, &sz)) {
    TLV(r, m, nums);
    unsigned n = qmi_rd_u8(&r);
    for (unsigned i = 0; i < n && !r.bad; i++) {
      int id = qmi_rd_u8(&r);
      (void)qmi_rd_u8(&r);                                                // presentation
      unsigned len = qmi_rd_u8(&r);
      const uint8_t *num = qmi_rd_bytes(&r, len);
      if (r.bad) break;
      for (int j = 0; j < out->n; j++) if (out->c[j].id == id)
        for (unsigned x = 0; num && x < len && x + 1 < sizeof out->c[j].number; x++) out->c[j].number[x] = num[x] >= 0x20 && num[x] < 0x7f ? (char)num[x] : '?';
    }
  }
  return 0;
}

// ---- WDS ----
int qmi_wds_start_network(qmi_client *c, int profile_index, const char *apn, int ip_family, qmi_wds_started *out, uint16_t *qmi_err)
{
  qmi_buf req, rb;
  qmi_msg m;
  memset(out, 0, sizeof *out);
  qmi_msg_begin(&req, QMI_REQUEST, 0, 0x20);
  if (apn && *apn) qmi_tlv(&req, 0x14, apn, strlen(apn));
  if (ip_family) qmi_tlv_u8(&req, 0x19, (uint8_t)ip_family);
  if (profile_index > 0) qmi_tlv_u8(&req, 0x31, (uint8_t)profile_index);
  int rc = act(c, &req, &rb, &m, qmi_err);
  if (rc == -EREMOTEIO) {
    TLV(r, &m, 0x10);
    out->end_reason = qmi_rd_u16(&r);
    TLV(v, &m, 0x11);
    out->verbose_type = qmi_rd_u16(&v); out->verbose_reason = (int16_t)qmi_rd_u16(&v);
    out->have_reason = !r.bad;
  }
  if (rc) return rc;
  TLV(r, &m, 0x01);
  out->handle = qmi_rd_u32(&r);
  return r.bad ? -EPROTO : 0;
}

int qmi_wds_stop_network(qmi_client *c, uint32_t handle, uint16_t *qmi_err)
{
  qmi_buf req, rb;
  qmi_msg m;
  qmi_msg_begin(&req, QMI_REQUEST, 0, 0x21);
  qmi_tlv_u32(&req, 0x01, handle);
  return act(c, &req, &rb, &m, qmi_err);
}

int qmi_wds_decode_status_ind(const qmi_msg *m, qmi_wds_status_ind *s)
{
  memset(s, 0, sizeof *s);
  s->ip_family = -1;
  if (m->type != QMI_INDICATION || m->msg != 0x22) return -EINVAL;
  TLV(r, m, 0x01);
  s->status = qmi_rd_u8(&r); s->reconfiguration = qmi_rd_u8(&r) != 0;
  if (r.bad) return -EPROTO;
  size_t n;
  if (qmi_find(m, 0x10, &n)) { TLV(e, m, 0x10); s->end_reason = qmi_rd_u16(&e); }
  if (qmi_find(m, 0x12, &n)) { TLV(f, m, 0x12); s->ip_family = qmi_rd_u8(&f); }
  return 0;
}

// Bind Mux Data Port (0xa2): TLV 0x10 endpoint info {type, interface}, 0x11 mux id. Per client.
int qmi_wds_bind_mux_data_port(qmi_client *c, uint32_t ep_type, uint32_t iface, int mux_id, uint16_t *qmi_err)
{
  qmi_buf req, rb;
  qmi_msg m;
  uint8_t ep[8] = { (uint8_t)ep_type, (uint8_t)(ep_type >> 8), (uint8_t)(ep_type >> 16), (uint8_t)(ep_type >> 24),
                    (uint8_t)iface, (uint8_t)(iface >> 8), (uint8_t)(iface >> 16), (uint8_t)(iface >> 24) };
  qmi_msg_begin(&req, QMI_REQUEST, 0, 0xa2);
  qmi_tlv(&req, 0x10, ep, 8);
  qmi_tlv_u8(&req, 0x11, (uint8_t)mux_id);
  return act(c, &req, &rb, &m, qmi_err);
}

// Set IP Family (0x4d): TLV 0x01 4 or 6. Per client.
int qmi_wds_set_ip_family(qmi_client *c, int family, uint16_t *qmi_err)
{
  qmi_buf req, rb;
  qmi_msg m;
  qmi_msg_begin(&req, QMI_REQUEST, 0, 0x4d);
  qmi_tlv_u8(&req, 0x01, (uint8_t)family);
  return act(c, &req, &rb, &m, qmi_err);
}

int qmi_nas_set_mode(qmi_client *c, unsigned mask, bool permanent, uint16_t *qmi_err)
{
  qmi_buf req, rb;
  qmi_msg m;
  qmi_msg_begin(&req, QMI_REQUEST, 0, 0x33);
  qmi_tlv_u16(&req, 0x11, (uint16_t)mask);
  qmi_tlv_u8(&req, 0x17, permanent ? 1 : 0);
  return act(c, &req, &rb, &m, qmi_err);
}
