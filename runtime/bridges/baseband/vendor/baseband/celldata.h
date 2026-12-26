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
#define BR_CD_GUEST_MTU 1500u     // pdp_ip's MTU in the guest (kPdpMtu): the size coalesced TCP packets are cut back to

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
typedef struct { uint64_t to_modem, to_guest, dropped_to_modem, dropped_to_guest, opened, checksums_completed, split, unreadable; } br_cd_stats;
// One packet the modem link coalesced cut back into the packets it was made of (IPv4 not fragmented, IPv6 without
// extension headers), each passed to emit with its lengths, IPv4 id (+1 a packet) and checksums made for it, as Linux's GSO
// does. gso_size: the payload size of one, as the kernel gives it (virtio_net_hdr), 0 when not known.
//  - TCP: in pieces of gso_size when one fits mtu and the payload is more than one; else, when the packet is larger than
//    mtu, in the fewest pieces of at most mtu bytes, of even size (a packet of whole segments of the sender's comes back in
//    those). Sequence numbers moved, FIN and PSH on the last only, CWR on the first only. Not with URG.
//  - UDP: only with gso_size (datagram bounds cannot be guessed): datagrams of gso_size, the last the rest, each with its
//    UDP length.
// The number of packets, 0 when the packet is not one to cut. mtu at most BR_CD_MAX_PACKET.
typedef void (*br_cd_segment_fn)(void *ctx, const uint8_t *segment, size_t length);
unsigned br_cd_split(const uint8_t *packet, size_t length, size_t mtu, size_t gso_size, br_cd_segment_fn emit, void *ctx);
// The TCP or UDP checksum of one IPv4 or IPv6 packet computed in place (not for a fragment, an IPv6 packet with extension
// headers, another protocol or a truncated packet). 1 when written, 0 when left as it was. The reader does it for the
// packets Linux took without checking (celldata.c).
int br_cd_complete_checksum(uint8_t *packet, size_t length);
void br_celldata_stats(br_celldata *c, br_cd_stats *out);
void br_celldata_destroy(br_celldata *c);

#endif
