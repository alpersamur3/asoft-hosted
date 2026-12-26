// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Ported from brunostjohn/ios-on-switch-lmao (drivers/SwitchWLAN/SwitchWLANAwdl.cpp, BSD-2-Clause-Patent) for
// OneiOS (Galaxy S24 Ultra SM-S928B, iOS 27).
//
// awdl0: the AWDL interface iOS 27's wifip2pd asks en0 to create (VIRTUAL_IF_CREATE, role AWDL):
//   - an Ethernet ifnet "awdl<unit>" with IFEF_AWDL (XNU ND6ALT; peers installed via ifnet_notice_node_presence);
//   - its Apple80211 requests on the socket path (drivers/net/awdl/awdl_apple80211.c answers them);
//   - an IOService wifip2pd matches (IOInterfaceName, IO80211InterfaceRole "AirLink") with the IO80211 user client
//     (selectors 0-5 and 7, 64 KiB read-only event ring type 1, 4 KiB read-write state page type 2, async wake-up);
//   - the portable AWDL protocol engine (drivers/net/awdl/awdl_core.c) driven over OneiOS's virtio-net control channel
//     (OW_AWDL_*) into xnuhost's Google Wonder 1.5 PASSTHRU vdev (wondermon0 / wondertap0 beside wlan0).
//
// Nothing touches Wonder before wifip2pd enables AWDL (OW_AWDL_ENABLE); disabling AWDL or deleting awdl0 immediately
// stops Wonder on the host. If the host reports no Wonder radio (capable == 0) or oneios-awdl=0 is set in boot-args,
// en0 does not advertise capability bit 32 and a down-only awdl0 is created with no IO80211 service.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOBSD.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_ether.h>
#include <net/if_media.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/mbuf.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/socket.h>
#include <sys/sockio.h>
extern "C" {
#include <net/bpf.h>
}
#include "OneiOSAwdl.h"
#include "OneiOSAwdlInput.h"
#include "OneiOSAwdlNeighbor.h"
#include "OneiOSAwdlPresence.h"
#include "awdl.h"
#include "awdl_apple80211.h"
#include "awdl_radio.h"

#define SIOCSA80211 0x802869c8UL
#define SIOCGA80211 0xc02869c9UL

namespace {

struct apple80211req {
    char req_if_name[16];
    int32_t req_type;
    int32_t req_val;
    uint32_t req_len;
    user_addr_t req_data __attribute__((aligned(8)));
};

constexpr uint32_t kRingSize = 64 * 1024;
constexpr IOOptionBits kSharedOptions =
    static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared);
constexpr uint32_t kMaxRequest = 4096;
// Our bridge's 40 B AWDL data encap (awdl_wire.c awdl_data_encap: eth frame len + 26 on air) puts an MTU of 1560
// exactly at the 1600 B OW_AWDL_MAX_FRAME the host advertises in OW_AWDL_CAPS (and up to 1600 B jumbo 0x88b5 in both
// directions): 1560 instead of Apple's 1484 is ~5% more TCP payload per MSS and fewer AirDrop chunks per file.
// Fall back to 1420 when talking to an older xnuhost whose OW_AWDL_CAPS.max_frame is 1476.
constexpr uint32_t kOneiOSAwdlMtuFull = 1560;
constexpr uint32_t kOneiOSAwdlMtuFallback = 1420;

IOLock *gLock;     // protects core, facade, event ring, peer state and host bridge state
IOLock *gSend;     // serialises awdl0 ifOutput (taken before gLock)
int gCapable = -1; // -1 waiting for host OW_AWDL_CAPS, 0 off, 1 on
int gAwdlActive;   // atomic 0/1 mirror of gHostRunning for lock-free Bluetooth coex queries
uint32_t gInfraFreqAtomic; // atomic mirror of gInfraFreq (MHz) for lock-free Bluetooth coex queries
uint32_t gProbeEnabled; // boot-arg oneios-awdl-probe=1 enables awdl_core TCP/data probe lines
bool gBootDisabled;
bool gStackReady;
bool gCoreInitialized;
bool gDownScheduled;

uint8_t gStationMac[6];
char gCountry[3] = "US";
uint16_t gInfraFreq;

// Host Wonder 1.5/1.6 state (OW_AWDL_CAPS / OW_AWDL_STATE)
ow_awdl_caps gHostCaps;
bool gHostRunning;
bool gStartPending;
int32_t gHostError;
uint16_t gActiveFreq;

struct awdl_core *gCore;
a80211_awdl gFacade;
awdl_tsf_clock gClock;
oneios_awdl_tsf_map gTsfMap;
uint64_t gLastStatsNs;
struct awdl_stats gLastStats;

thread_call_t gTimer, gDeferred, gCreate, gDownCreate;
ifnet_t gIf;
uint8_t gMac[6];    // awdl0's guest MAC (owned by wifip2pd via VIRTUAL_IF_CREATE / SIOCSIFLLADDR)
uint8_t gAirMac[6]; // Wonder PASSTHRU vdev MAC used on-air by awdl_core (NAT'd to gMac at awdl0 boundary)
unsigned gUnit;
char gName[16];
bool gCreating;
bool gAddressChanging;
IOService *gService;
IOBufferMemoryDescriptor *gRingMemory, *gStateMemory;
a80211_ring gRing;
OSAsyncReference64 gAsync;
bool gAsyncArmed, gMonitoring;
IOUserClient *gEventClient;
IOUserClient *gAsyncClient;

using PeerChange = OneiOSAwdlPresence::Change;
struct PeerSlot {
    uint64_t incarnation;
    OneiOSAwdlPresence presence;
    OneiOSPeerIdentity bufferedFor;
    mbuf_t head, tail;
    unsigned count;
};
PeerSlot gPeers[AWDL_MAX_PEERS];
bool gPeerWork;
uint64_t gRetryPresenceAfter;
mbuf_t gInputHead, gInputTail;

uint64_t hostNs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

bool validUnicastMac(const uint8_t m[6])
{
    static const uint8_t zero[6] = {};
    return memcmp(m, zero, 6) != 0 && (m[0] & 1u) == 0;
}

const uint8_t *airMacLocked()
{
    return (gHostRunning && validUnicastMac(gAirMac)) ? gAirMac : gMac;
}

void logStatsLocked(const char *reason)
{
    if (!gCore)
        return;
    const struct awdl_stats *s = awdl_core_stats(gCore);
    if (!s)
        return;
    if (!s->af_rx && !s->af_tx && !s->data_rx && !s->data_tx && !s->data_bad && !s->data_drop && !s->tx_refused)
        return;
    IOLog("ONEIOS AWDL: stats (%s): af_rx=%u af_tx=%u data_rx=%u data_tx=%u data_bad=%u data_drop=%u tx_refused=%u\n",
          reason, s->af_rx, s->af_tx, s->data_rx, s->data_tx, s->data_bad, s->data_drop, s->tx_refused);
    gLastStats = *s;
    gLastStatsNs = hostNs();
}

void maybeLogStatsLocked()
{
    if (!gCore || !gHostRunning)
        return;
    const uint64_t ns = hostNs();
    if (gLastStatsNs && ns - gLastStatsNs < 60000000000ULL)
        return;
    const struct awdl_stats *s = awdl_core_stats(gCore);
    if (!s)
        return;
    gLastStatsNs = ns;
    if (s->af_rx == gLastStats.af_rx && s->af_tx == gLastStats.af_tx && s->data_rx == gLastStats.data_rx &&
        s->data_tx == gLastStats.data_tx && s->data_bad == gLastStats.data_bad &&
        s->data_drop == gLastStats.data_drop && s->tx_refused == gLastStats.tx_refused)
        return;
    logStatsLocked("60s");
}

uint64_t nowTsf()
{
    const uint64_t ns = hostNs();
    if (!gClock.valid)
        awdl_tsf_clock_anchor(&gClock, ns / 1000, ns);
    return awdl_tsf_clock_now(&gClock, ns);
}

uint16_t defaultSocialFreq()
{
    if (gHostCaps.channels_mask & OW_AWDL_CH_149)
        return 5745;
    if (gHostCaps.channels_mask & OW_AWDL_CH_44)
        return 5220;
    return 2437;
}

