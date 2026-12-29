// SPDX-License-Identifier: MIT
// GSM SMS PDUs (3GPP TS 23.040) for the WMS bridge: the SMS-SUBMIT encoder (GSM 7-bit default alphabet with its
// extension table, UCS-2 when a character is not in it -- the Turkish s, g, i with cedilla, breve and dot are not --
// and concatenation by a UDH of 8-bit reference), the SMS-DELIVER decoder (7-bit, 8-bit data, UCS-2, the UDH's
// concatenation information) and the reassembly of parts. Pure: tests/test_qmi.c checks them with the spec's examples.
// A PDU here is as the modem takes it on QMI WMS Raw Send and sends it on a transfer-route event: the SMSC address
// first (length byte, type, digits; a length of 0 is the default SMSC), then the TPDU.
#ifndef ASOFT_BRIDGES_SMS_PDU_H
#define ASOFT_BRIDGES_SMS_PDU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SMS_MAX_PARTS 16
#define SMS_PART_MAX 176                       // SMSC (up to 12 bytes) + the TPDU (up to 164)

typedef struct { uint8_t pdu[SMS_PART_MAX]; size_t length; } sms_part;

// Encodes utf8 for dest ("+905321234567": international; digits only: unknown type) into up to max_parts parts (at most
// SMS_MAX_PARTS). smsc: "+90532..." or NULL for the default SMSC. concat_ref: the reference of a multi-part message.
// Returns the number of parts, -EINVAL (a bad number, empty or invalid text), -EMSGSIZE (too long for max_parts).
// *ucs2 tells which alphabet was used.
int sms_encode_submit(const char *smsc, const char *dest, const char *utf8, uint8_t concat_ref, sms_part *parts, int max_parts, bool *ucs2);

typedef struct {
  char sender[24];                              // "+905321234567", or the alphanumeric name
  char text[800];                               // UTF-8 (a part's own text)
  int year, month, day, hour, minute, second;   // the service centre's time stamp
  int tz_minutes;                               // its zone, east of UTC
  int dcs;                                      // the data coding scheme byte
  bool ucs2, data8;                             // the alphabet
  bool concat;                                  // a concatenation UDH was there
  uint16_t ref;
  uint8_t total, seq;                           // part seq of total (1-based)
  bool status_report;                           // the TPDU was a SMS-STATUS-REPORT, not a SMS-DELIVER (then only sender holds the recipient)
  int status;                                   // its status byte
  uint8_t mr;                                   // its message reference
} sms_deliver;

// Decodes a SMS-DELIVER (or SMS-STATUS-REPORT) with its SMSC address in front (has_sca true), or the bare TPDU. 0 or -EINVAL.
int sms_decode_deliver(const uint8_t *pdu, size_t length, bool has_sca, sms_deliver *out);

// Joins the parts of a concatenated message, which can arrive in any order and mixed with another's.
typedef struct {
  struct { bool used; char sender[24]; uint16_t ref; uint8_t total, have; char *text[SMS_MAX_PARTS]; } slot[4];
} sms_assembler;
void sms_assembler_init(sms_assembler *a);
void sms_assembler_free(sms_assembler *a);
// A part (or a single message): 1 with the whole text in out (UTF-8, out_size bytes), 0 when more parts are to come,
// -EINVAL for a part that does not fit (sequence, total), -ENOSPC when out is too small.
int sms_assembler_add(sms_assembler *a, const sms_deliver *d, char *out, size_t out_size);

// The GSM 7-bit default alphabet (basic and extension tables): septets to and from UTF-8; for the tests and the tools.
size_t sms_gsm7_encode(const char *utf8, uint8_t *septets, size_t max, bool *ok);          // *ok false: a character is not in the alphabet
size_t sms_gsm7_decode(const uint8_t *septets, size_t count, char *utf8, size_t size);

#endif
