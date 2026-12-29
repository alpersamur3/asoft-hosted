// SPDX-License-Identifier: MIT
// Typed GET messages of the QMI services (qmi.h). Message ids and TLV layouts: libqmi's data/qmi-service-*.json
// (see README.md). Every decoder reads what the JSON lists and skips the rest by the TLV's own length.
#include "qmi.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

const char *qmi_service_name(unsigned s)
{
  switch (s) {
  case 1: return "WDS"; case 2: return "DMS"; case 3: return "NAS"; case 4: return "QOS"; case 5: return "WMS"; case 8: return "AT";
  case 9: return "VOICE"; case 10: return "CAT"; case 11: return "UIM"; case 12: return "PBM"; case 25: return "SAP"; case 26: return "WDA";
  case 36: return "PDC"; case 42: return "DSD"; case 47: return "DPM"; case 48: return "DFS"; default: return "?";
  }
}

// ---- the read-only allow-list ----
static bool in_list(const uint16_t *l, unsigned n, uint16_t m) { for (unsigned i = 0; i < n; i++) if (l[i] == m) return true; return false; }
#define IN(list) in_list(list, sizeof list / sizeof *list, msg)

bool qmi_is_readonly(unsigned service, uint16_t msg)
{
  // 0x001e Get Supported Messages is in every service. The registrations (NAS 0x03, WMS 0x01 and 0x47, UIM 0x2e, Voice
  // 0x03, WDS 0x03) and the binds (WDS 0xa2, 0xaf) are per client: they change what this client is sent, not the modem.
  static const uint16_t dms[] = { 0x1e, 0x20, 0x23, 0x24, 0x25, 0x2d, 0x3c, 0x43, 0x59 };
  static const uint16_t pbm[] = { 0x1e, 0x1a };
  static const uint16_t nas[] = { 0x1e, 0x03, 0x20, 0x24, 0x25, 0x26, 0x2b, 0x31, 0x34, 0x39, 0x43, 0x44, 0x4d, 0x4f, 0x5a, 0x7d, 0x89, 0xac, 0xe8, 0x45 };
  static const uint16_t uim[] = { 0x1e, 0x20, 0x21, 0x24, 0x2e, 0x2f, 0x3a, 0x47 };
  static const uint16_t wds[] = { 0x1e, 0x03, 0x22, 0x23, 0x24, 0x2a, 0x2b, 0x2c, 0x2d, 0x30, 0x34, 0x37, 0x44, 0x49, 0x6c, 0x85, 0x92, 0x94, 0xa2, 0xaf, 0xb0, 0x4d };
  static const uint16_t wms[] = { 0x1e, 0x01, 0x22, 0x30, 0x31, 0x33, 0x34, 0x3e, 0x47, 0x4a, 0x4c };
  static const uint16_t voice[] = { 0x1e, 0x03, 0x2f, 0x34, 0x41, 0x44 };
  switch (service) {
  case QMI_SVC_DMS: return IN(dms);
  case QMI_SVC_NAS: return IN(nas);
  case QMI_SVC_UIM: return IN(uim);
  case QMI_SVC_WDS: return IN(wds);
  case QMI_SVC_WMS: return IN(wms);
  case QMI_SVC_VOICE: return IN(voice);
  case QMI_SVC_PBM: return IN(pbm);
  default: return false;
  }
}

void qmi_mask(const char *in, char *out, size_t size)
{
  size_t n = strlen(in), keep = n > 4 ? 4 : 0, o = 0;
  for (size_t i = 0; i < n - keep && o + 1 < size; i++) out[o++] = '*';
  for (size_t i = n - keep; i < n && o + 1 < size; i++) out[o++] = in[i];
  if (size) out[o] = 0;
}