uint16_t socialMaskFromHost(uint32_t hostMask)
{
    uint16_t m = 0;
    if (hostMask & OW_AWDL_CH_6)
        m |= 0x1u;
    if (hostMask & OW_AWDL_CH_44)
        m |= 0x2u;
    if (hostMask & OW_AWDL_CH_149)
        m |= 0x4u;
    return m;
}

bool validWonderFreq(uint16_t freq)
{
    return (freq == 2437 && (gHostCaps.channels_mask & OW_AWDL_CH_6)) ||
           (freq == 5220 && (gHostCaps.channels_mask & OW_AWDL_CH_44)) ||
           (freq == 5745 && (gHostCaps.channels_mask & OW_AWDL_CH_149));
}

// Tune Wonder to `freq` if running and currently on another channel. Called under gLock (oneios_wifi_send_msg only
// touches the virtio-net TX spinlock and never calls back into AWDL).
void tuneChannelLocked(uint16_t freq)
{
    if (!gHostRunning || !validWonderFreq(freq) || freq == gActiveFreq)
        return;
    ow_awdl_channel ch = {};
    ch.freq_mhz = freq;
    ch.dwell_us = 65536; // one 4-AW social slot hint for Wonder 1.6+ SET_CHANNEL_SCHEDULE_REQ
    if (oneios_wifi_send_msg(OW_AWDL_CHANNEL, &ch, sizeof ch) == 0)
        gActiveFreq = freq;
}

void syncSlotChannelLocked(uint64_t now)
{
    if (!gCore || !gHostRunning || !awdl_core_running(gCore))
        return;
    const struct awdl_chan *seq = awdl_core_sequence(gCore);
    if (!seq)
        return;
    const uint16_t aw = awdl_core_aw_seq(gCore, now);
    const unsigned slot = (aw / 4u) % AWDL_SEQ_SLOTS;
    const uint16_t freq = awdl_chan_freq(seq[slot]);
    if (validWonderFreq(freq))
        tuneChannelLocked(freq);
}

void armTimer(uint64_t tsf)
{
    if (!gTimer)
        return;
    const uint64_t host = tsf == UINT64_MAX ? UINT64_MAX : awdl_tsf_clock_host(&gClock, tsf);
    if (host == UINT64_MAX) {
        thread_call_cancel(gTimer);
        return;
    }
    const uint64_t minHost = hostNs() + 1000000ULL;
    uint64_t deadline = 0;
    uint64_t leeway = 0;
    nanoseconds_to_absolutetime(host < minHost ? minHost : host, &deadline);
    nanoseconds_to_absolutetime(1000000ULL, &leeway);
    thread_call_enter_delayed_with_leeway(gTimer, nullptr, deadline, leeway, THREAD_CALL_DELAY_LEEWAY);
}

void rearm()
{
    if (gCore && awdl_core_running(gCore)) {
        const uint64_t now = nowTsf();
        syncSlotChannelLocked(now);
        armTimer(awdl_core_timer(gCore, now));
    } else if (gTimer) {
        thread_call_cancel(gTimer);
    }
    if (gFacade.core)
        switch_a80211_awdl_refresh(&gFacade);
}

// ---- events to wifip2pd ---------------------------------------------------------------------------------------------
void wakeEventClient();

void postEvent(uint32_t event, const void *payload, uint32_t length)
{
    if (!gMonitoring)
        return;
    if (a80211_ring_post(&gRing, event, gName, payload, length)) {
        static unsigned said;
        if (said++ < 2)
            IOLog("ONEIOS AWDL: event ring full, event %u dropped (%u so far)\n", event, gRing.dropped);
        return;
    }
    if (gAsyncArmed && gAsyncClient == gEventClient)
        wakeEventClient();
}

// ---- core host callbacks (gLock held) -------------------------------------------------------------------------------
uint32_t awdlMtuLocked()
{
    const uint16_t maxFrame = gHostCaps.max_frame ? gHostCaps.max_frame : OW_AWDL_MAX_FRAME;
    return maxFrame >= 40u + kOneiOSAwdlMtuFull ? kOneiOSAwdlMtuFull : kOneiOSAwdlMtuFallback;
}

int hostTx(void *, const uint8_t *frame, size_t length, uint16_t freq, uint64_t stayUntil, int noAck)
{
    if (!gHostRunning || gHostError)
        return AWDL_TX_BUSY;
    const uint16_t maxFrame = gHostCaps.max_frame ? gHostCaps.max_frame : OW_AWDL_MAX_FRAME;
    if (length == 0 || length > maxFrame || sizeof(ow_awdl_tx) + length > OW_AWDL_MAX_PAYLOAD)
        return -1;

    uint16_t targetFreq = validWonderFreq(freq) ? freq : (gActiveFreq ? gActiveFreq : defaultSocialFreq());
    const uint64_t now = nowTsf();
    const uint64_t dwell = stayUntil > now ? stayUntil - now : 0;

    static uint8_t buf[OW_AWDL_MAX_PAYLOAD]; // serialised under gLock
    ow_awdl_tx hdr = {};
    hdr.freq_mhz = targetFreq;
    hdr.flags = static_cast<uint16_t>(noAck ? 1u : 0u);
    hdr.stay_us = static_cast<uint32_t>(dwell > UINT32_MAX ? UINT32_MAX : dwell);
    memcpy(buf, &hdr, sizeof hdr);
    memcpy(buf + sizeof hdr, frame, length);

    if (targetFreq != gActiveFreq)
        gActiveFreq = targetFreq;
    const int rc = oneios_wifi_send_msg(OW_AWDL_TX, buf, static_cast<uint16_t>(sizeof hdr + length));
    return rc == 0 ? 0 : AWDL_TX_BUSY;
}

void hostSchedule(void *, const struct awdl_chan seq[AWDL_SEQ_SLOTS], uint64_t anchorTsf)
{
    (void)anchorTsf;
    if (!gHostRunning || !seq)
        return;
    const uint64_t now = nowTsf();
    const uint16_t aw = awdl_core_aw_seq(gCore, now);
    const unsigned slot = (aw / 4u) % AWDL_SEQ_SLOTS;
    const uint16_t freq = awdl_chan_freq(seq[slot]);
    if (validWonderFreq(freq)) {
        tuneChannelLocked(freq);
        return;
    }
    for (unsigned i = 0; i < AWDL_SEQ_SLOTS; ++i) {
        const uint16_t f = awdl_chan_freq(seq[i]);
        if (validWonderFreq(f)) {
            tuneChannelLocked(f);
            return;
        }
    }
}

void retryPeerPresence()
{
    if (gRetryPresenceAfter && hostNs() >= gRetryPresenceAfter) {
        gRetryPresenceAfter = 0;
        thread_call_enter(gDeferred);
    }
}

void hostPeer(void *, const uint8_t address[6], int present, int8_t)
{
    if (present) {
        for (unsigned i = 0; i < AWDL_MAX_PEERS; ++i) {
            const auto *peer = awdl_core_peer(gCore, i);
            if (peer && !memcmp(peer->addr, address, sizeof peer->addr)) {
                ++gPeers[i].incarnation;
                break;
            }
        }
    }
    gPeerWork = true;
    thread_call_enter(gDeferred);
}

bool desiredPeer(unsigned index, OneiOSPeerIdentity &identity)
{
    const auto *peer = awdl_core_peer(gCore, index);
    if (!peer || !peer->reachable || !awdl_core_running(gCore) || gAddressChanging)
        return false;
    memcpy(identity.address, peer->addr, sizeof identity.address);
    identity.generation = switch_awdl_core_generation(gCore);
    identity.incarnation = gPeers[index].incarnation;
    identity.rssi = peer->rssi;
    return true;
}

void appendInput(mbuf_t &head, mbuf_t &tail, mbuf_t first, mbuf_t last)
{
    if (tail)
        mbuf_setnextpkt(tail, first);
    else
        head = first;
    tail = last;
}

void clearPeerInput(PeerSlot &slot)
{
    if (slot.head)
        mbuf_freem_list(slot.head);
    slot.head = slot.tail = nullptr;
    slot.count = 0;
}

