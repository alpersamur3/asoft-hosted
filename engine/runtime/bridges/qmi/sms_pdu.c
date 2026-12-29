// SPDX-License-Identifier: MIT
// GSM SMS PDUs (sms_pdu.h): 3GPP TS 23.040 (the TPDUs), TS 23.038 (the 7-bit alphabet and the data coding scheme).
#include "sms_pdu.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- UTF-8 ----
static size_t utf8_to_cp(const char *s, uint32_t *cp, size_t max)
{
  size_t n = 0;
  const uint8_t *p = (const uint8_t *)s;
  while (*p && n < max) {
    uint32_t c = *p++, extra = 0;
    if (c >= 0xf0) { c &= 7; extra = 3; }
    else if (c >= 0xe0) { c &= 15; extra = 2; }
    else if (c >= 0xc0) { c &= 31; extra = 1; }
    else if (c >= 0x80) c = 0xfffd;
    for (; extra && (*p & 0xc0) == 0x80; extra--) c = c << 6 | (*p++ & 0x3f);
    cp[n++] = extra ? 0xfffd : c;
  }
  return n;
}

static size_t cp_to_utf8(uint32_t c, char *out)
{
  if (c < 0x80) { out[0] = (char)c; return 1; }
  if (c < 0x800) { out[0] = (char)(0xc0 | c >> 6); out[1] = (char)(0x80 | (c & 63)); return 2; }
  if (c < 0x10000) { out[0] = (char)(0xe0 | c >> 12); out[1] = (char)(0x80 | (c >> 6 & 63)); out[2] = (char)(0x80 | (c & 63)); return 3; }
  out[0] = (char)(0xf0 | c >> 18); out[1] = (char)(0x80 | (c >> 12 & 63)); out[2] = (char)(0x80 | (c >> 6 & 63)); out[3] = (char)(0x80 | (c & 63));
  return 4;
}

// ---- the GSM 7-bit default alphabet (TS 23.038 6.2.1) and its extension table (6.2.1.1) ----
static const uint16_t gsm7_basic[128] = {
  '@', 0xa3, '$', 0xa5, 0xe8, 0xe9, 0xf9, 0xec, 0xf2, 0xc7, '\n', 0xd8, 0xf8, '\r', 0xc5, 0xe5,
  0x394, '_', 0x3a6, 0x393, 0x39b, 0x3a9, 0x3a0, 0x3a8, 0x3a3, 0x398, 0x39e, 0xffff /* escape */, 0xc6, 0xe6, 0xdf, 0xc9,
  ' ', '!', '"', '#', 0xa4, '%', '&', '\'', '(', ')', '*', '+', ',', '-', '.', '/',
  '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', ':', ';', '<', '=', '>', '?',
  0xa1, 'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O',
  'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z', 0xc4, 0xd6, 0xd1, 0xdc, 0xa7,
  0xbf, 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o',
  'p', 'q', 'r', 's', 't', 'u', 'v', 'w', 'x', 'y', 'z', 0xe4, 0xf6, 0xf1, 0xfc, 0xe0,
};
static const struct { uint8_t code; uint16_t cp; } gsm7_ext[] = {
  { 0x0a, 0x0c }, { 0x14, '^' }, { 0x28, '{' }, { 0x29, '}' }, { 0x2f, '\\' }, { 0x3c, '[' }, { 0x3d, '~' }, { 0x3e, ']' }, { 0x40, '|' }, { 0x65, 0x20ac },
};

// The septets of one code point: 1 (basic), 2 (escape and extension), 0 (not in the alphabet).
static int gsm7_septets(uint32_t cp, uint8_t out[2])
{
  for (unsigned i = 0; i < 128; i++) if (gsm7_basic[i] == cp && i != 0x1b) { out[0] = (uint8_t)i; return 1; }
  for (unsigned i = 0; i < sizeof gsm7_ext / sizeof *gsm7_ext; i++) if (gsm7_ext[i].cp == cp) { out[0] = 0x1b; out[1] = gsm7_ext[i].code; return 2; }
  return 0;
}

size_t sms_gsm7_encode(const char *utf8, uint8_t *septets, size_t max, bool *ok)
{
  uint32_t cps[1024];
  size_t n = utf8_to_cp(utf8, cps, 1024), o = 0;
  *ok = true;
  for (size_t i = 0; i < n; i++) {
    uint8_t s[2];
    int k = gsm7_septets(cps[i], s);
    if (!k) { *ok = false; return o; }
    if (o + (size_t)k > max) { *ok = false; return o; }
    for (int j = 0; j < k; j++) septets[o++] = s[j];
  }
  return o;
}

