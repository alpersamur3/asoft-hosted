// SPDX-License-Identifier: MIT
// The guest's data interfaces on the phone's modem link. The guest's pdp_ip<unit> carries raw IP packets over
// OB_BB_PACKET (drivers/bridge/oneios_bridge_proto.h); here each unit is one rmnet netdev of the phone, rmnet_data<first +
// unit>, the one the QMUX proxy binds that context's WDS clients to (QMUX_DATA_MUX_BASE). The packets pass as they are, through
// a packet socket on the netdev: the address, the routes and the DNS servers are the guest's (CommCenter gets them from the
// modem over WDS and configures pdp_ip<unit>), the phone's own stack has no address there.
#ifndef ASOFT_BRIDGES_CELLDATA_H
#define ASOFT_BRIDGES_CELLDATA_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define BR_CD_UNITS 7u            // pdp_ip0 .. pdp_ip6: rmnet_data7 .. rmnet_data13
#define BR_CD_MAX_PACKET 4084u    // OB_BB_MAX_PACKET

typedef struct br_celldata br_celldata;
// A packet for the guest's pdp_ip<unit>. Called from the reader thread with no lock held.
typedef void (*br_cd_send_fn)(void *ctx, unsigned unit, const uint8_t *packet, size_t length);

typedef struct {
  unsigned first_netdev;          // unit u is rmnet_data<first_netdev + u>
  FILE *log;                      // "celldata: ..." lines; NULL: none
  // Test hook: a connected datagram socket in place of the netdev's packet socket (-1: none). Owned by the bridge afterwards.
  int (*open_unit)(void *ctx, unsigned unit);
  void *open_ctx;
} br_celldata_config;

br_celldata *br_celldata_create(const br_celldata_config *cfg, br_cd_send_fn send, void *ctx);
// One packet of the guest's. The unit's netdev is opened (and brought up) by its first packet.
void br_celldata_from_guest(br_celldata *c, unsigned unit, const uint8_t *packet, size_t length);
typedef struct { uint64_t to_modem, to_guest, dropped_to_modem, dropped_to_guest, opened; } br_cd_stats;
void br_celldata_stats(br_celldata *c, br_cd_stats *out);
void br_celldata_destroy(br_celldata *c);

#endif