void hostDeliver(void *, const uint8_t *eth, size_t length)
{
    if (!gIf || length < ETHER_HDR_LEN)
        return;
    const uint8_t *pkt = eth;
    const uint8_t *airMac = airMacLocked();
    if (memcmp(gMac, airMac, ETHER_ADDR_LEN) != 0 && length <= AWDL_MAX_FRAME) {
        static uint8_t rxBuf[AWDL_MAX_FRAME]; // serialised under gLock
        memcpy(rxBuf, eth, length);
        (void)oneios_awdl_nat_rx(rxBuf, length, gMac, airMac);
        pkt = rxBuf;
    }
    mbuf_t m = oneios_awdl_input_packet(pkt, length);
    if (!m) {
        ifnet_stat_increment_in(gIf, 0, 0, 1);
        return;
    }
    mbuf_pkthdr_setrcvif(m, gIf);
    const auto *source = gPeerWork ? awdl_core_find(gCore, pkt + ETHER_ADDR_LEN) : nullptr;
    if (source && source->reachable) {
        for (unsigned i = 0; i < AWDL_MAX_PEERS; ++i) {
            if (awdl_core_peer(gCore, i) != source)
                continue;
            OneiOSPeerIdentity desired = {};
            auto &slot = gPeers[i];
            if (!desiredPeer(i, desired) || slot.presence.ready(desired))
                break;
            if (slot.head && !slot.bufferedFor.same(desired))
                clearPeerInput(slot);
            if (slot.count < 8) {
                slot.bufferedFor = desired;
                appendInput(slot.head, slot.tail, m, m);
                ++slot.count;
            } else {
                mbuf_freem(m);
                ifnet_stat_increment_in(gIf, 0, 0, 1);
            }
            retryPeerPresence();
            return;
        }
    }
    appendInput(gInputHead, gInputTail, m, m);
}

void hostLog(void *, const char *line)
{
    IOLog("ONEIOS AWDL: %s\n", line);
}

void hostProbe(void *, const char *line)
{
    if (!gProbeEnabled || !line)
        return;
    IOLog("ONEIOS AWDL: %s\n", line);
}

void deliverPackets(ifnet_t ifp, mbuf_t input)
{
    for (mbuf_t m = input, next = nullptr; m; m = next) {
        next = mbuf_nextpkt(m);
        mbuf_setnextpkt(m, nullptr);
        const size_t length = mbuf_pkthdr_len(m);
        bpf_tap_in(ifp, DLT_EN10MB, m, nullptr, 0);
        mbuf_pkthdr_setheader(m, mbuf_data(m));
        mbuf_adj(m, ETHER_HDR_LEN);
        struct ifnet_stat_increment_param inc = {};
        inc.packets_in = 1;
        inc.bytes_in = static_cast<uint32_t>(length);
        (void)ifnet_input(ifp, m, &inc);
    }
}

void drain()
{
    IOLockLock(gLock);
    mbuf_t input = gInputHead;
    gInputHead = gInputTail = nullptr;
    ifnet_t ifp = gIf;
    const bool retained = input && ifp && !ifnet_reference(ifp);
    IOLockUnlock(gLock);
    if (retained) {
        deliverPackets(ifp, input);
        ifnet_release(ifp);
    } else if (input) {
        mbuf_freem_list(input);
    }
}

bool otherRoute(unsigned index, const OneiOSPeerIdentity &peer)
{
    for (unsigned i = 0; i < AWDL_MAX_PEERS; ++i) {
        const auto &p = gPeers[i].presence;
        if (i != index && p.installedRoute && !memcmp(p.installed.address, peer.address, sizeof peer.address))
            return true;
    }
    return false;
}

void deferredWork(thread_call_param_t, thread_call_param_t)
{
    IOLockLock(gLock);
    ifnet_t ifp = gIf;
    if (!ifp || ifnet_reference(ifp)) {
        IOLockUnlock(gLock);
        return;
    }
    bool failed = false;
    const PeerChange passes[] = {PeerChange::Remove, PeerChange::Add};
    for (PeerChange pass : passes) {
        for (unsigned i = 0; i < AWDL_MAX_PEERS && gIf == ifp; ++i) {
            auto &slot = gPeers[i];
            OneiOSPeerIdentity desired = {};
            const auto *want = desiredPeer(i, desired) ? &desired : nullptr;
            if (slot.head && (!want || !slot.bufferedFor.same(desired)))
                clearPeerInput(slot);
            const auto change = slot.presence.change(want);
            if (change != pass || (change == PeerChange::Add && otherRoute(i, desired)))
                continue;
            const auto request = change == PeerChange::Add ? desired : slot.presence.installed;
            IOLockUnlock(gLock);
            uint32_t flags = 0;
            const int error =
                oneios_awdl_neighbor_update(ifp, request.address, change == PeerChange::Add, request.rssi, &flags);
            IOLockLock(gLock);
            if (gIf != ifp)
                break;
            if (error && change == PeerChange::Add) {
                if (!failed && !gRetryPresenceAfter)
                    IOLog("ONEIOS AWDL: neighbor add failed (%d)\n", error);
                failed = true;
                continue;
            }
            if (error) {
                const uint8_t *a = request.address;
                IOLog("ONEIOS AWDL: neighbor remove failed (%d): %02x:%02x:%02x:%02x:%02x:%02x flags %#x\n",
                      error, a[0], a[1], a[2], a[3], a[4], a[5], flags);
            }
            want = desiredPeer(i, desired) ? &desired : nullptr;
            const int publish = slot.presence.complete(change, request, want);
            if (publish)
                a80211_awdl_peer(&gFacade, request.address, publish > 0, request.rssi);
            if (want && slot.presence.ready(desired) && slot.head && slot.bufferedFor.same(desired)) {
                appendInput(gInputHead, gInputTail, slot.head, slot.tail);
                slot.head = slot.tail = nullptr;
                slot.count = 0;
            }
        }
    }
    if (ifp == gIf) {
        gPeerWork = false;
        for (unsigned i = 0; i < AWDL_MAX_PEERS; ++i) {
            OneiOSPeerIdentity desired = {};
            if (gPeers[i].presence.change(desiredPeer(i, desired) ? &desired : nullptr) != PeerChange::None) {
                gPeerWork = true;
                break;
            }
        }
        if (failed)
            gRetryPresenceAfter = hostNs() + 1000000000ULL;
        else if (gPeerWork)
            thread_call_enter(gDeferred);
        else
            gRetryPresenceAfter = 0;
    }
    IOLockUnlock(gLock);
    ifnet_release(ifp);
    drain();
}

void timerFired(thread_call_param_t, thread_call_param_t)
{
    IOLockLock(gLock);
    rearm();
    maybeLogStatsLocked();
    IOLockUnlock(gLock);
    drain();
}

// ---- facade operations (gLock held) ---------------------------------------------------------------------------------
int opStart(void *)
{
    if (gAddressChanging)
        return EINPROGRESS;
    if (gHostRunning) {
        switch_awdl_core_radio_ready(gCore, 1);
        awdl_core_set_infra(gCore, gInfraFreq, nowTsf());
        return 0;
    }
    if (!gStartPending) {
        ow_awdl_enable en = {};
        en.enable = 1;
        en.freq_mhz = defaultSocialFreq();
        memcpy(en.mac, gMac, 6);
        gHostError = 0;
        if (oneios_wifi_send_msg(OW_AWDL_ENABLE, &en, sizeof en) != 0)
            return EAGAIN;
        gStartPending = true;
        gActiveFreq = en.freq_mhz;
        IOLog("ONEIOS AWDL: enabling Wonder on %u MHz\n", en.freq_mhz);
    }
    switch_awdl_core_radio_ready(gCore, 0);
    return EINPROGRESS;
}

int opActive(void *)
{
    return gHostRunning && !gHostError && gCore && awdl_core_running(gCore) && switch_awdl_core_ready(gCore);
}