size_t sms_gsm7_decode(const uint8_t *s, size_t count, char *out, size_t size)
{
  size_t o = 0;
  for (size_t i = 0; i < count; i++) {
    uint32_t cp = gsm7_basic[s[i] & 0x7f];
    if (s[i] == 0x1b) {                                 // the extension table; an unknown code shows as a space
      cp = ' ';
      if (i + 1 < count) {
        i++;
        for (unsigned k = 0; k < sizeof gsm7_ext / sizeof *gsm7_ext; k++) if (gsm7_ext[k].code == s[i]) cp = gsm7_ext[k].cp;
      }
    }
    char u[4];
    size_t n = cp_to_utf8(cp, u);
    if (o + n + 1 > size) break;
    memcpy(out + o, u, n);
    o += n;
  }
  if (size) out[o] = 0;
  return o;
}

// ---- bits ----
static void put_bits7(uint8_t *out, size_t bit, uint8_t septet)
{
  for (int b = 0; b < 7; b++, bit++) if (septet >> b & 1) out[bit / 8] = (uint8_t)(out[bit / 8] | 1u << (bit % 8));
}
static uint8_t get_bits7(const uint8_t *in, size_t bit)
{
  unsigned v = 0;
  for (int b = 0; b < 7; b++, bit++) v |= (unsigned)(in[bit / 8] >> (bit % 8) & 1u) << b;
  return (uint8_t)v;
}

// ---- addresses ----
static size_t put_bcd(uint8_t *out, const char *digits, size_t n)
{
  size_t bytes = (n + 1) / 2;
  for (size_t i = 0; i < bytes; i++) {
    unsigned lo = (unsigned)(digits[2 * i] - '0'), hi = 2 * i + 1 < n ? (unsigned)(digits[2 * i + 1] - '0') : 0xfu;
    out[i] = (uint8_t)(lo | hi << 4);
  }
  return bytes;
}

// "+9053..." or "9053...": the type byte, the digits; false for anything else.
static bool parse_number(const char *s, uint8_t *type, char *digits, size_t *n)
{
  *type = 0x81;
  if (*s == '+') { *type = 0x91; s++; }
  size_t k = 0;
  for (; *s; s++) { if (*s < '0' || *s > '9' || k >= 20) return false; digits[k++] = *s; }
  *n = k;
  return k > 0;
}

// ---- the encoder ----
// Builds one SMS-SUBMIT part. ud/ud_len: the user data as the PDU carries it (UDH included); udl: its length field.
static bool build_part(sms_part *p, const uint8_t *sca, size_t sca_len, bool udhi, const uint8_t *da, size_t da_digits, uint8_t da_type, uint8_t dcs,
                       const uint8_t *ud, size_t ud_len, unsigned udl)
{
  size_t o = 0;
  if (sca_len + 1 + 1 + 1 + 1 + (da_digits + 1) / 2 + 3 + 1 + ud_len > sizeof p->pdu) return false;
  if (sca_len) { memcpy(p->pdu, sca, sca_len); o = sca_len; } else p->pdu[o++] = 0;     // 0: the phone's default SMSC
  p->pdu[o++] = (uint8_t)(0x11 | (udhi ? 0x40 : 0));          // SMS-SUBMIT, validity period relative, UDHI
  p->pdu[o++] = 0;                                             // message reference: the modem sets it
  p->pdu[o++] = (uint8_t)da_digits;
  p->pdu[o++] = da_type;
  memcpy(p->pdu + o, da, (da_digits + 1) / 2);
  o += (da_digits + 1) / 2;
  p->pdu[o++] = 0;                                             // PID
  p->pdu[o++] = dcs;
  p->pdu[o++] = 0xaa;                                          // validity: 4 days
  p->pdu[o++] = (uint8_t)udl;
  memcpy(p->pdu + o, ud, ud_len);
  p->length = o + ud_len;
  return true;
}

