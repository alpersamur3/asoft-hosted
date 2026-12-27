/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Ported from brunostjohn/ios-on-switch-lmao (drivers/SwitchWLAN/awdl/awdl_radio.c, BSD-2-Clause-Patent).
 */
#include "awdl_radio.h"

#include <string.h>

int switch_awdl_radio_clock_request_begin(struct switch_awdl_radio_clock_request *request, int independent)
{
    if (independent)
        request->blocked = 0;
    if (request->pending || request->blocked)
        return 0;
    request->pending = 1;
    return 1;
}

void switch_awdl_radio_clock_request_complete(struct switch_awdl_radio_clock_request *request, int error)
{
    request->pending = 0;
    request->blocked = error != 0;
}

uint64_t switch_awdl_radio_clock_tolerance_us(uint32_t previous_uncertainty_ns, uint32_t uncertainty_ns,
                                              uint64_t elapsed_ns)
{
    const uint64_t drift_ns = elapsed_ns / 1000000ULL * SWITCH_AWDL_CLOCK_DRIFT_PPM +
                              (elapsed_ns % 1000000ULL * SWITCH_AWDL_CLOCK_DRIFT_PPM + 999999ULL) / 1000000ULL;
    return (previous_uncertainty_ns + (uint64_t)uncertainty_ns + drift_ns + 999ULL) / 1000ULL;
}

uint64_t switch_awdl_radio_clock_expires(const struct switch_awdl_radio_clock *clock)
{
    if (!clock->affine.valid || clock->uncertainty_ns > SWITCH_AWDL_CLOCK_UNCERTAINTY_NS)
        return 0;
    /* Assume at most 500 ppm oscillator error between samples; age consumes the remaining slot guard. */
    const uint64_t budget =
        (SWITCH_AWDL_CLOCK_UNCERTAINTY_NS - clock->uncertainty_ns) * 1000000ULL / SWITCH_AWDL_CLOCK_DRIFT_PPM;
    return UINT64_MAX - clock->affine.host0_ns < budget ? UINT64_MAX : clock->affine.host0_ns + budget;
}

int switch_awdl_radio_clock_valid(const struct switch_awdl_radio_clock *clock, uint64_t now_ns)
{
    return clock->affine.valid && now_ns >= clock->affine.host0_ns && now_ns < switch_awdl_radio_clock_expires(clock);
}

uint64_t switch_awdl_radio_clock_deadline(const struct switch_awdl_radio_clock *clock)
{
    const uint64_t expires = switch_awdl_radio_clock_expires(clock);
    if (!expires || clock->renewal_attempted)
        return expires;
    const uint64_t lead = (expires - clock->affine.host0_ns) / 4;
    return expires - (lead < 100000000ULL ? lead : 100000000ULL);
}

int switch_awdl_radio_clock_try_renew(struct switch_awdl_radio_clock *clock, uint64_t now_ns)
{
    if (clock->renewal_attempted || !switch_awdl_radio_clock_valid(clock, now_ns) ||
        now_ns < switch_awdl_radio_clock_deadline(clock))
        return 0;
    clock->renewal_attempted = 1;
    return 1;
}

void switch_awdl_radio_clock_clear(struct switch_awdl_radio_clock *clock)
{
    memset(clock, 0, sizeof *clock);
}

int switch_awdl_radio_clock_update(struct switch_awdl_radio_clock *clock, uint64_t tsf, uint64_t host_ns,
                                   uint32_t uncertainty_ns, uint32_t epoch, uint64_t now_ns)
{
    if (epoch && clock->affine.valid && epoch != clock->epoch)
        switch_awdl_radio_clock_clear(clock);
    if (!epoch || epoch == clock->invalid_epoch || !host_ns || host_ns > now_ns ||
        uncertainty_ns >= SWITCH_AWDL_CLOCK_UNCERTAINTY_NS ||
        now_ns - host_ns >= (SWITCH_AWDL_CLOCK_UNCERTAINTY_NS - uncertainty_ns) * 2000ULL || tsf > INT64_MAX ||
        host_ns > INT64_MAX)
        return -1;
    const int had_clock = clock->affine.valid;
    const int epoch_changed = had_clock && epoch != clock->epoch;
    if (had_clock && !epoch_changed && host_ns <= clock->affine.host0_ns)
        return host_ns == clock->affine.host0_ns && tsf == clock->affine.tsf0 ? 0 : -1;
    int changed = !had_clock || epoch_changed;
    if (had_clock && !epoch_changed) {
        const uint64_t predicted = awdl_tsf_clock_now(&clock->affine, host_ns);
        const uint64_t error = tsf > predicted ? tsf - predicted : predicted - tsf;
        const uint64_t tolerance = switch_awdl_radio_clock_tolerance_us(
            clock->uncertainty_ns, uncertainty_ns, host_ns - clock->affine.host0_ns);
        if (error > SWITCH_AWDL_CLOCK_JUMP_US && error > tolerance)
            return -1;
    }
    if (changed)
        memset(&clock->affine, 0, sizeof clock->affine);
    awdl_tsf_clock_anchor(&clock->affine, tsf, host_ns);
    clock->epoch = epoch;
    clock->invalid_epoch = 0;
    clock->uncertainty_ns = uncertainty_ns;
    clock->renewal_attempted = 0;
    return changed;
}

