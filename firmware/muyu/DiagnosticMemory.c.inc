// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by the board MemoryMapLib. SEC alone adds the optional mapping.
STATIC UINTN mRegionCount = ARRAY_SIZE(gMemoryDescriptor) - 1;

BOOLEAN
MapDiagnosticMailbox(UINT64 Base, UINT32 Bytes)
{
    UINT64 PageBytes = ((UINT64)Bytes + 4095) & ~4095ULL;
    if ((Base & 4095) || Bytes < 65536 || Bytes > 0x1000000 || Base > MAX_UINT64 - PageBytes)
        return FALSE;
    for (UINTN i = 0; i < mRegionCount; ++i) {
        EFI_MEMORY_REGION_DESCRIPTOR *region = &gMemoryDescriptor[i];
        if (region->Length == 0 || region->Address > MAX_UINT64 - region->Length)
            return FALSE;
        UINT64 end = region->Address + region->Length;
        if (Base < end && Base + PageBytes > region->Address)
            return Base >= region->Address && Base + PageBytes <= end &&
                   region->MemoryType == Reserv && region->HobOption != HobOnlyNoCacheSetting;
    }
    if (mRegionCount >= ARRAY_SIZE(gMemoryDescriptor))
        return FALSE;
    EFI_MEMORY_REGION_DESCRIPTOR mailbox = {
        "Diagnostic_Mailbox", Base, PageBytes, AddMem, MEM_RES, UNCACHEABLE,
        Reserv, UNCACHED_UNBUFFERED_XN
    };
    gMemoryDescriptor[mRegionCount++] = mailbox;
    return TRUE;
}