void opStop(void *)
{
    if (gTimer)
        thread_call_cancel(gTimer);
    if (gCore) {
        logStatsLocked("stop");
        switch_awdl_core_radio_ready(gCore, 0);
    }
    if (gHostRunning || gStartPending) {
        ow_awdl_enable en = {};
        en.enable = 0;
        (void)oneios_wifi_send_msg(OW_AWDL_ENABLE, &en, sizeof en);
        IOLog("ONEIOS AWDL: disabling Wonder\n");
    }
    gHostRunning = false;
    __atomic_store_n(&gAwdlActive, 0, __ATOMIC_RELEASE);
    gStartPending = false;
    gHostError = 0;
    gActiveFreq = 0;
    memcpy(gAirMac, gMac, ETHER_ADDR_LEN);
    if (gCore)
        awdl_core_set_addr(gCore, gMac);
    oneios_awdl_tsf_map_reset(&gTsfMap);
    gPeerWork = true;
    if (gDeferred)
        thread_call_enter(gDeferred);
}

void opPost(void *, uint32_t event, const void *payload, uint32_t length)
{
    postEvent(event, payload, length);
}

void opLog(void *, const char *line)
{
    IOLog("ONEIOS AWDL: %s\n", line);
}

// ---- ifnet ----------------------------------------------------------------------------------------------------------
errno_t ifOutput(ifnet_t ifp, mbuf_t m)
{
    bpf_tap_out(ifp, DLT_EN10MB, m, nullptr, 0);
    const size_t length = mbuf_pkthdr_len(m);
    static uint8_t frame[AWDL_MAX_FRAME]; // under gSend + gLock
    int r = -1;
    IOLockLock(gSend);
    IOLockLock(gLock);
    if (ifp == gIf && !gAddressChanging && length >= ETHER_HDR_LEN && length <= sizeof frame - 64 && gCore &&
        !mbuf_copydata(m, 0, length, frame)) {
        (void)oneios_awdl_nat_tx(frame, length, gMac, airMacLocked());
        r = awdl_core_output(gCore, frame, length, nowTsf());
        rearm();
    }
    IOLockUnlock(gLock);
    IOLockUnlock(gSend);
    if (r)
        ifnet_stat_increment_out(ifp, 0, 0, 1);
    else
        ifnet_stat_increment_out(ifp, 1, static_cast<uint32_t>(length), 0);
    mbuf_freem(m);
    return 0;
}

int awdlRequest(ifnet_t ifp, bool set, apple80211req &rq)
{
    if (rq.req_len > kMaxRequest || (set && rq.req_len && !rq.req_data))
        return EINVAL;
    const uint32_t capacity = rq.req_len;
    uint8_t stackBuf[512];
    uint8_t *heapBuf = nullptr;
    uint8_t *data = nullptr;
    if (capacity > 0) {
        if (capacity <= sizeof stackBuf) {
            memset(stackBuf, 0, capacity);
            data = stackBuf;
        } else {
            heapBuf = static_cast<uint8_t *>(IOMallocZeroData(capacity));
            if (!heapBuf)
                return ENOMEM;
            data = heapBuf;
        }
    }
    int e = 0;
    if (set && capacity && rq.req_data)
        e = copyin(rq.req_data, data, capacity);
    uint32_t length = set ? capacity : 0;
    if (!e) {
        IOLockLock(gLock);
        if (ifp != gIf) {
            e = ENXIO;
        } else if (set && rq.req_type == A80211_IOC_COMPANION_SKYWALK_IF_CREATE) {
            e = EOPNOTSUPP;
        } else {
            e = a80211_awdl_request(&gFacade, static_cast<int>(set), rq.req_type, &rq.req_val, data, &length, capacity,
                                    nowTsf());
            if (!e && set && !gFacade.enabled) {
                gHostError = 0;
                gStartPending = false;
            }
            rearm();
        }
        IOLockUnlock(gLock);
    }
    if (!e && !set && length && rq.req_data)
        e = copyout(data, rq.req_data, length);
    if (!e && !set)
        rq.req_len = length;
    if (heapBuf)
        IOFreeData(heapBuf, capacity);
    drain();
    return e;
}

errno_t answerMedia(void *arg, int status)
{
    struct ifmediareq64 *m = static_cast<struct ifmediareq64 *>(arg);
    static const int media = IFM_IEEE80211 | IFM_AUTO; // wifip2pd: (ifm_active & 0xe0) == IFM_IEEE80211
    m->ifm_current = media;
    m->ifm_mask = 0;
    m->ifm_status = status;
    m->ifm_active = media;
    if (m->ifmu_ulist && m->ifm_count > 0 && copyout(&media, m->ifmu_ulist, sizeof media))
        return EFAULT;
    m->ifm_count = 1;
    return 0;
}

errno_t changeAddress(ifnet_t ifp, const uint8_t *mac)
{
    IOLockLock(gSend);
    IOLockLock(gLock);
    errno_t error = 0;
    const bool changed = memcmp(mac, gMac, ETHER_ADDR_LEN) != 0;
    mbuf_t oldInput = nullptr;
    IOService *svc = nullptr;
    if (ifp != gIf) {
        error = ENXIO;
    } else if (gAddressChanging) {
        error = EBUSY;
    } else if (changed) {
        gAddressChanging = true;
        // Keep awdl_core on Wonder's hardware vdev MAC while Wonder is running; NAT maps gMac <-> gAirMac.
        if (gCore && !gHostRunning)
            awdl_core_set_addr(gCore, mac);
        oldInput = gInputHead;
        gInputHead = gInputTail = nullptr;
        if (gFacade.core)
            switch_a80211_awdl_refresh(&gFacade);
    }
    IOLockUnlock(gLock);
    IOLockUnlock(gSend);
    if (error || !changed)
        return error;

    if (oldInput)
        mbuf_freem_list(oldInput);
    error = ifnet_set_lladdr(ifp, mac, ETHER_ADDR_LEN);

    IOLockLock(gLock);
    gAddressChanging = false;
    if (ifp == gIf) {
        if (!error) {
            memcpy(gMac, mac, ETHER_ADDR_LEN);
            if (!gHostRunning)
                memcpy(gAirMac, gMac, ETHER_ADDR_LEN);
            if (gService) {
                svc = gService;
                svc->retain();
            }
        } else if (gCore && !gHostRunning) {
            awdl_core_set_addr(gCore, gMac);
        }
        rearm();
    }
    IOLockUnlock(gLock);
    if (svc) {
        if (OSData *macProp = OSData::withBytes(mac, ETHER_ADDR_LEN)) {
            svc->setProperty("IOMACAddress", macProp);
            macProp->release();
        }
        svc->release();
    }
    drain();
    return error;
}

errno_t ifIoctl(ifnet_t ifp, unsigned long cmd, void *arg)
{
    switch (cmd) {
    case SIOCGA80211:
    case SIOCSA80211:
        return awdlRequest(ifp, cmd == SIOCSA80211, *static_cast<apple80211req *>(arg));
    case SIOCGIFMEDIA64: {
        IOLockLock(gLock);
        const bool ready = ifp == gIf && switch_a80211_awdl_active(&gFacade);
        IOLockUnlock(gLock);
        return answerMedia(arg, IFM_AVALID | (ready ? IFM_ACTIVE : 0u));
    }
    case SIOCSIFLLADDR: {
        const struct ifreq *ifr = static_cast<const struct ifreq *>(arg);
        if (ifr->ifr_addr.sa_len != ETHER_ADDR_LEN)
            return EINVAL;
        const uint8_t *mac = reinterpret_cast<const uint8_t *>(ifr->ifr_addr.sa_data);
        static const uint8_t zero[6] = {};
        if ((mac[0] & 1u) || !memcmp(mac, zero, sizeof zero))
            return EINVAL;
        return changeAddress(ifp, mac);
    }
    case SIOCSIFMTU: {
        const int mtu = static_cast<const struct ifreq *>(arg)->ifr_mtu;
        IOLockLock(gLock);
        const uint32_t maxMtu = awdlMtuLocked();
        IOLockUnlock(gLock);
        if (mtu <= 0 || static_cast<uint32_t>(mtu) > maxMtu)
            return EINVAL;
        return ifnet_set_mtu(ifp, static_cast<uint32_t>(mtu));
    }
    case SIOCSIFFLAGS:
    case SIOCADDMULTI:
    case SIOCDELMULTI:
    case SIOCSIFADDR:
    case SIOCSIFMEDIA:
        return 0;
    default: {
        static unsigned said;
        if (said++ < 8)
            IOLog("ONEIOS AWDL: %s ioctl %lx not handled\n", gName, cmd);
        return EOPNOTSUPP;
    }
    }
}

