// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Ported from brunostjohn/ios-on-switch-lmao (drivers/SwitchWLAN/SwitchWLANAwdlNeighbor.h, BSD-2-Clause-Patent) for
// OneiOS (Galaxy S24 Ultra SM-S928B, iOS 27).
#ifndef ONEIOS_AWDL_NEIGHBOR_H
#define ONEIOS_AWDL_NEIGHBOR_H

#include <stdint.h>
#include <net/kpi_interface.h>

#ifdef __cplusplus
extern "C" {
#endif

// Install (present != 0) or remove (present == 0) an AWDL peer's ND6ALT neighbor entry on awdl0 via
// ifnet_notice_node_presence / ifnet_notice_node_absence and verify the resulting route.
int oneios_awdl_neighbor_update(ifnet_t ifp, const uint8_t address[6], int present, int8_t rssi,
                                uint32_t *route_flags);

#ifdef __cplusplus
}
#endif

#endif
