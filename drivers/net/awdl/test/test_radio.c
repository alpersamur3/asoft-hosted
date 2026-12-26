/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Ported from brunostjohn/ios-on-switch-lmao (drivers/SwitchWLAN/awdl/test/test_radio.c, BSD-2-Clause-Patent).
 */
#include "../awdl.h"
#include "../awdl_apple80211.h"
#include "../awdl_radio.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int test_failures;
#define RCHECK(condition)                                                        \
    do {                                                                         \
        if (!(condition)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            ++test_failures;                                                     \
        }                                                                        \
    } while (0)

static struct {
    int result, calls, accepted, starts, start_error;
    int async_schedule, schedules, pending, cancelled;
    uint16_t sequence[AWDL_TXQ_FRAMES + 16];
    uint8_t marker[AWDL_TXQ_FRAMES + 16], attempted[AWDL_MAX_FRAME], late[6];
    size_t attempted_bytes;
    uint64_t data_deadline;
    struct awdl_core *core;
} switch_radio_test;

static int switch_radio_tx(void *ctx, const uint8_t *frame, size_t len, uint16_t freq, uint64_t stay, int no_ack)
{
    (void)ctx;
    (void)freq;
    (void)no_ack;
    if ((frame[0] & 0x0c) != 8)
        return 0;
    if (switch_radio_test.async_schedule && !switch_awdl_core_ready(switch_radio_test.core))
        return AWDL_TX_BUSY;
    ++switch_radio_test.calls;
    switch_radio_test.data_deadline = stay;
    memcpy(switch_radio_test.attempted, frame, len);
    switch_radio_test.attempted_bytes = len;
    if (!memcmp(frame + 4, switch_radio_test.late, 6))
        return AWDL_TX_LATE;
    if (!switch_radio_test.result) {
        switch_radio_test.pending++;
        uint8_t ether[AWDL_MAX_FRAME];
        uint16_t seq;
        const size_t bytes = awdl_data_decap(frame, len, ether, sizeof ether, &seq, NULL);
        RCHECK(bytes >= 15);
        const unsigned i = (unsigned)switch_radio_test.accepted++;
        if (i < sizeof switch_radio_test.sequence / sizeof switch_radio_test.sequence[0]) {
            switch_radio_test.sequence[i] = seq;
            switch_radio_test.marker[i] = ether[14];
        }
    }
    return switch_radio_test.result;
}

static void switch_radio_schedule(void *ctx, const struct awdl_chan seq[AWDL_SEQ_SLOTS], uint64_t anchor)
{
    (void)ctx;
    (void)seq;
    (void)anchor;
    if (!switch_radio_test.async_schedule)
        return;
    switch_radio_test.schedules++;
    switch_radio_test.cancelled += switch_radio_test.pending;
    switch_radio_test.pending = 0;
    switch_awdl_core_radio_ready(switch_radio_test.core, 0);
}

static struct awdl_core *switch_radio_core(void)
{
    const uint8_t address[6] = {2, 1, 2, 3, 4, 5};
    struct awdl_config config;
    awdl_config_default(&config, address);
    config.backend = AWDL_BACKEND_SOFT;
    struct awdl_host host = {0};
    host.tx = switch_radio_tx;
    host.schedule = switch_radio_schedule;
    struct awdl_core *core = calloc(1, awdl_core_size());
    RCHECK(core && awdl_core_init(core, &host, &config) == 0);
    switch_radio_test.core = core;
    struct awdl_chan seq[AWDL_SEQ_SLOTS];
    for (unsigned i = 0; i < AWDL_SEQ_SLOTS; ++i)
        seq[i] = (struct awdl_chan){6, 81};
    awdl_core_set_sequence(core, seq, 0);
    return core;
}

static void switch_test_backpressure(void)
{
    memset(&switch_radio_test, 0, sizeof switch_radio_test);
    struct awdl_core *core = switch_radio_core();
    awdl_core_start(core, 1000);
    uint8_t ether[64] = {0x33, 0x33, 0, 0, 0, 1, 2, 1, 2, 3, 4, 5, 0x86, 0xdd, 0xa1};
    switch_radio_test.result = AWDL_TX_BUSY;
    RCHECK(!awdl_core_output(core, ether, sizeof ether, 1000));
    const size_t bytes = switch_radio_test.attempted_bytes;
    uint8_t first[AWDL_MAX_FRAME];
    memcpy(first, switch_radio_test.attempted, bytes);
    ether[14] = 0xb2;
    RCHECK(!awdl_core_output(core, ether, sizeof ether, 1000));
    RCHECK(switch_radio_test.calls == 1);
    switch_awdl_core_tx_ready(core, 1100);
    RCHECK(switch_radio_test.calls == 2 && switch_radio_test.attempted_bytes == bytes &&
           !memcmp(first, switch_radio_test.attempted, bytes));
    switch_radio_test.result = 0;
    switch_awdl_core_tx_ready(core, 1200);
    RCHECK(switch_radio_test.accepted == 2 && switch_radio_test.sequence[0] == 0 &&
           switch_radio_test.sequence[1] == 1 && switch_radio_test.marker[0] == 0xa1 &&
           switch_radio_test.marker[1] == 0xb2);
    switch_radio_test.result = -7;
    RCHECK(awdl_core_output(core, ether, sizeof ether, 1200) == -7);
    switch_radio_test.result = 0;
    RCHECK(!awdl_core_output(core, ether, sizeof ether, 1200));
    RCHECK(switch_radio_test.sequence[2] == 2);
    switch_radio_test.result = AWDL_TX_BUSY;
    for (unsigned i = 0; i < AWDL_TXQ_FRAMES; ++i) {
        ether[14] = (uint8_t)i;
        RCHECK(!awdl_core_output(core, ether, sizeof ether, 1300));
    }
    RCHECK(awdl_core_output(core, ether, sizeof ether, 1300) < 0);
    const int calls = switch_radio_test.calls;
    switch_awdl_core_radio_ready(core, 0);
    RCHECK(!switch_awdl_core_ready(core) && awdl_core_timer(core, 1300) == UINT64_MAX);
    switch_awdl_core_tx_ready(core, 1400);
    RCHECK(switch_radio_test.calls == calls);
    switch_awdl_core_radio_ready(core, 1);
    switch_radio_test.result = 0;
    switch_awdl_core_tx_ready(core, 1500);
    RCHECK(switch_radio_test.accepted == 3 + AWDL_TXQ_FRAMES);
    for (unsigned i = 0; i < AWDL_TXQ_FRAMES; ++i)
        RCHECK(switch_radio_test.sequence[i + 3] == i + 3 && switch_radio_test.marker[i + 3] == i);
    RCHECK(!awdl_core_output(core, ether, sizeof ether, 1500));
    RCHECK(switch_radio_test.sequence[3 + AWDL_TXQ_FRAMES] == 3 + AWDL_TXQ_FRAMES);
    switch_radio_test.result = AWDL_TX_BUSY;
    RCHECK(!awdl_core_output(core, ether, sizeof ether, 1600));
    switch_radio_test.result = -7;
    switch_awdl_core_tx_ready(core, 1700);
    switch_radio_test.result = 0;
    const int accepted = switch_radio_test.accepted;
    switch_awdl_core_tx_ready(core, 1800);
    RCHECK(switch_radio_test.accepted == accepted && awdl_core_stats(core)->data_drop == 3);
    switch_awdl_core_radio_ready(core, 0);
    RCHECK(!awdl_core_output(core, ether, sizeof ether, 1900));
    RCHECK(switch_radio_test.accepted == accepted);
    switch_awdl_core_radio_ready(core, 1);
    switch_awdl_core_tx_ready(core, 2000);
    RCHECK(switch_radio_test.accepted == accepted + 1);
    awdl_core_stop(core);
    free(core);
}