void ifDetached(ifnet_t ifp)
{
    ifnet_release(ifp);
}

void ifEventStub(ifnet_t, const struct kev_msg *)
{}

} // namespace

// ---- IOService and IOUserClient for wifip2pd ------------------------------------------------------------------------
class OneiOSAwdlUserClient : public IOUserClient {
    OSDeclareDefaultStructors(OneiOSAwdlUserClient);

public:
    static void wake(OSAsyncReference64 reference)
    {
        sendAsyncResult64(reference, kIOReturnSuccess, nullptr, 0);
    }

    IOReturn clientClose() override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;

private:
    static IOReturn passthrough(IOExternalMethodArguments *a);
};

OSDefineMetaClassAndStructors(OneiOSAwdlUserClient, IOUserClient);

namespace {
void wakeEventClient()
{
    OneiOSAwdlUserClient::wake(gAsync);
}
} // namespace

IOReturn OneiOSAwdlUserClient::clientClose()
{
    IOLockLock(gLock);
    if (gEventClient == this) {
        gMonitoring = false;
        gEventClient = nullptr;
    }
    if (gAsyncClient == this) {
        if (gAsyncArmed)
            releaseAsyncReference64(gAsync);
        gAsyncArmed = false;
        gAsyncClient = nullptr;
    }
    IOLockUnlock(gLock);
    terminate();
    return kIOReturnSuccess;
}

IOReturn OneiOSAwdlUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
    IOBufferMemoryDescriptor *md = type == 2 ? gStateMemory : nullptr;
    if (type == 1)
        md = gRingMemory;
    if (!md)
        return kIOReturnBadArgument;
    md->retain();
    *memory = md;
    *options = type == 1 ? kIOMapReadOnly : 0;
    return kIOReturnSuccess;
}

IOReturn OneiOSAwdlUserClient::passthrough(IOExternalMethodArguments *a)
{
    const uint32_t size = a->structureInputDescriptor ? static_cast<uint32_t>(a->structureInputDescriptor->getLength())
                                                      : a->structureInputSize;
    if (size < 0x30 + 8 || size > 0x40000)
        return kIOReturnBadArgument;
    uint8_t head[8];
    uint8_t trailer[0x28];
    if (a->structureInputDescriptor) {
        IOMemoryDescriptor *md = a->structureInputDescriptor;
        if (md->prepare() != kIOReturnSuccess)
            return kIOReturnVMError;
        const bool ok = md->readBytes(0, head, 8) == 8 && md->readBytes(size - 0x28, trailer, 0x28) == 0x28;
        md->complete();
        if (!ok)
            return kIOReturnVMError;
    } else {
        memcpy(head, a->structureInput, 8);
        memcpy(trailer, static_cast<const uint8_t *>(a->structureInput) + size - 0x28, 0x28);
    }
    uint32_t cmd = 0;
    int32_t type = 0;
    int32_t val = 0;
    memcpy(&cmd, head, 4);
    memcpy(&type, trailer + 0x10, 4);
    memcpy(&val, trailer + 0x14, 4);
    if (cmd != SIOCGA80211)
        return kIOReturnUnsupported;
    uint8_t out[512] = {};
    uint32_t length = 0;
    const uint32_t capacity = a->structureOutputSize < sizeof out ? a->structureOutputSize : sizeof out;
    IOLockLock(gLock);
    const int e = a80211_awdl_request(&gFacade, 0, type, &val, out, &length, capacity, nowTsf());
    IOLockUnlock(gLock);
    if (e)
        return kIOReturnUnsupported;
    memcpy(a->structureOutput, out, length);
    a->structureOutputSize = length;
    return kIOReturnSuccess;
}

IOReturn OneiOSAwdlUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a,
                                              IOExternalMethodDispatch *, OSObject *, void *)
{
    switch (selector) {
    case 0:
        return passthrough(a);
    case 1: // useIOUCWhenPossible: no, keep Apple80211RawGet/RawSet on the socket
    case 7: // isDKSupported: no
    case 5: // useIOUCEventPipe: yes
        if (a->structureOutputSize < 1 || !a->structureOutput)
            return kIOReturnBadArgument;
        *static_cast<uint8_t *>(a->structureOutput) = static_cast<uint8_t>(selector == 5);
        a->structureOutputSize = 1;
        return kIOReturnSuccess;
    case 3: { // start event monitoring
        IOLockLock(gLock);
        if (gEventClient && gEventClient != this) {
            IOLog("ONEIOS AWDL: a second event monitor on %s takes over the ring\n", gName);
            if (gAsyncArmed && gAsyncClient != this) {
                releaseAsyncReference64(gAsync);
                gAsyncArmed = false;
                gAsyncClient = nullptr;
            }
        }
        gEventClient = this;
        a80211_ring_init(&gRing, gRingMemory->getBytesNoCopy(), kRingSize,
                         static_cast<volatile uint32_t *>(gStateMemory->getBytesNoCopy()));
        gMonitoring = true;
        postEvent(A80211_M_AWDL_SYNC_STATE_CHANGED, nullptr, 0);
        if (switch_a80211_awdl_active(&gFacade)) {
            for (unsigned index = 0; index < AWDL_MAX_PEERS; ++index) {
                OneiOSPeerIdentity current = {};
                if (desiredPeer(index, current) && gPeers[index].presence.ready(current))
                    a80211_awdl_peer(&gFacade, current.address, 1, current.rssi);
            }
        }
        IOLockUnlock(gLock);
        return kIOReturnSuccess;
    }
    case 4: { // stop event monitoring
        IOLockLock(gLock);
        if (gEventClient == this) {
            gMonitoring = false;
            gEventClient = nullptr;
        }
        if (gAsyncClient == this) {
            if (gAsyncArmed)
                releaseAsyncReference64(gAsync);
            gAsyncArmed = false;
            gAsyncClient = nullptr;
        }
        IOLockUnlock(gLock);
        return kIOReturnSuccess;
    }
    case 2: { // arm async wake-up
        if (!a->asyncReference || a->asyncReferenceCount < kOSAsyncRef64Count)
            return kIOReturnBadArgument;
        IOLockLock(gLock);
        if (gAsyncArmed)
            releaseAsyncReference64(gAsync);
        bcopy(a->asyncReference, gAsync, sizeof(OSAsyncReference64));
        gAsyncArmed = true;
        gAsyncClient = this;
        if (gEventClient == this && gMonitoring && gRing.state &&
            __atomic_load_n(&gRing.state[0], __ATOMIC_ACQUIRE) != __atomic_load_n(&gRing.state[1], __ATOMIC_ACQUIRE))
            wakeEventClient();
        IOLockUnlock(gLock);
        return kIOReturnSuccess;
    }
    default:
        return kIOReturnUnsupported;
    }
}

