// SPDX-License-Identifier: MIT
// A QMUX endpoint for iOS's CommCenter, backed by the real modem over QRTR.
//
// The guest speaks classic QMUX on byte-message channels (qmux1, qmux2): 0x01 | u16 length | u8 control flags (0x00 from the
// control point, 0x80 from the service) | u8 service | u8 client id, then the QMI SDU. The modem here is reached over QRTR,
// where there is no QMUX header, no CTL service and no client ids: a client is a QRTR socket talking to the service's
// node/port. The proxy turns one into the other: CTL (service 0) is answered by the proxy itself from the QRTR name service,
// every other service's SDU is forwarded unchanged (QMUX header stripped, the guest's transaction id kept) on the socket of
// the (service, client id) pair, and what comes back is wrapped again.
//
// Transport-agnostic: the proxy has no socket on the guest side. Bytes go in with qmux_proxy_from_guest (any split, several
// frames at once), whole frames come out through the to_guest callback.
// Threads: the proxy has one reader thread (the modem side). to_guest is called from it AND from the thread that calls
// qmux_proxy_from_guest (answers the proxy gives itself), always with the proxy's lock held: to_guest must not call back
// into the proxy.
#ifndef ASOFT_BRIDGES_QMUX_PROXY_H
#define ASOFT_BRIDGES_QMUX_PROXY_H

#include "qmi.h"
#include <stdio.h>

// CommCenter's mux id m (the packets of pdp_ip<m-1>) is the phone's mux id m + QMUX_DATA_MUX_BASE: the netdev
// rmnet_data<m + QMUX_DATA_MUX_BASE - 1>, in the range Android's own data calls use (qmux_proxy.c, baseband/celldata.c).
enum { QMUX_DATA_MUX_BASE = 7, QMUX_DATA_MUX_LAST = 14 };

typedef struct qmux_proxy qmux_proxy;

// ---- policy ----
typedef enum {
  QMUX_ALLOW = 0,    // forward (the default for everything not matched)
  QMUX_DENY,         // the proxy answers with result failure and `error`
  QMUX_FAKE,         // the proxy answers success followed by the canned TLVs `tlvs`
  QMUX_LOG,          // forward, and say so in the log
} qmux_action;

// A rule matches a request to `service` whose message id is in [msg_lo, msg_hi]; the first matching rule (the config's own
// rules, then the default table) decides. unless_tlv != 0: the rule only applies when that TLV is absent or its first byte
// is NOT a bit of unless_mask ("deny unless the mode is 0 or 1").
typedef struct {
  uint8_t service;
  uint16_t msg_lo, msg_hi;
  uint8_t unless_tlv;
  uint64_t unless_mask;
  qmux_action action;
  uint16_t error;               // QMUX_DENY: the QMI error (0 = 0x005e not supported)
  const uint8_t *tlvs;          // QMUX_FAKE: encoded TLVs (id, u16 length, value ...)
  size_t tlvs_len;
  const char *why;              // for the log and the documentation
} qmux_rule;

// The built-in table (see qmux_proxy.c and qmi/README.md for what it lists and from where).
const qmux_rule *qmux_default_policy(size_t *n);

// ---- configuration ----
enum { QMUX_BIND_NONE = -1, QMUX_BIND_AUTO = -2, QMUX_BIND_OTHER = -3 };   // or 0 / 1: that subscription

// The modem's voice calls as its All Call Status indication (VOICE 0x2e, TLV 0x01) lists them on one subscription.
enum { QMUX_VOICE_ALL_CALL_STATUS = 0x2e, QMUX_CALLS_MAX = 8 };
typedef struct { uint8_t id, state, type, direction, mode; } qmux_call;   // state, mode: libqmi's QmiVoiceCallState / Mode
typedef struct { int subscription; unsigned n; qmux_call call[QMUX_CALLS_MAX]; } qmux_calls;

typedef struct {
  // A new transport for every QRTR socket the proxy needs (control, one per client, the card-status probe). NULL: qmi_qrtr_open.
  qmi_transport *(*open_transport)(void *ctx);
  void *transport_ctx;
  // The subscription NAS, Voice, WMS, PBM and WDS clients are bound to right after opening, before anything is forwarded:
  // 0 or 1, QMUX_BIND_AUTO (the subscription whose USIM is ready, from UIM card status), QMUX_BIND_OTHER (the other one),
  // QMUX_BIND_NONE.
  int bind_subscription;
  // The message ids of the bind requests, NAS, Voice, WMS, PBM, WDS in that order (a port's modem.bind_*); -1 = that service has no bind
  // request on this modem. bind_ids_set false: the built-in ids (0x45, 0x44, 0x4c, 0x1a, 0xaf).
  bool bind_ids_set;
  int16_t bind_id[5];
  const qmux_rule *policy; size_t npolicy;      // consulted before the default table
  bool no_default_policy;
  const uint8_t *fake_services; size_t nfake_services;   // service types that "exist" and answer every request with not supported
  unsigned max_clients_per_service;             // 0: 254 (client ids 1..254)
  const char *name;                             // label in the log ("qmux1"); NULL: "qmux"
  FILE *log;                                    // one line per frame and decision; never TLV payloads. NULL: none
  const char *trace_path;                       // every frame hex-dumped here (append, mode 0600). NULL: none
  // The calls of a subscription each time the modem lists them (on every VOICE client of that subscription: the same list
  // may come more than once). From the reader thread with the proxy's lock held: must not block or call back in. NULL: none.
  void (*calls)(void *ctx, const qmux_calls *calls);
  void *calls_ctx;
} qmux_proxy_config;

void qmux_proxy_config_default(qmux_proxy_config *cfg);     // bind NONE, everything else zero

// NULL with errno when the name service cannot be reached. A modem with no services yet is not an error: the table fills in as
// the name service announces them.
qmux_proxy *qmux_proxy_create(const qmux_proxy_config *cfg, void (*to_guest)(void *ctx, const uint8_t *frame, size_t len), void *ctx);
void qmux_proxy_from_guest(qmux_proxy *p, const uint8_t *bytes, size_t len);
// Nothing of the guest's reaches the modem any more and no frame is made for the guest; returns with no send of the
// guest's in progress. The proxy stays until it is destroyed. Takes the proxy's lock only.
void qmux_proxy_halt(qmux_proxy *p);
void qmux_proxy_destroy(qmux_proxy *p);

// For the tests and tools.
enum { QMUX_ERR_MALFORMED = 1, QMUX_ERR_INTERNAL = 3, QMUX_ERR_CLIENT_IDS_EXHAUSTED = 5, QMUX_ERR_INVALID_CLIENT_ID = 7,
       QMUX_ERR_NO_EFFECT = 26, QMUX_ERR_INVALID_SERVICE_TYPE = 31, QMUX_ERR_NOT_SUPPORTED = 0x5e };
#define QMUX_BIND_TXN 0xfffeu       // the transaction id of the proxy's own bind requests (their responses are not forwarded)
unsigned qmux_proxy_client_count(qmux_proxy *p);
unsigned qmux_proxy_dropped_bytes(qmux_proxy *p);      // bytes skipped while resynchronising

#endif