// ---- plumbing ----
// A request with no TLVs, or with one u32 / u8 TLV (id >= 0); the response parsed in m.
static int get(qmi_client *c, uint16_t msg, int tlv_id, int tlv_bytes, uint32_t tlv_value, qmi_buf *rbuf, qmi_msg *m, uint16_t *qmi_err)
{
  qmi_buf req;
  qmi_msg_begin(&req, QMI_REQUEST, 0, msg);
  if (tlv_id >= 0 && tlv_bytes == 1) qmi_tlv_u8(&req, (uint8_t)tlv_id, (uint8_t)tlv_value);
  else if (tlv_id >= 0 && tlv_bytes == 4) qmi_tlv_u32(&req, (uint8_t)tlv_id, tlv_value);
  qmi_msg_end(&req);
  return qmi_call_ok(c, &req, rbuf, m, 5000, qmi_err);
}
#define SIMPLE(msg, rbuf, m) get(c, msg, -1, 0, 0, rbuf, m, qmi_err)
#define TLV(rd, m, id) qmi_rd rd; { size_t n_; const uint8_t *p_ = qmi_find(m, id, &n_); qmi_rd_init(&rd, p_, n_); }
static bool has(const qmi_msg *m, uint8_t id) { return qmi_find(m, id, NULL) != NULL; }
static int ok(const qmi_rd *r) { return r->bad ? -EPROTO : 0; }

// ---- DMS ----
int qmi_dms_get_operating_mode(qmi_client *c, qmi_dms_mode *out, uint16_t *qmi_err)
{
  qmi_buf rb; qmi_msg m;
  int rc = SIMPLE(0x2d, &rb, &m);
  if (rc) return rc;
  TLV(r, &m, 0x01);
  out->mode = qmi_rd_u8(&r);
  return ok(&r);
}

int qmi_dms_get_revision(qmi_client *c, char *out, size_t size, uint16_t *qmi_err) { return qmi_dms_get_string(c, 0x23, out, size, qmi_err); }

int qmi_dms_get_string(qmi_client *c, uint16_t msg, char *out, size_t size, uint16_t *qmi_err)
{
  qmi_buf rb; qmi_msg m;
  if (size) out[0] = 0;
  int rc = SIMPLE(msg, &rb, &m);
  if (rc) return rc;
  TLV(r, &m, 0x01);
  qmi_rd_string(&r, out, size);
  return ok(&r);
}

int qmi_dms_get_ids(qmi_client *c, qmi_dms_ids *out, uint16_t *qmi_err)
{
  qmi_buf rb; qmi_msg m;
  memset(out, 0, sizeof *out);
  int rc = SIMPLE(0x25, &rb, &m);
  if (rc) return rc;
  { TLV(r, &m, 0x10); qmi_rd_string(&r, out->esn, sizeof out->esn); }
  { TLV(r, &m, 0x11); qmi_rd_string(&r, out->imei, sizeof out->imei); }
  { TLV(r, &m, 0x12); qmi_rd_string(&r, out->meid, sizeof out->meid); }
  { TLV(r, &m, 0x13); qmi_rd_string(&r, out->imeisv, sizeof out->imeisv); }
  return 0;
}

// ---- NAS ----
int qmi_nas_get_serving_system(qmi_client *c, qmi_nas_serving *out, uint16_t *qmi_err)
{
  qmi_buf rb; qmi_msg m;
  memset(out, 0, sizeof *out);
  out->roaming = out->lac = out->tac = -1;
  out->cid = -1;
  int rc = SIMPLE(0x24, &rb, &m);
  if (rc) return rc;
  { TLV(r, &m, 0x01);
    out->reg_state = qmi_rd_u8(&r); out->cs_attach = qmi_rd_u8(&r); out->ps_attach = qmi_rd_u8(&r); out->selected_network = qmi_rd_u8(&r);
    unsigned n = qmi_rd_u8(&r);
    for (unsigned i = 0; i < n && !r.bad; i++) { int v = qmi_rd_u8(&r); if (out->nifaces < 8) out->ifaces[out->nifaces++] = v; }
    if (r.bad) return -EPROTO; }
  if (has(&m, 0x12)) { TLV(r, &m, 0x12); out->have_plmn = true; out->mcc = qmi_rd_u16(&r); out->mnc = qmi_rd_u16(&r); qmi_rd_string(&r, out->plmn_name, sizeof out->plmn_name); if (r.bad) return -EPROTO; }
  if (has(&m, 0x10)) { TLV(r, &m, 0x10); out->roaming = qmi_rd_u8(&r); }
  if (has(&m, 0x1c)) { TLV(r, &m, 0x1c); out->lac = qmi_rd_u16(&r); }
  if (has(&m, 0x1d)) { TLV(r, &m, 0x1d); out->cid = qmi_rd_u32(&r); }
  if (has(&m, 0x24)) { TLV(r, &m, 0x24); out->tac = qmi_rd_u16(&r); }
  return 0;
}

