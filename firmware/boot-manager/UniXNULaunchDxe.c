// SPDX-License-Identifier: BSD-2-Clause-Patent
// The last a priori driver: starts the boot manager.
//
// The firmware in boot_a holds only drivers and is written once. The boot
// manager (UniXNU.efi, with the DarwinBoot loader linked in) changes with
// macOS, so it lives on the macOS ESP beside the previous version, which an
// update keeps as UniXNU.prev.efi. A firmware built without the UFS driver,
// for a temporary RAM boot, carries the boot manager in its own volume.
//
// Consecutive unconfirmed starts are counted in macos_nvram: if UniXNU.efi fails
// twice in a row (including hangs caught by the Gunyah watchdog), the launcher
// falls back to UniXNU.prev.efi. If no copy starts, the first failure waits
// 30 s and cold-resets; on the second consecutive failure it waits up to 30 s
// for a manual key (power shuts down, volume restarts) and then enters the
// shared terminal state (Fastboot if plugged or VBUS unknown, power off if
// unplugged).
#include <Uefi.h>
#include <Guid/Gpt.h>
#include <Library/ArmSmcLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DevicePathLib.h>
#include <Library/DxeServicesLib.h>
#include <Library/HobLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/PartitionInfo.h>
#include <Uefi/UefiInternalFormRepresentation.h>

#include "BoardPartition.h"
#include "Checkpoint.h"
#include "ErhaiBootBoard.h"

#if defined(__has_include) && __has_include("BootHandoff.h")
#  include "BootHandoff.h"
#else
#  include "../../../../package/UniXNUPkg/Library/UniXNULib/BootHandoff.h"
#endif

#include "ErhaiSdam.h"
#include "ErhaiGuardStore.h"
#include "ErhaiBootTerminal.h"

extern EFI_GUID gSiliciumEntryArgHobGuid;

// MdeModulePkg/Universal/Console/GraphicsConsoleDxe/LaffStd.c, the 8x19 font of the EDK II text console.
extern EFI_NARROW_GLYPH gUsStdNarrowGlyphData[];
extern UINT32 mNarrowFontSize;

// FILE_GUID of package/UniXNUPkg/Application/UniXNU/UniXNU.inf.
STATIC CONST EFI_GUID mEmbeddedManager = {
    0x9b665204, 0xa133, 0x47a2, { 0x93, 0x96, 0x9e, 0x2b, 0x37, 0x0a, 0x4e, 0x25 }
};

STATIC CONST CHAR16 *CONST mEspPaths[] = {
    L"\\EFI\\UniXNU\\UniXNU.efi",
    L"\\EFI\\UniXNU\\UniXNU.prev.efi",
};

// The Gunyah watchdog barks at 30 s and bites at 32 s (tools/boot/boot-build-kc.py); the boot menu feeds it every 5 s.
#define STOP_WAIT_100NS (30ULL * 10000000ULL)
#define FEED_WAIT_100NS (5ULL * 10000000ULL)
#define STOP_WAIT_TICKS (STOP_WAIT_100NS / FEED_WAIT_100NS)

#define MAX_LINES   10
#define LINE_CHARS  96

STATIC struct mailbox *mBox;
STATIC CHAR8 mLines[MAX_LINES][LINE_CHARS];
STATIC UINTN mLineCount;
STATIC BOOLEAN mCountedThisBoot;

STATIC VOID Log(CONST CHAR8 *Line)
{
    if (mBox != NULL) {
        checkpoint(mBox, "Launch ");
        checkpoint(mBox, Line);
        checkpoint(mBox, "\n");
    }
}

// A line for the screen and the console.
STATIC VOID Note(CONST CHAR8 *Format, ...)
{
    VA_LIST Args;
    CHAR8 *Line = mLines[mLineCount < MAX_LINES ? mLineCount++ : MAX_LINES - 1];
    VA_START(Args, Format);
    AsciiVSPrint(Line, LINE_CHARS, Format, Args);
    VA_END(Args);
    Log(Line);
}