static void switch_radio_learn_peer(struct awdl_core *core, const uint8_t address[6], uint64_t now)
{
    struct awdl_config config;
    awdl_config_default(&config, address);
    for (unsigned i = 0; i < AWDL_SEQ_SLOTS; ++i)
        config.seq[i] = (struct awdl_chan){6, 81};
    const struct awdl_host host = {.tx = switch_radio_tx};
    struct awdl_core *peer = calloc(1, awdl_core_size());
    RCHECK(peer && !awdl_core_init(peer, &host, &config));
    awdl_core_set_sequence(peer, config.seq, now);
    awdl_core_start(peer, now);
    uint8_t frame[AWDL_MAX_FRAME];
    const size_t length = awdl_core_build_af(peer, AWDL_SUBTYPE_MIF, now, frame, sizeof frame);
    const struct awdl_rx_meta meta = {now, 2437, -40};
    awdl_core_rx(core, frame, length, &meta);
    const struct awdl_peer *found = awdl_core_find(core, address);
    RCHECK(found && found->reachable);
    free(peer);
}

static void switch_test_home_discovery(void)
{
    memset(&switch_radio_test, 0, sizeof switch_radio_test);
    struct awdl_core *core = switch_radio_core();
    awdl_core_set_infra(core, 2437, 0);
    awdl_core_start(core, 0);
    const uint64_t mid = AWDL_EAW_TU * AWDL_TU_US / 2;
    RCHECK(awdl_core_timer(core, 0) == mid);
    RCHECK(awdl_core_stats(core)->psf_tx == 1);
    awdl_core_timer(core, mid);
    RCHECK(awdl_core_stats(core)->mif_tx == 1);

    struct awdl_chan seq[AWDL_SEQ_SLOTS] = {0};
    awdl_core_set_sequence(core, seq, mid + 1);
    RCHECK(awdl_core_timer(core, mid + 1) == UINT64_MAX);
    seq[8] = (struct awdl_chan){6, 81};
    awdl_core_set_sequence(core, seq, mid + 2);
    uint64_t t = awdl_core_timer(core, mid + 2);
    RCHECK(t > 16 * mid && t < 17 * mid);
    RCHECK(awdl_core_timer(core, t) == 17 * mid);
    awdl_core_timer(core, 19 * mid);
    RCHECK(awdl_core_stats(core)->mif_tx == 1);
    awdl_core_stop(core);
    free(core);
}

static void switch_test_legacy_channels(void)
{
    const uint8_t frame[59] = {
        [0] = 0xd0, [16] = 0x00, 0x25, 0x00, 0xff, 0x94, 0x73,
        [24] = 0x7f, 0x00, 0x17, 0xf2, 0x08, 0x10, 0x03,
        [40] = AWDL_TLV_CHANNEL_SEQUENCE, 16, 0, 4, AWDL_CHAN_ENC_LEGACY, 0, 3, 0xff, 0xff,
        0x1d, 46, 0x1e, 46, 0x2b, 6, 0x1d, 1, 0x1e, 255,
    };
    struct awdl_af a;
    RCHECK(!awdl_af_parse(frame, sizeof frame, &a) && a.chanseq.count == 5);
    const uint8_t want[5] = {44, 48, 6, 0, 0};
    for (unsigned i = 0; i < 5; ++i)
        RCHECK(awdl_chan_primary(a.chanseq.chan[i]) == want[i]);
}

static struct awdl_core *switch_timed_peer(const uint8_t address[6], unsigned metric, uint64_t start)
{
    struct awdl_config cfg;
    awdl_config_default(&cfg, address);
    cfg.self_metric = metric;
    for (unsigned i = 0; i < AWDL_SEQ_SLOTS; ++i)
        cfg.seq[i] = (struct awdl_chan){44, 115};
    cfg.seq[1] = (struct awdl_chan){6, 81};
    const struct awdl_host host = {.tx = switch_radio_tx};
    struct awdl_core *peer = calloc(1, awdl_core_size());
    RCHECK(peer && awdl_core_init(peer, &host, &cfg) == 0);
    awdl_core_set_sequence(peer, cfg.seq, start);
    awdl_core_start(peer, start);
    return peer;
}

static void switch_receive_mif(struct awdl_core *core, struct awdl_core *peer, uint64_t now)
{
    uint8_t frame[AWDL_MAX_FRAME];
    const size_t length = awdl_core_build_af(peer, AWDL_SUBTYPE_MIF, now, frame, sizeof frame);
    const struct awdl_rx_meta meta = {now, 5220, -39};
    RCHECK(length > 0);
    awdl_core_rx(core, frame, length, &meta);
}

static void switch_test_peer_window(uint64_t start, int rephase)
{
    memset(&switch_radio_test, 0, sizeof switch_radio_test);
    struct awdl_core *core = switch_radio_core();
    awdl_core_set_infra(core, 2437, start);
    awdl_core_start(core, start);
    uint8_t eth[64] = {2, 1, 2, 3, 4, 7, 2, 1, 2, 3, 4, 5, 0x86, 0xdd, 0x60};
    struct awdl_core *peer = switch_timed_peer(eth, 10, start + 81920);
    const uint64_t now = start + 83000;
    switch_receive_mif(core, peer, now);
    RCHECK(awdl_core_role(core) == AWDL_ROLE_ROOT);
    RCHECK(!awdl_core_output(core, eth, sizeof eth, now));
    const uint8_t peer_address[6] = {2, 1, 2, 3, 4, 7};
    RCHECK(!awdl_core_output(core, eth, sizeof eth, now));
    uint64_t t = awdl_core_timer(core, now);
    const uint64_t shift = rephase ? 16384 : 0;
    if (rephase) {
        free(peer);
        peer = switch_timed_peer(peer_address, 10, start + 81920 + shift);
        switch_receive_mif(core, peer, start + 100000);
        t = awdl_core_timer(core, start + 100000);
    }
    const uint64_t open = start + 147456 + shift + 3 * AWDL_TU_US;
    for (unsigned i = 0; i < 8 && t < open; ++i)
        t = awdl_core_timer(core, t);
    RCHECK(t == open && switch_radio_test.accepted == 0);
    awdl_core_timer(core, open);
    RCHECK(switch_radio_test.accepted == 2 && switch_radio_test.sequence[0] == 0 && switch_radio_test.sequence[1] == 1);
    switch_awdl_core_tx_done(core, 0, SWITCH_AWDL_TX_ACKED, 0, start + 205000);
    switch_awdl_core_tx_done(core, 1, SWITCH_AWDL_TX_ACKED, 0, start + 205000);
    RCHECK(!awdl_core_output(core, eth, sizeof eth, start + 205000));
    RCHECK(switch_radio_test.accepted == 3 && switch_radio_test.data_deadline == start + 212992 + shift - 3 * AWDL_TU_US);
    awdl_core_stop(core);
    free(core);
    free(peer);
}

