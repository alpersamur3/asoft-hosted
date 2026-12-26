// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ported from brunostjohn/ios-on-switch-lmao (drivers/NativeKeyStoreEvents/AKSSelectors.h and
// NativeKeyStoreEvents.cpp, BSD-2-Clause-Patent, commit 9f681c3358 / fdf962b832).
// Included by OneiOSKeyStore.cpp and host unit tests (keystore/tests/selectors.cpp).

namespace oneios_aks {

constexpr uint32_t kSelLockDevice          = 8;
constexpr uint32_t kSelGetBagUUID          = 23;
constexpr uint32_t kSelGetConfiguration    = 31;
constexpr uint32_t kSelLockDeviceNow       = 32;
constexpr uint32_t kSelGeneration          = 40;
constexpr uint32_t kSelAssertPromote       = 100;
constexpr uint32_t kSelNotifyStateSet      = 102;
constexpr uint32_t kSelNotifyStateIsSet    = 103;
constexpr uint32_t kSelSeSupportInRecovery = 107;
constexpr uint32_t kSelPrewarm             = 115;
constexpr uint32_t kSelMementoState        = 139;

constexpr uint64_t kSystemBagHandle        = 0;
constexpr IOReturn kAksNotFound            = static_cast<IOReturn>(0xe00002f0);

// An async IOKit call transfers a send right on args->asyncWakePort to the driver only when
// externalMethod returns kIOReturnSuccess; drop it when no async completion is queued.
inline bool shouldReleaseAsyncReference(IOReturn result, bool hasWakePort)
{
    return result == kIOReturnSuccess && hasWakePort;
}

// Formats 16 hash bytes as an RFC 9562 version-8 (custom) UUID with RFC 4122/9562 variant bits.
inline void formatBagUuidV8(const uint8_t digest16[16], uint8_t uuid[16])
{
    for (unsigned i = 0; i < 16; ++i) uuid[i] = digest16[i];
    uuid[6] = static_cast<uint8_t>((uuid[6] & 0x0fu) | 0x80u);
    uuid[8] = static_cast<uint8_t>((uuid[8] & 0x3fu) | 0x80u);
}

using StructOutputWriter = IOReturn (*)(IOExternalMethodArguments *args, const uint8_t *bytes, uint32_t length);

inline IOReturn dispatchExtendedSelector(uint32_t selector, IOExternalMethodArguments *args, uint32_t *notifyState,
                                         const uint8_t systemBagUuid[16], StructOutputWriter writeStruct)
{
    if (!args || !notifyState) return kIOReturnBadArgument;
    switch (selector) {
    case kSelLockDevice:
    case kSelLockDeviceNow:
    case kSelAssertPromote:
    case kSelPrewarm:
        args->scalarOutputCount = 0;
        return kIOReturnSuccess;
    case kSelGetBagUUID: {
        if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 0) {
            return kIOReturnBadArgument;
        }
        if (static_cast<int64_t>(args->scalarInput[0]) != static_cast<int64_t>(kSystemBagHandle)) {
            return kAksNotFound;
        }
        if (!systemBagUuid || !writeStruct) return kIOReturnBadArgument;
        return writeStruct(args, systemBagUuid, 16);
    }
    case kSelGetConfiguration:
    case kSelMementoState:
        return (args->scalarInputCount == 1 && args->scalarOutputCount == 0) ? kAksNotFound : kIOReturnBadArgument;
    case kSelGeneration:
        if (args->scalarOutputCount >= 1) {
            if (!args->scalarOutput) return kIOReturnBadArgument;
            args->scalarOutput[0] = 0;
            args->scalarOutputCount = 1;
        }
        return kIOReturnSuccess;
    case kSelNotifyStateSet:
        __atomic_store_n(notifyState, 1u, __ATOMIC_RELEASE);
        args->scalarOutputCount = 0;
        return kIOReturnSuccess;
    case kSelNotifyStateIsSet:
        if (args->scalarOutputCount < 1 || !args->scalarOutput) return kIOReturnBadArgument;
        args->scalarOutput[0] = __atomic_load_n(notifyState, __ATOMIC_ACQUIRE);
        args->scalarOutputCount = 1;
        return kIOReturnSuccess;
    case kSelSeSupportInRecovery:
        if (args->scalarInputCount != 0 || args->scalarOutputCount != 1 || !args->scalarOutput) {
            return kIOReturnBadArgument;
        }
        args->scalarOutput[0] = 0;
        return kIOReturnSuccess;
    default:
        return kIOReturnUnsupported;
    }
}

}  // namespace oneios_aks
