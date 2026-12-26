// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Ported from brunostjohn/ios-on-switch-lmao (drivers/SwitchWLAN/SwitchWLANAwdlInput.h, BSD-2-Clause-Patent) for
// OneiOS (Galaxy S24 Ultra SM-S928B, iOS 27).
//
// awdl0's received Ethernet frames as contiguous packets for ifnet_input.
#ifndef ONEIOS_AWDL_INPUT_H
#define ONEIOS_AWDL_INPUT_H

#include <stddef.h>
#include <stdint.h>
#include <libkern/libkern.h>
#include <net/ethernet.h>
#include <sys/mbuf.h>

// One buffer for the whole frame: deliverPackets points the link header at mbuf_data() of the first mbuf, where
// ether_demux reads it. For a frame over MHLEN but not over MINCLSIZE (289 to 576 bytes on arm64) mbuf_allocpacket
// otherwise returns a chain of two empty mbufs, and mbuf_copyback writes into an mbuf only what its length covers and
// grows only the last one: the first would stay empty and the stack would demux on stale bytes.
inline mbuf_t oneios_awdl_input_packet(const uint8_t *eth, size_t length)
{
    unsigned int chunks = 1;
    mbuf_t m = nullptr;
    if (mbuf_allocpacket(MBUF_DONTWAIT, length, &chunks, &m) || !m)
        return nullptr;
    if (mbuf_copyback(m, 0, length, eth, MBUF_DONTWAIT)) {
        mbuf_freem(m);
        return nullptr;
    }
    mbuf_pkthdr_setlen(m, length);
    return m;
}

#endif
