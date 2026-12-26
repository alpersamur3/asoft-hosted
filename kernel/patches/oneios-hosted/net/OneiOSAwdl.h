// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// OneiOS: guest kernel interface for awdl0 (AirDrop / AWDL over Wonder 1.5), shared between OneiOSWifi.cpp (en0)
// and OneiOSAwdl.cpp (awdl0).
#ifndef ONEIOS_AWDL_H
#define ONEIOS_AWDL_H

#include <stddef.h>
#include <stdint.h>
#include "oneios_wifi_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

// Provided by OneiOSWifi.cpp: send an in-band OW_* control/AWDL message to xnuhost over virtio-net.
// Returns 0 on success, -1 if dropped or payload exceeds OW_AWDL_MAX_PAYLOAD (for OW_AWDL_TX) / OW_MAX_PAYLOAD.
int oneios_wifi_send_msg(uint16_t type, const void *payload, uint16_t length);

// Called by OneiOSWifi.cpp once en0 is attached with wlan0's MAC address.
void oneios_awdl_init(const uint8_t mac[6], const char country[2]);

// Returns 1 if en0 should advertise Apple80211 capability bit 32 (AWDL), 0 otherwise.
int oneios_awdl_capable(void);

// Lock-free queries for Bluetooth coexistence (drivers/bluetooth/oneios_bt_h4.c):
//   oneios_awdl_active():     1 while Wonder AWDL is active.
//   oneios_awdl_infra_freq(): current en0 infrastructure frequency in MHz (0 when unassociated).
int oneios_awdl_active(void);
uint32_t oneios_awdl_infra_freq(void);

// Apple80211 requests handled on en0 on behalf of awdl0:
//   VIRTUAL_IF_CREATE (94), VIRTUAL_IF_DELETE (95), VIRTUAL_IF_STATE (503).
int oneios_awdl_vif_create(void *payload, size_t length);
int oneios_awdl_vif_delete(const void *payload, size_t length);
int oneios_awdl_vif_state(const void *payload, size_t length);

// Station state notifications from en0 (OW_STATE).
void oneios_awdl_set_infra(uint16_t freq_mhz);
void oneios_awdl_set_country(const char country[2]);

// Host -> guest OW_AWDL_* messages delivered by OneiOSWifi.cpp's host_message().
void oneios_awdl_host_caps(const struct ow_awdl_caps *caps);
void oneios_awdl_host_state(const struct ow_awdl_state *st);
void oneios_awdl_host_rx(const struct ow_awdl_rx *rx, const uint8_t *mpdu, size_t len);
void oneios_awdl_host_tx_done(const struct ow_awdl_tx_done *done);

#ifdef __cplusplus
}
#endif

#endif
