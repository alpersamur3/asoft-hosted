// SPDX-License-Identifier: MIT
// Private FFI: configuration is owned here, not exposed as a packed Rust struct.
#include "qmi/qmux_proxy.h"
#include <stdint.h>
#include <stdlib.h>

qmi_transport *br_bb_sim_open(void *ctx);
typedef void (*oneios_raw_fn)(void *, const uint8_t *, size_t);
typedef void (*oneios_calls_fn)(void *, int, unsigned, const qmux_call *);

struct oneios_qmux {
    qmux_proxy *proxy;
    oneios_calls_fn calls;
    void *ctx;
};

static void calls(void *opaque, const qmux_calls *status)
{
    struct oneios_qmux *q = opaque;
    if (q->calls) q->calls(q->ctx, status->subscription, status->n, status->call);
}

void *oneios_qmux_new(unsigned interface, bool simulated, oneios_raw_fn out, oneios_calls_fn voice, void *ctx)
{
    if (!out || (interface != 4 && interface != 5)) return NULL;
    struct oneios_qmux *q = calloc(1, sizeof *q);
    if (!q) return NULL;
    q->calls = voice;
    q->ctx = ctx;
    qmux_proxy_config cfg;
    qmux_proxy_config_default(&cfg);
    cfg.open_transport = simulated ? br_bb_sim_open : NULL;
    cfg.bind_subscription = interface == 4 ? QMUX_BIND_AUTO : QMUX_BIND_OTHER;
    cfg.calls = calls;
    cfg.calls_ctx = q;
    // No diagnostic traffic dump, no guest-supplied policy, and no disabling the default policy.
    cfg.max_clients_per_service = 64;
    q->proxy = qmux_proxy_create(&cfg, out, ctx);
    if (!q->proxy) { free(q); return NULL; }
    return q;
}

void oneios_qmux_push(void *opaque, const uint8_t *data, size_t len)
{
    struct oneios_qmux *q = opaque;
    qmux_proxy_from_guest(q->proxy, data, len);
}

void oneios_qmux_free(void *opaque)
{
    struct oneios_qmux *q = opaque;
    if (!q) return;
    qmux_proxy_destroy(q->proxy);
    free(q);
}

#include "baseband/celldata.h"
void *oneios_data_new(br_cd_send_fn out, void *ctx)
{
    br_celldata_config cfg = { .first_netdev = QMUX_DATA_MUX_BASE };
    return br_celldata_create(&cfg, out, ctx);
}
void oneios_data_push(void *p, unsigned unit, const uint8_t *bytes, size_t len)
{
    if (unit > QMUX_DATA_MUX_LAST - QMUX_DATA_MUX_BASE) return;
    br_celldata_from_guest(p, unit, bytes, len);
}
void oneios_data_free(void *p)
{
    br_celldata_destroy(p);
}