static void switch_test_bonjour_windows(void)
{
    memset(&switch_radio_test, 0, sizeof switch_radio_test);
    struct awdl_core *core = switch_radio_core();
    awdl_core_start(core, 0);
    uint8_t frame[64] = {0x33, 0x33, 0, 0, 0, 0xfb, 2, 1, 2, 3, 4, 5, 0x86, 0xdd};
    const uint64_t guard = 16 * AWDL_TU_US, slot = AWDL_EAW_TU * AWDL_TU_US;
    RCHECK(!awdl_core_output(core, frame, sizeof frame, 0));
    RCHECK(awdl_core_timer(core, guard - 1) == guard && !switch_radio_test.accepted);
    awdl_core_timer(core, guard);
    RCHECK(switch_radio_test.accepted == 1 && switch_radio_test.data_deadline == slot - guard);
    memcpy(frame, (const uint8_t[6]){1, 0, 0x5e, 0, 0, 0xfb}, 6);
    RCHECK(!awdl_core_output(core, frame, sizeof frame, slot - guard));
    RCHECK(awdl_core_timer(core, 10 * slot + guard - 1) == 10 * slot + guard && switch_radio_test.accepted == 1);
    awdl_core_timer(core, 10 * slot + guard);
    RCHECK(switch_radio_test.accepted == 2 && switch_radio_test.data_deadline == 11 * slot - guard);

    struct awdl_chan seq[AWDL_SEQ_SLOTS] = {0};
    seq[8] = (struct awdl_chan){6, 81};
    const uint64_t now = 11 * slot;
    awdl_core_set_sequence(core, seq, now);
    RCHECK(!awdl_core_output(core, frame, sizeof frame, now));
    awdl_core_timer(core, (AWDL_SEQ_SLOTS + 8) * slot + guard);
    RCHECK(switch_radio_test.accepted == 2);
    awdl_core_timer(core, now + 3000000u + slot * AWDL_SEQ_SLOTS);
    RCHECK(switch_radio_test.accepted == 2 && awdl_core_stats(core)->data_drop == 1);
    awdl_core_stop(core);
    free(core);
}

static void switch_test_queued_expiry(void)
{
    memset(&switch_radio_test, 0, sizeof switch_radio_test);
    struct awdl_core *core = switch_radio_core();
    awdl_core_start(core, 1000);
    uint8_t ether[64] = {0x33, 0x33, 0, 0, 0, 1, 2, 1, 2, 3, 4, 5, 0x86, 0xdd};
    switch_radio_test.result = AWDL_TX_BUSY;
    RCHECK(!awdl_core_output(core, ether, sizeof ether, 1000) && switch_radio_test.calls == 1);
    switch_radio_test.result = 0;
    const uint64_t expiry = 1000 + 3000000u + AWDL_SEQ_SLOTS * AWDL_EAW_TU * AWDL_TU_US;
    awdl_core_timer(core, expiry);
    switch_awdl_core_tx_ready(core, expiry + 1);
    RCHECK(switch_radio_test.accepted == 0 && awdl_core_stats(core)->data_drop == 1);
    RCHECK(!awdl_core_output(core, ether, sizeof ether, expiry + 5) && switch_radio_test.accepted == 1);
    const uint64_t resumed = (uint64_t)1 << 33;
    struct awdl_chan seq[AWDL_SEQ_SLOTS] = {0};
    awdl_core_set_sequence(core, seq, expiry + 10);
    RCHECK(awdl_core_timer(core, expiry + 10) == UINT64_MAX);
    seq[8] = (struct awdl_chan){6, 81};
    awdl_core_set_sequence(core, seq, resumed);
    const uint64_t due = awdl_core_timer(core, resumed);
    RCHECK(due > resumed && due < resumed + AWDL_SEQ_SLOTS * AWDL_EAW_TU * AWDL_TU_US);
    awdl_core_stop(core);
    free(core);
}

static void switch_test_delayed_action(void)
{
    memset(&switch_radio_test, 0, sizeof switch_radio_test);
    struct awdl_core *core = switch_radio_core();
    awdl_core_start(core, 0);
    const uint8_t addr[6] = {2, 7, 0, 0, 0, 1};
    struct awdl_core *peer = switch_timed_peer(addr, 180, 81920);
    switch_awdl_core_radio_ready(core, 0);
    switch_radio_test.async_schedule = 1;
    switch_receive_mif(core, peer, 84000);
    const struct awdl_peer *p = awdl_core_find(core, addr);
    RCHECK(p && p->reachable && p->last_seen == 84000);
    const uint64_t anchor = p ? p->next_aw_tsf : 0;
    switch_receive_mif(core, peer, 83000);
    RCHECK(p && p->frames == 1 && p->next_aw_tsf == anchor && p->last_seen == 84000);
    RCHECK(switch_radio_test.schedules == 0 && awdl_core_timer(core, 85000) == UINT64_MAX);
    switch_awdl_core_radio_ready(core, 1);
    RCHECK(awdl_core_timer(core, 85000) == UINT64_MAX && switch_radio_test.schedules == 1);
    switch_awdl_core_radio_ready(core, 1);
    awdl_core_timer(core, 85001);
    RCHECK(switch_radio_test.schedules == 1);
    awdl_core_set_addr(core, (const uint8_t[6]){2, 1, 0, 0, 0, 7});
    RCHECK(!awdl_core_find(core, addr));
    awdl_core_stop(core);
    free(core);
    free(peer);
}

static void switch_test_transfer_backpressure(int queued)
{
    memset(&switch_radio_test, 0, sizeof switch_radio_test);
    struct awdl_core *core = switch_radio_core();
    awdl_core_start(core, 1000);
    uint8_t ether[64] = {2, 1, 2, 3, 4, 6, 2, 1, 2, 3, 4, 5, 8, 0, 0x45};
    ether[23] = 6;
    ether[63] = 0xa1;
    switch_radio_learn_peer(core, ether, 1000);
    uint8_t expected[AWDL_MAX_FRAME];
    const size_t expected_bytes = awdl_data_encap(ether, sizeof ether, ether + 6, 0, expected, sizeof expected);
    switch_radio_test.async_schedule = 1;
    if (queued)
        switch_awdl_core_radio_ready(core, 0);
    RCHECK(!awdl_core_output(core, ether, sizeof ether, 1000));
    RCHECK(switch_radio_test.accepted == !queued && !switch_radio_test.schedules && !switch_radio_test.cancelled);
    switch_awdl_core_radio_ready(core, 1);
    switch_awdl_core_tx_ready(core, 1100);
    RCHECK(switch_radio_test.accepted == 1 && switch_radio_test.pending == 1 && !switch_radio_test.cancelled);
    RCHECK(switch_radio_test.attempted_bytes == expected_bytes &&
           !memcmp(switch_radio_test.attempted, expected, expected_bytes) && switch_radio_test.sequence[0] == 0);
    awdl_core_timer(core, 1000 + 2 * AWDL_PEER_TIMEOUT_US);
    RCHECK(!switch_radio_test.schedules && awdl_core_stats(core)->data_drop == 1);
    awdl_core_stop(core);
    free(core);
}