int qmi_nas_get_system_info(qmi_client *c, qmi_nas_sysinfo *out, uint16_t *qmi_err)
{
  qmi_buf rb; qmi_msg m;
  memset(out, 0, sizeof *out);
  out->lte_voice = out->ims_voice = -1;
  int rc = SIMPLE(0x4d, &rb, &m);
  if (rc) return rc;
  struct { uint8_t id; qmi_nas_rat *rat; } rats[] = { { 0x12, &out->gsm }, { 0x13, &out->wcdma }, { 0x14, &out->lte }, { 0x4a, &out->nr5g } };
  for (unsigned i = 0; i < 4; i++) if (has(&m, rats[i].id)) { TLV(r, &m, rats[i].id); rats[i].rat->have = true; rats[i].rat->status = qmi_rd_u8(&r); if (r.bad) return -EPROTO; }
  if (has(&m, 0x21)) { TLV(r, &m, 0x21); out->lte_voice = qmi_rd_u8(&r); }
  if (has(&m, 0x29)) { TLV(r, &m, 0x29); out->ims_voice = qmi_rd_u8(&r); }
  return 0;
}

static int16_t s16(uint16_t v) { return (int16_t)v; }
int qmi_nas_get_signal_info(qmi_client *c, qmi_nas_signal *out, uint16_t *qmi_err)
{
  qmi_buf rb; qmi_msg m;
  memset(out, 0, sizeof *out);
  int rc = SIMPLE(0x4f, &rb, &m);
  if (rc) return rc;
  if (has(&m, 0x12)) { TLV(r, &m, 0x12); out->have_gsm = true; out->gsm_rssi = (int8_t)qmi_rd_u8(&r); if (r.bad) return -EPROTO; }
  if (has(&m, 0x13)) { TLV(r, &m, 0x13); out->have_wcdma = true; out->wcdma_rssi = (int8_t)qmi_rd_u8(&r); out->wcdma_ecio = s16(qmi_rd_u16(&r)); if (r.bad) return -EPROTO; }
  if (has(&m, 0x14)) {
    TLV(r, &m, 0x14);
    out->have_lte = true;
    out->lte_rssi = (int8_t)qmi_rd_u8(&r); out->lte_rsrq = (int8_t)qmi_rd_u8(&r); out->lte_rsrp = s16(qmi_rd_u16(&r)); out->lte_snr = s16(qmi_rd_u16(&r));
    if (r.bad) return -EPROTO;
  }
  if (has(&m, 0x17)) { TLV(r, &m, 0x17); out->have_nr = true; out->nr_rsrp = s16(qmi_rd_u16(&r)); out->nr_snr = s16(qmi_rd_u16(&r)); if (r.bad) return -EPROTO; }
  if (has(&m, 0x18)) { TLV(r, &m, 0x18); out->have_nr_rsrq = true; out->nr_rsrq = s16(qmi_rd_u16(&r)); }
  return 0;
}

// A PLMN name record's name: GSM 7-bit packed (encoding 0) or UCS-2 little-endian (1), as printable ASCII.
static void plmn_name(qmi_rd *r, unsigned enc, unsigned spare_bits, char *out, size_t size)
{
  unsigned n = qmi_rd_u8(r);
  const uint8_t *p = qmi_rd_bytes(r, n);
  size_t o = 0;
  if (size) out[0] = 0;
  if (!p) return;
  if (enc == 1) {
    for (unsigned i = 0; i + 1 < n && o + 1 < size; i += 2) out[o++] = p[i] >= 0x20 && p[i] < 0x7f && !p[i + 1] ? (char)p[i] : '?';
  } else {
    unsigned septets = (n * 8u - (spare_bits & 7u)) / 7u;
    for (unsigned i = 0; i < septets && o + 1 < size; i++) {
      unsigned bit = i * 7, byte = bit / 8, shift = bit % 8;
      unsigned v = (unsigned)(p[byte] >> shift) | (byte + 1 < n ? (unsigned)p[byte + 1] << (8 - shift) : 0u);
      v &= 0x7f;
      out[o++] = v >= 0x20 && v < 0x7f ? (char)v : '?';
    }
  }
  if (size) out[o] = 0;
}

