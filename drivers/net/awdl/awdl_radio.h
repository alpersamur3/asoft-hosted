/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Ported from brunostjohn/ios-on-switch-lmao (drivers/SwitchWLAN/awdl/awdl_radio.h, BSD-2-Clause-Patent).
 */
#ifndef ONEIOS_AWDL_RADIO_H
#define ONEIOS_AWDL_RADIO_H

#include "awdl.h"

#define SWITCH_AWDL_CLOCK_UNCERTAINTY_NS 1000000u
/* Maximum assumed TSF drift between correlated samples. */
#define SWITCH_AWDL_CLOCK_DRIFT_PPM 500u
#define SWITCH_AWDL_CLOCK_JUMP_US   3000u
#define ONEIOS_AWDL_TSF_MAP_JUMP_US 50000u

struct switch_awdl_radio_clock {
    struct awdl_tsf_clock affine;
    uint32_t epoch, uncertainty_ns, invalid_epoch;
    uint8_t renewal_attempted;
};

/* Maps a foreign-epoch radio TSF (e.g. WCN7851 radiotap TSFT) smoothly onto the guest awdl_tsf_clock epoch so
 * awdl_core timers and peer timestamps never jump backwards when the first RX frame arrives or a vdev resets. */
struct oneios_awdl_tsf_map {
    uint64_t offset;
    uint8_t mapped;
};

struct switch_awdl_radio_clock_request {
    uint8_t pending, blocked;
};

#ifdef __cplusplus
extern "C" {
#endif

/* 1: a new epoch or discontinuity; 0: same clock; -1: rejected sample. */
int switch_awdl_radio_clock_update(struct switch_awdl_radio_clock *clock, uint64_t tsf, uint64_t host_ns,
                                   uint32_t uncertainty_ns, uint32_t epoch, uint64_t now_ns);
int switch_awdl_radio_clock_valid(const struct switch_awdl_radio_clock *clock, uint64_t now_ns);
uint64_t switch_awdl_radio_clock_expires(const struct switch_awdl_radio_clock *clock);
uint64_t switch_awdl_radio_clock_deadline(const struct switch_awdl_radio_clock *clock);
int switch_awdl_radio_clock_try_renew(struct switch_awdl_radio_clock *clock, uint64_t now_ns);
void switch_awdl_radio_clock_clear(struct switch_awdl_radio_clock *clock);
uint64_t switch_awdl_radio_clock_tolerance_us(uint32_t previous_uncertainty_ns, uint32_t uncertainty_ns,
                                              uint64_t elapsed_ns);
int switch_awdl_radio_clock_request_begin(struct switch_awdl_radio_clock_request *request, int independent);
void switch_awdl_radio_clock_request_complete(struct switch_awdl_radio_clock_request *request, int error);
void oneios_awdl_tsf_map_reset(struct oneios_awdl_tsf_map *map);
uint64_t oneios_awdl_tsf_map_sample(struct oneios_awdl_tsf_map *map, struct awdl_tsf_clock *clock, uint64_t raw_tsf,
                                    uint64_t host_ns);

/* Derive RFC 4291 EUI-64 IPv6 link-local address (fe80::...) from a 6-byte Ethernet MAC. */
void oneios_awdl_eui64_linklocal(const uint8_t mac[6], uint8_t out[16]);
/* Stateless AWDL link-local MAC + IPv6 translator between wifip2pd's awdl0 MAC (guest_mac) and Wonder's hardware
 * PASSTHRU vdev MAC (air_mac). Rewrites Ethernet src/dst, IPv6 link-local src/dst, L4 checksums (TCP/UDP/ICMPv6 via
 * RFC 1624), and mDNS (UDP 5353) AAAA payloads so awdl0 stays on wifip2pd's expected address while over-the-air AWDL
 * frames match Wonder's hardware-ACK MAC. Returns non-zero if any byte was rewritten. */
int oneios_awdl_nat_tx(uint8_t *eth, size_t len, const uint8_t guest_mac[6], const uint8_t air_mac[6]);
int oneios_awdl_nat_rx(uint8_t *eth, size_t len, const uint8_t guest_mac[6], const uint8_t air_mac[6]);

enum switch_awdl_tx_outcome {
    SWITCH_AWDL_TX_ACKED,
    SWITCH_AWDL_TX_UNACKED,
    SWITCH_AWDL_TX_EXPIRED,
    SWITCH_AWDL_TX_CANCELLED,
    SWITCH_AWDL_TX_FAILED
};

/* A unicast data frame the core built: its AWDL data sequence number, which names it to switch_awdl_core_tx_done. */
int switch_awdl_data_token(const uint8_t *frame, size_t len, uint16_t *token);
/* The radio's outcome for a unicast data frame the core handed it. A frame that never went on air (expired, cancelled)
 * waits in its place in the queue again while its lifetime lasts; any other outcome retires it. */
void switch_awdl_core_tx_done(struct awdl_core *c, uint16_t token, enum switch_awdl_tx_outcome outcome, uint64_t tsf,
                              uint64_t now);

#if DEVELOPMENT || DEBUG
struct switch_awdl_data_probe {
    uint8_t addr[6];
    uint32_t rx_frames[4]; /* unicast data frames on channel 6, 44, 149, other */
    uint32_t rx_retry, rx_dup, rx_delivered;
    uint32_t tx_queued, tx_handed, tx_acked, tx_unacked, tx_expired, tx_cancelled, tx_failed, tx_requeued;
    uint64_t max_wait_us, max_done_us;
};

/* The data counters of peer slot `index` since the previous call, then zeroed; 0 when it had no data traffic. */
int switch_awdl_core_data_probe(struct awdl_core *c, unsigned index, struct switch_awdl_data_probe *out);
#endif

#ifdef __cplusplus
}
#endif
#endif