class OneiOSAwdlInterface : public IOService {
    OSDeclareDefaultStructors(OneiOSAwdlInterface);

public:
    IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override
    {
        if (type != 0)
            return kIOReturnBadArgument;
        const bool entitled = IOTaskHasEntitlement(task, ONEIOS_A80211_AWDL_CLIENT_ENTITLEMENT);
        const bool admin = IOUserClient::clientHasPrivilege(security, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
        if (!entitled && !admin)
            return kIOReturnNotPrivileged;
        OneiOSAwdlUserClient *client = OSTypeAlloc(OneiOSAwdlUserClient);
        if (!client || !client->initWithTask(task, security, type, properties)) {
            OSSafeReleaseNULL(client);
            return kIOReturnNoMemory;
        }
        if (!client->attach(this)) {
            client->release();
            return kIOReturnError;
        }
        if (!client->start(this)) {
            client->detach(this);
            client->release();
            return kIOReturnError;
        }
        *handler = client;
        return kIOReturnSuccess;
    }
};

OSDefineMetaClassAndStructors(OneiOSAwdlInterface, IOService);

namespace {

void publishService()
{
    OneiOSAwdlInterface *s = OSTypeAlloc(OneiOSAwdlInterface);
    IOService *platform = IOService::getPlatform();
    if (!s || !platform || !s->init()) {
        OSSafeReleaseNULL(s);
        IOLog("ONEIOS AWDL: no registry entry for %s\n", gName);
        return;
    }
    s->setName(gName);
    s->setProperty("IOInterfaceName", gName);
    s->setProperty("BSD Name", gName);
    s->setProperty("IOInterfaceNamePrefix", "awdl");
    s->setProperty("IO80211InterfaceRole", ONEIOS_A80211_AWDL_ROLE);
    s->setProperty("IO80211VirtualInterfaceRole", ONEIOS_A80211_AWDL_VIRTUAL_ROLE);
    s->setProperty("NativeSandboxGrantProcess", ONEIOS_A80211_AWDL_CLIENT_PROCESS);
    if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(gUnit), 32)) {
        s->setProperty("IOInterfaceUnit", n);
        n->release();
    }
    if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(IFT_ETHER), 32)) {
        s->setProperty("IOInterfaceType", n);
        n->release();
    }
    if (OSData *mac = OSData::withBytes(gMac, 6)) {
        s->setProperty("IOMACAddress", mac);
        mac->release();
    }
    if (!s->attach(platform)) {
        s->release();
        IOLog("ONEIOS AWDL: registry entry for %s did not attach\n", gName);
        return;
    }
    if (!s->start(platform)) {
        s->detach(platform);
        s->release();
        IOLog("ONEIOS AWDL: registry entry for %s did not start\n", gName);
        return;
    }
    s->registerService();
    gService = s;
}

void createInterface(thread_call_param_t, thread_call_param_t)
{
    struct ifnet_init_eparams p = {};
    p.ver = IFNET_INIT_CURRENT_VERSION;
    p.len = sizeof p;
    p.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO;
    p.name = "awdl";
    p.unit = gUnit;
    p.family = IFNET_FAMILY_ETHERNET;
    p.subfamily = IFNET_SUBFAMILY_WIFI;
    p.type = IFT_ETHER;
    p.output = ifOutput;
    p.demux = ether_demux;
    p.add_proto = ether_add_proto;
    p.del_proto = ether_del_proto;
    p.check_multi = ether_check_multi;
    p.framer = ether_frameout;
    p.ioctl = ifIoctl;
    p.event = ifEventStub;
    p.detach = ifDetached;
    static const uint8_t bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    p.broadcast_addr = bcast;
    p.broadcast_len = 6;
    ifnet_t ifp = nullptr;
    errno_t e = ifnet_allocate_extended(&p, &ifp);
    if (e || !ifp) {
        IOLog("ONEIOS AWDL: %s allocation failed (%d)\n", gName, e);
        gCreating = false;
        return;
    }
    IOLockLock(gLock);
    const uint32_t mtu = awdlMtuLocked();
    IOLockUnlock(gLock);
    ifnet_set_mtu(ifp, mtu);
    ifnet_set_flags(ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xffff);
    ifnet_set_baudrate(ifp, 300000000ULL);
    ifnet_set_hdrlen(ifp, ETHER_HDR_LEN);
    ifnet_set_addrlen(ifp, ETHER_ADDR_LEN);
    ifnet_set_eflags(ifp, IFEF_AWDL, IFEF_AWDL); // XNU sets LOCALNET_PRIVATE, IPV6_ND6ALT, RESTRICTED_RECV
    e = ifnet_attach(ifp, nullptr);
    if (e) {
        IOLog("ONEIOS AWDL: %s attach failed (%d)\n", gName, e);
        ifnet_release(ifp);
        gCreating = false;
        return;
    }
    ifnet_set_lladdr(ifp, gMac, 6);
    bpf_attach(ifp, DLT_EN10MB, ETHER_HDR_LEN, nullptr, nullptr);
    ifnet_set_flags(ifp, IFF_RUNNING, IFF_RUNNING);
    IOLockLock(gLock);
    gIf = ifp;
    gCreating = false;
    IOLockUnlock(gLock);
    publishService();
    IOLog("ONEIOS AWDL: %s created (%02x:%02x:%02x:%02x:%02x:%02x, MTU %u)\n", gName, gMac[0], gMac[1], gMac[2], gMac[3],
          gMac[4], gMac[5], mtu);
}

static_assert(A80211_IFF_BROADCAST == IFF_BROADCAST && A80211_IFF_SIMPLEX == IFF_SIMPLEX &&
              A80211_IFF_MULTICAST == IFF_MULTICAST && A80211_IFM_AVALID == IFM_AVALID);

errno_t downOutput(ifnet_t ifp, mbuf_t m)
{
    ifnet_stat_increment_out(ifp, 0, 0, 1);
    mbuf_freem(m);
    return ENETDOWN;
}

errno_t downIoctl(ifnet_t, unsigned long cmd, void *arg)
{
    switch (cmd) {
    case SIOCGIFMEDIA64:
        return answerMedia(arg, a80211_awdl_down_media_status());
    case SIOCSIFFLAGS:
    case SIOCSIFMTU:
    case SIOCADDMULTI:
    case SIOCDELMULTI:
    case SIOCSIFADDR:
        return 0;
    default:
        return EOPNOTSUPP;
    }
}

void createDownInterface(thread_call_param_t, thread_call_param_t)
{
    struct a80211_awdl_down_if d;
    if (a80211_awdl_down_if(gStationMac, &d)) {
        IOLog("ONEIOS AWDL: down awdl0 not made: invalid station address\n");
        return;
    }
    struct ifnet_init_eparams p = {};
    p.ver = IFNET_INIT_CURRENT_VERSION;
    p.len = sizeof p;
    p.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO;
    p.name = "awdl";
    p.unit = 0;
    p.family = IFNET_FAMILY_ETHERNET;
    p.subfamily = IFNET_SUBFAMILY_WIFI;
    p.type = IFT_ETHER;
    p.output = downOutput;
    p.demux = ether_demux;
    p.add_proto = ether_add_proto;
    p.del_proto = ether_del_proto;
    p.check_multi = ether_check_multi;
    p.framer = ether_frameout;
    p.ioctl = downIoctl;
    p.event = ifEventStub;
    p.detach = ifDetached;
    static const uint8_t bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    p.broadcast_addr = bcast;
    p.broadcast_len = 6;
    ifnet_t ifp = nullptr;
    errno_t e = ifnet_allocate_extended(&p, &ifp);
    if (e || !ifp) {
        IOLog("ONEIOS AWDL: down awdl0 allocation failed (%d)\n", e);
        return;
    }
    ifnet_set_mtu(ifp, d.mtu);
    ifnet_set_flags(ifp, d.if_flags, 0xffff);
    ifnet_set_hdrlen(ifp, ETHER_HDR_LEN);
    ifnet_set_addrlen(ifp, ETHER_ADDR_LEN);
    ifnet_set_eflags(ifp, IFEF_AWDL, IFEF_AWDL);
    e = ifnet_attach(ifp, nullptr);
    if (e) {
        IOLog("ONEIOS AWDL: down awdl0 attach failed (%d)\n", e);
        ifnet_release(ifp);
        return;
    }
    ifnet_set_lladdr(ifp, d.lladdr, 6);
    bpf_attach(ifp, DLT_EN10MB, ETHER_HDR_LEN, nullptr, nullptr);
    IOLog("ONEIOS AWDL: awdl0 present and down (%02x:%02x:%02x:%02x:%02x:%02x): Wonder AWDL unavailable\n",
          d.lladdr[0], d.lladdr[1], d.lladdr[2], d.lladdr[3], d.lladdr[4], d.lladdr[5]);
}

void scheduleDownInterface()
{
    if (__atomic_exchange_n(&gDownScheduled, true, __ATOMIC_ACQ_REL))
        return;
    gDownCreate = thread_call_allocate(createDownInterface, nullptr);
    if (gDownCreate)
        thread_call_enter(gDownCreate);
}

