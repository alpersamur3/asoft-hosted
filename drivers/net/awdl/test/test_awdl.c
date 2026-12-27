// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Ported from brunostjohn/ios-on-switch-lmao (drivers/SwitchWLAN/awdl/test/test_awdl.c, BSD-2-Clause-Patent).
// Host tests of the AWDL core and awdl0's Apple80211 side. Run via drivers/net/awdl/test/run_tests.sh.
#include "../awdl.h"
#include "../awdl_apple80211.h"
#include "../awdl_radio.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int test_failures;
#define failures test_failures
void test_owl_main(void);       // test_owl.c
void test_sched_main(void);     // test_sched.c
void test_radio_main(void);     // test_radio.c
void test_services_main(void);  // test_services.c
void test_election_main(void);  // test_election.c
#define CHECK(x)                                                         \
    do {                                                                 \
        if (!(x)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
            failures++;                                                  \
        }                                                                \
    } while (0)

static void hex(const char *s, uint8_t *out, size_t *n)
{
    size_t k = 0;
    for (; s[0] && s[1];) {
        if (s[0] == ' ') {
            s++;
            continue;
        }
        unsigned v;
        sscanf(s, "%2x", &v);
        out[k++] = (uint8_t)v;
        s += 2;
    }
    *n = k;
}

#define NODES 4

struct node {
    struct awdl_core *core;
    struct awdl_tsf_clock clock;
    int64_t offset;
    int32_t ppm;
    struct awdl_chan sched[AWDL_SEQ_SLOTS];
    uint64_t anchor;
    int scheduled, schedules;
    uint64_t deadline;
    int peers_present, peers_lost;
    uint8_t last_peer[6];
    uint8_t delivered[2048];
    size_t delivered_len;
    int deliveries;
    struct a80211_awdl *facade;
};
static struct node nodes[NODES];
static int nnodes;
static uint64_t sim_now;
static int reach[NODES][NODES];

struct frame {
    uint64_t at;
    int from;
    uint16_t freq;
    size_t len;
    uint8_t data[1700];
};
static struct frame air[512];
static int nair;
static int air_lost_offchannel __attribute__((unused));

static uint64_t local_of(int i, uint64_t g)
{
    return (uint64_t)((int64_t)g + nodes[i].offset + (int64_t)g * nodes[i].ppm / 1000000);
}

static uint64_t global_of(int i, uint64_t l)
{
    const int64_t x = (int64_t)l - nodes[i].offset;
    return (uint64_t)(x - x * nodes[i].ppm / 1000000);
}

static int node_index(void *ctx)
{
    return (int)(intptr_t)ctx;
}

static int sim_tx(void *ctx, const uint8_t *frame, size_t len, uint16_t freq, uint64_t stay_until, int no_ack)
{
    (void)no_ack;
    (void)stay_until;
    const int i = node_index(ctx);
    if (nair == (int)(sizeof air / sizeof air[0]) || len > sizeof air[0].data)
        return -1;
    struct frame *f = &air[nair++];
    f->from = i;
    f->freq = freq;
    f->len = len;
    memcpy(f->data, frame, len);
    f->at = 0;
    return 0;
}

static void sim_schedule(void *ctx, const struct awdl_chan seq[AWDL_SEQ_SLOTS], uint64_t anchor)
{
    struct node *n = &nodes[node_index(ctx)];
    memcpy(n->sched, seq, sizeof n->sched);
    n->anchor = anchor;
    n->scheduled = 1;
    n->schedules++;
}

static void sim_peer(void *ctx, const uint8_t addr[6], int present, int8_t rssi)
{
    struct node *n = &nodes[node_index(ctx)];
    if (present)
        n->peers_present++;
    else
        n->peers_lost++;
    memcpy(n->last_peer, addr, 6);
    if (n->facade)
        a80211_awdl_peer(n->facade, addr, present, rssi);
}

static void sim_deliver(void *ctx, const uint8_t *eth, size_t len)
{
    struct node *n = &nodes[node_index(ctx)];
    memcpy(n->delivered, eth, len < sizeof n->delivered ? len : sizeof n->delivered);
    n->delivered_len = len;
    n->deliveries++;
}

static int verbose;

static void sim_log(void *ctx, const char *line)
{
    if (verbose)
        printf("  [node %d] %s\n", node_index(ctx), line);
}

static uint16_t radio_freq(int i, uint64_t g)
{
    struct node *n = &nodes[i];
    if (!n->scheduled)
        return 0;
    const uint64_t l = local_of(i, g);
    if (l < n->anchor)
        return awdl_chan_freq(n->sched[0]);
    const uint64_t slot = ((l - n->anchor) / (64 * 1024)) % AWDL_SEQ_SLOTS;
    return awdl_chan_freq(n->sched[slot]);
}

static void sim_reset(int count)
{
    for (int i = 0; i < nnodes; ++i)
        free(nodes[i].core);
    memset(nodes, 0, sizeof nodes);
    memset(reach, 0, sizeof reach);
    nair = 0;
    sim_now = 0;
    air_lost_offchannel = 0;
    nnodes = count;
    for (int i = 0; i < count; ++i)
        for (int j = 0; j < count; ++j)
            reach[i][j] = i != j;
}

static void sim_node(int i, uint8_t last, uint32_t metric, int64_t offset, int32_t ppm)
{
    struct node *n = &nodes[i];
    n->core = (struct awdl_core *)calloc(1, awdl_core_size());
    n->offset = offset;
    n->ppm = ppm;
    const uint8_t addr[6] = {0x02, 0x11, 0x22, 0x33, 0x44, last};
    struct awdl_config cfg;
    awdl_config_default(&cfg, addr);
    cfg.self_metric = metric;
    cfg.backend = AWDL_BACKEND_SOFT;
    snprintf(cfg.hostname, sizeof cfg.hostname, "node%d", i);
    const struct awdl_host h = {(void *)(intptr_t)i, sim_tx, sim_schedule, sim_peer, sim_deliver, sim_log, NULL, NULL};
    CHECK(awdl_core_init(n->core, &h, &cfg) == 0);
    struct awdl_chan seq[AWDL_SEQ_SLOTS];
    for (unsigned k = 0; k < AWDL_SEQ_SLOTS; ++k)
        seq[k] = (struct awdl_chan){149, 0x80};
    awdl_core_set_sequence(n->core, seq, 0);
}

static void sim_start(int i, uint64_t g)
{
    awdl_core_start(nodes[i].core, local_of(i, g));
    nodes[i].deadline = awdl_core_timer(nodes[i].core, local_of(i, g));
}

static void sim_run(uint64_t until)
{
    for (long steps = 0;; ++steps) {
        if (steps > 10000000) {
            fprintf(stderr, "FAIL: simulation stuck at %llu (%d frames queued)\n", (unsigned long long)sim_now, nair);
            failures++;
            return;
        }
        uint64_t next = until;
        int which = -1, kind = 0;
        for (int i = 0; i < nnodes; ++i) {
            if (!awdl_core_running(nodes[i].core))
                continue;
            const uint64_t g = global_of(i, nodes[i].deadline);
            if (g < next) {
                next = g;
                which = i;
                kind = 1;
            }
        }
        for (int k = 0; k < nair; ++k) {
            if (!air[k].at)
                air[k].at = sim_now;
            if (air[k].at <= next) {
                next = air[k].at;
                which = k;
                kind = 2;
            }
        }
        if (next < sim_now)
            next = sim_now;
        if (which < 0 || next > until)
            break;
        sim_now = next;
        if (kind == 1) {
            struct node *n = &nodes[which];
            uint64_t l = local_of(which, sim_now);
            if (l < n->deadline)
                l = n->deadline;
            n->deadline = awdl_core_timer(n->core, l);
            if (n->deadline <= l)
                n->deadline = l + 1;
        } else {
            struct frame f = air[which];
            air[which] = air[--nair];
            for (int j = 0; j < nnodes; ++j) {
                if (!reach[j][f.from] || !awdl_core_running(nodes[j].core))
                    continue;
                if (radio_freq(j, f.at) != f.freq || radio_freq(f.from, f.at) != f.freq) {
                    air_lost_offchannel++;
                    continue;
                }
                const struct awdl_rx_meta m = {local_of(j, f.at), f.freq, -50};
                awdl_core_rx(nodes[j].core, f.data, f.len, &m);
                nodes[j].deadline = awdl_core_timer(nodes[j].core, local_of(j, f.at));
            }
        }
    }
    sim_now = until;
}

static const char *kHandMif =
    "d000 0000 ffffffffffff 0a1b2c3d4e5f 002500ff9473 1000"
    "7f 0017f2 08 10 03 00 e8030000 e0030000"
    "04 4900 95 0900 95 00 1000 6e00 0018 1000 1000 0000 03 03 03 03 0a1b2c3d4e5f 04 00 3412 0000"
    "0f 03 00 03 ffff 9b80 9b80 9b80 9b80 9b80 9b80 9b80 9b80 9b80 9b80 9b80 9b80 9b80 9b80 9b80 9b80 0000"
    "05 1500 00 0000 00 00 0a1b2c3d4e5f c8000000 c8000000 0000"
    "12 2900 0f 03 00 03 ffff 9b80 9b80 9b80 9b80 9b80 9b80 9b80 9b80 9b80 9b80 9b80 9b80 9b80 9b80 9b80 9b80 000000"
    "18 2800 0a1b2c3d4e5f 0a1b2c3d4e5f 07000000 00000000 c8000000 c8000000 00000000 00000000 07000000"
    "06 0600 00 0000 0500 00"
    "07 0800 0000 ce11 17 ff 0000"
    "0c 0d00 0403 555300 0400 0a1b2c3d4e5f"
    "10 0a00 03 06 6950686f6e65 c00c"
    "15 0200 34 02";

