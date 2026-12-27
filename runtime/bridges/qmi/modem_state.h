// SPDX-License-Identifier: MIT
// The modem's settings as they were before the guest, and putting them back (README.md). The guest's CommCenter writes
// the real modem's system selection preference and operating mode, which the modem may keep after the session.
//   snapshot  NAS Get System Selection Preference (0x34) of each subscription and DMS Get Operating Mode (0x2d)
//   restore   what differs is written back, one Set System Selection Preference (0x33) per field with change duration
//             "permanent", and DMS Set Operating Mode (0x2e) when the mode was online or low power
// Every failure is logged and otherwise ignored. The calls are short and the first one the modem does not answer ends
// the snapshot or the restore. Every line starts with "modem state:".
#ifndef ASOFT_BRIDGES_MODEM_STATE_H
#define ASOFT_BRIDGES_MODEM_STATE_H

#include "qmi.h"

typedef struct {
  qmi_transport *(*open_transport)(void *ctx);   // NULL: qmi_qrtr_open
  void *transport_ctx;
  int nas_bind_msg;                              // the modem's NAS bind-subscription message id; negative: it has none
  void (*log)(void *ctx, const char *line);      // NULL: no lines
  void *log_ctx;
} br_modem_state_config;

typedef struct br_modem_state br_modem_state;

// Reads the modem. NULL only when out of memory; what could not be read is left out of the restore.
br_modem_state *br_modem_state_snapshot(const br_modem_state_config *cfg);
// Reads the modem again, writes back what differs and logs one summary line. The caller sees to it that nothing of the
// guest's can still write. May be called again.
void br_modem_state_restore(br_modem_state *s);
void br_modem_state_free(br_modem_state *s);
#endif