// MdeModulePkg/Universal/BdsDxe/BdsEntry.c sets the vendor string in a firmware with BDS; here the launcher is
// in its place. Linux reads it without a check: drivers/firmware/efi/efi.c efi_systab_report_header().
STATIC VOID PublishFirmwareVendor(EFI_SYSTEM_TABLE *SystemTable)
{
    CONST CHAR16 *Vendor = PcdGetPtr(PcdFirmwareVendor);
    if (SystemTable == NULL || Vendor == NULL) {
        Log("Firmware vendor string unavailable");
        return;
    }
    SystemTable->FirmwareVendor = AllocateRuntimeCopyPool(StrSize(Vendor), Vendor);
    if (SystemTable->FirmwareVendor == NULL) {
        Log("No memory for the firmware vendor string");
        return;
    }
    SystemTable->Hdr.CRC32 = 0;
    gBS->CalculateCrc32(&SystemTable->Hdr, SystemTable->Hdr.HeaderSize, &SystemTable->Hdr.CRC32);
}

STATIC VOID NoteLauncherAttemptOnce(VOID)
{
    struct boot_guard_io Guard;
    if (!mCountedThisBoot && !EFI_ERROR(ErhaiGuardInit(&Guard))) {
        (VOID)boot_guard_note_launcher(&Guard);
        mCountedThisBoot = TRUE;
    }
}

// Returns only if the image could not be started or returned.
STATIC VOID Launch(EFI_HANDLE Self, CONST CHAR16 *Name, EFI_DEVICE_PATH_PROTOCOL *Path, VOID *Buffer, UINTN Size, BOOLEAN CountAttempt)
{
    EFI_HANDLE Image = NULL;
    EFI_STATUS Status = gBS->LoadImage(FALSE, Self, Path, Buffer, Size, &Image);
    if (EFI_ERROR(Status)) {
        // A security failure still returns a handle.
        if (Image != NULL) {
            gBS->UnloadImage(Image);
        }
        Note("%s: not loaded (%r)", Name, Status);
        return;
    }
    if (CountAttempt) {
        NoteLauncherAttemptOnce();
    }
    CHAR8 Line[LINE_CHARS];
    AsciiSPrint(Line, sizeof(Line), "%s: starting", Name);
    Log(Line);
    UINTN ExitDataSize = 0;
    CHAR16 *ExitData = NULL;
    Status = gBS->StartImage(Image, &ExitDataSize, &ExitData);
    if (ExitData != NULL) {
        FreePool(ExitData);
    }
    Note("%s: returned (%r)", Name, Status);
}

// The ESP the UFS driver published, confirmed by its GPT type and name.
STATIC EFI_HANDLE FindEsp(VOID)
{
    STATIC CONST EFI_GUID EspType = EFI_PART_TYPE_EFI_SYSTEM_PART_GUID;
    EFI_HANDLE *Handles;
    UINTN Count;
    EFI_HANDLE Found = NULL;
    if (EFI_ERROR(gBS->LocateHandleBuffer(ByProtocol, &gEfiPartitionInfoProtocolGuid, NULL, &Count, &Handles))) {
        return NULL;
    }
    for (UINTN i = 0; i < Count && Found == NULL; ++i) {
        EFI_PARTITION_INFO_PROTOCOL *Info = NULL;
        if (!EFI_ERROR(gBS->HandleProtocol(Handles[i], &gEfiPartitionInfoProtocolGuid, (VOID **)&Info)) &&
            Info != NULL && Info->Revision >= EFI_PARTITION_INFO_PROTOCOL_REVISION &&
            Info->Type == PARTITION_TYPE_GPT && CompareGuid(&Info->Info.Gpt.PartitionTypeGUID, &EspType) &&
            StrnCmp(Info->Info.Gpt.PartitionName, UFS_ESP_NAME, ARRAY_SIZE(Info->Info.Gpt.PartitionName)) == 0) {
            Found = Handles[i];
        }
    }
    if (Handles != NULL) {
        FreePool(Handles);
    }
    return Found;
}