static void test_parse_hand_frame(void)
{
    uint8_t f[512];
    size_t n;
    hex(kHandMif, f, &n);
    struct awdl_af a;
    CHECK(awdl_af_parse(f, n, &a) == 0);
    CHECK(a.subtype == AWDL_SUBTYPE_MIF && a.version == 0x10);
    CHECK(a.phy_tx_time == 1000 && a.target_tx_time == 992);
    const uint8_t src[6] = {0x0a, 0x1b, 0x2c, 0x3d, 0x4e, 0x5f};
    CHECK(!memcmp(a.src, src, 6));
    CHECK(a.present & (1u << AWDL_TLV_SYNC_PARAMS));
    CHECK(a.sync.tx_channel == 149 && a.sync.tx_counter == 9 && a.sync.aw_period == 16 && a.sync.af_period == 110);
    CHECK(a.sync.aw_seq == 0x1234 && a.sync.presence_mode == 4 && !memcmp(a.sync.master, src, 6));
    CHECK(a.sync.has_seq && a.sync.seq.count == 16 && a.sync.seq.chan[3].number == 155 &&
          a.sync.seq.chan[3].opclass == 0x80);
    CHECK(a.present & (1u << AWDL_TLV_ELECTION_PARAMS));
    CHECK(a.election.master_metric == 200 && !memcmp(a.election.master, src, 6));
    CHECK(a.present & (1u << AWDL_TLV_ELECTION_PARAMS_V2));
    CHECK(a.election2.root_counter == 7 && a.election2.hops == 0 && a.election2.root_metric == 200);
    CHECK(a.present & (1u << AWDL_TLV_CHANNEL_SEQUENCE));
    CHECK(a.chanseq.count == 16 && awdl_chan_freq(a.chanseq.chan[0]) == 5745);
    CHECK(a.service_update_indicator == 5);
    CHECK(a.ht_caps == 0x11ce);
    CHECK(a.dps.flags == (AWDL_DPS_COUNTRY_CODE | AWDL_DPS_SOCIAL_CHANNEL_MAP | AWDL_DPS_AWDL_ADDRESS));
    CHECK(a.dps.country[0] == 'U' && a.dps.country[1] == 'S' && !memcmp(a.dps.awdl_address, src, 6));
    CHECK(!strcmp(a.hostname, "iPhone"));
    CHECK(a.awdl_version == 0x34 && a.device_class == 2);

    for (size_t k = 0; k < n; ++k) {
        uint8_t *copy = (uint8_t *)malloc(k ? k : 1);
        memcpy(copy, f, k);
        (void)awdl_af_parse(copy, k, &a);
        free(copy);
    }
    srand(1);
    for (int round = 0; round < 20000; ++round) {
        uint8_t r[300];
        memcpy(r, f, 40);
        const size_t len = 40 + (size_t)(rand() % 260);
        for (size_t k = 40; k < len; ++k)
            r[k] = (uint8_t)rand();
        uint8_t *copy = (uint8_t *)malloc(len);
        memcpy(copy, r, len);
        (void)awdl_af_parse(copy, len, &a);
        free(copy);
    }
    uint8_t g[512];
    memcpy(g, f, n);
    g[21] ^= 1;
    CHECK(awdl_af_parse(g, n, &a) < 0);
    memcpy(g, f, n);
    g[28] = 0x09;
    CHECK(awdl_af_parse(g, n, &a) < 0);
    memcpy(g, f, n);
    g[0] = 0x80;
    CHECK(awdl_af_parse(g, n, &a) < 0);
    memcpy(g, f, n);
    g[n - 4] = 0x40;
    CHECK(awdl_af_parse(g, n, &a) < 0);
}

static void test_build_roundtrip(void)
{
    sim_reset(1);
    sim_node(0, 0x01, 60, 5000000, 0);
    awdl_core_set_country(nodes[0].core, "GB");
    sim_start(0, 1000);
    uint8_t buf[1600];
    const uint64_t now = local_of(0, 77777);
    const size_t n = awdl_core_build_af(nodes[0].core, AWDL_SUBTYPE_MIF, now, buf, sizeof buf);
    CHECK(n > 100);
    struct awdl_af a;
    CHECK(awdl_af_parse(buf, n, &a) == 0);
    const uint32_t want = (1u << AWDL_TLV_SYNC_PARAMS) | (1u << AWDL_TLV_ELECTION_PARAMS) |
                          (1u << AWDL_TLV_CHANNEL_SEQUENCE) | (1u << AWDL_TLV_ELECTION_PARAMS_V2) |
                          (1u << AWDL_TLV_SERVICE_PARAMS) | (1u << AWDL_TLV_HT_CAPS) |
                          (1u << AWDL_TLV_DATA_PATH_STATE) | (1u << AWDL_TLV_VERSION);
    CHECK((a.present & want) == want);
    CHECK(a.dps.country[0] == 'G' && a.dps.country[1] == 'B');
#if ONEIOS_AWDL_IOS27
    CHECK(!(a.present & (1u << AWDL_TLV_ARPA)));
#else
    CHECK((a.present & (1u << AWDL_TLV_ARPA)) && !strcmp(a.hostname, "node0"));
#endif
    CHECK(a.sync.seq.count == 16 && a.chanseq.count == 16);
    const uint64_t target = (now & ~0xffffffffull) | a.target_tx_time;
    const uint64_t next = target + (uint64_t)a.sync.tx_counter * AWDL_TU_US;
    CHECK(a.phy_tx_time == (uint32_t)now && a.sync.aw_seq == awdl_core_aw_seq(nodes[0].core, now));
    CHECK(awdl_core_aw_start(nodes[0].core, (uint16_t)((a.sync.aw_seq & ~3u) + 4), now) == next);
    CHECK(target <= now && now - target < AWDL_TU_US && a.sync.tx_counter >= 1 && a.sync.tx_counter <= 64);
    CHECK(a.sync.presence_mode == 4 && a.sync.aw_seq != 0 && a.sync.ap_beacon_delta == 0);
    const size_t p = awdl_core_build_af(nodes[0].core, AWDL_SUBTYPE_PSF, now, buf, sizeof buf);
    CHECK(awdl_af_parse(buf, p, &a) == 0 && a.subtype == AWDL_SUBTYPE_PSF && !(a.present & (1u << AWDL_TLV_ARPA)));
    CHECK(a.sync.aw_seq != 0 && a.sync.ap_beacon_delta == 0);
    CHECK(awdl_core_build_af(nodes[0].core, AWDL_SUBTYPE_MIF, now, buf, 80) == 0);
}

static void test_data_encap(void)
{
    uint8_t eth[200], f[400], back[400];
    const uint8_t dst[6] = {0x33, 0x33, 0, 0, 0, 0xfb}, self[6] = {0x02, 1, 2, 3, 4, 5};
    memcpy(eth, dst, 6);
    memcpy(eth + 6, self, 6);
    eth[12] = 0x86;
    eth[13] = 0xdd;
    for (int i = 14; i < 200; ++i)
        eth[i] = (uint8_t)i;
    const size_t n = awdl_data_encap(eth, 200, self, 0x123, f, sizeof f);
    CHECK(n == 200 - 14 + 40);
    const uint8_t want[] = {0x08, 0x00, 0,    0,    0x33, 0x33, 0,    0,    0,    0xfb, 0x02, 1,    2,    3,
                            4,    5,    0x00, 0x25, 0x00, 0xff, 0x94, 0x73, 0x30, 0x12, 0xaa, 0xaa, 0x03, 0x00,
                            0x17, 0xf2, 0x08, 0x00, 0x03, 0x04, 0x23, 0x01, 0x00, 0x00, 0x86, 0xdd};
    CHECK(!memcmp(f, want, sizeof want));
    uint16_t seq;
    int retry;
    CHECK(awdl_data_decap(f, n, back, sizeof back, &seq, &retry) == 200 && !memcmp(back, eth, 200));
    CHECK(seq == 0x123 && !retry);
    uint8_t q[420];
    memcpy(q, f, 24);
    q[0] = 0x88;
    q[1] = 0x08;
    q[24] = 0;
    q[25] = 0;
    memcpy(q + 26, f + 24, n - 24);
    CHECK(awdl_data_decap(q, n + 2, back, sizeof back, &seq, &retry) == 200 && !memcmp(back, eth, 200) && retry);
    memcpy(q, f, n);
    q[29] = 0x18;
    CHECK(awdl_data_decap(q, n, back, sizeof back, NULL, NULL) == 0);
    memcpy(q, f, n);
    q[1] = 0x01;
    CHECK(awdl_data_decap(q, n, back, sizeof back, NULL, NULL) == 0);
    memcpy(q, f, n);
    q[17] = 0x26;
    CHECK(awdl_data_decap(q, n, back, sizeof back, NULL, NULL) == 0);
    CHECK(awdl_data_decap(f, 39, back, sizeof back, NULL, NULL) == 0);
    CHECK(awdl_data_encap(eth, 13, self, 0, f, sizeof f) == 0);

    uint8_t big_eth[1514], big_plain[1600], big_wrap[1600], big_back[1600];
    memcpy(big_eth, dst, 6);
    memcpy(big_eth + 6, self, 6);
    big_eth[12] = 0x86;
    big_eth[13] = 0xdd;
    for (size_t i = 14; i < sizeof big_eth; ++i)
        big_eth[i] = (uint8_t)(i * 3 + 1);
    const size_t plain_len = awdl_data_encap(big_eth, sizeof big_eth, self, 0x456, big_plain, sizeof big_plain);
    CHECK(plain_len == 24 + 1516);
    memcpy(big_wrap, big_plain, 24);
    big_wrap[0] = 0x88;
    big_wrap[24] = 0;
    big_wrap[25] = 0;
    const uint8_t rfc1042[8] = {0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00, 0x05, 0xec};
    memcpy(big_wrap + 26, rfc1042, sizeof rfc1042);
    memcpy(big_wrap + 34, big_plain + 24, 1516);
    const size_t wrap_len = 26 + 8 + 1516;
    CHECK(awdl_data_decap(big_wrap, wrap_len, big_back, sizeof big_back, &seq, &retry) == sizeof big_eth);
    CHECK(!memcmp(big_back, big_eth, sizeof big_eth) && seq == 0x456 && !retry);
    big_wrap[wrap_len] = 0xde;
    big_wrap[wrap_len + 1] = 0xad;
    CHECK(awdl_data_decap(big_wrap, wrap_len + 2, big_back, sizeof big_back, &seq, &retry) == sizeof big_eth);
    CHECK(!memcmp(big_back, big_eth, sizeof big_eth));
    uint8_t amsdu[1600];
    memcpy(amsdu, big_plain, 24);
    amsdu[0] = 0x88;
    amsdu[24] = 0x80;
    amsdu[25] = 0;
    memcpy(amsdu + 26, dst, 6);
    memcpy(amsdu + 32, self, 6);
    amsdu[38] = (uint8_t)((8 + 1516) >> 8);
    amsdu[39] = (uint8_t)((8 + 1516) & 0xff);
    memcpy(amsdu + 40, big_wrap + 26, 8 + 1516);
    struct awdl_msdu msdu;
    CHECK(awdl_data_msdus(amsdu, 40 + 8 + 1516, &msdu, 1, &seq, &retry) == 1);
    CHECK(msdu.ethertype == 0x86dd && msdu.len == 1500 && seq == 0x456);
    CHECK(!memcmp(msdu.payload, big_eth + 14, 1500));
}

