// SPDX-License-Identifier: MIT
// The SMS PDU code (qmi/sms_pdu.c) against the vectors of 3GPP TS 23.040 / 23.038 and the well-known worked examples
// (the "hellohello" PDU of the SMS article, the 7-bit packing example "hellohello" = E8329BFD4697D9EC37).
#include "../qmi/sms_pdu.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); fflush(stdout); } } while (0)

static void hex(const sms_part *p, char *out)
{
  for (size_t i = 0; i < p->length; i++) sprintf(out + 2 * i, "%02X", p->pdu[i]);
}
static size_t unhex(const char *h, uint8_t *out)
{
  size_t n = strlen(h) / 2;
  for (size_t i = 0; i < n; i++) { unsigned v; sscanf(h + 2 * i, "%2x", &v); out[i] = (uint8_t)v; }
  return n;
}

int main(void)
{
  sms_part parts[SMS_MAX_PARTS];
  char h[400];
  bool ucs2;

  // 1. The classic: "hellohello" to 46708251358, default SMSC (SCA length 0): 00 | 11 00 0B 91 6407281553F8 00 00 AA 0A E8329BFD4697D9EC37
  CHECK(sms_encode_submit(NULL, "46708251358", "hellohello", 1, parts, 4, &ucs2) == 1 && !ucs2);
  hex(&parts[0], h);
  CHECK(!strcmp(h, "0011000B816407281553F80000AA0AE8329BFD4697D9EC37"));            // number without '+': type 81 (unknown)
  CHECK(sms_encode_submit(NULL, "+46708251358", "hellohello", 1, parts, 4, &ucs2) == 1);
  hex(&parts[0], h);
  CHECK(!strcmp(h, "0011000B916407281553F80000AA0AE8329BFD4697D9EC37"));            // international: the vector of the SMS article

  // 2. With an SMSC: +447802000332 (07 91 44 87 20 00 30 23).
  CHECK(sms_encode_submit("+447802000332", "+46708251358", "hellohello", 1, parts, 4, &ucs2) == 1);
  hex(&parts[0], h);
  CHECK(!strncmp(h, "07914487200030231100", 20) && !strcmp(h + 20, "0B916407281553F80000AA0AE8329BFD4697D9EC37"));

  // 3. 7-bit packing: "a@b" is 61 00 62: septets 0x61 0x00 0x62 pack to 61 80 18 (the first bytes of the stream)
  uint8_t s7[8];
  bool ok;
  size_t n = sms_gsm7_encode("a@b", s7, sizeof s7, &ok);
  CHECK(ok && n == 3 && s7[0] == 0x61 && s7[1] == 0x00 && s7[2] == 0x62);
  // The extension table: the euro sign is ESC 0x65; a curly brace ESC 0x28; the Turkish letter is not in the alphabet.
  n = sms_gsm7_encode("\xe2\x82\xac{", s7, sizeof s7, &ok);
  CHECK(ok && n == 4 && s7[0] == 0x1b && s7[1] == 0x65 && s7[2] == 0x1b && s7[3] == 0x28);
  n = sms_gsm7_encode("\xc5\x9f", s7, sizeof s7, &ok);                                // U+015F
  CHECK(!ok);
  // Accented letters of the default alphabet stay 7-bit: e with grave 0x04, u with diaeresis 0x7e, section sign 0x5f.
  n = sms_gsm7_encode("\xc3\xa8\xc3\xbc\xc2\xa7", s7, sizeof s7, &ok);
  CHECK(ok && n == 3 && s7[0] == 0x04 && s7[1] == 0x7e && s7[2] == 0x5f);
  char back[32];
  uint8_t all[4] = { 0x1b, 0x65, 0x04, 0x00 };
  sms_gsm7_decode(all, 4, back, sizeof back);
  CHECK(!strcmp(back, "\xe2\x82\xac\xc3\xa8@"));

  // 4. UCS-2: "Hi " and U+015F: DCS 08, UDL 8, UD 0048 0069 0020 015F.
  CHECK(sms_encode_submit(NULL, "+46708251358", "Hi \xc5\x9f", 1, parts, 4, &ucs2) == 1 && ucs2);
  hex(&parts[0], h);
  CHECK(!strcmp(h, "0011000B916407281553F80008AA0800480069002001" "5F"));
  // The same, by its bytes: after SCA 00, first octet 11, MR 00, DA, PID 00, DCS 08, VP AA, UDL 08, UD.
  CHECK(parts[0].pdu[parts[0].length - 9] == 0x08 && parts[0].pdu[parts[0].length - 1] == 0x5f && parts[0].pdu[parts[0].length - 2] == 0x01);
  // A Turkish sentence goes UCS-2 and comes back.
  const char *turkish = "G\xc3\xbc" "naydin \xc5\x9f" "imdi \xc4\xb1\xc4\x9f";   // "Gunaydin simdi ig" with the Turkish letters
  CHECK(sms_encode_submit(NULL, "05321234567", turkish, 1, parts, 4, &ucs2) == 1 && ucs2);

  // 5. Concatenation, 7-bit: 200 characters = 153 + 47, UDH 05 00 03 ref 02 nn, first octet 0x51, UDL 160 and 54.
  char big[512];
  memset(big, 'a', 200);
  big[200] = 0;
  CHECK(sms_encode_submit(NULL, "+46708251358", big, 0x2a, parts, 4, &ucs2) == 2 && !ucs2);
  size_t ud0 = 1 + 1 + 1 + 1 + 1 + 6 + 1 + 1 + 1;                                     // SCA, first, MR, DA len, DA type, DA digits, PID, DCS, VP
  CHECK(parts[0].pdu[1] == 0x51 && parts[0].pdu[ud0] == 160 && parts[1].pdu[ud0] == 54);
  CHECK(!memcmp(parts[0].pdu + ud0 + 1, "\x05\x00\x03\x2a\x02\x01", 6) && !memcmp(parts[1].pdu + ud0 + 1, "\x05\x00\x03\x2a\x02\x02", 6));
  // Decoded as received (the same PDU with an SMS-DELIVER header) the parts join into the original: tested below with a built DELIVER.

  // 6. Concatenation, UCS-2: 100 characters of U+015F = 67 + 33.
  char big2[400];
  for (int i = 0; i < 100; i++) memcpy(big2 + 2 * i, "\xc5\x9f", 2);
  big2[200] = 0;
  CHECK(sms_encode_submit(NULL, "+46708251358", big2, 7, parts, 4, &ucs2) == 2 && ucs2 && parts[0].pdu[ud0] == 6 + 134 && parts[1].pdu[ud0] == 6 + 66);
  // An escape pair is not split: 152 'a' then a euro sign (2 septets) -> the second part starts with it.
  memset(big, 'a', 152);
  strcpy(big + 152, "\xe2\x82\xac" "bcdefgh");
  CHECK(sms_encode_submit(NULL, "+46708251358", big, 1, parts, 4, &ucs2) == 2 && parts[0].pdu[ud0] == 7 + 152 && parts[1].pdu[ud0] == 7 + 9);
  // Too long for the parts allowed; bad numbers and empty text.
  memset(big, 'a', 500);
  big[500] = 0;
  CHECK(sms_encode_submit(NULL, "+46708251358", big, 1, parts, 2, &ucs2) == -EMSGSIZE);
  CHECK(sms_encode_submit(NULL, "+4670x", "a", 1, parts, 2, &ucs2) == -EINVAL && sms_encode_submit(NULL, "+4670", "", 1, parts, 2, &ucs2) == -EINVAL);
  // An emoji (outside the BMP) goes as a surrogate pair: 1F600 = D83D DE00.
  CHECK(sms_encode_submit(NULL, "+4670", "\xf0\x9f\x98\x80", 1, parts, 2, &ucs2) == 1 && ucs2 && parts[0].pdu[parts[0].length - 1] == 0x00 && parts[0].pdu[parts[0].length - 4] == 0xd8);

  // 7. SMS-DELIVER: SCA +447802000332, DELIVER, OA +46708251358, PID 00, DCS 00, SCTS 2026-11-14 12:30:45 +03:00 (zone byte 0x21 = 12 quarters), "hellohello".
  uint8_t pdu[200];
  size_t len = unhex("0791448720003023" "04" "0B916407281553F8" "0000" "62114121035421" "0A" "E8329BFD4697D9EC37", pdu);
  sms_deliver d;
  CHECK(sms_decode_deliver(pdu, len, true, &d) == 0 && !strcmp(d.sender, "+46708251358") && !strcmp(d.text, "hellohello") && !d.concat);
  CHECK(d.year == 2026 && d.month == 11 && d.day == 14 && d.hour == 12 && d.minute == 30 && d.second == 45 && d.tz_minutes == 180);
  // Without the SMSC address in front.
  CHECK(sms_decode_deliver(pdu + 8, len - 8, false, &d) == 0 && !strcmp(d.text, "hellohello"));
  // A negative zone: -08:00 = 32 quarters, sign bit: tens digit 3 | 8 = 0xB, ones 2 -> byte 0x2B.
  uint8_t neg[200];
  memcpy(neg, pdu, len);
  neg[8 + 1 + 8 + 2 + 6] = 0x2b;
  CHECK(sms_decode_deliver(neg, len, true, &d) == 0 && d.tz_minutes == -480);
  // UCS-2 deliver: DCS 08, "Hi " + U+015F.
  len = unhex("00" "04" "0B916407281553F8" "0008" "62114121035421" "08" "00480069002001" "5F", pdu);
  CHECK(sms_decode_deliver(pdu, len, true, &d) == 0 && d.ucs2 && !strcmp(d.text, "Hi \xc5\x9f"));
  // Alphanumeric sender "Test": type D0 (alphanumeric, unknown), 8 nibbles = 4 septets: T=0x54 e=0x65 s=0x73 t=0x74 -> D4 F2 9C 0E.
  len = unhex("00" "04" "08D0" "D4F29C0E" "0000" "62114121035421" "02" "6162", pdu);
  CHECK(sms_decode_deliver(pdu, len, true, &d) == 0 && !strcmp(d.sender, "Test"));
  // Garbage and truncated PDUs are refused, not read past.
  CHECK(sms_decode_deliver(pdu, 3, true, &d) == -EINVAL && sms_decode_deliver(pdu, 0, true, &d) == -EINVAL);
  for (size_t cut = 1; cut < len; cut++) (void)sms_decode_deliver(pdu, cut, true, &d);          // sanitizers watch

  // 8. Round trip: encode a 7-bit multi-part submit, rewrite it as a DELIVER (same UD), decode and reassemble out of order.
  memset(big, 0, sizeof big);
  for (int i = 0; i < 200; i++) big[i] = (char)('a' + i % 26);
  CHECK(sms_encode_submit(NULL, "+46708251358", big, 0x55, parts, 4, &ucs2) == 2);
  sms_assembler as;
  sms_assembler_init(&as);
  char whole[600];
  int rc[2], order[2] = { 1, 0 };
  for (int k = 0; k < 2; k++) {
    sms_part *sp = &parts[order[k]];
    // SUBMIT: SCA 00, first, MR, DA(len, type, 6 bytes), PID, DCS, VP, UDL, UD  ->  DELIVER: SCA 00, first(UDHI), OA, PID, DCS, SCTS, UDL, UD
    uint8_t dl[200];
    size_t o = 0;
    dl[o++] = 0; dl[o++] = 0x44;                                                       // DELIVER with a UDH
    memcpy(dl + o, sp->pdu + 3, 8); o += 8;                                            // the address (len, type, digits)
    dl[o++] = 0; dl[o++] = 0;
    static const uint8_t scts[7] = { 0x62, 0x11, 0x41, 0x21, 0x03, 0x54, 0x21 };
    memcpy(dl + o, scts, 7); o += 7;
    size_t udl_at = 1 + 1 + 1 + 1 + 1 + 6 + 1 + 1 + 1;
    memcpy(dl + o, sp->pdu + udl_at, sp->length - udl_at); o += sp->length - udl_at;
    CHECK(sms_decode_deliver(dl, o, true, &d) == 0 && d.concat && d.ref == 0x55 && d.total == 2 && d.seq == (uint8_t)(order[k] + 1));
    rc[k] = sms_assembler_add(&as, &d, whole, sizeof whole);
  }
  CHECK(rc[0] == 0 && rc[1] == 1 && !strcmp(whole, big));
  sms_assembler_free(&as);

  // 9. A status report: SCA 00, 06, MR 5, RA +4670, SCTS, DT, ST 00.
  len = unhex("00" "06" "05" "04916407" "62114121035421" "62114121035521" "00", pdu);
  CHECK(sms_decode_deliver(pdu, len, true, &d) == 0 && d.status_report && d.mr == 5 && d.status == 0 && !strcmp(d.sender, "+4670"));

  printf("sms: %d checks, %d failed\n", checks, failures);
  return failures ? 1 : 0;
}