static void switch_test_requeue(void)
{
    memset(&switch_radio_test, 0, sizeof switch_radio_test);
    struct awdl_core *core = switch_radio_core();
    awdl_core_start(core, 1000);
    uint8_t ether[64] = {2, 1, 2, 3, 4, 8, 2, 1, 2, 3, 4, 5, 0x86, 0xdd, 0xa1};
    switch_radio_learn_peer(core, ether, 1000);
    RCHECK(!awdl_core_output(core, ether, sizeof ether, 1000));
    ether[14] = 0xb2;
    RCHECK(!awdl_core_output(core, ether, sizeof ether, 1000));
    RCHECK(switch_radio_test.accepted == 2);
    const uint64_t first_closes = switch_radio_test.data_deadline;
    const uint16_t a = switch_radio_test.sequence[0], b = switch_radio_test.sequence[1];
    switch_awdl_core_tx_done(core, a, SWITCH_AWDL_TX_EXPIRED, 0, 2000);
    switch_awdl_core_tx_done(core, b, SWITCH_AWDL_TX_CANCELLED, 0, 2000);
    switch_awdl_core_tx_ready(core, 2000);
    RCHECK(switch_radio_test.accepted == 2);
    switch_awdl_core_tx_ready(core, first_closes);
    RCHECK(switch_radio_test.accepted == 4 && switch_radio_test.sequence[2] == a && switch_radio_test.sequence[3] == b);
    RCHECK(switch_radio_test.marker[2] == 0xa1 && switch_radio_test.marker[3] == 0xb2);
    switch_awdl_core_tx_done(core, a, SWITCH_AWDL_TX_ACKED, 0, first_closes + 1);
    switch_awdl_core_tx_done(core, b, SWITCH_AWDL_TX_UNACKED, 0, first_closes + 1);
    switch_awdl_core_tx_ready(core, first_closes + 1);
    RCHECK(switch_radio_test.accepted == 4);

    ether[14] = 0xc3;
    RCHECK(!awdl_core_output(core, ether, sizeof ether, first_closes + 1) && switch_radio_test.accepted == 5);
    const uint16_t c = switch_radio_test.sequence[4];
    const uint64_t later = 3 * AWDL_EAW_TU * AWDL_TU_US;
    ether[14] = 0xd4;
    RCHECK(!awdl_core_output(core, ether, sizeof ether, later));
    switch_awdl_core_tx_ready(core, later);
    RCHECK(switch_radio_test.accepted == 5);
    switch_awdl_core_tx_done(core, c, SWITCH_AWDL_TX_EXPIRED, 0, later + 1);
    switch_awdl_core_tx_ready(core, later + 1);
    RCHECK(switch_radio_test.accepted == 7 && switch_radio_test.sequence[5] == c &&
           switch_radio_test.marker[5] == 0xc3 && switch_radio_test.marker[6] == 0xd4);
    const uint64_t closes = switch_radio_test.data_deadline;

    switch_awdl_core_tx_done(core, switch_radio_test.sequence[6], SWITCH_AWDL_TX_FAILED, 0, later + 2);
    switch_awdl_core_tx_ready(core, later + 2);
    RCHECK(switch_radio_test.accepted == 7);

    const uint32_t drops = awdl_core_stats(core)->data_drop;
    ether[14] = 0xe5;
    RCHECK(!awdl_core_output(core, ether, sizeof ether, closes + 1200000));
    RCHECK(switch_radio_test.accepted == 7 && awdl_core_stats(core)->data_drop == drops);
    switch_awdl_core_tx_ready(core, closes + 1200001);
    RCHECK(switch_radio_test.accepted == 8 && switch_radio_test.marker[7] == 0xe5 &&
           awdl_core_stats(core)->data_drop == drops + 1);

    const uint16_t e = switch_radio_test.sequence[7];
    const uint64_t dead = 1000 + 2 * AWDL_PEER_TIMEOUT_US;
    switch_awdl_core_tx_done(core, e, SWITCH_AWDL_TX_EXPIRED, 0, dead);
    switch_awdl_core_tx_done(core, e, SWITCH_AWDL_TX_EXPIRED, 0, dead);
    switch_awdl_core_tx_ready(core, dead);
    RCHECK(switch_radio_test.accepted == 8 && awdl_core_stats(core)->data_drop == drops + 2);

    uint16_t token = 0;
    RCHECK(switch_awdl_data_token(switch_radio_test.attempted, switch_radio_test.attempted_bytes, &token) &&
           token == e);
    uint8_t frame[AWDL_MAX_FRAME];
    size_t length = awdl_core_build_af(core, AWDL_SUBTYPE_PSF, dead, frame, sizeof frame);
    RCHECK(length && !switch_awdl_data_token(frame, length, &token));
    length = awdl_core_build_af(core, AWDL_SUBTYPE_MIF, dead, frame, sizeof frame);
    RCHECK(length && !switch_awdl_data_token(frame, length, &token));
    awdl_core_stop(core);
    free(core);
}

static void switch_test_late_window(void)
{
    memset(&switch_radio_test, 0, sizeof switch_radio_test);
    struct awdl_core *core = switch_radio_core();
    awdl_core_start(core, 1000);
    uint8_t ether[64] = {2, 1, 2, 3, 4, 9, 2, 1, 2, 3, 4, 5, 0x86, 0xdd, 0xa1};
    uint8_t other[64] = {2, 1, 2, 3, 4, 10, 2, 1, 2, 3, 4, 5, 0x86, 0xdd, 0xb2};
    switch_radio_learn_peer(core, ether, 1000);
    switch_radio_learn_peer(core, other, 1000);
    memcpy(switch_radio_test.late, ether, 6);
    RCHECK(!awdl_core_output(core, ether, sizeof ether, 1000) && switch_radio_test.calls == 1 &&
           !awdl_core_stats(core)->data_drop);
    const uint64_t closes = switch_radio_test.data_deadline;

    ether[14] = 0xaa;
    RCHECK(!awdl_core_output(core, ether, sizeof ether, 1000));
    RCHECK(!awdl_core_output(core, other, sizeof other, 1000));
    awdl_core_timer(core, 1000);
    RCHECK(switch_radio_test.calls == 2 && switch_radio_test.accepted == 1 && switch_radio_test.marker[0] == 0xb2 &&
           !awdl_core_stats(core)->data_drop);

    memset(switch_radio_test.late, 0, 6);
    awdl_core_timer(core, closes);
    RCHECK(switch_radio_test.accepted == 3 && switch_radio_test.marker[1] == 0xa1 &&
           switch_radio_test.sequence[1] == 0 && switch_radio_test.marker[2] == 0xaa &&
           switch_radio_test.sequence[2] == 1 && switch_radio_test.data_deadline > closes);
    switch_awdl_core_tx_done(core, 0, SWITCH_AWDL_TX_ACKED, 0, closes + 1);
    switch_awdl_core_tx_done(core, 1, SWITCH_AWDL_TX_ACKED, 0, closes + 1);
    switch_awdl_core_tx_done(core, 2, SWITCH_AWDL_TX_ACKED, 0, closes + 1);

    memcpy(switch_radio_test.late, ether, 6);
    const uint64_t queued = closes + 2;
    const uint64_t expires = queued + 3000000u + AWDL_SEQ_SLOTS * AWDL_EAW_TU * AWDL_TU_US;
    ether[14] = 0xc3;
    RCHECK(!awdl_core_output(core, ether, sizeof ether, queued) && !awdl_core_stats(core)->data_drop);
    switch_radio_learn_peer(core, ether, queued + 2000000);
    const int calls = switch_radio_test.calls;
    awdl_core_timer(core, expires - 1);
    RCHECK(switch_radio_test.calls > calls && switch_radio_test.accepted == 3 && !awdl_core_stats(core)->data_drop);
    const int offered = switch_radio_test.calls;
    awdl_core_timer(core, expires);
    RCHECK(switch_radio_test.calls == offered && switch_radio_test.accepted == 3 &&
           awdl_core_stats(core)->data_drop == 1);
    awdl_core_stop(core);
    free(core);
}