static void test_sync_two_nodes(void)
{
    sim_reset(2);
    sim_node(0, 0x0a, 200, 1700000, 0);
    sim_node(1, 0x0b, 60, 333333, 40);
    sim_start(0, 0);
    sim_start(1, 50000);
    sim_run(3000000);
    CHECK(awdl_core_role(nodes[0].core) == AWDL_ROLE_ROOT);
    CHECK(awdl_core_role(nodes[1].core) == AWDL_ROLE_FOLLOWER);
    CHECK(!memcmp(awdl_core_election(nodes[1].core)->root, awdl_core_election(nodes[0].core)->root, 6));
    CHECK(awdl_core_election(nodes[1].core)->hops == 1);
    for (uint64_t g = 3000000; g < 3500000; g += 9973) {
        const uint16_t s0 = awdl_core_aw_seq(nodes[0].core, local_of(0, g));
        const uint16_t s1 = awdl_core_aw_seq(nodes[1].core, local_of(1, g));
        CHECK(s0 == s1);
        const uint64_t a0 = global_of(0, awdl_core_aw_start(nodes[0].core, s0, local_of(0, g)));
        const uint64_t a1 = global_of(1, awdl_core_aw_start(nodes[1].core, s1, local_of(1, g)));
        const int64_t d = (int64_t)a0 - (int64_t)a1;
        const int64_t bound = 4 + (int64_t)(g - 3000000 + 120000) * 45 / 1000000;
        CHECK(d > -bound && d < bound);
    }
    CHECK(nodes[0].peers_present == 1 && nodes[1].peers_present == 1);
    CHECK(nodes[1].schedules >= 2);
    const struct awdl_peer *p = awdl_core_find(nodes[1].core, (const uint8_t[6]){0x02, 0x11, 0x22, 0x33, 0x44, 0x0a});
#if ONEIOS_AWDL_IOS27
    CHECK(p && p->reachable && !p->hostname[0] && p->awdl_version == 0x34);
#else
    CHECK(p && p->reachable && !strcmp(p->hostname, "node0") && p->awdl_version == 0x34);
#endif
    CHECK(p && p->sync.af_period == 110);
    const struct awdl_peer *follower = awdl_core_find(nodes[0].core, nodes[0].last_peer);
    CHECK(follower && follower->sync.af_period == 440);
    const struct awdl_stats *st = awdl_core_stats(nodes[0].core);
    CHECK(st->psf_tx > 20 && st->mif_tx > 40);

    uint8_t eth[120];
    memcpy(eth, (const uint8_t[6]){0x02, 0x11, 0x22, 0x33, 0x44, 0x0a}, 6);
    memcpy(eth + 6, (const uint8_t[6]){0x02, 0x11, 0x22, 0x33, 0x44, 0x0b}, 6);
    eth[12] = 0x86;
    eth[13] = 0xdd;
    for (int i = 14; i < 120; ++i)
        eth[i] = (uint8_t)(i * 3);
    CHECK(awdl_core_output(nodes[1].core, eth, sizeof eth, local_of(1, sim_now)) == 0);
    sim_run(sim_now + 200000);
    CHECK(nodes[0].deliveries == 1 && nodes[0].delivered_len == sizeof eth &&
          !memcmp(nodes[0].delivered, eth, sizeof eth));
    memcpy(eth, (const uint8_t[6]){0x33, 0x33, 0, 0, 0, 0xfb}, 6);
    CHECK(awdl_core_output(nodes[0].core, eth, sizeof eth, local_of(0, sim_now)) == 0);
    sim_run(sim_now + AWDL_SEQ_SLOTS * AWDL_EAW_TU * AWDL_TU_US);
    CHECK(nodes[1].deliveries == 1 && !memcmp(nodes[1].delivered, eth, 6));
    CHECK(!memcmp(nodes[1].delivered + 6, (const uint8_t[6]){0x02, 0x11, 0x22, 0x33, 0x44, 0x0a}, 6));
    memcpy(eth, (const uint8_t[6]){0x02, 0x99, 0x99, 0x99, 0x99, 0x99}, 6);
    CHECK(awdl_core_output(nodes[1].core, eth, sizeof eth, local_of(1, sim_now)) < 0);

    reach[1][0] = 0;
    sim_run(sim_now + 5000000);
    CHECK(nodes[1].peers_lost == 0 && awdl_core_role(nodes[1].core) == AWDL_ROLE_FOLLOWER);
    sim_run(sim_now + AWDL_PEER_TIMEOUT_US);
    CHECK(nodes[1].peers_lost == 1);
    CHECK(awdl_core_role(nodes[1].core) == AWDL_ROLE_ROOT);
    awdl_core_stop(nodes[0].core);
    awdl_core_stop(nodes[1].core);
}

static void test_election_chain(void)
{
    sim_reset(3);
    sim_node(0, 0x0a, 300, 0, 0);
    sim_node(1, 0x0b, 100, 999999, -25);
    sim_node(2, 0x0c, 60, 123456, 30);
    reach[0][2] = reach[2][0] = 0;
    sim_start(0, 0);
    sim_start(1, 10000);
    sim_start(2, 20000);
    sim_run(4000000);
    CHECK(awdl_core_role(nodes[0].core) == AWDL_ROLE_ROOT);
    CHECK(awdl_core_role(nodes[1].core) == AWDL_ROLE_FOLLOWER && awdl_core_election(nodes[1].core)->hops == 1);
    CHECK(awdl_core_role(nodes[2].core) == AWDL_ROLE_FOLLOWER && awdl_core_election(nodes[2].core)->hops == 2);
    CHECK(!memcmp(awdl_core_election(nodes[2].core)->root, awdl_core_election(nodes[0].core)->root, 6));
    CHECK(
        !memcmp(awdl_core_election(nodes[2].core)->parent, (const uint8_t[6]){0x02, 0x11, 0x22, 0x33, 0x44, 0x0b}, 6));
    const uint64_t g = 4000000;
    const uint16_t s0 = awdl_core_aw_seq(nodes[0].core, local_of(0, g));
    CHECK(awdl_core_aw_seq(nodes[2].core, local_of(2, g)) == s0);
    const int64_t d = (int64_t)global_of(0, awdl_core_aw_start(nodes[0].core, s0, local_of(0, g))) -
                      (int64_t)global_of(2, awdl_core_aw_start(nodes[2].core, s0, local_of(2, g)));
    CHECK(d > -16 && d < 16);
    reach[1][0] = reach[0][1] = 0;
    sim_run(sim_now + AWDL_PEER_TIMEOUT_US + 3000000);
    CHECK(awdl_core_role(nodes[1].core) == AWDL_ROLE_ROOT);
    CHECK(awdl_core_role(nodes[2].core) == AWDL_ROLE_FOLLOWER && awdl_core_election(nodes[2].core)->hops == 1);
    CHECK(!memcmp(awdl_core_election(nodes[2].core)->root, (const uint8_t[6]){0x02, 0x11, 0x22, 0x33, 0x44, 0x0b}, 6));
    for (int i = 0; i < 3; ++i)
        awdl_core_stop(nodes[i].core);
}

static void test_two_channel_sequence(void)
{
    sim_reset(2);
    sim_node(0, 0x0a, 200, 0, 0);
    sim_node(1, 0x0b, 60, 77777, 10);
    struct awdl_chan seq[AWDL_SEQ_SLOTS];
    for (unsigned i = 0; i < AWDL_SEQ_SLOTS; ++i)
        seq[i] = i % 2 ? (struct awdl_chan){6, 0x51} : (struct awdl_chan){155, 0x80};
    sim_start(0, 0);
    sim_start(1, 0);
    awdl_core_set_sequence(nodes[0].core, seq, local_of(0, 0));
    awdl_core_set_sequence(nodes[1].core, seq, local_of(1, 0));
    sim_run(3000000);
    CHECK(awdl_core_role(nodes[1].core) == AWDL_ROLE_FOLLOWER);
    CHECK(nodes[1].peers_present == 1);
    const uint64_t g = 3000000;
    CHECK(awdl_core_aw_seq(nodes[0].core, local_of(0, g)) == awdl_core_aw_seq(nodes[1].core, local_of(1, g)));
    CHECK(awdl_chan_freq(awdl_core_channel_at(nodes[1].core, local_of(1, g))) ==
          awdl_chan_freq(awdl_core_channel_at(nodes[0].core, local_of(0, g))));
    awdl_core_stop(nodes[0].core);
    awdl_core_stop(nodes[1].core);
}