int sms_encode_submit(const char *smsc, const char *dest, const char *utf8, uint8_t ref, sms_part *parts, int max_parts, bool *ucs2_out)
{
  uint8_t da_type, da[12], sca[12];
  char digits[24];
  size_t nd, sca_len = 0;
  static uint32_t cps[1024];
  if (!dest || !utf8 || !*utf8 || max_parts < 1 || !parse_number(dest, &da_type, digits, &nd)) return -EINVAL;
  put_bcd(da, digits, nd);
  if (smsc && *smsc) {
    uint8_t st;
    char sd[24];
    size_t sn;
    if (!parse_number(smsc, &st, sd, &sn)) return -EINVAL;
    sca[1] = st;
    size_t b = put_bcd(sca + 2, sd, sn);
    sca[0] = (uint8_t)(1 + b);
    sca_len = 2 + b;
  }
  if (max_parts > SMS_MAX_PARTS) max_parts = SMS_MAX_PARTS;
  size_t ncp = utf8_to_cp(utf8, cps, 1024);
  if (!ncp) return -EINVAL;

  // 7-bit first: a code point is one septet or an escape pair (kept together).
  static uint8_t sept[2100];
  size_t ns = 0;
  bool seven = true;
  for (size_t i = 0; i < ncp && seven; i++) {
    int k = gsm7_septets(cps[i], sept + ns);
    if (!k) seven = false; else ns += (size_t)k;
  }
  if (ucs2_out) *ucs2_out = !seven;
  int nparts = 0, total = 0;
  static uint16_t u16[2100];
  size_t nu = 0;
  if (!seven) {
    for (size_t i = 0; i < ncp; i++) {
      uint32_t c = cps[i];
      if (c >= 0x10000) { c -= 0x10000; u16[nu++] = (uint16_t)(0xd800 + (c >> 10)); u16[nu++] = (uint16_t)(0xdc00 + (c & 0x3ff)); }
      else u16[nu++] = (uint16_t)c;
    }
  }
  size_t units = seven ? ns : nu;                                  // septets or UTF-16 units
  bool multi = seven ? units > 160 : units > 70;
  size_t per = seven ? (multi ? 153 : 160) : (multi ? 67 : 70);
  for (int pass = 0; pass < 2; pass++) {                           // the first pass counts the parts: every UDH carries the total
    size_t at = 0;
    nparts = 0;
    while (at < units) {
      size_t take = units - at < per ? units - at : per;
      if (take == per && seven && sept[at + take - 1] == 0x1b) take--;                                  // an escape pair is not split
      if (take == per && !seven && u16[at + take - 1] >= 0xd800 && u16[at + take - 1] < 0xdc00) take--;   // nor a surrogate pair
      if (nparts >= max_parts) return -EMSGSIZE;
      if (pass == 1) {
        uint8_t ud[145] = { 0 };
        size_t bytes = 0;
        if (seven) {
          size_t bit = 0;
          if (multi) { ud[0] = 5; ud[1] = 0; ud[2] = 3; ud[3] = ref; ud[4] = (uint8_t)total; ud[5] = (uint8_t)(nparts + 1); bit = 49; }   // 6 header bytes, a fill bit
          for (size_t i = 0; i < take; i++, bit += 7) put_bits7(ud, bit, sept[at + i]);
          bytes = (bit + 7) / 8;
          if (!build_part(&parts[nparts], sca, sca_len, multi, da, nd, da_type, 0x00, ud, bytes, (unsigned)(take + (multi ? 7 : 0)))) return -EMSGSIZE;
        } else {
          if (multi) { ud[bytes++] = 5; ud[bytes++] = 0; ud[bytes++] = 3; ud[bytes++] = ref; ud[bytes++] = (uint8_t)total; ud[bytes++] = (uint8_t)(nparts + 1); }
          for (size_t i = 0; i < take; i++) { ud[bytes++] = (uint8_t)(u16[at + i] >> 8); ud[bytes++] = (uint8_t)u16[at + i]; }
          if (!build_part(&parts[nparts], sca, sca_len, multi, da, nd, da_type, 0x08, ud, bytes, (unsigned)bytes)) return -EMSGSIZE;
        }
      }
      nparts++;
      at += take;
    }
    total = nparts;
  }
  return nparts;
}

// ---- the decoder ----
static int bcd_digit(unsigned nib, char *c) { if (nib > 9) { if (nib == 0xa) *c = '*'; else if (nib == 0xb) *c = '#'; else return 0; return 1; } *c = (char)('0' + nib); return 1; }

