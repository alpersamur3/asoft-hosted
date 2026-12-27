// SPDX-License-Identifier: MIT
// The host end of the guest's baseband (OB_CH_BASEBAND of drivers/bridge/oneios_bridge_proto.h): one QMUX proxy per qmux
// interface (qmux1 -> the subscription with the ready USIM, qmux2 -> the other), the other interfaces opened and idle.
// Transport-agnostic: messages from the guest go in through br_baseband_from_guest, messages for the guest come out of
// `send` (called from the proxy's reader thread or the caller's thread; it must not call back in).
#ifndef ASOFT_BRIDGES_BASEBAND_H
#define ASOFT_BRIDGES_BASEBAND_H

#include "../qmi/qmux_proxy.h"
#include "celldata.h"
#include "callaudio.h"

typedef struct br_baseband br_baseband;
typedef void (*br_bb_send_fn)(void *ctx, uint16_t type, const void *payload, size_t length);

enum { BR_BB_OFF = 0, BR_BB_AUTO, BR_BB_SIM };       // config baseband=off|auto|sim

typedef struct {
  int mode;                       // BR_BB_AUTO: the real modem over QRTR; BR_BB_SIM: the canned endpoint below
  const char *trace_path;         // every QMUX frame hex-dumped here (qmux_proxy's trace)
  FILE *log;                      // "baseband: ..." lines; NULL: none
  // Test hook: a transport factory for the proxies (NULL: qmi_qrtr_open for auto, br_bb_sim_open for sim).
  qmi_transport *(*open_transport)(void *ctx);
  void *transport_ctx;
  // Test hook: the data interfaces' sockets (celldata.h's open_unit). NULL: the phone's netdevs for auto, no data for sim.
  int (*open_data)(void *ctx, unsigned unit);
  void *data_ctx;
  // The sound of the guest's calls (callaudio.h): with the real modem Android's call path is turned on while a call needs
  // it. no_call_audio: never; call_audio: its configuration (the tests' fake audioserver; NULL: /dev/binder). With the
  // canned endpoint only when call_audio is given.
  bool no_call_audio;
  const br_callaudio_config *call_audio;
} br_baseband_config;

// NULL for BR_BB_OFF. Proxies are made when the guest opens the interface.
br_baseband *br_baseband_create(const br_baseband_config *cfg, br_bb_send_fn send, void *ctx);
// The bind-subscription message ids a proxy of this modem uses, into a proxy config: the port's modem.bind_* (an empty one: that
// service has no bind request), else the proxy's own. Nothing is set (bind_ids_set false) when the port names none of them.
void br_baseband_bind_ids(qmux_proxy_config *pc);
void br_baseband_from_guest(br_baseband *b, uint16_t type, const uint8_t *payload, uint32_t length);
// The guest restarted: close everything (safe to call from a thread that send() would wait for).
void br_baseband_reset(br_baseband *b);
void br_baseband_destroy(br_baseband *b);
typedef struct { uint64_t opens, closes, frames_to_modem, frames_to_guest, bytes_to_modem, bytes_to_guest, other_if_bytes, bad_messages, packets_from_guest; } br_bb_stats;
// The call path's module (NULL when it is off): the tests wait on it.
br_callaudio *br_baseband_callaudio(br_baseband *b);
// xnuhost stops: a call's sound off now (Android's MODE_NORMAL), whatever the proxies say afterwards.
void br_baseband_end_calls(br_baseband *b);
// xnuhost stops: the proxies send nothing more (no interface opens again either), then what differs from the modem's
// settings of br_baseband_create is written back (qmi/modem_state.h). The second call does nothing. Not from send().
void br_baseband_restore_modem(br_baseband *b);
void br_baseband_stats(br_baseband *b, br_bb_stats *out);

// The canned endpoint (baseband=sim): a QRTR name service and a few services that answer every request with success
// (a few with content). No thread: the answer is queued by send() on a socketpair. A fresh transport per call.
qmi_transport *br_bb_sim_open(void *ctx);

#endif