static void test_tsf_clock(void)
{
    struct awdl_tsf_clock k;
    memset(&k, 0, sizeof k);
    for (uint64_t s = 0; s <= 10; ++s) {
        const uint64_t host = 5000000000ull + s * 1000000000ull;
        const uint64_t tsf = 1000000 + s * 1000020;
        awdl_tsf_clock_anchor(&k, tsf, host);
    }
    const uint64_t host = 5000000000ull + 10500000000ull;
    const uint64_t want = 1000000 + 10 * 1000020 + 500010;
    const int64_t err = (int64_t)awdl_tsf_clock_now(&k, host) - (int64_t)want;
    CHECK(err > -5 && err < 5);
    const int64_t back = (int64_t)awdl_tsf_clock_host(&k, want) - (int64_t)host;
    CHECK(back > -5000 && back < 5000);
}

static void test_ring(void)
{
    static uint8_t buf[512];
    static volatile uint32_t state[2];
    struct a80211_ring r;
    CHECK(a80211_ring_init(&r, buf, sizeof buf, state) == 0);
    uint8_t payload[200], out[4096];
    char ifname[16];
    uint32_t event, len;
    for (int i = 0; i < 200; ++i)
        payload[i] = (uint8_t)(i ^ 0x5a);
    for (int round = 0; round < 300; ++round) {
        const uint32_t n = (uint32_t)(round * 37 % 150);
        CHECK(a80211_ring_post(&r, 47, "awdl0", payload, n) == 0);
        CHECK(a80211_ring_take(&r, &event, ifname, out, &len, sizeof out) == 1);
        CHECK(event == 47 && len == n && !memcmp(out, payload, n) && !strcmp(ifname, "awdl0"));
        CHECK((state[0] & 3) == 0 && state[0] == state[1]);
    }
    CHECK(a80211_ring_take(&r, &event, ifname, out, &len, sizeof out) == 0);
    int posted = 0;
    while (a80211_ring_post(&r, 46, "awdl0", payload, 68) == 0)
        posted++;
    CHECK(posted >= 3 && r.dropped == 1);
    for (int i = 0; i < posted; ++i)
        CHECK(a80211_ring_take(&r, &event, ifname, out, &len, sizeof out) == 1 && event == 46);
    CHECK(a80211_ring_take(&r, &event, ifname, out, &len, sizeof out) == 0);
    CHECK(a80211_ring_post(&r, 1, "awdl0", payload, 0xff1) == -1);
    CHECK(a80211_ring_init(&r, buf, sizeof buf, state) == 0);
    CHECK(a80211_ring_post(&r, 195, "awdl0", payload, 5) == 0);
    uint32_t w;
    uint16_t h;
    memcpy(&w, buf, 4);
    CHECK(w == 0x57);
    memcpy(&h, buf + 0x18, 2);
    CHECK(h == 5);
    memcpy(&h, buf + 0x1a, 2);
    CHECK(h == 3);
    memcpy(&w, buf + 0x1c, 4);
    CHECK(w == 195);
    CHECK(!memcmp(buf + 0x20, "awdl0", 6));
    CHECK(state[1] == 0x30 + 8);
}

static struct a80211_ring facade_ring;
static int started, stopped, start_error;

static int f_start(void *ctx)
{
    (void)ctx;
    started++;
    return start_error;
}

static void f_stop(void *ctx)
{
    (void)ctx;
    stopped++;
}

static void f_post(void *ctx, uint32_t event, const void *payload, uint32_t len)
{
    (void)ctx;
    a80211_ring_post(&facade_ring, event, "awdl0", payload, len);
}

static void test_facade(void)
{
    static uint8_t buf[8192];
    static volatile uint32_t state[2];
    CHECK(a80211_ring_init(&facade_ring, buf, sizeof buf, state) == 0);
    sim_reset(2);
    sim_node(0, 0x0a, 200, 0, 0);
    sim_node(1, 0x0b, 60, 4242, 0);
    static struct a80211_awdl f;
    const uint8_t caps[12] = {0x4c, 0x46, 0x0a, 0, 0x01};
    const struct a80211_awdl_ops ops = {NULL, f_start, f_stop, f_post, NULL, NULL};
    a80211_awdl_init(&f, nodes[1].core, &ops, "awdl0", "en0", caps);
    nodes[1].facade = &f;
    uint8_t data[512];
    uint32_t len;
    int32_t val = 0;
    len = 0;
    CHECK(a80211_awdl_request(&f, 0, A80211_IOC_VIRTUAL_IF_PARENT, &val, data, &len, 16, 0) == 0 && len == 16 &&
          !strcmp((char *)data, "en0"));
    CHECK(a80211_awdl_request(&f, 0, A80211_IOC_CARD_CAPABILITIES, &val, data, &len, 16, 0) == 0 && (data[4] & 1));
    CHECK(a80211_awdl_request(&f, 0, A80211_IOC_SSID, &val, data, &len, 32, 0) == ENOENT);
    CHECK(a80211_awdl_request(&f, 0, A80211_IOC_DRIVER_VERSION, &val, data, &len, 256, 0) == 0 &&
          !strcmp((char *)data, "OneiOS AWDL 1"));
    started = stopped = start_error = 0;
    struct a80211_awdl_sync_enabled invalid = {1, 0, 1};
    len = sizeof invalid - 1;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_SYNC_ENABLED, &val, &invalid, &len, sizeof invalid, 0) == EINVAL);
    len = sizeof invalid;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_SYNC_ENABLED, &val, NULL, &len, len, 0) == EINVAL);
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_SYNC_ENABLED, &val, &invalid, &len, len - 1, 0) == EINVAL);
    invalid.version = 0;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_SYNC_ENABLED, &val, &invalid, &len, len, 0) == EINVAL);
    invalid.version = 1;
    invalid.enabled = 2;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_SYNC_ENABLED, &val, &invalid, &len, len, 0) == EINVAL);
    CHECK(!started && !f.enabled && !awdl_core_running(f.core));
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_CTL, &val, &invalid, &len, len, 0) == EOPNOTSUPP);
    data[0] = 0xa5;
    CHECK(a80211_awdl_request(&f, 0, A80211_IOC_AWDL_STATISTICS, &val, data, &len, 1, 0) == EOPNOTSUPP &&
          data[0] == 0xa5);
    const struct a80211_awdl_sync_enabled on = {1, 0, 1};
    memcpy(data, &on, sizeof on);
    len = sizeof on;
    sim_start(0, 0);
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_SYNC_ENABLED, &val, data, &len, sizeof data, local_of(1, 0)) == 0);
    CHECK(started == 1 && awdl_core_running(nodes[1].core));
    nodes[1].deadline = awdl_core_timer(nodes[1].core, local_of(1, 0));
    len = 0;
    CHECK(a80211_awdl_request(&f, 0, A80211_IOC_AWDL_SYNC_CHANNEL_SEQUENCE, &val, data, &len, 400, 0) == 0 &&
          len == 400);
    struct a80211_awdl_sync_channel_sequence seq;
    memcpy(&seq, data, sizeof seq);
    CHECK(seq.length == 16 && seq.channel[0].channel == 149 && seq.channel[15].channel == 149 &&
          (seq.channel[0].flags & 0x10));
    struct a80211_awdl_peer_traffic_registration t;
    memset(&t, 0, sizeof t);
    t.version = 1;
    t.active = 1;
    t.unique_id_length = 17;
    memcpy(t.unique_id, "com.apple.airdrop", 17);
    len = sizeof t;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_PEER_TRAFFIC_REGISTRATION, &val, &t, &len, sizeof t, 0) == 0 &&
          f.traffic_registrations == 1);
    len = 4;
    CHECK(a80211_awdl_request(&f, 1, 116, &val, data, &len, 4, 0) == EOPNOTSUPP);
    sim_run(2000000);
    char ifname[16];
    uint32_t event;
    uint8_t out[256];
    int presence = 0;
    while (a80211_ring_take(&facade_ring, &event, ifname, out, &len, sizeof out) == 1) {
        if (event != A80211_M_PEER_PRESENCE)
            continue;
        struct a80211_peer_presence p;
        CHECK(len == sizeof p);
        memcpy(&p, out, sizeof p);
        CHECK(!memcmp(p.address, (const uint8_t[6]){0x02, 0x11, 0x22, 0x33, 0x44, 0x0a}, 6));
        CHECK(A80211_PEER_PRESENT == 0 && A80211_PEER_ABSENT == 1);
        CHECK(p.state == A80211_PEER_PRESENT);
        presence++;
    }
    CHECK(presence == 1);
    len = 0;
    CHECK(a80211_awdl_request(&f, 0, A80211_IOC_AWDL_ADVERTISERS, &val, data, &len, 44 * 4, 0) == 0 && len == 44);
    const struct a80211_awdl_sync_enabled off = {1, 0, 0};
    len = sizeof off;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_SYNC_ENABLED, &val, (void *)&off, &len, sizeof off, 0) == 0);
    CHECK(stopped == 1 && !awdl_core_running(nodes[1].core));
    CHECK(a80211_ring_take(&facade_ring, &event, ifname, out, &len, sizeof out) == 1 &&
          event == A80211_M_PEER_PRESENCE);
    struct a80211_peer_presence p;
    memcpy(&p, out, sizeof p);
    CHECK(p.state == A80211_PEER_ABSENT);
    awdl_core_stop(nodes[0].core);

    // down interface fallback helper
    struct a80211_awdl_down_if down;
    const uint8_t sta[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    CHECK(a80211_awdl_down_if(sta, &down) == 0 && memcmp(down.lladdr, sta, 6) != 0 && (down.lladdr[0] & 0x02));
    CHECK(a80211_awdl_down_if((const uint8_t[6]){0}, &down) == -1);
    CHECK(a80211_awdl_down_media_status() == A80211_IFM_AVALID);
}

