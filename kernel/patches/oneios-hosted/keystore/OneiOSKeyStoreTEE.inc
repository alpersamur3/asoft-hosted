// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by OneiOSKeyStore.cpp for XNU_HOSTED after the software backend definitions.
namespace {
constexpr unsigned kTeeSlots = 8;
constexpr unsigned kTeeTimeoutMS = 750;
static_assert(sizeof(ob_keystore_header) == 16, "key request header");
static_assert(OB_KS_MAX_PAYLOAD == kMaxKey + OB_KS_OVERHEAD, "largest key envelope");
static_assert(kClasses == 32, "key class scope");

struct TeePacket {
    ob_keystore_header header;
    uint8_t bytes[OB_KS_MAX_PAYLOAD];
};

void teeWipe(void *data, size_t size)
{
    auto *bytes = static_cast<volatile uint8_t *>(data);
    while (size--) *bytes++ = 0;
}

struct TeeBuffers {
    TeePacket request;
    uint8_t reply[OB_KS_MAX_PAYLOAD];
    ~TeeBuffers() { teeWipe(this, sizeof(*this)); }
};

struct TeeSlot {
    uint64_t id;
    uint64_t deadline;
    void *out;
    uint32_t expected;
    uint8_t scope;
    bool done;
    bool success;
};

IOLock *gTeeLock;
TeeSlot gTeeSlots[kTeeSlots];
uint64_t gTeeNextId;
bool gTeeRequested;

void teeReply(void *, uint16_t type, const uint8_t *bytes, uint32_t length)
{
    ob_keystore_header header;
    if (!gTeeRequested || !gTeeLock || type != OB_KEYSTORE_REPLY || length < sizeof(header)) return;
    memcpy(&header, bytes, sizeof(header));
    if (!header.id || header.reserved || header.length != length - sizeof(header) ||
        header.length > OB_KS_MAX_PAYLOAD || header.code > OB_KS_FAILED ||
        (header.code != OB_KS_OK && header.length)) return;

    IOLockLock(gTeeLock);
    for (auto &slot : gTeeSlots) {
        if (slot.id != header.id || slot.scope != header.scope || slot.done) continue;
        if (mach_absolute_time() >= slot.deadline) break;
        slot.success = header.code == OB_KS_OK && header.length == slot.expected;
        if (slot.success) memcpy(slot.out, bytes + sizeof(header), header.length);
        slot.done = true;
        IOLockWakeup(gTeeLock, &slot, true);
        break;
    }
    IOLockUnlock(gTeeLock);
}

IOReturn teeExchange(TeeBuffers &io, uint16_t op, uint8_t scope, uint32_t size, uint32_t expected)
{
    if (!gTeeLock || !(oneios_bridge_channels() & (1u << OB_CH_KEYSTORE))) return kIOReturnNotReady;

    uint64_t deadline;
    clock_interval_to_deadline(kTeeTimeoutMS, NSEC_PER_MSEC, &deadline);
    IOLockLock(gTeeLock);
    TeeSlot *slot = nullptr;
    for (auto &candidate : gTeeSlots) {
        if (!candidate.id) { slot = &candidate; break; }
    }
    if (!slot) {
        IOLockUnlock(gTeeLock);
        return kIOReturnBusy;
    }
    if (++gTeeNextId == 0) ++gTeeNextId;
    *slot = {gTeeNextId, deadline, io.reply, expected, scope, false, false};
    io.request.header = {slot->id, op, scope, 0, size};
    IOLockUnlock(gTeeLock);

    const int sent = oneios_bridge_send(OB_CH_KEYSTORE, OB_KEYSTORE_REQUEST, &io.request,
                                        (uint32_t)sizeof(io.request.header) + size);
    teeWipe(io.request.bytes, size);

    IOLockLock(gTeeLock);
    if (sent == 0) {
        while (!slot->done) {
            if (IOLockSleepDeadline(gTeeLock, slot, deadline, THREAD_ABORTSAFE) != THREAD_AWAKENED) break;
        }
    }
    IOReturn result = sent == 0 ? kIOReturnTimeout : kIOReturnBusy;
    if (slot->done) result = slot->success ? kIOReturnSuccess : kAksError;
    *slot = {};
    IOLockUnlock(gTeeLock);
    return result;
}

uint32_t teeEnvelopeSize(uint32_t length)
{
    return ((length + 7) & ~7u) + OB_KS_OVERHEAD;
}

uint32_t teeUnwrapSize(const uint8_t *bytes, uint32_t length, uint8_t scope)
{
    if (length < teeEnvelopeSize(1) || memcmp(bytes, "OKS\x01", 4) || bytes[4] != scope || bytes[5]) return 0;
    const uint32_t plain = bytes[6] | ((uint32_t)bytes[7] << 8);
    return plain > 0 && plain <= kMaxKey && teeEnvelopeSize(plain) == length ? plain : 0;
}

bool teeStart(void)
{
    uint32_t requested = 0;
    PE_parse_boot_argn("oneios-keystore-tee", &requested, sizeof(requested));
    gTeeRequested = requested == 1;
    if (!gTeeRequested) return true;
    gTeeLock = IOLockAlloc();
    if (!gTeeLock) return false;
    oneios_bridge_listen(OB_CH_KEYSTORE, teeReply, nullptr);
    return true;
}
} // namespace

// This entry point also identifies collections that implement the KeyMint wrap/unwrap path to xnuhost.
extern "C" IOReturn oneios_keystore_tee_wrap(bool wrap, IOExternalMethodArguments *args,
                                             IOByteCount length, uint32_t keyclass)
{
    if (!gTeeRequested) return kIOReturnNotReady;
    if (!length || length > (wrap ? (unsigned)kMaxKey : (unsigned)OB_KS_MAX_PAYLOAD)) return kIOReturnBadArgument;
    TeeBuffers io;
    if (args->structureInputDescriptor) {
        if (args->structureInputDescriptor->readBytes(0, io.request.bytes, length) != length)
            return kIOReturnBadArgument;
    } else {
        if (!args->structureInput) return kIOReturnBadArgument;
        memcpy(io.request.bytes, args->structureInput, length);
    }
    const uint8_t scope = (uint8_t)(keyclass % kClasses);
    const uint32_t expected = wrap ? teeEnvelopeSize((uint32_t)length) : teeUnwrapSize(io.request.bytes, (uint32_t)length, scope);
    if (!expected) return kIOReturnBadArgument;
    const IOByteCount capacity = args->structureOutputDescriptor
        ? args->structureOutputDescriptor->getLength() : args->structureOutputSize;
    if (expected > capacity || (!args->structureOutputDescriptor && !args->structureOutput)) return kIOReturnNoSpace;

    IOReturn rc = teeExchange(io, wrap ? OB_KS_WRAP : OB_KS_UNWRAP, scope, (uint32_t)length, expected);
    if (rc != kIOReturnSuccess) return rc;
    if (args->structureOutputDescriptor) {
        if (args->structureOutputDescriptor->writeBytes(0, io.reply, expected) != expected) return kAksError;
        args->structureOutputDescriptorSize = expected;
    } else {
        memcpy(args->structureOutput, io.reply, expected);
        args->structureOutputSize = expected;
    }
    if (wrap) {
        args->scalarOutput[0] = keyclass;
        args->scalarOutputCount = 1;
    }
    return kIOReturnSuccess;
}