static void switch_test_clock(void)
{
    struct switch_awdl_radio_clock clock = {0};
    RCHECK(switch_awdl_radio_clock_update(&clock, 10000, 1000000000, 100000, 1, 1000010000) == 1);
    RCHECK(switch_awdl_radio_clock_valid(&clock, 1000010000));
    RCHECK(switch_awdl_radio_clock_expires(&clock) == 2800000000ULL);
    RCHECK(switch_awdl_radio_clock_valid(&clock, 2799999999ULL));
    RCHECK(!switch_awdl_radio_clock_valid(&clock, 2800000000ULL));
    RCHECK(switch_awdl_radio_clock_update(&clock, 510010, 1500000000, 50000, 1, 1500010000) == 0);
    RCHECK(awdl_tsf_clock_now(&clock.affine, 1600000000) >= 610010);
    RCHECK(switch_awdl_radio_clock_update(&clock, 510010, 1500000000, 50000, 1, 1500020000) == 0);
    RCHECK(switch_awdl_radio_clock_update(&clock, 600000, 1600000000, 0, 1, 1500020000) < 0);
    RCHECK(switch_awdl_radio_clock_update(&clock, 610010, 1600000000, 1000000, 1, 1600000000) < 0);
    RCHECK(switch_awdl_radio_clock_update(&clock, 9999999, 1600000000, 0, 1, 1600000000) < 0);
    RCHECK(switch_awdl_radio_clock_valid(&clock, 1600000000));
    RCHECK(clock.affine.host0_ns == 1500000000 && !clock.invalid_epoch);
    RCHECK(switch_awdl_radio_clock_update(&clock, 10000000, 1700000000, 0, 1, 1700000000) < 0);
    RCHECK(switch_awdl_radio_clock_update(&clock, 710010, 1700000000, 50000, 1, 1700000000) == 0);
    RCHECK(switch_awdl_radio_clock_update(&clock, 5, 1700000000, 0, 2, 1700000000) == 1);
    RCHECK(clock.affine.ppm_x16 == 0 && clock.epoch == 2);
    RCHECK(switch_awdl_radio_clock_update(&clock, 8, 1800000000, 1000000, 3, 1800000000) < 0);
    RCHECK(!switch_awdl_radio_clock_valid(&clock, 1800000000));
    RCHECK(switch_awdl_radio_clock_update(&clock, 8, 1800000000, 0, 3, 3800000000) < 0);
    switch_awdl_radio_clock_clear(&clock);
    RCHECK(switch_awdl_radio_clock_update(&clock, 10000, 1000000000, 100000, 1, 1000010000) == 1);
    RCHECK(switch_awdl_radio_clock_tolerance_us(100000, 100000, 10000000000ULL) == 5200);
    RCHECK(switch_awdl_radio_clock_tolerance_us(0, 0, 1) == 1);
    RCHECK(switch_awdl_radio_clock_update(&clock, 10014000, 11000000000ULL, 100000, 1, 11000010000ULL) == 0);
    RCHECK(switch_awdl_radio_clock_valid(&clock, 11000010000ULL));
}

static void switch_test_clock_renewal(void)
{
    struct switch_awdl_radio_clock clock = {0};
    RCHECK(!switch_awdl_radio_clock_deadline(&clock) && !switch_awdl_radio_clock_try_renew(&clock, 1));
    RCHECK(switch_awdl_radio_clock_update(&clock, 10000, 1000000000, 100000, 1, 1000010000) == 1);
    const uint64_t expires = switch_awdl_radio_clock_expires(&clock);
    const uint64_t renewal = switch_awdl_radio_clock_deadline(&clock);
    RCHECK(renewal > clock.affine.host0_ns && renewal < expires);
    RCHECK(!switch_awdl_radio_clock_try_renew(&clock, renewal - 1));
    RCHECK(switch_awdl_radio_clock_try_renew(&clock, renewal));
    RCHECK(switch_awdl_radio_clock_deadline(&clock) == expires);
    RCHECK(switch_awdl_radio_clock_update(&clock, 10000, 1000000000, 100000, 1, renewal + 1) == 0);
    RCHECK(switch_awdl_radio_clock_update(&clock, 1710000, renewal, 1000000, 1, renewal + 1) < 0);
    RCHECK(!switch_awdl_radio_clock_try_renew(&clock, renewal + 1));
    RCHECK(switch_awdl_radio_clock_valid(&clock, expires - 1));
    RCHECK(!switch_awdl_radio_clock_valid(&clock, expires));
    RCHECK(!switch_awdl_radio_clock_try_renew(&clock, expires));

    RCHECK(switch_awdl_radio_clock_update(&clock, 2010000, 3000000000ULL, 100000, 1, 3000010000ULL) == 0);
    const uint64_t next = switch_awdl_radio_clock_deadline(&clock);
    RCHECK(next > expires && next < switch_awdl_radio_clock_expires(&clock));
    RCHECK(switch_awdl_radio_clock_try_renew(&clock, next));
    RCHECK(!switch_awdl_radio_clock_try_renew(&clock, next + 1));
}

static void switch_test_clock_request_events(void)
{
    struct switch_awdl_radio_clock_request request = {0};
    RCHECK(switch_awdl_radio_clock_request_begin(&request, 0));
    RCHECK(!switch_awdl_radio_clock_request_begin(&request, 0));
    RCHECK(!switch_awdl_radio_clock_request_begin(&request, 1));
    switch_awdl_radio_clock_request_complete(&request, EAGAIN);
    RCHECK(!request.pending && request.blocked);
    for (unsigned i = 0; i < 10; ++i)
        RCHECK(!switch_awdl_radio_clock_request_begin(&request, 0));
    RCHECK(switch_awdl_radio_clock_request_begin(&request, 1));
    RCHECK(!switch_awdl_radio_clock_request_begin(&request, 0));
    switch_awdl_radio_clock_request_complete(&request, 0);
    RCHECK(!request.pending && !request.blocked);
    RCHECK(switch_awdl_radio_clock_request_begin(&request, 0));
    switch_awdl_radio_clock_request_complete(&request, EIO);
    request = (struct switch_awdl_radio_clock_request){0};
    RCHECK(switch_awdl_radio_clock_request_begin(&request, 0));
}

static void switch_test_address_change(void)
{
    memset(&switch_radio_test, 0, sizeof switch_radio_test);
    struct awdl_core *core = switch_radio_core();
    awdl_core_start(core, 1000);
    uint8_t ether[64] = {0x33, 0x33, 0, 0, 0, 1, 2, 1, 2, 3, 4, 5, 0x86, 0xdd, 0xa1};
    switch_radio_test.result = AWDL_TX_BUSY;
    RCHECK(!awdl_core_output(core, ether, sizeof ether, 1000));
    const uint32_t generation = switch_awdl_core_generation(core);
    awdl_core_set_addr(core, ether + 6);
    RCHECK(switch_awdl_core_generation(core) == generation);
    const uint8_t address[6] = {2, 6, 7, 8, 9, 10};
    awdl_core_set_addr(core, address);
    RCHECK(switch_awdl_core_generation(core) != generation);
    switch_radio_test.result = 0;
    switch_awdl_core_tx_ready(core, 1200);
    RCHECK(!switch_radio_test.accepted && awdl_core_stats(core)->data_drop == 1);
    memcpy(ether + 6, address, sizeof address);
    RCHECK(!awdl_core_output(core, ether, sizeof ether, 1200));
    RCHECK(switch_radio_test.accepted == 1 && !memcmp(switch_radio_test.attempted + 10, address, sizeof address));
    uint8_t frame[AWDL_MAX_FRAME];
    const size_t length = awdl_core_build_af(core, AWDL_SUBTYPE_MIF, 1200, frame, sizeof frame);
    struct awdl_af parsed;
    RCHECK(length && !awdl_af_parse(frame, length, &parsed));
    RCHECK(!memcmp(parsed.src, address, sizeof address));
    RCHECK(!memcmp(awdl_core_election(core)->root, address, sizeof address));
    awdl_core_stop(core);
    free(core);
}