STATIC VOID DrawLines(VOID)
{
    EFI_GRAPHICS_OUTPUT_PROTOCOL *Gop = NULL;
    if (EFI_ERROR(gBS->LocateProtocol(&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&Gop)) ||
        Gop == NULL || Gop->Mode == NULL || Gop->Mode->Info == NULL || Gop->Blt == NULL) {
        return;
    }
    UINT32 Width = Gop->Mode->Info->HorizontalResolution;
    UINT32 Height = Gop->Mode->Info->VerticalResolution;
    UINTN Scale = MAX(1U, Width / (EFI_GLYPH_WIDTH * (LINE_CHARS - 16)));
    UINTN CellWidth = EFI_GLYPH_WIDTH * Scale, CellHeight = EFI_GLYPH_HEIGHT * Scale;
    EFI_GRAPHICS_OUTPUT_BLT_PIXEL Black = { 0, 0, 0, 0 }, White = { 0xff, 0xff, 0xff, 0 };
    EFI_GRAPHICS_OUTPUT_BLT_PIXEL *Cell = AllocatePool(CellWidth * CellHeight * sizeof(*Cell));
    if (Cell == NULL) {
        return;
    }
    Gop->Blt(Gop, &Black, EfiBltVideoFill, 0, 0, 0, 0, Width, Height, 0);
    UINTN Glyphs = mNarrowFontSize / sizeof(EFI_NARROW_GLYPH);
    for (UINTN Line = 0; Line < mLineCount; ++Line) {
        UINTN Y = CellHeight * (2 + Line * 3 / 2);
        for (UINTN Column = 0; mLines[Line][Column] != '\0'; ++Column) {
            UINTN X = CellWidth * (2 + Column);
            if (X + CellWidth > Width || Y + CellHeight > Height) {
                break;
            }
            CONST UINT8 *Rows = NULL;
            for (UINTN g = 0; g < Glyphs && Rows == NULL; ++g) {
                if (gUsStdNarrowGlyphData[g].UnicodeWeight == (CHAR16)mLines[Line][Column]) {
                    Rows = gUsStdNarrowGlyphData[g].GlyphCol1;
                }
            }
            for (UINTN Py = 0; Py < CellHeight; ++Py) {
                for (UINTN Px = 0; Px < CellWidth; ++Px) {
                    BOOLEAN On = Rows != NULL && (Rows[Py / Scale] & (0x80 >> (Px / Scale))) != 0;
                    Cell[Py * CellWidth + Px] = On ? White : Black;
                }
            }
            Gop->Blt(Gop, Cell, EfiBltBufferToVideo, 0, 0, X, Y, CellWidth, CellHeight, 0);
        }
    }
    FreePool(Cell);
}

STATIC VOID FeedWatchdog(VOID)
{
    // Gunyah watchdog PING (SMC32 0x86000007, Linux drivers/watchdog/gunyah_wdt.c).
    ARM_SMC_ARGS Args;
    ZeroMem(&Args, sizeof(Args));
    Args.Arg0 = 0x86000007U;
    ArmCallSmc(&Args);
}

STATIC VOID ClearLauncherGuardForManualRetry(VOID)
{
    struct boot_guard_io Guard;
    if (!EFI_ERROR(ErhaiGuardInit(&Guard))) {
        (VOID)boot_guard_clear_launcher(&Guard);
    }
}

