// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "../../../../../drivers/bridge/oneios_bridge_proto.h"

using IOByteCount = uint64_t;
using IOReturn = int;
enum { kIOReturnSuccess, kIOReturnBadArgument, kIOReturnNotReady, kIOReturnNoSpace,
       kIOReturnBusy, kIOReturnTimeout, kAksError };
enum { NSEC_PER_MSEC = 1, THREAD_ABORTSAFE = 1, THREAD_AWAKENED = 0 };
constexpr unsigned kClasses = 32;
constexpr unsigned kMaxKey = 512;

struct Descriptor {
    IOByteCount getLength() const { return 512; }
    IOByteCount readBytes(IOByteCount, void *, IOByteCount) const { return 0; }
    IOByteCount writeBytes(IOByteCount, const void *, IOByteCount) const { return 0; }
};

struct IOExternalMethodArguments {
    const void *structureInput = nullptr;
    Descriptor *structureInputDescriptor = nullptr;
    void *structureOutput = nullptr;
    IOByteCount structureOutputSize = 0;
    Descriptor *structureOutputDescriptor = nullptr;
    IOByteCount structureOutputDescriptorSize = 0;
    uint64_t *scalarOutput = nullptr;
    uint32_t scalarOutputCount = 0;
};

struct IOLock {};
static IOLock lock;
static bool requested, success = true, respond = true;
static unsigned sends;
static IOLock *IOLockAlloc() { return &lock; }
static void IOLockLock(IOLock *) {}
static void IOLockUnlock(IOLock *) {}
static void IOLockWakeup(IOLock *, void *, bool) {}
static int IOLockSleepDeadline(IOLock *, void *, uint64_t, int) { return 1; }
static uint64_t mach_absolute_time() { return 0; }
static void clock_interval_to_deadline(unsigned ms, unsigned, uint64_t *deadline) { *deadline = ms; }
static void PE_parse_boot_argn(const char *, uint32_t *value, size_t) { *value = requested; }
using Reply = void (*)(void *, uint16_t, const uint8_t *, uint32_t);
static Reply receiver;
static void oneios_bridge_listen(uint16_t channel, Reply callback, void *)
{
    assert(channel == OB_CH_KEYSTORE);
    receiver = callback;
}

static uint32_t oneios_bridge_channels() { return 1u << OB_CH_KEYSTORE; }

static int oneios_bridge_send(uint16_t channel, uint16_t type, const void *data, uint32_t length)
{
    assert(channel == OB_CH_KEYSTORE && type == OB_KEYSTORE_REQUEST);
    ++sends;
    ob_keystore_header request;
    memcpy(&request, data, sizeof(request));
    assert(request.length + sizeof(request) == length);
    if (!respond) return 0;

    struct {
        ob_keystore_header header;
        uint8_t body[68];
    } reply = {};
    reply.header.id = request.id;
    reply.header.scope = request.scope;
    reply.header.code = success ? OB_KS_OK : OB_KS_FAILED;
    if (success && request.code == OB_KS_WRAP) {
        assert(request.length == 32);
        reply.header.length = 68;
        memcpy(reply.body, "OKS\x01", 4);
        reply.body[4] = request.scope;
        reply.body[6] = 32;
    } else if (success) {
        assert(request.code == OB_KS_UNWRAP && request.length == 68);
        reply.header.length = 32;
        memset(reply.body, 0xa5, 32);
    }
    receiver(nullptr, OB_KEYSTORE_REPLY, reinterpret_cast<const uint8_t *>(&reply),
             (uint32_t)sizeof(reply.header) + reply.header.length);
    return 0;
}

#include "../OneiOSKeyStoreTEE.inc"

int main()
{
    assert(teeStart());
    assert(oneios_keystore_tee_wrap(true, nullptr, 32, 6) == kIOReturnNotReady);
    assert(!receiver && sends == 0);
    requested = true;
    assert(teeStart() && receiver);

    const uint8_t key[32] = {};
    uint8_t envelope[68] = {};
    uint64_t outputClass = UINT64_MAX;
    IOExternalMethodArguments args;
    args.structureInput = key;
    args.structureOutput = envelope;
    args.structureOutputSize = 40; // legacy 32-byte key capacity
    args.scalarOutput = &outputClass;
    assert(oneios_keystore_tee_wrap(true, &args, sizeof(key), 6) == kIOReturnNoSpace);
    assert(sends == 0 && outputClass == UINT64_MAX);
    args.structureOutputSize = sizeof(envelope);
    assert(oneios_keystore_tee_wrap(true, &args, sizeof(key), 6) == kIOReturnSuccess);
    assert(sends == 1 && args.structureOutputSize == 68 && outputClass == 6);

    uint8_t plaintext[32] = {};
    args.structureInput = envelope;
    args.structureOutput = plaintext;
    args.structureOutputSize = sizeof(plaintext);
    assert(oneios_keystore_tee_wrap(false, &args, sizeof(envelope), 5) == kIOReturnBadArgument);
    assert(sends == 1 && plaintext[0] == 0);
    success = false;
    assert(oneios_keystore_tee_wrap(false, &args, sizeof(envelope), 6) == kAksError);
    assert(sends == 2 && plaintext[0] == 0);
    respond = false;
    assert(oneios_keystore_tee_wrap(false, &args, sizeof(envelope), 6) == kIOReturnTimeout);
    assert(sends == 3 && plaintext[0] == 0);
    success = respond = true;
    assert(oneios_keystore_tee_wrap(false, &args, sizeof(envelope), 6) == kIOReturnSuccess);
    assert(sends == 4 && plaintext[0] == 0xa5 && plaintext[31] == 0xa5);
}