static int decode_address(const uint8_t *p, size_t avail, size_t *used, char *out, size_t size)
{
  if (avail < 2) return -EINVAL;
  unsigned digits = p[0], type = p[1];
  size_t bytes = (digits + 1) / 2;
  if (2 + bytes > avail) return -EINVAL;
  *used = 2 + bytes;
  size_t o = 0;
  if (((type >> 4) & 7) == 5) {                                   // alphanumeric: 7-bit packed, digits is the nibble count
    uint8_t s[16];
    size_t count = digits * 4 / 7;
    if (count > sizeof s) count = sizeof s;
    for (size_t i = 0; i < count; i++) s[i] = get_bits7(p + 2, i * 7);
    sms_gsm7_decode(s, count, out, size);
    return 0;
  }
  if (((type >> 4) & 7) == 1 && o + 1 < size) out[o++] = '+';
  for (unsigned i = 0; i < digits; i++) {
    unsigned nib = (i & 1) ? p[2 + i / 2] >> 4 : p[2 + i / 2] & 15;
    char c;
    if (bcd_digit(nib, &c) && o + 1 < size) out[o++] = c;
  }
  if (size) out[o] = 0;
  return 0;
}

static int swapped(uint8_t b) { return (b & 15) * 10 + (b >> 4); }

static void decode_scts(const uint8_t *p, sms_deliver *d)
{
  d->year = 2000 + swapped(p[0]); d->month = swapped(p[1]); d->day = swapped(p[2]);
  d->hour = swapped(p[3]); d->minute = swapped(p[4]); d->second = swapped(p[5]);
  int q = (p[6] & 7) * 10 + (p[6] >> 4);
  d->tz_minutes = (p[6] & 8 ? -q : q) * 15;
}

int sms_decode_deliver(const uint8_t *pdu, size_t n, bool has_sca, sms_deliver *d)
{
  memset(d, 0, sizeof *d);
  size_t at = 0;
  if (has_sca) {
    if (n < 1 || (size_t)pdu[0] + 1 > n) return -EINVAL;
    at = (size_t)pdu[0] + 1;
  }
  if (at >= n) return -EINVAL;
  unsigned first = pdu[at++], mti = first & 3;
  if (mti == 2) {                                                  // SMS-STATUS-REPORT: MR, RA, SCTS, DT, ST
    size_t used;
    if (at >= n) return -EINVAL;
    d->mr = pdu[at++];
    if (decode_address(pdu + at, n - at, &used, d->sender, sizeof d->sender)) return -EINVAL;
    at += used;
    if (at + 15 > n) return -EINVAL;
    decode_scts(pdu + at, d);
    d->status = pdu[at + 14];
    d->status_report = true;
    return 0;
  }
  if (mti != 0) return -EINVAL;
  size_t used;
  if (decode_address(pdu + at, n - at, &used, d->sender, sizeof d->sender)) return -EINVAL;
  at += used;
  if (at + 2 + 7 + 1 > n) return -EINVAL;
  at++;                                                            // PID
  unsigned dcs = pdu[at++];
  decode_scts(pdu + at, d);
  at += 7;
  unsigned udl = pdu[at++];
  const uint8_t *ud = pdu + at;
  size_t avail = n - at;
  d->dcs = (int)dcs;
  int coding = 0;                                                  // 0 GSM 7-bit, 1 8-bit data, 2 UCS-2
  if ((dcs & 0xc0) == 0) coding = (int)(dcs >> 2 & 3);
  else if ((dcs & 0xf0) == 0xf0) coding = (dcs & 4) ? 1 : 0;
  else if ((dcs & 0xf0) == 0xe0) coding = 2;
  if (coding == 3) coding = 0;
  d->ucs2 = coding == 2;
  d->data8 = coding == 1;
  size_t hdr = 0;                                                  // bytes of the UDH, with its length byte
  if (first & 0x40) {
    if (avail < 1 || (size_t)ud[0] + 1 > avail) return -EINVAL;
    hdr = (size_t)ud[0] + 1;
    for (size_t i = 1; i + 2 <= hdr;) {                            // the information elements
      unsigned iei = ud[i], len = ud[i + 1];
      if (i + 2 + len > hdr) return -EINVAL;
      if (iei == 0 && len == 3) { d->concat = true; d->ref = ud[i + 2]; d->total = ud[i + 3]; d->seq = ud[i + 4]; }
      if (iei == 8 && len == 4) { d->concat = true; d->ref = (uint16_t)(ud[i + 2] << 8 | ud[i + 3]); d->total = ud[i + 4]; d->seq = ud[i + 5]; }
      i += 2 + len;
    }
  }
  if (coding == 0) {
    size_t hbits = hdr * 8, skip = (hbits + 6) / 7;                // the header takes whole septets
    if (udl < skip || ((size_t)udl * 7 + 7) / 8 > avail) return -EINVAL;
    size_t count = udl - skip;
    uint8_t s[200];
    if (count > sizeof s) return -EINVAL;
    for (size_t i = 0; i < count; i++) s[i] = get_bits7(ud, skip * 7 + i * 7);
    sms_gsm7_decode(s, count, d->text, sizeof d->text);
  } else if (coding == 2) {
    if (udl > avail || udl < hdr) return -EINVAL;
    size_t o = 0;
    for (size_t i = hdr; i + 1 < udl; i += 2) {
      uint32_t c = (uint32_t)(ud[i] << 8 | ud[i + 1]);
      if (c >= 0xd800 && c < 0xdc00 && i + 3 < udl) {
        uint32_t e = (uint32_t)(ud[i + 2] << 8 | ud[i + 3]);
        if (e >= 0xdc00 && e < 0xe000) { c = 0x10000 + ((c - 0xd800) << 10) + (e - 0xdc00); i += 2; }
      }
      if (c >= 0xd800 && c < 0xe000) c = 0xfffd;
      char u[4];
      size_t k = cp_to_utf8(c, u);
      if (o + k + 1 > sizeof d->text) break;
      memcpy(d->text + o, u, k);
      o += k;
    }
    d->text[o] = 0;
  } else {                                                         // 8-bit data: shown as hex
    if (udl > avail || udl < hdr) return -EINVAL;
    size_t o = 0;
    for (size_t i = hdr; i < udl && o + 3 < sizeof d->text; i++) o += (size_t)snprintf(d->text + o, 3, "%02x", ud[i]);
  }
  return 0;
}

