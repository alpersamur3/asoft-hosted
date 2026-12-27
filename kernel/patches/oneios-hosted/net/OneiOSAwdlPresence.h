// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Ported from brunostjohn/ios-on-switch-lmao (drivers/SwitchWLAN/SwitchWLANAwdlPresence.h, BSD-2-Clause-Patent) for
// OneiOS (Galaxy S24 Ultra SM-S928B, iOS 27).
#ifndef ONEIOS_AWDL_PRESENCE_H
#define ONEIOS_AWDL_PRESENCE_H

#include <stdint.h>
#include <string.h>

struct OneiOSPeerIdentity {
    uint32_t generation;
    uint64_t incarnation;
    uint8_t address[6];
    int8_t rssi;

    bool same(const OneiOSPeerIdentity &other) const
    {
        return generation == other.generation && incarnation == other.incarnation &&
               !memcmp(address, other.address, sizeof address);
    }
};

struct OneiOSAwdlPresence {
    OneiOSPeerIdentity installed;
    bool installedRoute, published;

    bool ready(const OneiOSPeerIdentity &desired) const
    {
        return installedRoute && published && installed.same(desired);
    }

    enum class Change { None, Add, Remove };

    Change change(const OneiOSPeerIdentity *desired) const
    {
        if (installedRoute)
            return desired && installed.same(*desired) ? (published ? Change::None : Change::Add) : Change::Remove;
        return desired ? Change::Add : Change::None;
    }

    int complete(Change action, const OneiOSPeerIdentity &request, const OneiOSPeerIdentity *current)
    {
        if (action == Change::Remove) {
            const bool wasPublished = published;
            *this = {};
            return wasPublished ? -1 : 0;
        }
        installed = request;
        installedRoute = true;
        published = current && current->same(request);
        return published ? 1 : 0;
    }
};

#endif
