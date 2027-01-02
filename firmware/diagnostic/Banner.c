// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <Uefi.h>
#include <Library/HobLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/MemoryMapHelperLib.h>
#include "Checkpoint.h"

extern EFI_GUID gSiliciumEntryArgHobGuid;

EFI_STATUS EFIAPI BannerEntry(EFI_HANDLE Image, EFI_SYSTEM_TABLE *System)
{
    VOID *hob = GetFirstGuidHob(&gSiliciumEntryArgHobGuid);
    if (!hob || GET_GUID_HOB_DATA_SIZE(hob) < sizeof(UINT64))
        system_reset();
    struct mailbox *box = (struct mailbox *)(UINTN)*(UINT64 *)GET_GUID_HOB_DATA(hob);
    checkpoint(box, "DXE banner\n");
    EFI_MEMORY_REGION_DESCRIPTOR display;
    if (EFI_ERROR(LocateMemoryRegionByName("Display_Reserved", &display)) ||
        display.Length < 4 * 1024 * 1024) {
        checkpoint(box, "FRAMEBUFFER missing\n");
        system_reset();
    }
    // Four equal solid bands in the first 4 MiB; independent of row pitch.
    volatile UINT32 *pixels = (volatile UINT32 *)(UINTN)display.Address;
    const UINT32 colors[] = {0xffffffff, 0xff00ff00, 0xffff00ff, 0xffffffff};
    for (UINTN i = 0; i < 1024 * 1024; ++i)
        pixels[i] = colors[i >> 18];
    WriteBackDataCacheRange((VOID *)pixels, 4 * 1024 * 1024);
    checkpoint(box, "BANDS written\n");
    diag_u64 hz = frequency();
    unsigned next = 5;
    for (;;) {
        diag_u64 elapsed = (counter() - box->armed_at) / hz;
        if (elapsed >= 90)
            break;
        if (elapsed >= next) {
            char stamp[] = "UEFI T+00s\n";
            stamp[7] += elapsed / 10;
            stamp[8] += elapsed % 10;
            checkpoint(box, stamp);
            next = (elapsed / 5 + 1) * 5;
        }
    }
    checkpoint(box, "UEFI T+90s PSCI timeout\n");
    system_reset();
}