int qmi_nas_get_operator_name(qmi_client *c, qmi_nas_operator *out, uint16_t *qmi_err)
{
  qmi_buf rb; qmi_msg m;
  memset(out, 0, sizeof *out);
  int rc = SIMPLE(0x39, &rb, &m);
  if (rc) return rc;
  if (has(&m, 0x10)) { TLV(r, &m, 0x10); (void)qmi_rd_u8(&r); qmi_rd_string(&r, out->provider, sizeof out->provider); }
  if (has(&m, 0x12)) {
    TLV(r, &m, 0x12);
    unsigned count = qmi_rd_u8(&r);
    for (unsigned i = 0; i < count && !r.bad; i++) {
      unsigned enc = qmi_rd_u8(&r);
      (void)qmi_rd_u8(&r);
      unsigned long_spare = qmi_rd_u8(&r), short_spare = qmi_rd_u8(&r);
      char lname[64], sname[64];
      plmn_name(&r, enc, long_spare, lname, sizeof lname);
      plmn_name(&r, enc, short_spare, sname, sizeof sname);
      if (i == 0) { snprintf(out->name_long, sizeof out->name_long, "%s", lname); snprintf(out->name_short, sizeof out->name_short, "%s", sname); }
    }
  }
  if (has(&m, 0x13)) { TLV(r, &m, 0x13); qmi_rd_string(&r, out->plmn_string, sizeof out->plmn_string); }
  return 0;
}

int qmi_nas_get_home_network(qmi_client *c, qmi_nas_home *out, uint16_t *qmi_err)
{
  qmi_buf rb; qmi_msg m;
  memset(out, 0, sizeof *out);
  int rc = SIMPLE(0x25, &rb, &m);
  if (rc) return rc;
  TLV(r, &m, 0x01);
  out->mcc = qmi_rd_u16(&r); out->mnc = qmi_rd_u16(&r);
  qmi_rd_string(&r, out->name, sizeof out->name);
  return ok(&r);
}

// ---- UIM ----
int qmi_uim_get_card_status(qmi_client *c, qmi_uim_status *out, uint16_t *qmi_err)
{
  qmi_buf rb; qmi_msg m;
  memset(out, 0, sizeof *out);
  int rc = SIMPLE(0x2f, &rb, &m);
  if (rc) return rc;
  TLV(r, &m, 0x10);
  uint16_t idx[4];
  for (int i = 0; i < 4; i++) idx[i] = qmi_rd_u16(&r);
  out->gw_primary_card = idx[0] >> 8; out->gw_primary_app = idx[0] & 0xff;         // the index word: slot in the high byte, application in the low
  out->gw_secondary_card = idx[2] >> 8; out->gw_secondary_app = idx[2] & 0xff;
  unsigned cards = qmi_rd_u8(&r);
  for (unsigned i = 0; i < cards && !r.bad; i++) {
    qmi_uim_card k;
    memset(&k, 0, sizeof k);
    k.card_state = qmi_rd_u8(&r); k.pin_state = qmi_rd_u8(&r); (void)qmi_rd_u8(&r); (void)qmi_rd_u8(&r); k.error = qmi_rd_u8(&r);
    unsigned apps = qmi_rd_u8(&r);
    for (unsigned a = 0; a < apps && !r.bad; a++) {
      int type = qmi_rd_u8(&r), state = qmi_rd_u8(&r);
      for (int s = 0; s < 4; s++) (void)qmi_rd_u8(&r);                              // personalization state, feature, retries, unblock retries
      unsigned aidn = qmi_rd_u8(&r);
      const uint8_t *aid = qmi_rd_bytes(&r, aidn);
      (void)qmi_rd_u8(&r);                                                          // UPIN replaces PIN1
      int p1 = qmi_rd_u8(&r), p1r = qmi_rd_u8(&r), pk1 = qmi_rd_u8(&r);
      for (int s = 0; s < 3; s++) (void)qmi_rd_u8(&r);                              // PIN2 state, retries, PUK2 retries
      if (r.bad) break;
      if (k.napps < 4) {
        int j = k.napps++;
        k.apps[j].type = type; k.apps[j].state = state; k.apps[j].pin1_state = p1; k.apps[j].pin1_retries = p1r; k.apps[j].puk1_retries = pk1;
        for (unsigned x = 0; aid && x < aidn && x < 16; x++) snprintf(k.apps[j].aid + 2 * x, 3, "%02x", aid[x]);
      }
    }
    if (r.bad) break;
    if (out->ncards < 4) out->cards[out->ncards++] = k;
  }
  return ok(&r);
}

