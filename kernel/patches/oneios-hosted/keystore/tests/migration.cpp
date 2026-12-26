// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdint.h>

using IOReturn = int;
enum { kIOReturnSuccess, kIOReturnBadArgument, kIOReturnUnsupported };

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

#include "../OneiOSKeyStoreMigration.inc"

int main()
{
    uint64_t stashIn[] = {0, 0};
    uint64_t stashOut = 1;
    IOExternalMethodArguments stash;
    stash.scalarInput = stashIn;
    stash.scalarInputCount = 2;
    stash.scalarOutput = &stashOut;
    stash.scalarOutputCount = 1;
    assert(keystoreMigrationReply(34, &stash) == kIOReturnSuccess);
    assert(stashOut == 0 && stash.scalarOutputCount == 1);
    stash.scalarOutputCount = 0;
    stashOut = 1;
    assert(keystoreMigrationReply(34, &stash) == kIOReturnBadArgument && stashOut == 1);
    stash.scalarOutputCount = 1;
    stash.structureInputSize = 1;
    assert(keystoreMigrationReply(34, &stash) == kIOReturnBadArgument && stashOut == 1);

    const uint64_t bag = UINT64_MAX;
    uint8_t key[18] = {};
    uint8_t output[32] = {0x5a};
    IOExternalMethodArguments info;
    info.scalarInput = &bag;
    info.scalarInputCount = 1;
    info.structureInput = key;
    info.structureInputSize = sizeof key;
    info.structureOutput = output;
    info.structureOutputSize = sizeof output;
    assert(keystoreMigrationReply(93, &info) == kIOReturnSuccess);
    assert(info.structureOutputSize == 0 && output[0] == 0x5a);
    info.structureInput = nullptr;
    info.structureInputSize = 0;
    info.structureOutput = nullptr;
    info.structureOutputDescriptor = output;
    info.structureOutputDescriptorSize = 32768; // libaks's out-of-line reply.
    assert(keystoreMigrationReply(93, &info) == kIOReturnSuccess);
    assert(info.structureOutputDescriptorSize == 0 && output[0] == 0x5a);
    info.structureInputSize = sizeof key;
    assert(keystoreMigrationReply(93, &info) == kIOReturnBadArgument);
    info.structureInput = key;
    info.structureInputSize--;
    assert(keystoreMigrationReply(93, &info) == kIOReturnBadArgument);
    assert(keystoreMigrationReply(93, nullptr) == kIOReturnBadArgument);
}