bool allocateStack()
{
    if (gStackReady)
        return true;
    gLock = IOLockAlloc();
    gSend = gLock ? IOLockAlloc() : nullptr;
    gCore = gSend ? static_cast<awdl_core *>(IOMallocZero(awdl_core_size())) : nullptr;
    gTimer = gCore ? thread_call_allocate_with_priority(timerFired, nullptr, THREAD_CALL_PRIORITY_HIGH) : nullptr;
    gDeferred = gTimer ? thread_call_allocate_with_options(deferredWork, nullptr, THREAD_CALL_PRIORITY_HIGH,
                                                           THREAD_CALL_OPTIONS_ONCE) : nullptr;
    gCreate = gDeferred ? thread_call_allocate(createInterface, nullptr) : nullptr;
    if (!gCreate) {
        if (gDeferred) { thread_call_free(gDeferred); gDeferred = nullptr; }
        if (gTimer) { thread_call_free(gTimer); gTimer = nullptr; }
        if (gCore) { IOFree(gCore, awdl_core_size()); gCore = nullptr; }
        if (gSend) { IOLockFree(gSend); gSend = nullptr; }
        if (gLock) { IOLockFree(gLock); gLock = nullptr; }
        return false;
    }
    gStackReady = true;
    return true;
}

void initCoreLocked()
{
    awdl_config cfg;
    awdl_config_default(&cfg, gMac);
    cfg.backend = AWDL_BACKEND_SOFT;
    cfg.country[0] = gCountry[0];
    cfg.country[1] = gCountry[1];
    awdl_host host = {};
    host.tx = hostTx;
    host.schedule = hostSchedule;
    host.peer = hostPeer;
    host.deliver = hostDeliver;
    host.log = hostLog;
    if (gProbeEnabled)
        host.probe = hostProbe;
    awdl_core_init(gCore, &host, &cfg);
    switch_awdl_core_set_channels(gCore, socialMaskFromHost(gHostCaps.channels_mask), nowTsf());
    switch_awdl_core_radio_ready(gCore, 0);
}

} // namespace

// ---- public C API called by OneiOSWifi.cpp --------------------------------------------------------------------------
extern "C" void oneios_awdl_init(const uint8_t mac[6], const char country[2])
{
    uint32_t enabled = 1;
    PE_parse_boot_argn("oneios-awdl", &enabled, sizeof enabled);
    PE_parse_boot_argn("oneios-awdl-probe", &gProbeEnabled, sizeof gProbeEnabled);
    memcpy(gStationMac, mac, 6);
    memcpy(gMac, mac, 6);
    // Derive a locally administered AWDL address from wlan0's MAC until wifip2pd sets one via VIRTUAL_IF_CREATE or
    // SIOCSIFLLADDR.
    gMac[0] = static_cast<uint8_t>((gMac[0] | 0x02u) & ~0x01u);
    memcpy(gAirMac, gMac, 6);
    if (country && country[0] >= 'A' && country[0] <= 'Z' && country[1] >= 'A' && country[1] <= 'Z') {
        gCountry[0] = country[0];
        gCountry[1] = country[1];
    }
    if (!enabled) {
        gBootDisabled = true;
        __atomic_store_n(&gCapable, 0, __ATOMIC_RELEASE);
        IOLog("ONEIOS AWDL: off (oneios-awdl=0)\n");
        scheduleDownInterface();
        return;
    }
    if (!allocateStack()) {
        __atomic_store_n(&gCapable, 0, __ATOMIC_RELEASE);
        IOLog("ONEIOS AWDL: off: no memory for the AWDL stack\n");
        scheduleDownInterface();
        return;
    }
}

extern "C" int oneios_awdl_capable(void)
{
    return __atomic_load_n(&gCapable, __ATOMIC_ACQUIRE) > 0 ? 1 : 0;
}

extern "C" int oneios_awdl_active(void)
{
    return __atomic_load_n(&gAwdlActive, __ATOMIC_ACQUIRE) != 0 ? 1 : 0;
}

extern "C" uint32_t oneios_awdl_infra_freq(void)
{
    return __atomic_load_n(&gInfraFreqAtomic, __ATOMIC_ACQUIRE);
}

extern "C" void oneios_awdl_set_infra(uint16_t freq_mhz)
{
    __atomic_store_n(&gInfraFreqAtomic, static_cast<uint32_t>(freq_mhz), __ATOMIC_RELEASE);
    if (!gLock)
        return;
    IOLockLock(gLock);
    gInfraFreq = freq_mhz;
    if (gCore && awdl_core_running(gCore))
        awdl_core_set_infra(gCore, freq_mhz, nowTsf());
    IOLockUnlock(gLock);
}

extern "C" void oneios_awdl_set_country(const char country[2])
{
    if (!country || country[0] < 'A' || country[0] > 'Z' || country[1] < 'A' || country[1] > 'Z')
        return;
    if (!gLock) {
        gCountry[0] = country[0];
        gCountry[1] = country[1];
        return;
    }
    IOLockLock(gLock);
    gCountry[0] = country[0];
    gCountry[1] = country[1];
    if (gCore)
        awdl_core_set_country(gCore, gCountry);
    IOLockUnlock(gLock);
}

extern "C" void oneios_awdl_host_caps(const struct ow_awdl_caps *caps)
{
    if (!caps || gBootDisabled || !gLock)
        return;
    IOLockLock(gLock);
    gHostCaps = *caps;
    const bool ok = caps->capable != 0 && socialMaskFromHost(caps->channels_mask) != 0;
    if (ok) {
        if (!gCoreInitialized) {
            initCoreLocked();
            gCoreInitialized = true;
        } else if (gCore) {
            switch_awdl_core_set_channels(gCore, socialMaskFromHost(gHostCaps.channels_mask), nowTsf());
        }
        __atomic_store_n(&gCapable, 1, __ATOMIC_RELEASE);
        IOLog("ONEIOS AWDL: available via Wonder (channels mask 0x%x, max frame %u B, MTU %u)\n",
              static_cast<unsigned>(caps->channels_mask), caps->max_frame, awdlMtuLocked());
    } else {
        __atomic_store_n(&gCapable, 0, __ATOMIC_RELEASE);
        IOLog("ONEIOS AWDL: unavailable on host (capable=%u mask=0x%x)\n",
              static_cast<unsigned>(caps->capable), static_cast<unsigned>(caps->channels_mask));
    }
    IOLockUnlock(gLock);
    if (!ok)
        scheduleDownInterface();
}

extern "C" void oneios_awdl_host_state(const struct ow_awdl_state *st)
{
    if (!st || !gLock)
        return;
    mbuf_t oldInput = nullptr;

    IOLockLock(gLock);
    gStartPending = false;
    gHostError = st->error;
    const bool wasRunning = gHostRunning;
    gHostRunning = st->running != 0 && st->error == 0;
    __atomic_store_n(&gAwdlActive, gHostRunning ? 1 : 0, __ATOMIC_RELEASE);
    if (!gHostRunning || !wasRunning)
        oneios_awdl_tsf_map_reset(&gTsfMap);
    if (st->freq_mhz)
        gActiveFreq = st->freq_mhz;
    if (gHostRunning && st->tsf_us)
        (void)oneios_awdl_tsf_map_sample(&gTsfMap, &gClock, st->tsf_us, hostNs());

    if (gHostRunning) {
        // Adopt Wonder's hardware PASSTHRU vdev MAC ONLY for over-the-air awdl_core frames (so WCN7851 auto-ACKs
        // unicast frames). Never overwrite awdl0's lladdr/IPv6 behind wifip2pd's back — wifip2pd enforces its own
        // MAC/IPv6 and resets awdl0's link-local on mismatch, which drops incoming peer TCP packets. Instead,
        // oneios_awdl_nat_{tx,rx} statelessly translates gMac <-> gAirMac and their EUI-64 link-locals at awdl0.
        const uint8_t *wantAir = validUnicastMac(st->mac) ? st->mac : gMac;
        if (memcmp(wantAir, gAirMac, ETHER_ADDR_LEN) != 0) {
            memcpy(gAirMac, wantAir, ETHER_ADDR_LEN);
            oldInput = gInputHead;
            gInputHead = gInputTail = nullptr;
        }
        if (gCore) {
            awdl_core_set_addr(gCore, gAirMac);
            switch_awdl_core_radio_ready(gCore, 1);
            awdl_core_set_infra(gCore, gInfraFreq, nowTsf());
        }
        if (gFacade.core && gFacade.enabled)
            (void)switch_a80211_awdl_resume(&gFacade, nowTsf());
        rearm();
        gLastStatsNs = hostNs();
        IOLog("ONEIOS AWDL: Wonder active on %u MHz (vdev %02x:%02x:%02x:%02x:%02x:%02x, awdl0 %02x:%02x:%02x:%02x:%02x:%02x%s)\n",
              gActiveFreq, gAirMac[0], gAirMac[1], gAirMac[2], gAirMac[3], gAirMac[4], gAirMac[5], gMac[0], gMac[1],
              gMac[2], gMac[3], gMac[4], gMac[5], memcmp(gAirMac, gMac, ETHER_ADDR_LEN) ? ", link-local NAT" : "");
    } else {
        if (gCore) {
            if (wasRunning)
                logStatsLocked("host-stop");
            switch_awdl_core_radio_ready(gCore, 0);
            memcpy(gAirMac, gMac, ETHER_ADDR_LEN);
            awdl_core_set_addr(gCore, gMac);
        }
        if (gFacade.core)
            switch_a80211_awdl_suspend(&gFacade);
        if (st->error)
            IOLog("ONEIOS AWDL: Wonder stopped (error %d)\n", st->error);
    }
    IOLockUnlock(gLock);

    if (oldInput)
        mbuf_freem_list(oldInput);
    drain();
}