int qmi_uim_get_slot_status(qmi_client *c, qmi_uim_slots *out, uint16_t *qmi_err)
{
  qmi_buf rb; qmi_msg m;
  memset(out, 0, sizeof *out);
  int rc = SIMPLE(0x47, &rb, &m);
  if (rc) return rc;
  TLV(r, &m, 0x10);
  unsigned n = qmi_rd_u8(&r);
  for (unsigned i = 0; i < n && !r.bad; i++) {
    int card = (int)qmi_rd_u32(&r), slot = (int)qmi_rd_u32(&r), logical = qmi_rd_u8(&r);
    unsigned len = qmi_rd_u8(&r);
    const uint8_t *id = qmi_rd_bytes(&r, len);
    if (r.bad) break;
    if (out->nslots < 4) {
      int j = out->nslots++;
      out->slots[j].card_state = card; out->slots[j].slot_state = slot; out->slots[j].logical = logical;
      size_t o = 0;
      for (unsigned x = 0; id && x < len && o + 3 < sizeof out->slots[j].iccid; x++)      // BCD, low nibble first; F pads
        for (int h = 0; h < 2; h++) { unsigned d = h ? id[x] >> 4 : id[x] & 15; if (d < 10 && o + 1 < sizeof out->slots[j].iccid) out->slots[j].iccid[o++] = (char)('0' + d); }
      out->slots[j].iccid[o] = 0;
    }
  }
  return ok(&r);
}

// ---- WDS ----
int qmi_wds_get_packet_status(qmi_client *c, int *status, uint16_t *qmi_err)
{
  qmi_buf rb; qmi_msg m;
  int rc = SIMPLE(0x22, &rb, &m);
  if (rc) return rc;
  TLV(r, &m, 0x01);
  *status = qmi_rd_u8(&r);
  return ok(&r);
}

// The u32 of an IPv4 address in a QMI TLV is the address in host order: 10.117.84.243 is 0x0a7554f3.
static void ip4(uint32_t v, char *out, size_t size) { snprintf(out, size, "%u.%u.%u.%u", v >> 24, v >> 16 & 255, v >> 8 & 255, v & 255); }

int qmi_wds_get_current_settings(qmi_client *c, qmi_wds_settings *out, uint16_t *qmi_err)
{
  qmi_buf rb; qmi_msg m;
  memset(out, 0, sizeof *out);
  out->pdp_type = -1;
  int rc = get(c, 0x2d, 0x10, 4, 0x0001ffffu, &rb, &m, qmi_err);          // every setting this protocol version knows
  if (rc) return rc;
  if (has(&m, 0x10)) { TLV(r, &m, 0x10); qmi_rd_string(&r, out->profile, sizeof out->profile); }
  if (has(&m, 0x11)) { TLV(r, &m, 0x11); out->pdp_type = qmi_rd_u8(&r); }
  if (has(&m, 0x14)) { TLV(r, &m, 0x14); qmi_rd_string(&r, out->apn, sizeof out->apn); }
  if (has(&m, 0x15)) { TLV(r, &m, 0x15); ip4(qmi_rd_u32(&r), out->dns1, sizeof out->dns1); }
  if (has(&m, 0x16)) { TLV(r, &m, 0x16); ip4(qmi_rd_u32(&r), out->dns2, sizeof out->dns2); }
  if (has(&m, 0x1e)) { TLV(r, &m, 0x1e); out->have_ipv4 = true; ip4(qmi_rd_u32(&r), out->ipv4, sizeof out->ipv4); }
  if (has(&m, 0x20)) { TLV(r, &m, 0x20); ip4(qmi_rd_u32(&r), out->gateway, sizeof out->gateway); }
  if (has(&m, 0x21)) { TLV(r, &m, 0x21); ip4(qmi_rd_u32(&r), out->mask, sizeof out->mask); }
  if (has(&m, 0x29)) { TLV(r, &m, 0x29); out->mtu = qmi_rd_u32(&r); }
  return 0;
}