static void test_virtual_interface_state(void)
{
    sim_reset(1);
    sim_node(0, 0x0a, 200, 0, 0);
    static struct a80211_awdl f;
    const uint8_t caps[12] = {0};
    const struct a80211_awdl_ops ops = {NULL, f_start, f_stop, NULL, NULL, NULL};
    a80211_awdl_init(&f, nodes[0].core, &ops, "awdl0", "en0", caps);
    started = stopped = start_error = 0;
    struct switch_a80211_virtual_if_state state = {0, A80211_VIF_ROLE_AWDL, {1, 0, 0}};
    uint32_t len = sizeof state;
    int32_t val = 0;
#if ONEIOS_AWDL_IOS27
    CHECK(sizeof state == 20);
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_VIRTUAL_IF_STATE, &val, &state, &len, sizeof state, 0) == 0);
    CHECK(!f.enabled && !awdl_core_running(f.core) && started == 0 && stopped == 0);
    state.active = 1;
    CHECK(a80211_awdl_request(&f, 0, A80211_IOC_VIRTUAL_IF_STATE, &val, &state, &len, sizeof state, 0) == EOPNOTSUPP);
    len--;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_VIRTUAL_IF_STATE, &val, &state, &len, sizeof state, 0) == EINVAL);
    len = sizeof state;
    state.active = 2;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_VIRTUAL_IF_STATE, &val, &state, &len, sizeof state, 0) == EINVAL);
    state.active = 1;
    state.role = A80211_VIF_ROLE_NAN;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_VIRTUAL_IF_STATE, &val, &state, &len, sizeof state, 0) == EOPNOTSUPP);
    state.role = A80211_VIF_ROLE_AWDL;
    state.channel.version = 0;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_VIRTUAL_IF_STATE, &val, &state, &len, sizeof state, 0) == EINVAL);
    state.channel.version = 1;
    state.channel.channel = 149;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_VIRTUAL_IF_STATE, &val, &state, &len, sizeof state, 0) == EOPNOTSUPP);
    state.channel.channel = 0;
    state.channel.flags = 0x10;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_VIRTUAL_IF_STATE, &val, &state, &len, sizeof state, 0) == EOPNOTSUPP);
    state.channel.flags = 0;
    CHECK(started == 0 && stopped == 0 && !f.enabled);
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_VIRTUAL_IF_STATE, &val, &state, &len, sizeof state, 0) == 0);
    CHECK(f.enabled && awdl_core_running(f.core) && started == 1);
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_VIRTUAL_IF_STATE, &val, &state, &len, sizeof state, 0) == 0);
    CHECK(started == 1);
    state.active = 0;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_VIRTUAL_IF_STATE, &val, &state, &len, sizeof state, 0) == 0);
    CHECK(!f.enabled && !awdl_core_running(f.core) && stopped == 1);
    state.active = 1;
    start_error = EIO;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_VIRTUAL_IF_STATE, &val, &state, &len, sizeof state, 0) == EIO);
    CHECK(!f.enabled && !awdl_core_running(f.core) && started == 2);
    start_error = 0;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_VIRTUAL_IF_STATE, &val, &state, &len, sizeof state, 0) == 0);
    CHECK(f.enabled && awdl_core_running(f.core) && started == 3);
    const struct a80211_awdl_sync_enabled off = {1, 0, 0};
    len = sizeof off;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_SYNC_ENABLED, &val, (void *)&off, &len, sizeof off, 0) == 0);
    CHECK(!f.enabled && !awdl_core_running(f.core) && stopped == 2);
#endif
}

static void test_peer_service_clear(void)
{
    sim_reset(1);
    sim_node(0, 0x0a, 200, 0, 0);
    struct a80211_awdl f;
    const uint8_t caps[12] = {0};
    const struct a80211_awdl_ops ops = {0};
    a80211_awdl_init(&f, nodes[0].core, &ops, "awdl0", "en0", caps);
    uint8_t data[21] = {[0] = 1, [10] = 1};
    uint32_t len = 20;
    int32_t val = 0;
#if ONEIOS_AWDL_IOS27
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_PEER_SERVICE_REQUEST, &val, data, &len, sizeof data, 0) == 0);
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_PEER_SERVICE_REQUEST, &val, data, &len, sizeof data, 0) == 0);
    CHECK(!f.enabled && !awdl_core_running(f.core));
    for (unsigned i = 19; i <= 21; i += 2) {
        len = i;
        CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_PEER_SERVICE_REQUEST, &val, data, &len, sizeof data, 0) == EINVAL);
    }
    len = 20;
    data[0] = 2;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_PEER_SERVICE_REQUEST, &val, data, &len, sizeof data, 0) == EINVAL);
    data[0] = 1;
    data[10] = 2;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_PEER_SERVICE_REQUEST, &val, data, &len, sizeof data, 0) == EINVAL);
    data[10] = 0;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_PEER_SERVICE_REQUEST, &val, data, &len, sizeof data, 0) ==
          EOPNOTSUPP);
    data[10] = 1;
    for (unsigned i = 4; i < 19; i++) {
        if (i == 10 || i == 16 || i == 17)
            continue;
        data[i] = 1;
        CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_PEER_SERVICE_REQUEST, &val, data, &len, sizeof data, 0) ==
              EOPNOTSUPP);
        data[i] = 0;
    }
    data[16] = 1;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_PEER_SERVICE_REQUEST, &val, data, &len, sizeof data, 0) == EINVAL);
    len++;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_PEER_SERVICE_REQUEST, &val, data, &len, sizeof data, 0) == EINVAL);
#endif
}

#if ONEIOS_AWDL_IOS27
static void test_service_action_event(void)
{
    sim_reset(1);
    sim_node(0, 0x0a, 200, 0, 0);
    uint8_t frame[64] = {
        [0] = 0xd0, [4] = 0xff, [5] = 0xff, [6] = 0xff, [7] = 0xff, [8] = 0xff, [9] = 0xff,
        [10] = 0x02, [15] = 0xab, [24] = 0x7f, [26] = 0x17, [27] = 0xf2, [28] = 0x08,
        [29] = 0x10, [30] = 3, [40] = AWDL_TLV_SERVICE_REQUEST, [41] = 5, [47] = 0x01,
    };
    memcpy(frame + 16, awdl_bssid, 6);
    const struct awdl_rx_meta meta = {0x0807060504030201ull, 5220, -58};
    const size_t length = 48;
    CHECK(awdl_core_rx(nodes[0].core, frame, length, &meta) == 0);
    awdl_core_start(nodes[0].core, 0);
    CHECK(awdl_core_rx(nodes[0].core, frame, length, &meta) == 1);
    CHECK(awdl_core_rx(nodes[0].core, frame, length - 1, &meta) == 0);
    frame[4] = 0x02;
    CHECK(awdl_core_rx(nodes[0].core, frame, length, &meta) == 0);
    frame[4] = 0xff;

    uint8_t event[96];
    memset(event, 0xcc, sizeof event);
    CHECK(switch_a80211_awdl_action_rx(event, sizeof event - 1, frame, length, &meta) == 0);
    CHECK(switch_a80211_awdl_action_rx(event, sizeof event, frame, length, &meta) == sizeof event);
    const uint8_t fields[72] = {
        [0] = 2, [5] = 0xab, [6] = 0x00, [7] = 0x25, [9] = 0xff, [10] = 0x94, [11] = 0x73,
        [12] = 1, [16] = 44, [20] = 0x12, [44] = 0xc6, [45] = 0xff, [46] = 0xff, [47] = 0xff,
        [56] = 1, [57] = 2, [58] = 3, [59] = 4, [60] = 5, [61] = 6, [62] = 7, [63] = 8,
    };
    CHECK(memcmp(event, fields, sizeof fields) == 0);
    CHECK(memcmp(event + sizeof fields, frame + 24, length - 24) == 0);
    awdl_core_stop(nodes[0].core);
}
#endif

static int switch_test_peer_service(struct a80211_awdl *f, const uint8_t *tlv, uint16_t bytes, uint8_t remove)
{
    uint8_t data[sizeof(struct a80211_peer_service_request) + AWDL_MAX_FRAME];
    const struct a80211_peer_service_request request = {.version = 1, .delete_request = remove, .data_len = bytes};
    memcpy(data, &request, sizeof request);
    if (bytes)
        memcpy(data + sizeof request, tlv, bytes);
    uint32_t length = (uint32_t)sizeof request + bytes;
    int32_t value = 0;
    return a80211_awdl_request(f, 1, A80211_IOC_AWDL_PEER_SERVICE_REQUEST, &value, data, &length, sizeof data, 0);
}

