// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdint.h>
#include <string.h>

using IOReturn = int32_t;
enum : int32_t {
    kIOReturnSuccess     = 0,
    kIOReturnBadArgument = static_cast<int32_t>(0xe00002c2u),
    kIOReturnNoSpace     = static_cast<int32_t>(0xe00002bfu),
    kIOReturnUnsupported = static_cast<int32_t>(0xe00002c7u),
};

struct IOExternalMethodArguments {
    const uint64_t *scalarInput = nullptr;
    uint32_t scalarInputCount = 0;
    const void *structureInput = nullptr;
    uint32_t structureInputSize = 0;
    const void *structureInputDescriptor = nullptr;
    uint64_t *scalarOutput = nullptr;
    uint32_t scalarOutputCount = 0;
    void *structureOutput = nullptr;
    uint32_t structureOutputSize = 0;
    void *structureOutputDescriptor = nullptr;
    uint32_t structureOutputDescriptorSize = 0;
};

#include "../OneiOSKeyStoreSelectors.inc"

namespace {
IOReturn stubWriteStruct(IOExternalMethodArguments *args, const uint8_t *bytes, uint32_t length)
{
    if (args->structureOutputDescriptor) {
        if (length > args->structureOutputDescriptorSize) return kIOReturnNoSpace;
        memcpy(args->structureOutputDescriptor, bytes, length);
        args->structureOutputDescriptorSize = length;
        return kIOReturnSuccess;
    }
    if (!args->structureOutput || length > args->structureOutputSize) return kIOReturnNoSpace;
    memcpy(args->structureOutput, bytes, length);
    args->structureOutputSize = length;
    return kIOReturnSuccess;
}
}  // namespace