static int switch_radio_start(void *ctx)
{
    (void)ctx;
    ++switch_radio_test.starts;
    switch_awdl_core_radio_ready(switch_radio_test.core, 0);
    return switch_radio_test.start_error;
}

static void switch_test_recovery(void)
{
    memset(&switch_radio_test, 0, sizeof switch_radio_test);
    struct awdl_core *core = switch_radio_core();
    switch_radio_test.core = core;
    struct a80211_awdl facade;
    const uint8_t caps[12] = {0};
    const struct a80211_awdl_ops ops = {0, switch_radio_start, 0, 0, 0, 0};
    a80211_awdl_init(&facade, core, &ops, "awdl0", "en0", caps);
#if ONEIOS_AWDL_IOS27
    struct switch_a80211_virtual_if_state request = {1, A80211_VIF_ROLE_AWDL, {1, 0, 0}};
    const int32_t activation = A80211_IOC_VIRTUAL_IF_STATE;
#else
    struct a80211_awdl_sync_enabled request = {1, 0, 1};
    const int32_t activation = A80211_IOC_AWDL_SYNC_ENABLED;
#endif
    uint32_t size = sizeof request;
    int32_t val = 0;
    RCHECK(!a80211_awdl_request(&facade, 1, activation, &val, &request, &size, sizeof request, 1000));
    RCHECK(facade.enabled && awdl_core_running(core) && !switch_awdl_core_ready(core));
    struct a80211_awdl_sync_enabled response;
    uint32_t response_size = 0;
    RCHECK(!a80211_awdl_request(&facade, 0, A80211_IOC_AWDL_SYNC_ENABLED, &val, &response, &response_size,
                               sizeof response, 1000) &&
           !response.enabled);
    switch_awdl_core_radio_ready(core, 1);
    switch_a80211_awdl_refresh(&facade);
    RCHECK(facade.published_ready);
    switch_a80211_awdl_suspend(&facade);
    RCHECK(facade.enabled && !facade.published_ready && !awdl_core_running(core));
    switch_radio_test.start_error = EIO;
    RCHECK(switch_a80211_awdl_resume(&facade, 2000) == EIO && facade.enabled && !awdl_core_running(core));
    switch_radio_test.start_error = 0;
    RCHECK(!switch_a80211_awdl_resume(&facade, 3000) && awdl_core_running(core) && !switch_awdl_core_ready(core));
#if ONEIOS_AWDL_IOS27
    request.active = 0;
#else
    request.enabled = 0;
#endif
    RCHECK(!a80211_awdl_request(&facade, 1, activation, &val, &request, &size, sizeof request, 5000));
    RCHECK(!switch_a80211_awdl_resume(&facade, 6000) && !facade.enabled && !awdl_core_running(core));
    switch_radio_test.start_error = EINPROGRESS;
#if ONEIOS_AWDL_IOS27
    request.active = 1;
#else
    request.enabled = 1;
#endif
    RCHECK(!a80211_awdl_request(&facade, 1, activation, &val, &request, &size, sizeof request, 7000));
    RCHECK(facade.enabled && !awdl_core_running(core));
    switch_radio_test.start_error = 0;
    RCHECK(!switch_a80211_awdl_resume(&facade, 8000) && awdl_core_running(core));
    awdl_core_stop(core);
    free(core);
}

static void switch_test_skip_micro_window(void)
{
    memset(&switch_radio_test, 0, sizeof switch_radio_test);
    struct awdl_core *core = switch_radio_core();
    struct awdl_chan seq[AWDL_SEQ_SLOTS] = {0};
    seq[0] = (struct awdl_chan){44, 115};
    seq[1] = (struct awdl_chan){44, 115};
    seq[2] = (struct awdl_chan){149, 124};
    const uint64_t slot = AWDL_EAW_TU * AWDL_TU_US;
    const uint64_t base = AWDL_SEQ_SLOTS * slot;
    awdl_core_set_sequence(core, seq, base);
    awdl_core_start(core, base);

    uint8_t eth[64] = {2, 1, 2, 3, 4, 11, 2, 1, 2, 3, 4, 5, 0x86, 0xdd, 0x60};
    struct awdl_config cfg;
    awdl_config_default(&cfg, eth);
    cfg.self_metric = 10;
    const struct awdl_host host = {.tx = switch_radio_tx};
    struct awdl_core *peer = calloc(1, awdl_core_size());
    RCHECK(peer && awdl_core_init(peer, &host, &cfg) == 0);
    awdl_core_set_sequence(peer, seq, 0);
    awdl_core_start(peer, 0);

    uint8_t mif[AWDL_MAX_FRAME];
    const size_t mif_len = awdl_core_build_af(peer, AWDL_SUBTYPE_MIF, 10000, mif, sizeof mif);
    RCHECK(mif_len > 0);
    const struct awdl_rx_meta meta = {base + 10000 - 1000, 5220, -39};
    awdl_core_rx(core, mif, mif_len, &meta);

    const uint64_t peer_slot1 = base + slot - 1000;
    const uint64_t core_slot1 = base + slot;
    RCHECK(!awdl_core_output(core, eth, sizeof eth, peer_slot1));
    RCHECK(switch_radio_test.accepted == 0);
    uint64_t t = awdl_core_timer(core, peer_slot1);
    for (unsigned i = 0; i < 8 && t < core_slot1; ++i)
        t = awdl_core_timer(core, t);
    RCHECK(t == core_slot1 && switch_radio_test.accepted == 0);
    awdl_core_timer(core, core_slot1);
    const uint64_t slot1_close = peer_slot1 + slot - 3 * AWDL_TU_US;
    RCHECK(switch_radio_test.accepted == 1 && switch_radio_test.data_deadline == slot1_close);

    const uint64_t sliver = slot1_close - 1000;
    switch_awdl_core_tx_done(core, 0, SWITCH_AWDL_TX_ACKED, 0, sliver);
    RCHECK(!awdl_core_output(core, eth, sizeof eth, sliver));
    RCHECK(switch_radio_test.accepted == 1);
    const uint64_t slot2_open = base + 2 * slot + 3 * AWDL_TU_US;
    t = awdl_core_timer(core, sliver);
    for (unsigned i = 0; i < 8 && t < slot2_open; ++i)
        t = awdl_core_timer(core, t);
    RCHECK(t == slot2_open && switch_radio_test.accepted == 1);
    awdl_core_timer(core, slot2_open);
    RCHECK(switch_radio_test.accepted == 2 &&
           switch_radio_test.data_deadline == peer_slot1 + 2 * slot - 3 * AWDL_TU_US);

    awdl_core_stop(peer);
    awdl_core_stop(core);
    free(peer);
    free(core);
}