static void test_airdrop_srv_on_scheduled_mif(void)
{
    sim_reset(2);
    sim_node(0, 0x0a, 200, 0, 0);
    sim_node(1, 0x0b, 100, 0, 0);
    const uint8_t caps[12] = {0};
    const struct a80211_awdl_ops ops = {0};
    struct a80211_awdl f;
    a80211_awdl_init(&f, nodes[0].core, &ops, "awdl0", "en0", caps);

    static const uint8_t response[] = {
        2, 51, 0, 27, 0, 12, '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b',
        8, '_', 'a', 'i', 'r', 'd', 'r', 'o', 'p', 0xc0, 0x0c, 0, 33, 1, 18, 0, 0, 0,
        0, 0, 0, 0, 0x22, 0x42, 4, 'p', 'e', 'e', 'r', 5, 'l', 'o', 'c', 'a', 'l', 0,
    };
    const int result = switch_test_peer_service(&f, response, sizeof response, 0);
#if ONEIOS_AWDL_IOS27
    CHECK(result == 0);
    CHECK(f.enabled && awdl_core_running(f.core));
    awdl_core_start(nodes[1].core, 0);
    const uint64_t deadline = awdl_core_timer(f.core, 0);
    CHECK(deadline != UINT64_MAX);
    if (deadline == UINT64_MAX)
        return;
    awdl_core_timer(f.core, deadline);
    int mifs = 0;
    for (int i = 0; i < nair; ++i) {
        const struct frame *frame = &air[i];
        struct awdl_af af;
        if (awdl_af_parse(frame->data, frame->len, &af) || af.subtype != AWDL_SUBTYPE_MIF)
            continue;
        ++mifs;
        CHECK(frame->from == 0 && frame->freq == 5745);
        CHECK(af.present & awdl_tlv_bit(AWDL_TLV_SERVICE_RESPONSE));
        static const uint8_t on_air[] = {
            2, 35, 0, 16, 0, 12, '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 0xc0, 0x07,
            33, 13, 0, 0, 0, 0, 0, 0, 0, 0x22, 0x42, 4, 'p', 'e', 'e', 'r', 0xc0, 0x0c,
        };
        CHECK(frame->len >= sizeof on_air &&
              !memcmp(frame->data + frame->len - sizeof on_air, on_air, sizeof on_air));
        const struct awdl_rx_meta meta = {deadline, frame->freq, -48};
        CHECK(awdl_core_rx(nodes[1].core, frame->data, frame->len, &meta) == 1);
        const struct awdl_peer *peer = awdl_core_find(nodes[1].core, af.src);
        CHECK(peer && peer->reachable);
        uint8_t event[72 + AWDL_MAX_FRAME];
        const size_t bytes = switch_a80211_awdl_action_rx(event, sizeof event, frame->data, frame->len, &meta);
        CHECK(bytes == 72 + frame->len - 24);
        if (bytes) {
            CHECK(!memcmp(event, af.src, 6));
            CHECK(!memcmp(event + 72, frame->data + 24, frame->len - 24));
        }
    }
    CHECK(mifs == 1);
    uint8_t arpa[80], bloom[32], svcs[64];
    size_t arpa_len = 0;
    uint8_t has_bloom = 0;
    uint16_t sui = 0;
    const size_t full =
        switch_awdl_core_pack_fullmac(f.core, arpa, sizeof arpa, &arpa_len, bloom, &has_bloom, svcs, sizeof svcs, &sui);
    CHECK(has_bloom == 1 && full == 38);
    uint8_t small[16];
    CHECK(switch_awdl_core_pack_fullmac(f.core, NULL, 0, NULL, NULL, NULL, small, sizeof small, NULL) == 0);
    // A second record that would exceed the cap must not drop the first complete record.
    static const uint8_t txt[] = {
        2,   42,  0,   27, 0,   12,  '0', '1', '2', '3', '4', '5', '6',  '7',  '8',
        '9', 'a', 'b', 8,  '_', 'a', 'i', 'r', 'd', 'r', 'o', 'p', 0xc0, 0x0c, 0,
        16,  1,   9,   0,  0,   0,   8,   'f', 'l', 'a', 'g', 's', '=',  '1',  '0',
    };
    CHECK(switch_test_peer_service(&f, txt, sizeof txt, 0) == 0);
    const size_t partial =
        switch_awdl_core_pack_fullmac(f.core, arpa, sizeof arpa, &arpa_len, bloom, &has_bloom, svcs, 48, &sui);
    CHECK(partial == 38);
#endif
}

#if ONEIOS_AWDL_IOS27
static void test_discovery_demand(void)
{
    sim_reset(1);
    sim_node(0, 0x0a, 200, 0, 0);
    struct a80211_awdl f;
    const uint8_t caps[12] = {0};
    const struct a80211_awdl_ops ops = {NULL, f_start, f_stop, NULL, NULL, NULL};
    const uint8_t browse[] = {1, 18, 0, 0, 0, 0, 0, 8, '_', 'a', 'i', 'r', 'd', 'r', 'o', 'p', 0xc0, 0x0c, 0, 12, 1};
    a80211_awdl_init(&f, nodes[0].core, &ops, "awdl0", "en0", caps);
    started = stopped = 0;
    start_error = EIO;
    CHECK(switch_test_peer_service(&f, browse, sizeof browse - 1, 0) == EINVAL && !started);
    CHECK(switch_test_peer_service(&f, browse, sizeof browse, 0) == EIO && !f.enabled && started == 1);
    uint8_t frame[AWDL_MAX_FRAME];
    struct awdl_af action;
    size_t bytes = awdl_core_build_af(f.core, AWDL_SUBTYPE_MIF, 0, frame, sizeof frame);
    CHECK(!awdl_af_parse(frame, bytes, &action) && !(action.present & awdl_tlv_bit(AWDL_TLV_SERVICE_REQUEST)));

    start_error = EINPROGRESS;
    CHECK(switch_test_peer_service(&f, browse, sizeof browse, 0) == 0 && f.enabled && started == 2);
    CHECK(!awdl_core_running(f.core));
    CHECK(switch_test_peer_service(&f, browse, sizeof browse, 0) == 0 && started == 2);
    CHECK(switch_test_peer_service(&f, NULL, 0, 1) == 0 && !f.enabled && stopped == 1);
    CHECK(switch_a80211_awdl_resume(&f, 0) == 0 && started == 2);

    start_error = 0;
    CHECK(switch_test_peer_service(&f, browse, sizeof browse, 0) == 0 && awdl_core_running(f.core) && started == 3);
    struct a80211_awdl_peer_traffic_registration traffic = {.version = 1, .active = 1};
    uint32_t len = sizeof traffic;
    int32_t val = 0;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_PEER_TRAFFIC_REGISTRATION, &val, &traffic, &len,
                              sizeof traffic, 0) == 0 &&
          started == 3);
    CHECK(switch_test_peer_service(&f, browse, sizeof browse, 1) == 0 && f.enabled && stopped == 1);
    traffic.active = 0;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_PEER_TRAFFIC_REGISTRATION, &val, &traffic, &len,
                              sizeof traffic, 0) == 0 &&
          !f.enabled && stopped == 2);

    struct switch_a80211_virtual_if_state state = {0, A80211_VIF_ROLE_AWDL, {1, 0, 0}};
    len = sizeof state;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_VIRTUAL_IF_STATE, &val, &state, &len, sizeof state, 0) == 0);
    CHECK(switch_test_peer_service(&f, browse, sizeof browse, 0) == 0 && !f.enabled && started == 3);
    state.active = 1;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_VIRTUAL_IF_STATE, &val, &state, &len, sizeof state, 0) == 0);
    CHECK(switch_test_peer_service(&f, NULL, 0, 1) == 0 && f.enabled && started == 4 && stopped == 2);
    switch_a80211_awdl_suspend(&f);
    CHECK(f.enabled && !awdl_core_running(f.core));
    CHECK(switch_a80211_awdl_resume(&f, 0) == 0 && awdl_core_running(f.core) && started == 5);
    awdl_core_stop(f.core);
}

static void test_parent_state_feedback(void)
{
    sim_reset(1);
    sim_node(0, 0x0a, 200, 0, 0);
    struct a80211_awdl f;
    const uint8_t caps[12] = {0};
    const struct a80211_awdl_ops ops = {NULL, f_start, f_stop, NULL, NULL, NULL};
    a80211_awdl_init(&f, nodes[0].core, &ops, "awdl0", "en0", caps);
    started = stopped = start_error = 0;
    struct switch_a80211_virtual_if_state state = {1, A80211_VIF_ROLE_AWDL, {1, 0, 0}};
    CHECK(switch_a80211_awdl_parent_state(&f, &state, sizeof state - 1) == EINVAL);
    CHECK(switch_a80211_awdl_parent_state(&f, &state, sizeof state) == 0 && !f.enabled && !started);

    struct a80211_awdl_peer_traffic_registration traffic = {.version = 1, .active = 1};
    uint32_t len = sizeof traffic;
    int32_t val = 0;
    switch_awdl_core_radio_ready(f.core, 0);
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_PEER_TRAFFIC_REGISTRATION, &val, &traffic, &len,
                              sizeof traffic, 0) == 0 &&
          f.enabled && started == 1);
    struct a80211_awdl_sync_enabled sync;
    len = 0;
    CHECK(a80211_awdl_request(&f, 0, A80211_IOC_AWDL_SYNC_ENABLED, &val, &sync, &len, sizeof sync, 0) == 0 &&
          !sync.enabled);
    switch_awdl_core_radio_ready(f.core, 1);
    CHECK(switch_a80211_awdl_parent_state(&f, &state, sizeof state) == 0 && started == 1);

    switch_a80211_awdl_suspend(&f);
    state.active = 0;
    CHECK(switch_a80211_awdl_parent_state(&f, &state, sizeof state) == 0 && f.enabled && !stopped);
    len = 0;
    CHECK(a80211_awdl_request(&f, 0, A80211_IOC_AWDL_SYNC_ENABLED, &val, &sync, &len, sizeof sync, 0) == 0 &&
          !sync.enabled);
    CHECK(switch_a80211_awdl_resume(&f, 0) == 0 && awdl_core_running(f.core) && started == 2);
    traffic.active = 0;
    len = sizeof traffic;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_PEER_TRAFFIC_REGISTRATION, &val, &traffic, &len,
                              sizeof traffic, 0) == 0 &&
          !f.enabled && stopped == 1);
}
#endif

