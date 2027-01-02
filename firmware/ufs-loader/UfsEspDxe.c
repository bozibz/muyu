// SPDX-License-Identifier: BSD-2-Clause-Patent
// Publishes the macOS ESP (plus linux_rootfs and writable macos_nvram LBAs 0..3)
// as UEFI block devices and stops the UFS host controller at ExitBootServices.
#include "EspVolume.h"
#include <Library/HobLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>

extern EFI_GUID gSiliciumEntryArgHobGuid;

static ESP_VOLUME mVolume;
static struct mailbox *mBox;
static EFI_EVENT mExitBootServices;

static VOID Record(EFI_STATUS Status, const CHAR8 *Stage)
{
    CHAR8 result[124];
    AsciiSPrint(result, sizeof(result), "UFSESP status=%Lx first=%Lu last=%Lu block=%u fs=%Lx stage=%a\n",
        (UINT64)Status, mVolume.First, mVolume.Last, mVolume.BlockBytes, (UINT64)mVolume.FsStatus, Stage);
    UfsRecord(mBox, result);
}

// No memory services may be used here; UfsCloseEsp touches only the host
// controller and the SMMU context, as the root directory is already closed.
static VOID EFIAPI StopUfs(EFI_EVENT Event, VOID *Context)
{
    EFI_STATUS status = UfsCloseEsp(mBox, &mVolume);
    Record(status, EFI_ERROR(status) ? "UFS handoff" : "UFS stopped");
}

EFI_STATUS EFIAPI UfsEspEntry(EFI_HANDLE Image, EFI_SYSTEM_TABLE *System)
{
    VOID *hob = GetFirstGuidHob(&gSiliciumEntryArgHobGuid);
    if (!hob || GET_GUID_HOB_DATA_SIZE(hob) < sizeof(UINT64)) return EFI_NOT_FOUND;
    mBox = (VOID *)(UINTN)*(UINT64 *)GET_GUID_HOB_DATA(hob);

    EFI_STATUS status = UfsOpenEsp(mBox, &mVolume);
    const CHAR8 *stage = mVolume.Stage;
    if (!EFI_ERROR(status)) status = mVolume.FsStatus;
    if (mVolume.Root) {
        mVolume.Root->Close(mVolume.Root);
        mVolume.Root = NULL;
    }
    if (!EFI_ERROR(status)) {
        stage = "ExitBootServices event";
        status = gBS->CreateEvent(EVT_SIGNAL_EXIT_BOOT_SERVICES, TPL_NOTIFY, StopUfs, NULL, &mExitBootServices);
    }
    if (EFI_ERROR(status)) {
        UfsCloseEsp(mBox, &mVolume);
        Record(status, stage);
    } else {
        checkpoint(mBox, "ESP volume mounted\n");
    }
    // Stay resident either way: a published block device points into this image.
    return EFI_SUCCESS;
}