extern "C" void oneios_awdl_host_tx_done(const struct ow_awdl_tx_done *done)
{
    if (!done || !gLock)
        return;
    IOLockLock(gLock);
    if (gCore && gHostRunning && awdl_core_running(gCore)) {
        // Never anchor gClock from done->tsf_us: xnuhost populates it from the last RX frame's radiotap TSFT, which
        // can be seconds stale and lives in WCN7851's hardware TSF epoch rather than guest mach_absolute_time().
        const uint64_t now = nowTsf();
        enum switch_awdl_tx_outcome outcome = SWITCH_AWDL_TX_FAILED;
        switch (done->outcome) {
        case OW_AWDL_TX_ACKED:
            outcome = SWITCH_AWDL_TX_ACKED;
            break;
        case OW_AWDL_TX_UNACKED:
            outcome = SWITCH_AWDL_TX_UNACKED;
            break;
        case OW_AWDL_TX_EXPIRED:
            outcome = SWITCH_AWDL_TX_EXPIRED;
            break;
        case OW_AWDL_TX_CANCELLED:
            outcome = SWITCH_AWDL_TX_CANCELLED;
            break;
        default:
            outcome = SWITCH_AWDL_TX_FAILED;
            break;
        }
        switch_awdl_core_tx_done(gCore, done->token, outcome, now, now);
        switch_awdl_core_tx_ready(gCore, now);
        rearm();
    }
    IOLockUnlock(gLock);
    drain();
}

extern "C" void oneios_awdl_host_rx(const struct ow_awdl_rx *rx, const uint8_t *mpdu, size_t len)
{
    if (!rx || !mpdu || len < 24 || !gLock)
        return;
    IOLockLock(gLock);
    if (gCore && gHostRunning && awdl_core_running(gCore)) {
        const uint64_t ns = hostNs();
        const uint64_t rxTsf = ((rx->flags & OW_AWDL_RX_HAS_TSF) && rx->tsf_us)
                                   ? oneios_awdl_tsf_map_sample(&gTsfMap, &gClock, rx->tsf_us, ns)
                                   : nowTsf();
        const struct awdl_rx_meta meta = {
            rxTsf,
            rx->freq_mhz ? rx->freq_mhz : gActiveFreq,
            (rx->flags & OW_AWDL_RX_HAS_RSSI) ? rx->rssi_dbm : static_cast<int8_t>(-60),
        };
        const int service = awdl_core_rx(gCore, mpdu, len, &meta);
        if (service && gMonitoring) {
            static uint8_t event[A80211_RING_MAX_PAYLOAD];
            const size_t size = switch_a80211_awdl_action_rx(event, sizeof event, mpdu, len, &meta);
            if (size)
                postEvent(A80211_M_AWDL_ACTION_FRAME_RX, event, static_cast<uint32_t>(size));
        }
        retryPeerPresence();
        rearm();
    }
    IOLockUnlock(gLock);
    drain();
}

extern "C" int oneios_awdl_vif_create(void *payload, size_t length)
{
    if (!payload || length < sizeof(a80211_virt_if_create))
        return EINVAL;
    a80211_virt_if_create *r = static_cast<a80211_virt_if_create *>(payload);
    if (r->role != A80211_VIF_ROLE_AWDL || !oneios_awdl_capable() || !gLock)
        return EOPNOTSUPP;
    if (r->mac[0] & 1u)
        return EINVAL;
    IOLockLock(gLock);
    if (!gIf && !gCreating) {
        gUnit = r->unit < 8 ? r->unit : 0;
        snprintf(gName, sizeof gName, "awdl%u", gUnit);
        static const uint8_t zero[6] = {};
        if (memcmp(r->mac, zero, 6))
            memcpy(gMac, r->mac, 6);
        memcpy(gAirMac, gMac, 6);
        awdl_core_set_addr(gCore, gMac);
        uint8_t caps[12] = {0x4c, 0x46, 0x0a, 0, 0x01}; // en0 caps plus bit 32 (AWDL)
        const a80211_awdl_ops ops = {nullptr, opStart, opStop, opPost, opLog, opActive};
        a80211_awdl_init(&gFacade, gCore, &ops, gName, "en0", caps);
        if (!gRingMemory)
            gRingMemory = IOBufferMemoryDescriptor::withOptions(kSharedOptions, kRingSize, PAGE_SIZE);
        if (!gStateMemory)
            gStateMemory = IOBufferMemoryDescriptor::withOptions(kSharedOptions, PAGE_SIZE, PAGE_SIZE);
        if (!gRingMemory || !gStateMemory) {
            IOLockUnlock(gLock);
            IOLog("ONEIOS AWDL: no memory for the event ring\n");
            return ENOMEM;
        }
        a80211_ring_init(&gRing, gRingMemory->getBytesNoCopy(), kRingSize,
                         static_cast<volatile uint32_t *>(gStateMemory->getBytesNoCopy()));
        gCreating = true;
        thread_call_enter(gCreate);
    }
    memset(r->bsd_name, 0, sizeof r->bsd_name);
    strlcpy(r->bsd_name, gName, sizeof r->bsd_name);
    IOLockUnlock(gLock);
    return 0;
}

extern "C" int oneios_awdl_vif_delete(const void *payload, size_t length)
{
    if (!payload || length < sizeof(a80211_virt_if_delete) || !oneios_awdl_capable() || !gLock)
        return EOPNOTSUPP;
    const a80211_virt_if_delete *d = static_cast<const a80211_virt_if_delete *>(payload);
    IOLockLock(gLock);
    if (!gIf || strncmp(d->name, gName, sizeof d->name)) {
        IOLockUnlock(gLock);
        return ENXIO;
    }
    awdl_core_stop(gCore);
    opStop(nullptr);
    gFacade.enabled = 0;
    rearm();
    ifnet_t ifp = gIf;
    gIf = nullptr;
    for (auto &slot : gPeers) {
        clearPeerInput(slot);
        slot.presence = {};
    }
    mbuf_t oldInput = gInputHead;
    gInputHead = gInputTail = nullptr;
    gPeerWork = false;
    gRetryPresenceAfter = 0;
    IOService *s = gService;
    gService = nullptr;
    IOLockUnlock(gLock);
    if (oldInput)
        mbuf_freem_list(oldInput);
    if (s) {
        s->terminate();
        s->release();
    }
    ifnet_detach(ifp);
    IOLog("ONEIOS AWDL: %s deleted\n", gName);
    return 0;
}

extern "C" int oneios_awdl_vif_state(const void *payload, size_t length)
{
    if (!gLock)
        return ENXIO;
    IOLockLock(gLock);
    const int status = gIf ? switch_a80211_awdl_parent_state(&gFacade, payload, length) : ENXIO;
    IOLockUnlock(gLock);
    return status;
}