static unsigned switch_ready_events;

static void switch_ready_post(void *ctx, uint32_t event, const void *payload, uint32_t len)
{
    (void)ctx;
    CHECK(event == A80211_M_AWDL_SYNC_STATE_CHANGED && !payload && !len);
    switch_ready_events++;
}

static void test_facade_readiness(void)
{
    sim_reset(1);
    sim_node(0, 0x0a, 200, 0, 0);
    static struct a80211_awdl f;
    const uint8_t caps[12] = {0};
    const struct a80211_awdl_ops ops = {NULL, NULL, NULL, switch_ready_post, NULL, NULL};
    a80211_awdl_init(&f, nodes[0].core, &ops, "awdl0", "en0", caps);
    switch_ready_events = 0;
    switch_a80211_awdl_refresh(&f);
    f.enabled = 1;
    switch_a80211_awdl_refresh(&f);
    CHECK(switch_ready_events == 0 && !f.published_ready);
    awdl_core_start(f.core, 0);
    switch_a80211_awdl_refresh(&f);
    switch_a80211_awdl_refresh(&f);
    CHECK(switch_ready_events == 1 && f.published_ready);
    awdl_core_stop(f.core);
    switch_a80211_awdl_refresh(&f);
    switch_a80211_awdl_refresh(&f);
    CHECK(switch_ready_events == 2 && !f.published_ready && f.enabled);
    awdl_core_start(f.core, 0);
    switch_a80211_awdl_refresh(&f);
    f.enabled = 0;
    switch_a80211_awdl_refresh(&f);
    CHECK(switch_ready_events == 4 && !f.published_ready);
    awdl_core_stop(f.core);
}

static int switch_committed_active(void *ctx)
{
    return *(const int *)ctx;
}

static void test_facade_committed_activation(void)
{
    sim_reset(1);
    sim_node(0, 0x0a, 200, 0, 0);
    struct a80211_awdl f;
    int committed = 0;
    const uint8_t caps[12] = {0};
    const struct a80211_awdl_ops ops = {&committed, NULL, NULL, switch_ready_post, NULL, switch_committed_active};
    a80211_awdl_init(&f, nodes[0].core, &ops, "awdl0", "en0", caps);
    switch_ready_events = 0;
    f.enabled = 1;
    awdl_core_start(f.core, 1000);
    switch_a80211_awdl_refresh(&f);
    CHECK(!switch_a80211_awdl_active(&f) && switch_ready_events == 0);

    committed = 1;
    switch_a80211_awdl_refresh(&f);
    CHECK(switch_a80211_awdl_active(&f) && switch_ready_events == 1);
    switch_awdl_core_radio_ready(f.core, 0);
    switch_a80211_awdl_refresh(&f);
    CHECK(!switch_awdl_core_ready(f.core) && switch_a80211_awdl_active(&f) && switch_ready_events == 1);
    struct a80211_awdl_sync_enabled response;
    uint32_t length = 0;
    int32_t val = 0;
    CHECK(!a80211_awdl_request(&f, 0, A80211_IOC_AWDL_SYNC_ENABLED, &val, &response, &length, sizeof response, 0));
    CHECK(response.enabled == 1 && length == sizeof response);
    uint32_t state[2];
    length = 0;
    CHECK(!a80211_awdl_request(&f, 0, A80211_IOC_STATE, &val, &state, &length, sizeof state, 0));
    CHECK(state[0] == 1 && state[1] == 4);
    CHECK(awdl_core_timer(f.core, 2000) == UINT64_MAX);
    switch_awdl_core_radio_ready(f.core, 1);
    switch_a80211_awdl_refresh(&f);
    CHECK(switch_ready_events == 1);

    committed = 0;
    switch_a80211_awdl_refresh(&f);
    switch_a80211_awdl_suspend(&f);
    CHECK(f.enabled && !switch_a80211_awdl_active(&f) && switch_ready_events == 2);
    committed = 1;
    switch_a80211_awdl_refresh(&f);
    CHECK(!switch_a80211_awdl_active(&f) && switch_ready_events == 2);
    committed = 0;
    CHECK(!switch_a80211_awdl_resume(&f, 3000));
    switch_a80211_awdl_refresh(&f);
    CHECK(!switch_a80211_awdl_active(&f) && switch_ready_events == 2);
    committed = 1;
    switch_a80211_awdl_refresh(&f);
    CHECK(switch_a80211_awdl_active(&f) && switch_ready_events == 3);
    f.enabled = 0;
    switch_a80211_awdl_refresh(&f);
    CHECK(!switch_a80211_awdl_active(&f) && switch_ready_events == 4);
    awdl_core_stop(f.core);
}

static void test_wildcard_traffic_registration_coex(void)
{
    struct awdl_core *core = (struct awdl_core *)calloc(1, awdl_core_size());
    const uint8_t addr[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x0a};
    struct awdl_config cfg;
    awdl_config_default(&cfg, addr);
    cfg.backend = AWDL_BACKEND_SOFT;
    const struct awdl_host h = {NULL, sim_tx, NULL, NULL, NULL, NULL};
    CHECK(awdl_core_init(core, &h, &cfg) == 0);

    struct a80211_awdl f;
    const uint8_t caps[12] = {0};
    const struct a80211_awdl_ops ops = {NULL, f_start, f_stop, NULL, NULL, NULL};
    a80211_awdl_init(&f, core, &ops, "awdl0", "en0", caps);
    awdl_core_start(f.core, 1000);
    awdl_core_set_infra(f.core, 2437, 1000);
    CHECK(awdl_slots_away(awdl_core_sequence(f.core), 2437) == 2);

    struct a80211_awdl_peer_traffic_registration wildcard = {.version = 1, .active = 1};
    uint32_t len = sizeof wildcard;
    int32_t val = 0;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_PEER_TRAFFIC_REGISTRATION, &val, &wildcard, &len, sizeof wildcard,
                              2000) == 0);
    CHECK(f.traffic_registrations == 1 && f.peer_traffic_registrations == 0);
    CHECK(awdl_slots_away(awdl_core_sequence(f.core), 2437) == 2);

    struct a80211_awdl_peer_traffic_registration peer = {.version = 1, .active = 1, .address = {2, 1, 2, 3, 4, 5}};
    len = sizeof peer;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_PEER_TRAFFIC_REGISTRATION, &val, &peer, &len, sizeof peer, 3000) ==
          0);
    CHECK(f.traffic_registrations == 2 && f.peer_traffic_registrations == 1);
    CHECK(awdl_slots_away(awdl_core_sequence(f.core), 2437) == 7);

    peer.active = 0;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_PEER_TRAFFIC_REGISTRATION, &val, &peer, &len, sizeof peer, 4000) ==
          0);
    CHECK(f.traffic_registrations == 1 && f.peer_traffic_registrations == 0);
    CHECK(awdl_slots_away(awdl_core_sequence(f.core), 2437) == 2);

    wildcard.active = 0;
    CHECK(a80211_awdl_request(&f, 1, A80211_IOC_AWDL_PEER_TRAFFIC_REGISTRATION, &val, &wildcard, &len, sizeof wildcard,
                              5000) == 0);
    CHECK(f.traffic_registrations == 0 && f.peer_traffic_registrations == 0);
    awdl_core_stop(f.core);
    free(core);
}

struct offload_tx_rec {
    unsigned count;
    uint16_t tokens[8];
    uint8_t fc1[8];
};

static int offload_rec_tx(void *ctx, const uint8_t *frame, size_t len, uint16_t freq, uint64_t stay, int no_ack)
{
    (void)freq;
    (void)stay;
    (void)no_ack;
    struct offload_tx_rec *r = (struct offload_tx_rec *)ctx;
    uint16_t tok = 0;
    if (r->count < 8 && switch_awdl_data_token(frame, len, &tok)) {
        r->tokens[r->count] = tok;
        r->fc1[r->count] = frame[1];
        ++r->count;
    }
    return 0;
}