STATIC VOID Stop(BOOLEAN EnterTerminal)
{
    Note("The boot manager did not start.");
    if (EnterTerminal) {
        Note("Failed twice in a row; automatic restart paused.");
        Note("Power: shut down. Volume: restart. 30 s: Fastboot/power off.");
    } else {
        Note("Power key: shut down. Volume key or 30 s: restart.");
    }
    DrawLines();
    FeedWatchdog();

    EFI_EVENT Events[2];
    EFI_STATUS TimerStatus = gBS->CreateEvent(EVT_TIMER, TPL_CALLBACK, NULL, NULL, &Events[0]);
    if (!EFI_ERROR(TimerStatus)) {
        TimerStatus = gBS->SetTimer(Events[0], TimerPeriodic, FEED_WAIT_100NS);
        if (EFI_ERROR(TimerStatus)) {
            gBS->CloseEvent(Events[0]);
        }
    }
    if (EFI_ERROR(TimerStatus)) {
        if (EnterTerminal) {
            ErhaiEnterTerminalState(mBox, "Launch");
        }
        CpuDeadLoop();  // no timer: the watchdog's bite is the first restart
    }

    UINTN Count = 1;
    if (gST->ConIn != NULL) {
        Events[Count++] = gST->ConIn->WaitForKey;
    }
    UINTN Index;
    UINTN Ticks = 0;
    BOOLEAN ManualRestart = FALSE;
    while (!EFI_ERROR(gBS->WaitForEvent(Count, Events, &Index))) {
        if (Index == 0) {
            Ticks++;
            if (Ticks >= STOP_WAIT_TICKS) {
                break;
            }
            FeedWatchdog();
            continue;
        }
        EFI_INPUT_KEY Key;
        if (EFI_ERROR(gST->ConIn->ReadKeyStroke(gST->ConIn, &Key))) {
            continue;
        }
        if (Key.UnicodeChar == CHAR_CARRIAGE_RETURN) {
            gBS->SetTimer(Events[0], TimerCancel, 0);
            gBS->CloseEvent(Events[0]);
            gRT->ResetSystem(EfiResetShutdown, EFI_SUCCESS, 0, NULL);
        }
        if (Key.ScanCode == SCAN_UP || Key.ScanCode == SCAN_DOWN) {
            if (EnterTerminal) {
                ClearLauncherGuardForManualRetry();
            }
            ManualRestart = TRUE;
            break;
        }
    }
    gBS->SetTimer(Events[0], TimerCancel, 0);
    gBS->CloseEvent(Events[0]);
    if (EnterTerminal && !ManualRestart) {
        ErhaiEnterTerminalState(mBox, "Launch");
    }
    gRT->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
}

EFI_STATUS EFIAPI UniXNULaunchEntry(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable)
{
    if (SystemTable == NULL || gBS == NULL || gRT == NULL) {
        return EFI_INVALID_PARAMETER;
    }
    VOID *Hob = GetFirstGuidHob(&gSiliciumEntryArgHobGuid);
    if (Hob != NULL && GET_GUID_HOB_DATA_SIZE(Hob) >= sizeof(UINT64)) {
        mBox = (VOID *)(UINTN)*(UINT64 *)GET_GUID_HOB_DATA(Hob);
    }
    PublishFirmwareVendor(SystemTable);

    struct stage0_sdam_io Sdam;
    UINT16                Apid = 0;
    if (!EFI_ERROR(ErhaiSdamInit(&Sdam, &Apid))) {
        (VOID)stage0_sdam_stage_write(&Sdam, (stage0_u8)ERHAI_SDAM_STAGE_OFFSET, STAGE0_BOOT_STAGE_UEFI);
    }
    struct boot_guard    Counts;
    struct boot_guard_io Guard;
    boot_guard_zero(&Counts);
    if (!EFI_ERROR(ErhaiGuardInit(&Guard))) {
        boot_guard_read(&Guard, &Counts);
    } else {
        Log("No macos_nvram: boot guard off");
    }
    struct boot_launcher_plan Plan = boot_launcher_plan_for(Counts.launcher);

    EFI_HANDLE Esp = FindEsp();
    for (UINTN i = 0; Esp != NULL && i < ARRAY_SIZE(mEspPaths); ++i) {
        BOOLEAN Allowed = (i == 0) ? (Plan.try_primary != 0) : (Plan.try_prev != 0);
        if (!Allowed) {
            Note("%s: skipped after repeated failures", mEspPaths[i]);
            continue;
        }
        EFI_DEVICE_PATH_PROTOCOL *Path = FileDevicePath(Esp, mEspPaths[i]);
        if (Path == NULL) {
            Note("%s: no memory for its path", mEspPaths[i]);
            continue;
        }
        Launch(ImageHandle, mEspPaths[i], Path, NULL, 0, TRUE);
        FreePool(Path);
    }

    VOID *Buffer;
    UINTN Size;
    if (!EFI_ERROR(GetSectionFromAnyFv(&mEmbeddedManager, EFI_SECTION_PE32, 0, &Buffer, &Size))) {
        Launch(ImageHandle, L"Built-in UniXNU.efi", NULL, Buffer, Size, FALSE);
        FreePool(Buffer);
    } else if (Esp == NULL) {
        Note("No %s partition with the EFI system type", UFS_ESP_NAME);
    }

    NoteLauncherAttemptOnce();
    Stop(Plan.on_timeout == BOOT_LAUNCHER_TERMINAL);
    return EFI_DEVICE_ERROR;
}