int qmi_wds_get_profile_list(qmi_client *c, qmi_wds_profiles *out, uint16_t *qmi_err)
{
  qmi_buf rb; qmi_msg m;
  memset(out, 0, sizeof *out);
  int rc = SIMPLE(0x2a, &rb, &m);
  if (rc) return rc;
  TLV(r, &m, 0x01);
  unsigned n = qmi_rd_u8(&r);
  for (unsigned i = 0; i < n && !r.bad; i++) {
    int type = qmi_rd_u8(&r), index = qmi_rd_u8(&r);
    unsigned len = qmi_rd_u8(&r);
    const uint8_t *name = qmi_rd_bytes(&r, len);
    if (r.bad || out->n >= 16) break;
    int j = out->n++;
    out->p[j].type = type; out->p[j].index = index;
    for (unsigned x = 0; name && x < len && x + 1 < sizeof out->p[j].name; x++) out->p[j].name[x] = name[x] >= 0x20 && name[x] < 0x7f ? (char)name[x] : '?';
  }
  return ok(&r);
}

int qmi_wds_bind_subscription(qmi_client *c, int subscription, uint16_t *qmi_err)
{
  qmi_buf rb; qmi_msg m;
  return get(c, 0xaf, 0x01, 4, (uint32_t)subscription, &rb, &m, qmi_err);
}

// Bind Subscription: ids found on the modem (NAS 0x45, Voice 0x44, WMS 0x4c, PBM 0x1a, DMS 0x59: TLV 0x01 one byte),
// WDS 0xaf from libqmi (TLV 0x01 four bytes). They bind this client only.
int qmi_bind_subscription(qmi_client *c, int subscription, uint16_t *qmi_err)
{
  qmi_buf rb; qmi_msg m;
  switch (qmi_client_service(c)) {
  case QMI_SVC_WDS: return get(c, 0xaf, 0x01, 4, (uint32_t)subscription, &rb, &m, qmi_err);
  case QMI_SVC_NAS: return get(c, 0x45, 0x01, 1, (uint32_t)subscription, &rb, &m, qmi_err);
  case QMI_SVC_VOICE: return get(c, 0x44, 0x01, 1, (uint32_t)subscription, &rb, &m, qmi_err);
  case QMI_SVC_WMS: return get(c, 0x4c, 0x01, 1, (uint32_t)subscription, &rb, &m, qmi_err);
  case QMI_SVC_PBM: return get(c, 0x1a, 0x01, 1, (uint32_t)subscription, &rb, &m, qmi_err);
  case QMI_SVC_DMS: return get(c, 0x59, 0x01, 1, (uint32_t)subscription, &rb, &m, qmi_err);
  default: return -ENOSYS;
  }
}

int qmi_uim_ready_subscription(const qmi_uim_status *s)
{
  int card[2] = { s->gw_primary_card, s->gw_secondary_card }, app[2] = { s->gw_primary_app, s->gw_secondary_app };
  for (int i = 0; i < 2; i++)
    if (card[i] >= 0 && card[i] < s->ncards && app[i] >= 0 && app[i] < s->cards[card[i]].napps && s->cards[card[i]].apps[app[i]].state == 7) return i;
  return -1;
}

// ---- WMS ----
int qmi_wms_get_smsc(qmi_client *c, char *out, size_t size, uint16_t *qmi_err)
{
  qmi_buf rb; qmi_msg m;
  if (size) out[0] = 0;
  int rc = SIMPLE(0x34, &rb, &m);
  if (rc) return rc;
  TLV(r, &m, 0x01);                                    // { type[3] as text, length, digits }
  const uint8_t *type = qmi_rd_bytes(&r, 3);
  unsigned len = qmi_rd_u8(&r);
  const uint8_t *d = qmi_rd_bytes(&r, len);
  if (r.bad) return -EPROTO;
  size_t o = 0;
  for (unsigned i = 0; d && i < len && o + 1 < size; i++) out[o++] = d[i] >= 0x20 && d[i] < 0x7f ? (char)d[i] : '?';
  if (size) out[o] = 0;
  (void)type;
  return 0;
}