void oneios_awdl_tsf_map_reset(struct oneios_awdl_tsf_map *map)
{
    if (map)
        memset(map, 0, sizeof *map);
}

uint64_t oneios_awdl_tsf_map_sample(struct oneios_awdl_tsf_map *map, struct awdl_tsf_clock *clock, uint64_t raw_tsf,
                                    uint64_t host_ns)
{
    if (!clock)
        return host_ns / 1000ULL;
    if (!clock->valid)
        awdl_tsf_clock_anchor(clock, host_ns / 1000ULL, host_ns);
    const uint64_t predicted = awdl_tsf_clock_now(clock, host_ns);
    if (!map || !raw_tsf)
        return predicted;
    if (!map->mapped) {
        map->offset = predicted - raw_tsf;
        map->mapped = 1;
        return predicted;
    }
    const uint64_t mapped = raw_tsf + map->offset;
    const uint64_t diff = mapped >= predicted ? mapped - predicted : predicted - mapped;
    if (diff > ONEIOS_AWDL_TSF_MAP_JUMP_US) {
        map->offset = predicted - raw_tsf;
        return predicted;
    }
    awdl_tsf_clock_anchor(clock, mapped, host_ns);
    return mapped;
}

void oneios_awdl_eui64_linklocal(const uint8_t mac[6], uint8_t out[16])
{
    memset(out, 0, 16);
    out[0] = 0xfe;
    out[1] = 0x80;
    out[8] = (uint8_t)(mac[0] ^ 0x02u);
    out[9] = mac[1];
    out[10] = mac[2];
    out[11] = 0xff;
    out[12] = 0xfe;
    out[13] = mac[3];
    out[14] = mac[4];
    out[15] = mac[5];
}

/* RFC 1624 incremental checksum update for replacing an even number of bytes at `offset` (even or odd) in the
 * checksummed region (or pseudo-header, where offset is 0). */
static uint16_t nat_csum_replace(uint16_t old_csum, size_t offset, const uint8_t *old_bytes, const uint8_t *new_bytes,
                                 size_t nbytes, int is_udp)
{
    uint32_t sum = (~(uint32_t)old_csum) & 0xffffu;
    for (size_t i = 0; i < nbytes; ++i) {
        const unsigned shift = ((offset + i) & 1u) ? 0u : 8u;
        sum += ((~(uint32_t)old_bytes[i]) & 0xffu) << shift;
        sum += ((uint32_t)new_bytes[i]) << shift;
    }
    while (sum >> 16)
        sum = (sum & 0xffffu) + (sum >> 16);
    uint16_t res = (uint16_t)(~sum & 0xffffu);
    if (is_udp && res == 0)
        res = 0xffffu;
    return res;
}

/* Walk standard IPv6 extension headers (up to 8) to find the upper-layer protocol and offset within `ip6`. */
static int nat_find_l4(const uint8_t *ip6, size_t ip6_len, uint8_t *proto_out, size_t *off_out)
{
    if (ip6_len < 40)
        return 0;
    uint8_t next = ip6[6];
    size_t off = 40;
    for (unsigned i = 0; i < 8; ++i) {
        if (next == 6 || next == 17 || next == 58) {
            *proto_out = next;
            *off_out = off;
            return 1;
        }
        if (next == 0 || next == 43 || next == 60) {
            if (off + 2 > ip6_len)
                return 0;
            const size_t hlen = ((size_t)ip6[off + 1] + 1u) * 8u;
            if (off + hlen > ip6_len)
                return 0;
            next = ip6[off];
            off += hlen;
        } else if (next == 44) {
            if (off + 8 > ip6_len)
                return 0;
            const uint16_t frag = (uint16_t)((uint16_t)ip6[off + 2] << 8 | ip6[off + 3]);
            if ((frag & 0xfff8u) != 0)
                return 0; /* non-first fragment has no L4 header */
            next = ip6[off];
            off += 8;
        } else {
            return 0;
        }
    }
    return 0;
}