static void oneios_test_tsf_map(void)
{
    // Reproduces Batch 10b S24 Ultra failure: guest mach_absolute_time is ~103,131 s when awdl_core starts, then the
    // first Wonder RX frame arrives with WCN7851 hardware TSFT in a much smaller epoch (e.g. 134 ms).
    struct awdl_tsf_clock clock;
    struct oneios_awdl_tsf_map map;
    memset(&clock, 0, sizeof clock);
    oneios_awdl_tsf_map_reset(&map);

    const uint64_t guest0_ns = 103131000000000ULL;
    const uint64_t guest0_us = guest0_ns / 1000ULL;
    awdl_tsf_clock_anchor(&clock, guest0_us, guest0_ns);

    // 134 ms later, first RX arrives with hardware TSF = 134,000 us (28 hours smaller than guest0_us).
    const uint64_t t1_ns = guest0_ns + 134000000ULL;
    const uint64_t s1 = oneios_awdl_tsf_map_sample(&map, &clock, 134000ULL, t1_ns);
    RCHECK(s1 == guest0_us + 134000ULL);
    RCHECK(awdl_tsf_clock_now(&clock, t1_ns) == s1);

    // 65,536 us later (with +12 us hardware clock lead), correlated sample preserves exact radio delta.
    const uint64_t t2_ns = t1_ns + 65536000ULL;
    const uint64_t s2 = oneios_awdl_tsf_map_sample(&map, &clock, 134000ULL + 65548ULL, t2_ns);
    RCHECK(s2 == s1 + 65548ULL);
    RCHECK(awdl_tsf_clock_now(&clock, t2_ns) == s2);

    // Mid-session firmware TSF reset back to 5,000 us re-bases smoothly without jumping backwards.
    const uint64_t t3_ns = t2_ns + 100000000ULL;
    const uint64_t s3 = oneios_awdl_tsf_map_sample(&map, &clock, 5000ULL, t3_ns);
    RCHECK(s3 >= s2 + 99000ULL && s3 <= s2 + 101000ULL);

    // Radio TSF larger than guest clock (unsigned wraparound) also maps cleanly.
    oneios_awdl_tsf_map_reset(&map);
    memset(&clock, 0, sizeof clock);
    const uint64_t t4_ns = 5000000000ULL;
    const uint64_t s4 = oneios_awdl_tsf_map_sample(&map, &clock, 900000000000ULL, t4_ns);
    RCHECK(s4 == 5000000ULL);
    const uint64_t s5 = oneios_awdl_tsf_map_sample(&map, &clock, 900000065536ULL, t4_ns + 65536000ULL);
    RCHECK(s5 == 5065536ULL);

    // End-to-end check with awdl_core: peer MIF with small hardware TSF is learned and timers stay active.
    memset(&switch_radio_test, 0, sizeof switch_radio_test);
    struct awdl_core *core = switch_radio_core();
    struct awdl_core *peer = switch_radio_core();
    const uint8_t peer_addr[6] = {0x22, 0xc3, 0x02, 0xa3, 0x3b, 0xf1};
    awdl_core_set_addr(peer, peer_addr);
    switch_radio_test.core = core;
    memset(&clock, 0, sizeof clock);
    oneios_awdl_tsf_map_reset(&map);
    awdl_tsf_clock_anchor(&clock, guest0_us, guest0_ns);
    awdl_core_start(core, guest0_us);
    awdl_core_start(peer, 134000ULL);

    uint8_t mif[AWDL_MAX_FRAME];
    const size_t n = awdl_core_build_af(peer, AWDL_SUBTYPE_MIF, 134000ULL, mif, sizeof mif);
    RCHECK(n > 0);
    const uint64_t rx_tsf = oneios_awdl_tsf_map_sample(&map, &clock, 134000ULL, t1_ns);
    const struct awdl_rx_meta meta = {rx_tsf, 5220, -45};
    (void)awdl_core_rx(core, mif, n, &meta);
    const struct awdl_peer *found = awdl_core_peer(core, 0);
    RCHECK(found && found->reachable);
    const uint64_t next = awdl_core_timer(core, awdl_tsf_clock_now(&clock, t1_ns));
    RCHECK(next != UINT64_MAX && next >= rx_tsf && next - rx_tsf < 5000000ULL);

    awdl_core_stop(peer);
    awdl_core_stop(core);
    free(peer);
    free(core);
}

static uint16_t test_ipv6_l4_csum(const uint8_t ip6[40], uint8_t proto, const uint8_t *l4, size_t l4_len)
{
    uint32_t sum = 0;
    for (size_t i = 0; i < 16; i += 2) {
        sum += (uint32_t)ip6[8 + i] << 8 | ip6[8 + i + 1];
        sum += (uint32_t)ip6[24 + i] << 8 | ip6[24 + i + 1];
    }
    sum += (uint32_t)(l4_len >> 16) + (uint32_t)(l4_len & 0xffffu);
    sum += proto;
    for (size_t i = 0; i + 1 < l4_len; i += 2)
        sum += (uint32_t)l4[i] << 8 | l4[i + 1];
    if (l4_len & 1u)
        sum += (uint32_t)l4[l4_len - 1] << 8;
    while (sum >> 16)
        sum = (sum & 0xffffu) + (sum >> 16);
    uint16_t res = (uint16_t)(~sum & 0xffffu);
    if (proto == 17 && res == 0)
        res = 0xffffu;
    return res;
}