int qmi_wms_get_routes(qmi_client *c, qmi_wms_routes *out, uint16_t *qmi_err)
{
  qmi_buf rb; qmi_msg m;
  memset(out, 0, sizeof *out);
  int rc = SIMPLE(0x33, &rb, &m);
  if (rc) return rc;
  TLV(r, &m, 0x01);
  unsigned n = qmi_rd_u16(&r);
  for (unsigned i = 0; i < n && !r.bad; i++) {
    int t = qmi_rd_u8(&r), cl = qmi_rd_u8(&r), st = qmi_rd_u8(&r), ac = qmi_rd_u8(&r);
    if (!r.bad && out->n < 16) { out->r[out->n].type = t; out->r[out->n].cls = cl; out->r[out->n].storage = st; out->r[out->n].action = ac; out->n++; }
  }
  return ok(&r);
}

int qmi_wms_list_messages(qmi_client *c, int storage, int tag, qmi_wms_list *out, uint16_t *qmi_err)
{
  qmi_buf rb; qmi_msg m;
  memset(out, 0, sizeof *out);
  qmi_buf req;
  qmi_msg_begin(&req, QMI_REQUEST, 0, 0x31);
  qmi_tlv_u8(&req, 0x01, (uint8_t)storage);
  qmi_tlv_u8(&req, 0x11, (uint8_t)tag);
  qmi_tlv_u8(&req, 0x12, 1);                          // message mode: GSM/WCDMA (3GPP)
  qmi_msg_end(&req);
  int rc = qmi_call_ok(c, &req, &rb, &m, 5000, qmi_err);
  if (rc) return rc;
  TLV(r, &m, 0x01);
  uint32_t n = qmi_rd_u32(&r);
  for (uint32_t i = 0; i < n && !r.bad; i++) {
    uint32_t index = qmi_rd_u32(&r);
    int tag = qmi_rd_u8(&r);
    if (!r.bad && out->n < 64) { out->m[out->n].index = index; out->m[out->n].tag = tag; out->n++; }
  }
  return ok(&r);
}

// ---- Voice ----
int qmi_voice_get_all_call_info(qmi_client *c, qmi_voice_calls *out, uint16_t *qmi_err)
{
  qmi_buf rb; qmi_msg m;
  memset(out, 0, sizeof *out);
  int rc = SIMPLE(0x2f, &rb, &m);
  if (rc) return rc;
  return qmi_voice_decode_calls(&m, out);
}

// ---- indications ----
int qmi_register_indications(qmi_client *c, uint16_t *qmi_err)
{
  qmi_buf req, rb;
  qmi_msg m;
  switch (qmi_client_service(c)) {
  case QMI_SVC_NAS:                                    // serving system, system info, signal info
    qmi_msg_begin(&req, QMI_REQUEST, 0, 0x03);
    qmi_tlv_u8(&req, 0x13, 1); qmi_tlv_u8(&req, 0x18, 1); qmi_tlv_u8(&req, 0x19, 1);
    break;
  case QMI_SVC_WMS:                                    // new MT message
    qmi_msg_begin(&req, QMI_REQUEST, 0, 0x01);
    qmi_tlv_u8(&req, 0x10, 1);
    break;
  case QMI_SVC_UIM:                                    // card status
    qmi_msg_begin(&req, QMI_REQUEST, 0, 0x2e);
    qmi_tlv_u32(&req, 0x01, 1);
    break;
  case QMI_SVC_VOICE:                                  // call notifications
    qmi_msg_begin(&req, QMI_REQUEST, 0, 0x03);
    qmi_tlv_u8(&req, 0x13, 1);
    break;
  default: return -ENOSYS;
  }
  qmi_msg_end(&req);
  return qmi_call_ok(c, &req, &rb, &m, 5000, qmi_err);
}

int qmi_nas_get_ssp(qmi_client *c, qmi_nas_ssp *out, uint16_t *qmi_err)
{
  qmi_buf rb; qmi_msg m;
  memset(out, 0, sizeof *out);
  int rc = SIMPLE(0x34, &rb, &m);
  if (rc) return rc;
  size_t n;
  const uint8_t *v = qmi_find(&m, 0x11, &n);
  if (v && n == 2) { out->have_mode = true; out->mode = (unsigned)(v[0] | v[1] << 8); }
  out->raw_length = m.length > sizeof out->raw ? sizeof out->raw : m.length;
  memcpy(out->raw, m.tlvs, out->raw_length);
  return 0;
}