static int nat_translate_ip6(uint8_t *eth, size_t len, const uint8_t from_mac[6], const uint8_t to_mac[6],
                             int is_tx)
{
    if (!eth || len < 14 || !memcmp(from_mac, to_mac, 6))
        return 0;
    int changed = 0;
    uint8_t *mac_field = is_tx ? (eth + 6) : eth;
    if (!memcmp(mac_field, from_mac, 6)) {
        memcpy(mac_field, to_mac, 6);
        changed = 1;
    }
    if (eth[12] != 0x86 || eth[13] != 0xdd || len < 14 + 40)
        return changed;
    uint8_t *ip6 = eth + 14;
    if ((ip6[0] >> 4) != 6)
        return changed;
    const size_t payload_len = ((size_t)ip6[4] << 8) | ip6[5];
    const size_t ip6_len = 40u + payload_len <= len - 14u ? 40u + payload_len : len - 14u;
    if (ip6_len < 40)
        return changed;

    uint8_t from_ll6[16], to_ll6[16];
    oneios_awdl_eui64_linklocal(from_mac, from_ll6);
    oneios_awdl_eui64_linklocal(to_mac, to_ll6);

    uint8_t l4_proto = 0;
    size_t l4_off = 0;
    const int has_l4 = nat_find_l4(ip6, ip6_len, &l4_proto, &l4_off);
    uint8_t *l4 = has_l4 ? (ip6 + l4_off) : NULL;
    const size_t l4_len = has_l4 ? (ip6_len - l4_off) : 0;

    size_t csum_off = 0;
    int have_csum = 0;
    const int is_udp = has_l4 && l4_proto == 17;
    if (has_l4) {
        if (l4_proto == 6 && l4_len >= 20) {
            csum_off = 16;
            have_csum = 1;
        } else if (l4_proto == 17 && l4_len >= 8) {
            csum_off = 6;
            have_csum = 1;
        } else if (l4_proto == 58 && l4_len >= 4) {
            csum_off = 2;
            have_csum = 1;
        }
    }

    uint8_t *ip_field = is_tx ? (ip6 + 8) : (ip6 + 24);
    if (!memcmp(ip_field, from_ll6, 16)) {
        memcpy(ip_field, to_ll6, 16);
        changed = 1;
        if (have_csum) {
            const uint16_t old_csum = (uint16_t)((uint16_t)l4[csum_off] << 8 | l4[csum_off + 1]);
            if (!is_udp || old_csum != 0) {
                const uint16_t nc = nat_csum_replace(old_csum, 0, from_ll6, to_ll6, 16, is_udp);
                l4[csum_off] = (uint8_t)(nc >> 8);
                l4[csum_off + 1] = (uint8_t)(nc & 0xffu);
            }
        }
    }

    /* Translate any literal 16-byte AAAA link-local address inside mDNS (UDP 5353) payloads. */
    if (is_udp && l4_len >= 24) {
        const uint16_t sport = (uint16_t)((uint16_t)l4[0] << 8 | l4[1]);
        const uint16_t dport = (uint16_t)((uint16_t)l4[2] << 8 | l4[3]);
        if (sport == 5353 || dport == 5353) {
            const size_t udp_len = ((size_t)l4[4] << 8) | l4[5];
            const size_t end = (udp_len >= 8 && udp_len <= l4_len) ? udp_len : l4_len;
            for (size_t off = 8; off + 16 <= end;) {
                if (!memcmp(l4 + off, from_ll6, 16)) {
                    memcpy(l4 + off, to_ll6, 16);
                    changed = 1;
                    const uint16_t old_csum = (uint16_t)((uint16_t)l4[6] << 8 | l4[7]);
                    if (old_csum != 0) {
                        const uint16_t nc = nat_csum_replace(old_csum, off, from_ll6, to_ll6, 16, 1);
                        l4[6] = (uint8_t)(nc >> 8);
                        l4[7] = (uint8_t)(nc & 0xffu);
                    }
                    off += 16;
                } else {
                    ++off;
                }
            }
        }
    }
    return changed;
}

int oneios_awdl_nat_tx(uint8_t *eth, size_t len, const uint8_t guest_mac[6], const uint8_t air_mac[6])
{
    return nat_translate_ip6(eth, len, guest_mac, air_mac, 1);
}

int oneios_awdl_nat_rx(uint8_t *eth, size_t len, const uint8_t guest_mac[6], const uint8_t air_mac[6])
{
    return nat_translate_ip6(eth, len, air_mac, guest_mac, 0);
}
