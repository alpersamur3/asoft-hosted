// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for OneiOSRelbufInfo.h (ported from brunostjohn/ios-on-switch-lmao
// drivers/NativeMobileDisplay/test/switch_relbuf_info_test.cpp, BSD-2-Clause-Patent).
#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "../OneiOSRelbufInfo.h"

namespace {

void testPackPayload()
{
    uint64_t words[oneios_relbuf_info::kPayloadWords] = {};
    const uint64_t t1 = 0x1122334455667788ULL;
    const uint64_t t2 = 0x99aabbccddeeff01ULL;
    oneios_relbuf_info::packPayload(42u, t1, t2, words);
    assert(words[0] == 42u);
    assert(words[1] == 0x55667788u);
    assert(words[2] == 0x11223344u);
    assert(words[3] == 0xddeeff01u);
    assert(words[4] == 0x99aabbccu);
    // Reconstruct exactly as 24B156 IOMobileFramebuffer _RelbufinfoNotifyFunc does.
    assert(((words[1] & 0xffffffffULL) | ((words[2] & 0xffffffffULL) << 32)) == t1);
    assert(((words[3] & 0xffffffffULL) | ((words[4] & 0xffffffffULL) << 32)) == t2);
}

void testNotificationCallFilter()
{
    const uint64_t enableRelbuf[4]    = {0x22d29eb20ULL, 0x10000ULL, 7ULL, 0ULL};
    const uint64_t disableRelbuf[4]   = {0ULL, 0ULL, 7ULL, 0ULL};
    const uint64_t enableVsync[4]     = {0x22d29eb20ULL, 0x10000ULL, 5ULL, 0ULL};
    const uint64_t enableFrameInfo[4] = {0x22d29eb20ULL, 0x10000ULL, 3ULL, 0ULL};

    assert(oneios_relbuf_info::isNotificationCall(72, enableRelbuf, 4));
    assert(oneios_relbuf_info::isNotificationCall(72, disableRelbuf, 4));
    assert(!oneios_relbuf_info::isNotificationCall(72, enableVsync, 4));
    assert(!oneios_relbuf_info::isNotificationCall(72, enableFrameInfo, 4));
    assert(!oneios_relbuf_info::isNotificationCall(12, enableRelbuf, 4));
    assert(!oneios_relbuf_info::isNotificationCall(72, enableRelbuf, 2));
    assert(!oneios_relbuf_info::isNotificationCall(72, nullptr, 4));
}

void testClientLifecycle()
{
    oneios_relbuf_info::Table<void *, uintptr_t, void *> table;
    void *c1 = reinterpret_cast<void *>(uintptr_t(0x1000));
    void *c2 = reinterpret_cast<void *>(uintptr_t(0x2000));
    void *t1 = reinterpret_cast<void *>(uintptr_t(0xa000));
    void *t2 = reinterpret_cast<void *>(uintptr_t(0xb000));

    uintptr_t replaced = 99;
    assert(!table.maybeTracked(c1));
    assert(!table.registerPort(c1, 0x11, replaced));
    assert(replaced == 0u);
    assert(!table.setEnabled(c1, 0xdeadbeefULL, 0x1234ULL));

    assert(table.attach(c1, t1));
    assert(table.attach(c2, t2));
    assert(table.maybeTracked(c1));
    assert(table.maybeTracked(c2));
    assert(!table.maybeTracked(nullptr));
    assert(!table.anyReady());

    // Register port then enable (IOMFBServer's order: GetRunLoopSource(7) then RelbufInfo(..., 1)).
    assert(table.registerPort(c1, 0x11, replaced));
    assert(replaced == 0u);
    assert(!table.anyReady());
    assert(table.setEnabled(c1, 0x22d29eb20ULL, 0xfaceULL));
    assert(table.anyReady());

    // Enable before port also works once port arrives.
    assert(table.setEnabled(c2, 0x22d29eb20ULL, 0xbeefULL));
    assert(table.registerPort(c2, 0x22, replaced));
    assert(replaced == 0u);

    struct Sent {
        uintptr_t port;
        uint64_t cb;
        uint64_t ref;
        void *task;
    };
    Sent sent[8] = {};
    unsigned sentCount = 0;
    auto collect = [&]() -> unsigned {
        sentCount = 0;
        return table.forEachReady([&](uintptr_t port, uint64_t cb, uint64_t ref, void *task) {
            assert(sentCount < 8);
            sent[sentCount++] = {port, cb, ref, task};
        });
    };

    assert(collect() == 2u && sentCount == 2u);
    assert(sent[0].port == 0x11u && sent[0].ref == 0xfaceULL && sent[0].task == t1);
    assert(sent[1].port == 0x22u && sent[1].ref == 0xbeefULL && sent[1].task == t2);

    // Replacing a port returns the old port for release and preserves enabled state.
    assert(table.registerPort(c1, 0x33, replaced));
    assert(replaced == 0x11u);
    assert(collect() == 2u && sent[0].port == 0x33u);

    // Disabling via callback == 0 keeps the registered port until detach, but stops delivery.
    assert(table.setEnabled(c1, 0, 0));
    assert(collect() == 1u && sent[0].port == 0x22u);

    // Clearing port with 0 disables delivery and hands back the prior port.
    assert(table.registerPort(c2, 0, replaced));
    assert(replaced == 0x22u);
    assert(!table.anyReady());
    assert(collect() == 0u);

    // Detach releases the remaining port owned by c1 and is idempotent on repeat calls (clientClose then free).
    uintptr_t owned = 0;
    assert(table.detach(c1, owned) && owned == 0x33u);
    assert(!table.maybeTracked(c1));
    assert(!table.detach(c1, owned) && owned == 0u);

    assert(table.detach(c2, owned) && owned == 0u);
    assert(!table.maybeTracked(c2));
}

void testCapacityAndReuse()
{
    oneios_relbuf_info::Table<void *, uintptr_t, void *> table;
    for (unsigned i = 0; i < oneios_relbuf_info::kMaxClients; ++i) {
        assert(table.attach(reinterpret_cast<void *>(uintptr_t(0x100 + i)), nullptr));
    }
    assert(!table.attach(reinterpret_cast<void *>(uintptr_t(0x999)), nullptr));

    uintptr_t owned = 0;
    assert(table.detach(reinterpret_cast<void *>(uintptr_t(0x103)), owned));
    assert(table.attach(reinterpret_cast<void *>(uintptr_t(0x999)), nullptr));
}

}  // namespace

int main()
{
    testPackPayload();
    testNotificationCallFilter();
    testClientLifecycle();
    testCapacityAndReuse();
    return 0;
}
