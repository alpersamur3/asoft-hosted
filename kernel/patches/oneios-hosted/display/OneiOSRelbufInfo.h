// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ported from brunostjohn/ios-on-switch-lmao (drivers/NativeMobileDisplay/SwitchRelbufInfo.h,
// BSD-2-Clause-Patent, commits e4b1b52919 and a7bb323b42).
//
// 24B156 IOMobileFramebufferRelbufInfo (notification type 7, EnableNotifications selector 72): delivers each retired
// swap's swapId and mach_absolute_time latch timestamp via sendAsyncResult64WithOptions(..., kIOUserNotifyOptionCanDrop)
// so QuartzCore's IOMFBDisplay satisfies swap_wait immediately without polling. Opt-in on OneiOS via
// oneios-display-relbuf=1 (default 0).
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace oneios_relbuf_info {

constexpr uint32_t kNotificationType = 7;
constexpr uint32_t kEnableNotificationsSelector = 72;
constexpr uint32_t kPayloadWords = 5;
constexpr unsigned kMaxClients = 8;

inline void packPayload(uint32_t swapId, uint64_t time1, uint64_t time2, uint64_t out[kPayloadWords])
{
    out[0] = swapId;
    out[1] = static_cast<uint32_t>(time1);
    out[2] = static_cast<uint32_t>(time1 >> 32);
    out[3] = static_cast<uint32_t>(time2);
    out[4] = static_cast<uint32_t>(time2 >> 32);
}

inline bool isNotificationCall(uint32_t selector, const uint64_t *scalarInput, uint32_t scalarInputCount)
{
    return selector == kEnableNotificationsSelector && scalarInput && scalarInputCount >= 3 &&
           scalarInput[2] == kNotificationType;
}

template <typename ClientPtr, typename Port, typename TaskPtr> struct Table {
    struct Entry {
        ClientPtr client = nullptr;
        TaskPtr task = nullptr;
        Port port = Port{};
        uint64_t callback = 0;
        uint64_t refCon = 0;
        bool enabled = false;
    };

    Entry entries[kMaxClients] = {};

    // Lock-free fast-path precheck so non-display IOUserClient tear-downs avoid touching the display work loop.
    bool maybeTracked(ClientPtr client) const
    {
        if (!client) return false;
        for (const Entry &e : entries) {
            if (__atomic_load_n(&e.client, __ATOMIC_RELAXED) == client) return true;
        }
        return false;
    }

    Entry *find(ClientPtr client)
    {
        if (!client) return nullptr;
        for (Entry &e : entries) {
            if (e.client == client) return &e;
        }
        return nullptr;
    }

    bool attach(ClientPtr client, TaskPtr task)
    {
        if (!client) return false;
        if (Entry *existing = find(client)) {
            existing->task = task;
            return true;
        }
        for (Entry &e : entries) {
            if (!e.client) {
                e = {};
                e.task = task;
                __atomic_store_n(&e.client, client, __ATOMIC_RELEASE);
                return true;
            }
        }
        return false;
    }

    bool registerPort(ClientPtr client, Port port, Port &replacedPort)
    {
        replacedPort = Port{};
        Entry *e = find(client);
        if (!e) return false;
        replacedPort = e->port;
        e->port = port;
        if (port == Port{}) e->enabled = false;
        return true;
    }

    bool setEnabled(ClientPtr client, uint64_t callback, uint64_t refCon)
    {
        Entry *e = find(client);
        if (!e) return false;
        if (callback) {
            e->callback = callback;
            e->refCon = refCon;
            e->enabled = true;
        } else {
            e->callback = 0;
            e->refCon = 0;
            e->enabled = false;
        }
        return true;
    }

    bool detach(ClientPtr client, Port &ownedPort)
    {
        ownedPort = Port{};
        Entry *e = find(client);
        if (!e) return false;
        ownedPort = e->port;
        e->task = nullptr;
        e->port = Port{};
        e->callback = 0;
        e->refCon = 0;
        e->enabled = false;
        __atomic_store_n(&e->client, static_cast<ClientPtr>(nullptr), __ATOMIC_RELEASE);
        return true;
    }

    bool anyReady() const
    {
        for (const Entry &e : entries) {
            if (e.client && e.enabled && e.port != Port{} && e.callback) return true;
        }
        return false;
    }

    template <typename Fn> unsigned forEachReady(Fn &&fn) const
    {
        unsigned count = 0;
        for (const Entry &e : entries) {
            if (e.client && e.enabled && e.port != Port{} && e.callback) {
                fn(e.port, e.callback, e.refCon, e.task);
                ++count;
            }
        }
        return count;
    }
};

}  // namespace oneios_relbuf_info