int main()
{
    uint32_t notifyState = 0;
    const uint8_t rawDigest[16] = {
        0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87,
        0x98, 0xa9, 0xba, 0xcb, 0xdc, 0xed, 0xfe, 0x0f,
    };
    uint8_t bagUuid[16] = {};
    oneios_aks::formatBagUuidV8(rawDigest, bagUuid);
    // RFC 9562 version 8 (0x80..0x8f) and variant 10xx (0x80..0xbf)
    assert((bagUuid[6] & 0xf0u) == 0x80u);
    assert((bagUuid[8] & 0xc0u) == 0x80u);
    assert(bagUuid[0] == 0x10u && bagUuid[15] == 0x0fu);

    // 1. Success/no-output selectors: 8, 32, 100, 115
    const uint32_t noopSelectors[] = {8, 32, 100, 115};
    for (uint32_t sel : noopSelectors) {
        IOExternalMethodArguments args;
        args.scalarOutputCount = 3;
        assert(oneios_aks::dispatchExtendedSelector(sel, &args, &notifyState, bagUuid, stubWriteStruct) == kIOReturnSuccess);
        assert(args.scalarOutputCount == 0);
    }

    // 2. Selector 23 (aks_get_bag_uuid): system bag 0 returns stable 16-byte UUID (inline and descriptor)
    {
        uint64_t handle = 0;
        uint8_t out[16] = {};
        IOExternalMethodArguments args;
        args.scalarInput = &handle;
        args.scalarInputCount = 1;
        args.structureOutput = out;
        args.structureOutputSize = sizeof out;
        assert(oneios_aks::dispatchExtendedSelector(23, &args, &notifyState, bagUuid, stubWriteStruct) == kIOReturnSuccess);
        assert(args.structureOutputSize == 16);
        assert(memcmp(out, bagUuid, 16) == 0);

        // Repeat call returns the exact same bytes (stable across calls)
        uint8_t out2[16] = {};
        args.structureOutput = nullptr;
        args.structureOutputSize = 0;
        args.structureOutputDescriptor = out2;
        args.structureOutputDescriptorSize = sizeof out2;
        assert(oneios_aks::dispatchExtendedSelector(23, &args, &notifyState, bagUuid, stubWriteStruct) == kIOReturnSuccess);
        assert(args.structureOutputDescriptorSize == 16);
        assert(memcmp(out2, bagUuid, 16) == 0);

        // Non-system handle returns kAksNotFound (0xe00002f0)
        handle = 1;
        assert(oneios_aks::dispatchExtendedSelector(23, &args, &notifyState, bagUuid, stubWriteStruct) == oneios_aks::kAksNotFound);

        // Undersized output returns kIOReturnNoSpace
        handle = 0;
        args.structureOutputDescriptorSize = 8;
        assert(oneios_aks::dispatchExtendedSelector(23, &args, &notifyState, bagUuid, stubWriteStruct) == kIOReturnNoSpace);

        // Bad input/output counts return kIOReturnBadArgument
        args.scalarInputCount = 0;
        assert(oneios_aks::dispatchExtendedSelector(23, &args, &notifyState, bagUuid, stubWriteStruct) == kIOReturnBadArgument);
        args.scalarInputCount = 1;
        args.scalarOutputCount = 1;
        assert(oneios_aks::dispatchExtendedSelector(23, &args, &notifyState, bagUuid, stubWriteStruct) == kIOReturnBadArgument);
    }

    // 3. Selectors 31 (aks_get_configuration) and 139 (aks_memento_get_state) -> kAksNotFound (0xe00002f0)
    const uint32_t notFoundSelectors[] = {31u, 139u};
    for (uint32_t sel : notFoundSelectors) {
        uint64_t in = 0;
        IOExternalMethodArguments args;
        args.scalarInput = &in;
        args.scalarInputCount = 1;
        args.scalarOutputCount = 0;
        assert(oneios_aks::dispatchExtendedSelector(sel, &args, &notifyState, bagUuid, stubWriteStruct) == oneios_aks::kAksNotFound);
        args.scalarInputCount = 0;
        assert(oneios_aks::dispatchExtendedSelector(sel, &args, &notifyState, bagUuid, stubWriteStruct) == kIOReturnBadArgument);
        args.scalarInputCount = 1;
        args.scalarOutputCount = 1;
        assert(oneios_aks::dispatchExtendedSelector(sel, &args, &notifyState, bagUuid, stubWriteStruct) == kIOReturnBadArgument);
    }

    // 4. Selector 40 (aks_generation) -> scalar [0] when requested, success with 0 outputs otherwise
    {
        uint64_t out = 99;
        IOExternalMethodArguments args;
        args.scalarOutput = &out;
        args.scalarOutputCount = 2;
        assert(oneios_aks::dispatchExtendedSelector(40, &args, &notifyState, bagUuid, stubWriteStruct) == kIOReturnSuccess);
        assert(out == 0 && args.scalarOutputCount == 1);

        args.scalarOutput = nullptr;
        args.scalarOutputCount = 1;
        assert(oneios_aks::dispatchExtendedSelector(40, &args, &notifyState, bagUuid, stubWriteStruct) == kIOReturnBadArgument);

        args.scalarOutputCount = 0;
        assert(oneios_aks::dispatchExtendedSelector(40, &args, &notifyState, bagUuid, stubWriteStruct) == kIOReturnSuccess);
    }

    // 5. Selectors 102 / 103 (aks_notify_state_set / _is_set): latch 0 -> 1
    {
        uint64_t stateOut = 99;
        IOExternalMethodArguments query;
        query.scalarOutput = &stateOut;
        query.scalarOutputCount = 1;
        assert(oneios_aks::dispatchExtendedSelector(103, &query, &notifyState, bagUuid, stubWriteStruct) == kIOReturnSuccess);
        assert(stateOut == 0 && query.scalarOutputCount == 1);

        IOExternalMethodArguments setArgs;
        setArgs.scalarOutputCount = 1;
        assert(oneios_aks::dispatchExtendedSelector(102, &setArgs, &notifyState, bagUuid, stubWriteStruct) == kIOReturnSuccess);
        assert(setArgs.scalarOutputCount == 0 && notifyState == 1);

        stateOut = 99;
        query.scalarOutputCount = 2;
        assert(oneios_aks::dispatchExtendedSelector(103, &query, &notifyState, bagUuid, stubWriteStruct) == kIOReturnSuccess);
        assert(stateOut == 1 && query.scalarOutputCount == 1);

        // Missing output buffer rejected
        query.scalarOutput = nullptr;
        assert(oneios_aks::dispatchExtendedSelector(103, &query, &notifyState, bagUuid, stubWriteStruct) == kIOReturnBadArgument);
        query.scalarOutput = &stateOut;
        query.scalarOutputCount = 0;
        assert(oneios_aks::dispatchExtendedSelector(103, &query, &notifyState, bagUuid, stubWriteStruct) == kIOReturnBadArgument);
    }

    // 6. Selector 107 (aks_se_support_in_rm_is_set) -> scalar [0]
    {
        uint64_t out = 7;
        IOExternalMethodArguments args;
        args.scalarInputCount = 0;
        args.scalarOutput = &out;
        args.scalarOutputCount = 1;
        assert(oneios_aks::dispatchExtendedSelector(107, &args, &notifyState, bagUuid, stubWriteStruct) == kIOReturnSuccess);
        assert(out == 0 && args.scalarOutputCount == 1);

        args.scalarInputCount = 1;
        assert(oneios_aks::dispatchExtendedSelector(107, &args, &notifyState, bagUuid, stubWriteStruct) == kIOReturnBadArgument);
        args.scalarInputCount = 0;
        args.scalarOutputCount = 2;
        assert(oneios_aks::dispatchExtendedSelector(107, &args, &notifyState, bagUuid, stubWriteStruct) == kIOReturnBadArgument);
        args.scalarOutputCount = 1;
        args.scalarOutput = nullptr;
        assert(oneios_aks::dispatchExtendedSelector(107, &args, &notifyState, bagUuid, stubWriteStruct) == kIOReturnBadArgument);
    }

    // 7. Async reference release predicate
    assert(oneios_aks::shouldReleaseAsyncReference(kIOReturnSuccess, true));
    assert(!oneios_aks::shouldReleaseAsyncReference(kIOReturnSuccess, false));
    assert(!oneios_aks::shouldReleaseAsyncReference(kIOReturnBadArgument, true));
    assert(!oneios_aks::shouldReleaseAsyncReference(oneios_aks::kAksNotFound, true));
    assert(!oneios_aks::shouldReleaseAsyncReference(kIOReturnUnsupported, true));

    // 8. Null args / unknown selector
    assert(oneios_aks::dispatchExtendedSelector(8, nullptr, &notifyState, bagUuid, stubWriteStruct) == kIOReturnBadArgument);
    IOExternalMethodArguments unknown;
    assert(oneios_aks::dispatchExtendedSelector(250, &unknown, &notifyState, bagUuid, stubWriteStruct) == kIOReturnUnsupported);
    return 0;
}