// ---- reassembly ----
void sms_assembler_init(sms_assembler *a) { memset(a, 0, sizeof *a); }

static void slot_free(sms_assembler *a, int i)
{
  for (int k = 0; k < SMS_MAX_PARTS; k++) free(a->slot[i].text[k]);
  memset(&a->slot[i], 0, sizeof a->slot[i]);
}

void sms_assembler_free(sms_assembler *a) { for (int i = 0; i < 4; i++) slot_free(a, i); }

int sms_assembler_add(sms_assembler *a, const sms_deliver *d, char *out, size_t out_size)
{
  if (!d->concat || d->total <= 1) {
    size_t n = strlen(d->text);
    if (n + 1 > out_size) return -ENOSPC;
    memcpy(out, d->text, n + 1);
    return 1;
  }
  if (d->seq == 0 || d->seq > d->total || d->total > SMS_MAX_PARTS) return -EINVAL;
  int s = -1, empty = -1;
  for (int i = 0; i < 4; i++) {
    if (a->slot[i].used && a->slot[i].ref == d->ref && a->slot[i].total == d->total && !strcmp(a->slot[i].sender, d->sender)) { s = i; break; }
    if (!a->slot[i].used && empty < 0) empty = i;
  }
  if (s < 0) {
    if (empty < 0) { slot_free(a, 0); empty = 0; }                // the oldest incomplete message is given up
    s = empty;
    a->slot[s].used = true;
    a->slot[s].ref = d->ref;
    a->slot[s].total = d->total;
    snprintf(a->slot[s].sender, sizeof a->slot[s].sender, "%s", d->sender);
  }
  char **t = &a->slot[s].text[d->seq - 1];
  if (!*t) a->slot[s].have++;
  free(*t);
  *t = strdup(d->text);
  if (!*t) return -ENOMEM;
  if (a->slot[s].have < a->slot[s].total) return 0;
  size_t o = 0;
  for (int k = 0; k < a->slot[s].total; k++) {
    size_t n = strlen(a->slot[s].text[k]);
    if (o + n + 1 > out_size) { slot_free(a, s); return -ENOSPC; }
    memcpy(out + o, a->slot[s].text[k], n);
    o += n;
  }
  out[o] = 0;
  slot_free(a, s);
  return 1;
}
