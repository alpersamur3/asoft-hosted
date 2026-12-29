// SPDX-License-Identifier: MIT
// SIM files over UIM Read Transparent / Read Record (qmi.h): the ICCID, IMSI and phone number of a subscription's
// USIM without DMS (whose client cannot be bound to a subscription: DMS 0x59 answers "invalid QMI command").
#include "qmi.h"
#include <errno.h>
#include <string.h>

// A UIM request that names a session (a provisioning session: no application id) and a file with its path.
static void sim_request(qmi_buf *req, uint16_t msg, int session_type, uint16_t file_id, const uint8_t *path, size_t path_len)
{
  qmi_msg_begin(req, QMI_REQUEST, 0, msg);
  uint8_t session[2] = { (uint8_t)session_type, 0 };
  qmi_tlv(req, 0x01, session, 2);
  uint8_t file[3 + 8];
  file[0] = (uint8_t)file_id; file[1] = (uint8_t)(file_id >> 8); file[2] = (uint8_t)path_len;
  if (path_len > 8) { req->overflow = true; return; }
  memcpy(file + 3, path, path_len);
  qmi_tlv(req, 0x02, file, 3 + path_len);
}

// The content of TLV 0x11 (u16 length, bytes) of a Read response, and the card result's status words.
static int read_result(const qmi_msg *m, uint8_t *out, size_t size, size_t *length, int *sw)
{
  size_t n;
  const uint8_t *v = qmi_find(m, 0x11, &n);
  qmi_rd r;
  qmi_rd_init(&r, v, n);
  unsigned len = qmi_rd_u16(&r);
  const uint8_t *data = qmi_rd_bytes(&r, len);
  if (r.bad) return -EPROTO;
  if (len > size) len = (unsigned)size;
  memcpy(out, data, len);
  *length = len;
  v = qmi_find(m, 0x10, &n);
  *sw = v && n >= 2 ? v[0] << 8 | v[1] : 0;
  return 0;
}

int qmi_uim_read_transparent(qmi_client *c, int session_type, uint16_t file_id, const uint8_t *path, size_t path_len, uint8_t *out, size_t size,
                             size_t *length, int *sw, uint16_t *qmi_err)
{
  qmi_buf req, rb;
  qmi_msg m;
  sim_request(&req, 0x20, session_type, file_id, path, path_len);
  uint8_t info[4] = { 0, 0, 0, 0 };                    // offset 0, length 0: the whole file
  qmi_tlv(&req, 0x03, info, 4);
  qmi_msg_end(&req);
  int rc = qmi_call_ok(c, &req, &rb, &m, 5000, qmi_err);
  if (rc) return rc;
  return read_result(&m, out, size, length, sw);
}

int qmi_uim_read_record(qmi_client *c, int session_type, uint16_t file_id, const uint8_t *path, size_t path_len, int record, uint8_t *out, size_t size,
                        size_t *length, int *sw, uint16_t *qmi_err)
{
  qmi_buf req, rb;
  qmi_msg m;
  sim_request(&req, 0x21, session_type, file_id, path, path_len);
  uint8_t info[4] = { (uint8_t)record, (uint8_t)(record >> 8), 0, 0 };
  qmi_tlv(&req, 0x03, info, 4);
  qmi_msg_end(&req);
  int rc = qmi_call_ok(c, &req, &rb, &m, 5000, qmi_err);
  if (rc) return rc;
  return read_result(&m, out, size, length, sw);
}

// Packed BCD, low nibble first; 0xf ends it.
static void bcd(const uint8_t *p, size_t n, char *out, size_t size)
{
  size_t o = 0;
  for (size_t i = 0; i < n; i++)
    for (int h = 0; h < 2; h++) {
      unsigned d = h ? p[i] >> 4 : p[i] & 15;
      if (d > 9) goto done;
      if (o + 1 < size) out[o++] = (char)('0' + d);
    }
done:
  if (size) out[o] = 0;
}

void qmi_sim_decode_iccid(const uint8_t *ef, size_t n, char *out, size_t size) { bcd(ef, n, out, size); }

// EF IMSI: length byte, then the digits, the first in the high nibble of the first byte (its low nibble: parity).
void qmi_sim_decode_imsi(const uint8_t *ef, size_t n, char *out, size_t size)
{
  size_t o = 0;
  if (size) out[0] = 0;
  if (n < 2 || ef[0] + 1u > n) return;
  for (size_t i = 1; i <= ef[0]; i++) {
    unsigned nibbles[2] = { ef[i] & 15u, ef[i] >> 4 };
    for (int k = i == 1 ? 1 : 0; k < 2; k++)         // the first byte holds one digit (its high nibble); the others two, low nibble first
      if (nibbles[k] <= 9 && o + 1 < size) out[o++] = (char)('0' + nibbles[k]);
  }
  if (size) out[o] = 0;
}

// EF MSISDN record: an alpha identifier, then the 14 bytes of the dialling number: BCD length (including the TON byte),
// TON/NPI, 10 bytes of digits, capability, extension.
void qmi_sim_decode_msisdn(const uint8_t *rec, size_t n, char *out, size_t size)
{
  if (size) out[0] = 0;
  if (n < 14 || size < 2) return;
  const uint8_t *d = rec + n - 14;
  if (d[0] == 0xff || d[0] < 2 || d[0] > 11) return;                 // an empty record
  size_t o = 0;
  if ((d[1] & 0x70) == 0x10) out[o++] = '+';
  char digits[24];
  bcd(d + 2, d[0] - 1u, digits, sizeof digits);
  for (size_t i = 0; digits[i] && o + 1 < size; i++) out[o++] = digits[i];
  out[o] = 0;
}
