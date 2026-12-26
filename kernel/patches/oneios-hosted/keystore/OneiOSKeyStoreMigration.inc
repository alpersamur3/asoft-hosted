// SPDX-License-Identifier: BSD-2-Clause-Patent

static IOReturn keystoreMigrationReply(uint32_t selector, IOExternalMethodArguments *args)
{
    if (!args || !args->scalarInput) return kIOReturnBadArgument;
    switch (selector) {
    case 34: // aks_stash_load: {bag handle, flags} in, boolean "stash loaded" out.
        if (args->scalarInputCount != 2 || args->scalarOutputCount != 1 || !args->scalarOutput ||
            args->structureInputSize || args->structureInputDescriptor ||
            args->structureOutputSize || args->structureOutputDescriptor) return kIOReturnBadArgument;
        // The hosted system bag is available from boot. There is no separate stash.
        args->scalarOutput[0] = 0;
        return kIOReturnSuccess;
    case 93: // aks_get_internal_info_for_key: bag handle and optional 18-byte key identifier.
        if (args->scalarInputCount != 1 || args->scalarOutputCount ||
            args->structureInputDescriptor ||
            (args->structureInputSize && (args->structureInputSize != 18 || !args->structureInput)) ||
            (args->structureOutputSize && !args->structureOutput && !args->structureOutputDescriptor))
            return kIOReturnBadArgument;
        // Libaks accepts zero bytes. The software service has no SEP key metadata.
        args->structureOutputSize = 0;
        args->structureOutputDescriptorSize = 0;
        return kIOReturnSuccess;
    default:
        return kIOReturnUnsupported;
    }
}