static void test_offload_unacked_retry_and_fifo(void)
{
    struct awdl_core *core = (struct awdl_core *)calloc(1, awdl_core_size());
    const uint8_t us[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x0a};
    const uint8_t peer[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x0b};
    struct awdl_config cfg;
    awdl_config_default(&cfg, us);
    cfg.offload_af = 1;
    struct offload_tx_rec rec = {0};
    const struct awdl_host h = {&rec, offload_rec_tx, NULL, NULL, NULL, NULL};
    CHECK(awdl_core_init(core, &h, &cfg) == 0);
    awdl_core_start(core, 1000);
    switch_awdl_core_fw_peer(core, peer, 1, -45, 0x34, 2, "mac", 1000);

    uint8_t eth[64] = {0};
    memcpy(eth, peer, 6);
    memcpy(eth + 6, us, 6);
    eth[12] = 0x86;
    eth[13] = 0xdd;
    CHECK(awdl_core_output(core, eth, sizeof eth, 2000) == 0);
    CHECK(rec.count == 1 && (rec.fc1[0] & 0x08) == 0);

    /* Up to 3 retries on UNACKED, each with 802.11 Retry bit set; 4th UNACKED retires the frame. */
    const uint16_t tok0 = rec.tokens[0];
    for (unsigned attempt = 1; attempt <= 3; ++attempt) {
        switch_awdl_core_tx_done(core, tok0, SWITCH_AWDL_TX_UNACKED, 0, 2000 + attempt * 1000);
        switch_awdl_core_tx_ready(core, 2000 + attempt * 1000);
        CHECK(rec.count == 1 + attempt);
        CHECK(rec.tokens[attempt] == tok0 && (rec.fc1[attempt] & 0x08) == 0x08);
    }
    switch_awdl_core_tx_done(core, tok0, SWITCH_AWDL_TX_UNACKED, 0, 6000);
    switch_awdl_core_tx_ready(core, 6000);
    CHECK(rec.count == 4);

    /* FIFO order preserved when an earlier frame expires into retry_after backoff. */
    rec.count = 0;
    CHECK(awdl_core_output(core, eth, sizeof eth, 10000) == 0);
    CHECK(awdl_core_output(core, eth, sizeof eth, 10100) == 0);
    CHECK(rec.count == 2);
    const uint16_t first_tok = rec.tokens[0];
    const uint16_t second_tok = rec.tokens[1];
    switch_awdl_core_tx_done(core, first_tok, SWITCH_AWDL_TX_EXPIRED, 0, 10200);
    switch_awdl_core_tx_done(core, second_tok, SWITCH_AWDL_TX_ACKED, 0, 10200);
    CHECK(awdl_core_output(core, eth, sizeof eth, 10300) == 0);
    /* Third frame must NOT jump ahead of backed-off first_tok before retry_after (10200 + 16384). */
    CHECK(rec.count == 2);
    awdl_core_timer(core, 10200 + 16384);
    CHECK(rec.count == 4 && rec.tokens[2] == first_tok && rec.tokens[3] != first_tok);

    awdl_core_stop(core);
    free(core);
}

struct offload_data_rec {
    unsigned tx_calls;
    unsigned deliver_calls;
};

static int offload_data_tx(void *ctx, const uint8_t *frame, size_t len, uint16_t freq, uint64_t stay, int no_ack)
{
    (void)frame;
    (void)len;
    (void)freq;
    (void)stay;
    (void)no_ack;
    ++((struct offload_data_rec *)ctx)->tx_calls;
    return 0;
}

static void offload_data_deliver(void *ctx, const uint8_t *eth, size_t len)
{
    (void)eth;
    (void)len;
    ++((struct offload_data_rec *)ctx)->deliver_calls;
}

static void test_offload_data_bypasses_txq_and_decap(void)
{
    struct awdl_core *core = (struct awdl_core *)calloc(1, awdl_core_size());
    const uint8_t us[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x0a};
    const uint8_t peer[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x0b};
    struct awdl_config cfg;
    awdl_config_default(&cfg, us);
    cfg.offload_af = 1;
    cfg.offload_data = 1;
    struct offload_data_rec rec = {0};
    const struct awdl_host h = {&rec, offload_data_tx, NULL, NULL, offload_data_deliver, NULL};
    CHECK(awdl_core_init(core, &h, &cfg) == 0);
    awdl_core_start(core, 1000);
    switch_awdl_core_fw_peer(core, peer, 1, -45, 0x34, 2, "mac", 1000);

    uint8_t eth[64] = {0};
    memcpy(eth, peer, 6);
    memcpy(eth + 6, us, 6);
    eth[12] = 0x86;
    eth[13] = 0xdd;
    CHECK(awdl_core_output(core, eth, sizeof eth, 2000) < 0);
    CHECK(rec.tx_calls == 0);
    switch_awdl_core_tx_ready(core, 3000);
    CHECK(awdl_core_timer(core, 4000) == UINT64_MAX);
    CHECK(rec.tx_calls == 0);

    uint8_t enc[AWDL_MAX_FRAME];
    const size_t enc_len = awdl_data_encap(eth, sizeof eth, peer, 1, enc, sizeof enc);
    CHECK(enc_len > 0);
    const struct awdl_rx_meta rxm = {5000, 5745, -45};
    CHECK(awdl_core_rx(core, enc, enc_len, &rxm) == 0);
    CHECK(rec.deliver_calls == 0);

    awdl_core_stop(core);
    free(core);
}

static void role_log_cb(void *ctx, const char *line)
{
    unsigned *count = (unsigned *)ctx;
    if (line && (!strncmp(line, "AWDL: root,", 11) || !strncmp(line, "AWDL: follower,", 15)))
        ++(*count);
}

static void test_election_role_log_only(void)
{
    /* Verify awdl_run_election and switch_awdl_core_fw_role only log on role changes, not parent/root MAC rotation. */
    struct awdl_core *core = (struct awdl_core *)calloc(1, awdl_core_size());
    const uint8_t us[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x0a};
    const uint8_t root_a[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x0b};
    const uint8_t root_b[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x0c};
    struct awdl_config cfg;
    awdl_config_default(&cfg, us);
    cfg.offload_af = 1;
    unsigned role_logs = 0;
    const struct awdl_host h = {&role_logs, offload_data_tx, NULL, NULL, NULL, role_log_cb};
    CHECK(awdl_core_init(core, &h, &cfg) == 0);
    awdl_core_start(core, 1000);
    CHECK(role_logs == 0);

    /* ROOT -> FOLLOWER logs once. */
    switch_awdl_core_fw_role(core, AWDL_ROLE_FOLLOWER, root_a, root_a, 520, 1, 1);
    CHECK(role_logs == 1);
    /* Staying FOLLOWER with a rotated root/parent MAC stays quiet. */
    switch_awdl_core_fw_role(core, AWDL_ROLE_FOLLOWER, root_b, root_b, 530, 2, 1);
    CHECK(role_logs == 1 && !memcmp(awdl_core_election(core)->root, root_b, 6));
    /* FOLLOWER -> ROOT logs once. */
    switch_awdl_core_fw_role(core, AWDL_ROLE_ROOT, us, us, 60, 0, 0);
    CHECK(role_logs == 2);
    awdl_core_stop(core);
    free(core);

    /* Soft-backend election path: two stronger masters arriving sequentially only log on ROOT -> FOLLOWER. */
    struct awdl_core *soft = (struct awdl_core *)calloc(1, awdl_core_size());
    struct awdl_core *peer_a = (struct awdl_core *)calloc(1, awdl_core_size());
    struct awdl_core *peer_b = (struct awdl_core *)calloc(1, awdl_core_size());
    role_logs = 0;
    awdl_config_default(&cfg, us);
    CHECK(awdl_core_init(soft, &h, &cfg) == 0);
    awdl_config_default(&cfg, root_a);
    cfg.self_metric = 500;
    const struct awdl_host h_peer = {NULL, offload_data_tx, NULL, NULL, NULL, NULL};
    CHECK(awdl_core_init(peer_a, &h_peer, &cfg) == 0);
    awdl_config_default(&cfg, root_b);
    cfg.self_metric = 600;
    CHECK(awdl_core_init(peer_b, &h_peer, &cfg) == 0);
    awdl_core_start(soft, 1000);
    awdl_core_start(peer_a, 1000);
    awdl_core_start(peer_b, 1000);
    CHECK(role_logs == 0);

    uint8_t frame[AWDL_MAX_FRAME];
    const struct awdl_rx_meta rxm = {2000, 5745, -45};
    size_t flen = awdl_core_build_af(peer_a, AWDL_SUBTYPE_MIF, 2000, frame, sizeof frame);
    CHECK(flen > 0);
    awdl_core_rx(soft, frame, flen, &rxm);
    CHECK(awdl_core_role(soft) == AWDL_ROLE_FOLLOWER && role_logs == 1);

    /* Stronger root_b displaces root_a while soft stays FOLLOWER -> no extra role log. */
    const struct awdl_rx_meta rxm2 = {3000, 5745, -45};
    flen = awdl_core_build_af(peer_b, AWDL_SUBTYPE_MIF, 3000, frame, sizeof frame);
    CHECK(flen > 0);
    awdl_core_rx(soft, frame, flen, &rxm2);
    CHECK(awdl_core_role(soft) == AWDL_ROLE_FOLLOWER && !memcmp(awdl_core_election(soft)->root, root_b, 6));
    CHECK(role_logs == 1);

    awdl_core_stop(peer_b);
    awdl_core_stop(peer_a);
    awdl_core_stop(soft);
    free(peer_b);
    free(peer_a);
    free(soft);
}

int main(int argc, char **argv)
{
    verbose = argc > 1 && !strcmp(argv[1], "-v");
    test_parse_hand_frame();
    test_build_roundtrip();
    test_data_encap();
    test_sync_two_nodes();
    test_election_chain();
    test_two_channel_sequence();
    test_tsf_clock();
    test_ring();
    test_facade();
    test_wildcard_traffic_registration_coex();
    test_offload_unacked_retry_and_fifo();
    test_offload_data_bypasses_txq_and_decap();
    test_election_role_log_only();
    test_virtual_interface_state();
    test_peer_service_clear();
    test_airdrop_srv_on_scheduled_mif();
#if ONEIOS_AWDL_IOS27
    test_services_main();
    test_discovery_demand();
    test_parent_state_feedback();
    test_service_action_event();
#endif
    test_facade_readiness();
    test_facade_committed_activation();
    test_owl_main();
    test_sched_main();
    test_radio_main();
    test_election_main();
    sim_reset(0);
    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    puts("AWDL: hand-built MIF parse + fuzz, PSF/MIF round trip, data encap/decap, two-node sync (40 ppm), "
         "three-node chain election + root loss, two-channel sequence, TSF clock, IO80211 event ring, awdl0 requests, "
         "PEER_PRESENCE, iOS 27 D2D services & bloom filter, OWL wire match, shared radio schedules, radio clock & "
         "backpressure, Mac election decisions: ok");
    return 0;
}