static void oneios_test_nat_linklocal(void)
{
    // Exact Batch 11 S24 Ultra MACs: wifip2pd chose 2a:18:10:78:c3:dc while Wonder allocated ea:75:90:ff:42:90.
    const uint8_t guest_mac[6] = {0x2a, 0x18, 0x10, 0x78, 0xc3, 0xdc};
    const uint8_t air_mac[6] = {0xea, 0x75, 0x90, 0xff, 0x42, 0x90};
    const uint8_t peer_mac[6] = {0x22, 0xc3, 0x02, 0xa3, 0x3b, 0xf1};
    const uint8_t expect_guest_ll6[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0x28, 0x18, 0x10, 0xff, 0xfe, 0x78, 0xc3, 0xdc};
    const uint8_t expect_air_ll6[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0xe8, 0x75, 0x90, 0xff, 0xfe, 0xff, 0x42, 0x90};
    uint8_t guest_ll6[16], air_ll6[16], peer_ll6[16];
    oneios_awdl_eui64_linklocal(guest_mac, guest_ll6);
    oneios_awdl_eui64_linklocal(air_mac, air_ll6);
    oneios_awdl_eui64_linklocal(peer_mac, peer_ll6);
    RCHECK(memcmp(guest_ll6, expect_guest_ll6, 16) == 0);
    RCHECK(memcmp(air_ll6, expect_air_ll6, 16) == 0);

    // 1. Unicast TCP TX (guest -> peer) and RX (peer -> air -> guest), verifying exact RFC 1071 TCP checksum.
    uint8_t tcp_pkt[14 + 40 + 24];
    memset(tcp_pkt, 0, sizeof tcp_pkt);
    memcpy(tcp_pkt, peer_mac, 6);
    memcpy(tcp_pkt + 6, guest_mac, 6);
    tcp_pkt[12] = 0x86;
    tcp_pkt[13] = 0xdd;
    tcp_pkt[14] = 0x60;
    tcp_pkt[14 + 5] = 24;
    tcp_pkt[14 + 6] = 6; // TCP
    tcp_pkt[14 + 7] = 64;
    memcpy(tcp_pkt + 14 + 8, guest_ll6, 16);
    memcpy(tcp_pkt + 14 + 24, peer_ll6, 16);
    uint8_t *tcp = tcp_pkt + 14 + 40;
    tcp[0] = 0xd6;
    tcp[1] = 0x90; // sport 54928
    tcp[2] = 0xc0;
    tcp[3] = 0x01; // dport 49153
    tcp[12] = 0x50;
    tcp[13] = 0x12; // SYN+ACK
    tcp[20] = 0xde;
    tcp[21] = 0xad;
    tcp[22] = 0xbe;
    tcp[23] = 0xef;
    const uint16_t orig_tcp_csum = test_ipv6_l4_csum(tcp_pkt + 14, 6, tcp, 24);
    tcp[16] = (uint8_t)(orig_tcp_csum >> 8);
    tcp[17] = (uint8_t)(orig_tcp_csum & 0xffu);

    // Same-MAC is a fast no-op.
    RCHECK(oneios_awdl_nat_tx(tcp_pkt, sizeof tcp_pkt, guest_mac, guest_mac) == 0);
    RCHECK(oneios_awdl_nat_tx(tcp_pkt, sizeof tcp_pkt, guest_mac, air_mac) == 1);
    RCHECK(memcmp(tcp_pkt + 6, air_mac, 6) == 0);
    RCHECK(memcmp(tcp_pkt + 14 + 8, air_ll6, 16) == 0);
    const uint16_t tx_tcp_got = (uint16_t)((uint16_t)tcp[16] << 8 | tcp[17]);
    tcp[16] = tcp[17] = 0;
    RCHECK(tx_tcp_got == test_ipv6_l4_csum(tcp_pkt + 14, 6, tcp, 24));

    // RX direction (Mac sending TCP SYN to air_mac / air_ll6 -> translated to guest_mac / guest_ll6).
    memcpy(tcp_pkt, air_mac, 6);
    memcpy(tcp_pkt + 6, peer_mac, 6);
    memcpy(tcp_pkt + 14 + 8, peer_ll6, 16);
    memcpy(tcp_pkt + 14 + 24, air_ll6, 16);
    tcp[16] = tcp[17] = 0;
    const uint16_t air_rx_csum = test_ipv6_l4_csum(tcp_pkt + 14, 6, tcp, 24);
    tcp[16] = (uint8_t)(air_rx_csum >> 8);
    tcp[17] = (uint8_t)(air_rx_csum & 0xffu);
    RCHECK(oneios_awdl_nat_rx(tcp_pkt, sizeof tcp_pkt, guest_mac, air_mac) == 1);
    RCHECK(memcmp(tcp_pkt, guest_mac, 6) == 0);
    RCHECK(memcmp(tcp_pkt + 14 + 24, guest_ll6, 16) == 0);
    const uint16_t rx_tcp_got = (uint16_t)((uint16_t)tcp[16] << 8 | tcp[17]);
    tcp[16] = tcp[17] = 0;
    RCHECK(rx_tcp_got == test_ipv6_l4_csum(tcp_pkt + 14, 6, tcp, 24));

    // 2. Multicast mDNS (UDP 5353) with AAAA RDATA at both even (offset 12) and odd (offset 33) byte positions.
    const uint8_t mdns_mac[6] = {0x33, 0x33, 0x00, 0x00, 0x00, 0xfb};
    const uint8_t mdns_ip6[16] = {0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xfb};
    const size_t udp_len = 56;
    uint8_t mdns_pkt[14 + 40 + 56];
    memset(mdns_pkt, 0, sizeof mdns_pkt);
    memcpy(mdns_pkt, mdns_mac, 6);
    memcpy(mdns_pkt + 6, guest_mac, 6);
    mdns_pkt[12] = 0x86;
    mdns_pkt[13] = 0xdd;
    mdns_pkt[14] = 0x60;
    mdns_pkt[14 + 5] = (uint8_t)udp_len;
    mdns_pkt[14 + 6] = 17; // UDP
    mdns_pkt[14 + 7] = 255;
    memcpy(mdns_pkt + 14 + 8, guest_ll6, 16);
    memcpy(mdns_pkt + 14 + 24, mdns_ip6, 16);
    uint8_t *udp = mdns_pkt + 14 + 40;
    udp[0] = 0x14;
    udp[1] = 0xe9; // 5353
    udp[2] = 0x14;
    udp[3] = 0xe9; // 5353
    udp[5] = (uint8_t)udp_len;
    udp[8] = 0xaa;
    udp[9] = 0xbb;
    memcpy(udp + 12, guest_ll6, 16); // even offset
    udp[32] = 0x77;
    memcpy(udp + 33, guest_ll6, 16); // odd offset
    const uint16_t orig_mdns_csum = test_ipv6_l4_csum(mdns_pkt + 14, 17, udp, udp_len);
    udp[6] = (uint8_t)(orig_mdns_csum >> 8);
    udp[7] = (uint8_t)(orig_mdns_csum & 0xffu);

    RCHECK(oneios_awdl_nat_tx(mdns_pkt, sizeof mdns_pkt, guest_mac, air_mac) == 1);
    RCHECK(memcmp(mdns_pkt + 6, air_mac, 6) == 0);
    RCHECK(memcmp(mdns_pkt + 14 + 8, air_ll6, 16) == 0);
    RCHECK(memcmp(udp + 12, air_ll6, 16) == 0);
    RCHECK(memcmp(udp + 33, air_ll6, 16) == 0);
    const uint16_t tx_mdns_got = (uint16_t)((uint16_t)udp[6] << 8 | udp[7]);
    udp[6] = udp[7] = 0;
    RCHECK(tx_mdns_got == test_ipv6_l4_csum(mdns_pkt + 14, 17, udp, udp_len));

    // 3. ICMPv6 with Hop-by-Hop extension header (e.g. MLDv2), verifying extension-header walk and checksum.
    uint8_t mld_pkt[14 + 40 + 8 + 16];
    memset(mld_pkt, 0, sizeof mld_pkt);
    memcpy(mld_pkt, mdns_mac, 6);
    memcpy(mld_pkt + 6, guest_mac, 6);
    mld_pkt[12] = 0x86;
    mld_pkt[13] = 0xdd;
    mld_pkt[14] = 0x60;
    mld_pkt[14 + 5] = 8 + 16;
    mld_pkt[14 + 6] = 0; // Hop-by-Hop
    mld_pkt[14 + 7] = 1;
    memcpy(mld_pkt + 14 + 8, guest_ll6, 16);
    memcpy(mld_pkt + 14 + 24, mdns_ip6, 16);
    mld_pkt[14 + 40] = 58; // next = ICMPv6
    mld_pkt[14 + 41] = 0;  // len = (0+1)*8 = 8
    uint8_t *icmp = mld_pkt + 14 + 48;
    icmp[0] = 143; // MLDv2 report
    icmp[7] = 1;
    const uint16_t orig_icmp_csum = test_ipv6_l4_csum(mld_pkt + 14, 58, icmp, 16);
    icmp[2] = (uint8_t)(orig_icmp_csum >> 8);
    icmp[3] = (uint8_t)(orig_icmp_csum & 0xffu);
    RCHECK(oneios_awdl_nat_tx(mld_pkt, sizeof mld_pkt, guest_mac, air_mac) == 1);
    RCHECK(memcmp(mld_pkt + 14 + 8, air_ll6, 16) == 0);
    const uint16_t tx_icmp_got = (uint16_t)((uint16_t)icmp[2] << 8 | icmp[3]);
    icmp[2] = icmp[3] = 0;
    RCHECK(tx_icmp_got == test_ipv6_l4_csum(mld_pkt + 14, 58, icmp, 16));
}

void test_radio_main(void)
{
    const int before = test_failures;
    switch_test_legacy_channels();
    switch_test_home_discovery();
    switch_test_bonjour_windows();
    switch_test_peer_window(0, 0);
    switch_test_peer_window(0xffff0000u, 1);
    switch_test_skip_micro_window();
    switch_test_queued_expiry();
    switch_test_delayed_action();
    switch_test_backpressure();
    switch_test_transfer_backpressure(0);
    switch_test_transfer_backpressure(1);
    switch_test_clock();
    switch_test_clock_renewal();
    switch_test_clock_request_events();
    switch_test_address_change();
    switch_test_recovery();
    switch_test_requeue();
    switch_test_late_window();
    oneios_test_tsf_map();
    oneios_test_nat_linklocal();
    printf("radio: backpressure, clock renewal, TX requeue, late windows, recovery, TSF map, link-local NAT: %s\n",
           test_failures == before ? "ok" : "FAILED");
}
