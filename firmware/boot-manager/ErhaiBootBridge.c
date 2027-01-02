// SPDX-License-Identifier: BSD-2-Clause-Patent
// Board seam for UniXNULib: consume the stage 0 handoff record, record and
// revert pre-OS boot attempt counters in the retained-memory mailbox, write
// one-shot requests, reboot to fastboot, find an embedded Darwin bundle and
// feed the watchdog while the menu waits.
//
// The mailbox page is mapped uncached in the firmware memory map (checked when
// the tree is staged), so plain 32-bit volatile accesses reach DRAM directly.
// Hardware reference: Linux sm8750-erhai.dts, pmk8550.dtsi (nvmem-reboot-mode,
// reboot-reason@48), drivers/spmi/spmi-pmic-arb.c (v7) and
// drivers/watchdog/gunyah_wdt.c.
#include <PiDxe.h>

#include "Internal.h"

#include <Library/ArmSmcLib.h>
#include <Library/HobLib.h>
#include <Library/IoLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/PartitionInfo.h>

#include "BootHandoff.h"
#include "Handoff.h"
#include "ErhaiBootBoard.h"
#include "ErhaiSdam.h"
#include "ErhaiGuardStore.h"
#include "ErhaiBootTerminal.h"
#include "LinuxFdtTransplant.h"

#define DARWIN_BUNDLE_PATH      L"\\EFI\\DARWIN\\BOOT.BIN"
#define DARWIN_PREV_BUNDLE_PATH L"\\EFI\\DARWIN\\BOOT.PREV.BIN"
#define DARWIN_RAM_BUNDLE_PATH  L"\\ram:bundle"
#define ERHAI_MAX_ARGS_BYTES    (16U * 1024U)

extern EFI_GUID gSiliciumEntryArgHobGuid;

STATIC BOOLEAN              mHandoffSeen;
STATIC BOOLEAN              mHaveAndroid;
STATIC stage0_u32           mInstalledOs;
STATIC BOOLEAN              mHaveGuard;
STATIC struct boot_guard    mGuard;
STATIC BOOLEAN              mHasMacosPrev;
STATIC INTN                 mConfiguredTimeout;
STATIC UINT64               mFailedMask;
STATIC BOOLEAN              mCountedCurrentEntry;

UINT32 ErhaiGetInstalledOs(VOID)
{
    return (UINT32)mInstalledOs;
}

STATIC struct mailbox *GetEntryMailbox(VOID)
{
    VOID *Hob = GetFirstGuidHob(&gSiliciumEntryArgHobGuid);
    if (Hob == NULL || GET_GUID_HOB_DATA_SIZE(Hob) < sizeof(UINT64)) {
        return NULL;
    }
    return (VOID *)(UINTN)*(UINT64 *)GET_GUID_HOB_DATA(Hob);
}

STATIC struct handoff *GetEntryHandoff(VOID)
{
    struct handoff *Handoff = (struct handoff *)GetEntryMailbox();
    return (Handoff != NULL && Handoff->magic == HANDOFF_MAGIC) ? Handoff : NULL;
}

STATIC VOID MenuCheckpoint(CONST CHAR8 *Message)
{
    struct mailbox *Box = GetEntryMailbox();
    if (Box != NULL && Box->base != 0) {
        checkpoint(Box, Message);
    }
}

BOOLEAN ErhaiHasEmbeddedDarwinBundle(VOID)
{
    struct handoff *Handoff = GetEntryHandoff();
    return HANDOFF_HAS(Handoff, bundle) && Handoff->bundle != NULL;
}

EFI_HANDLE ErhaiFindPartitionByName(CONST CHAR8 *Name)
{
    if (Name == NULL || Name[0] == '\0' || AsciiStrLen(Name) > 35) {
        return NULL;
    }
    EFI_HANDLE *Handles = NULL;
    UINTN Count = 0;
    if (EFI_ERROR(gBS->LocateHandleBuffer(ByProtocol, &gEfiPartitionInfoProtocolGuid, NULL, &Count, &Handles))) {
        return NULL;
    }
    EFI_HANDLE Match = NULL;
    for (UINTN i = 0; i < Count; ++i) {
        EFI_PARTITION_INFO_PROTOCOL *Info = NULL;
        if (EFI_ERROR(gBS->HandleProtocol(Handles[i], &gEfiPartitionInfoProtocolGuid, (VOID **)&Info)) ||
            Info == NULL || Info->Revision < EFI_PARTITION_INFO_PROTOCOL_REVISION || Info->Type != PARTITION_TYPE_GPT) {
            continue;
        }
        UINTN k = 0;
        while (Name[k] != '\0' && k < ARRAY_SIZE(Info->Info.Gpt.PartitionName) &&
               Info->Info.Gpt.PartitionName[k] == (CHAR16)(UINT8)Name[k]) {
            ++k;
        }
        if (Name[k] == '\0' && k < ARRAY_SIZE(Info->Info.Gpt.PartitionName) && Info->Info.Gpt.PartitionName[k] == L'\0') {
            if (Match != NULL) {
                Match = NULL;
                break;
            }
            Match = Handles[i];
        }
    }
    FreePool(Handles);
    return Match;
}

EFI_STATUS ErhaiTransplantLinuxFdt(VOID *Tree)
{
    struct handoff *Handoff = GetEntryHandoff();
    if (!HANDOFF_HAS(Handoff, fdt) || Handoff->fdt == NULL || lfdt_check_header(Handoff->fdt) != 0) {
        MenuCheckpoint("Menu linux FDT missing in handoff\n");
    } else if (linux_fdt_transplant(Handoff->fdt, Tree) != 0) {
        MenuCheckpoint("Menu linux FDT transplant failed\n");
        return EFI_VOLUME_CORRUPTED;
    } else {
        MenuCheckpoint("Menu linux FDT transplanted\n");
    }
    if (linux_fdt_set_installed_os(Tree, (lfdt_u32)mInstalledOs) != 0) {
        MenuCheckpoint("Menu linux FDT installed-os failed\n");
        return EFI_VOLUME_CORRUPTED;
    }
    return EFI_SUCCESS;
}

EFI_STATUS ErhaiLoadEntryArgs(
    EFI_HANDLE Volume, CONST CHAR16 *ArgsFile, CONST CHAR16 *ExtraArgs, CHAR16 **OutOptions)
{
    if (OutOptions == NULL || ArgsFile == NULL) {
        return EFI_INVALID_PARAMETER;
    }
    VOID *Raw = NULL;
    UINTN Size = 0;
    EFI_STATUS Status = UniXNUReadFile(Volume, ArgsFile, &Raw, &Size);
    if (EFI_ERROR(Status)) {
        return Status;
    }
    if (Size > ERHAI_MAX_ARGS_BYTES) {
        if (Raw != NULL) FreePool(Raw);
        return EFI_BAD_BUFFER_SIZE;
    }
    if (Size > 0 && Raw == NULL) {
        return EFI_DEVICE_ERROR;
    }
    CHAR8 *Text = Raw;
    UINTN Start = 0;
    while (Start < Size && (Text[Start] == ' ' || Text[Start] == '\t' || Text[Start] == '\r' || Text[Start] == '\n')) {
        ++Start;
    }
    while (Size > Start && (Text[Size - 1] == ' ' || Text[Size - 1] == '\t' || Text[Size - 1] == '\r' ||
                            Text[Size - 1] == '\n' || Text[Size - 1] == '\0')) {
        --Size;
    }
    UINTN BaseLen = Size - Start;
    UINTN ExtraLen = (ExtraArgs != NULL) ? StrLen(ExtraArgs) : 0;
    UINTN Sep = (BaseLen > 0 && ExtraLen > 0) ? 1U : 0U;
    if (ExtraLen > ERHAI_MAX_ARGS_BYTES || BaseLen + Sep + ExtraLen + 1U > (MAX_UINTN / sizeof(CHAR16))) {
        if (Raw != NULL) FreePool(Raw);
        return EFI_BAD_BUFFER_SIZE;
    }
    CHAR16 *Combined = AllocateZeroPool((BaseLen + Sep + ExtraLen + 1U) * sizeof(CHAR16));
    if (Combined == NULL) {
        if (Raw != NULL) FreePool(Raw);
        return EFI_OUT_OF_RESOURCES;
    }
    UINTN Out = 0;
    for (UINTN i = 0; i < BaseLen; ++i) {
        UINT8 ch = (UINT8)Text[Start + i];
        Combined[Out++] = (ch >= 0x20U && ch < 0x7FU) ? (CHAR16)ch : L' ';
    }
    if (Raw != NULL) FreePool(Raw);
    if (ExtraLen > 0) {
        if (Out > 0) Combined[Out++] = L' ';
        CopyMem(Combined + Out, ExtraArgs, ExtraLen * sizeof(CHAR16));
        Out += ExtraLen;
    }
    Combined[Out] = L'\0';
    *OutOptions = Combined;
    return EFI_SUCCESS;
}

VOID ErhaiMenuWatchdogKick(VOID)
{
    // Gunyah watchdog PING (SMC32 0x86000007, Linux drivers/watchdog/gunyah_wdt.c).
    ARM_SMC_ARGS Args;
    ZeroMem(&Args, sizeof(Args));
    Args.Arg0 = 0x86000007U;
    ArmCallSmc(&Args);
}

VOID ErhaiMenuNoteHealthyExit(VOID)
{
    struct boot_guard_io Guard;
    if (!EFI_ERROR(ErhaiGuardInit(&Guard))) {
        (VOID)boot_guard_clear_launcher(&Guard);
    }
}

VOID ErhaiBeforeStartEntry(CONST CHAR8 *EntryId)
{
    struct boot_guard_io Guard;
    if (EFI_ERROR(ErhaiGuardInit(&Guard))) {
        return;
    }
    if (EntryId != NULL && AsciiStrCmp(EntryId, "linux") == 0) {
        if (!mCountedCurrentEntry && boot_guard_note_linux(&Guard) != 0U) {
            mCountedCurrentEntry = TRUE;
        }
    } else {
        (VOID)boot_guard_clear_launcher(&Guard);
    }
}

VOID ErhaiAfterEntryReturned(CONST CHAR8 *EntryId)
{
    struct boot_guard_io Guard;
    if (!EFI_ERROR(ErhaiGuardInit(&Guard))) {
        const int recordStatus = boot_record_entry_failure(&Guard, EntryId, mCountedCurrentEntry ? 1 : 0);
        if (recordStatus == 0) {
            boot_guard_read(&Guard, &mGuard);
            mHaveGuard = TRUE;
        }
    }
    mCountedCurrentEntry = FALSE;
}

VOID ErhaiHandleEntryFailed(
    CONST UNIXNU_CONFIG *Config,
    UINTN FailedIndex,
    CONST UNIXNU_ENTRY *Entry)
{
    if (FailedIndex < 64) {
        mFailedMask |= (1ULL << FailedIndex);
    }
    CONST CHAR8 *EntryId     = (Entry != NULL) ? Entry->Id : NULL;
    BOOLEAN      IsAction    = (Entry != NULL && Entry->Type == UniXNUEntryAction);
    BOOLEAN      IsRamBundle = (Entry != NULL && Entry->Path != NULL &&
                                StrCmp(Entry->Path, DARWIN_RAM_BUNDLE_PATH) == 0);
    BOOLEAN      WasPaused   = mHaveGuard &&
                               boot_entry_should_pause(EntryId, &mGuard, mHasMacosPrev ? 1 : 0) != 0;

    if (!IsRamBundle) {
        ErhaiAfterEntryReturned(EntryId);
    } else {
        mCountedCurrentEntry = FALSE;
    }

    if (!IsRamBundle && Config != NULL && mHaveGuard &&
        boot_decide_after_failure(EntryId, (unsigned)FailedIndex, (unsigned)Config->DefaultIndex,
                                  IsAction ? 1 : 0, WasPaused ? 1 : 0) == BOOT_FAIL_COLD_RESET) {
        MenuCheckpoint("Menu default entry failed; cold reset\n");
        gRT->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
    }
}

BOOLEAN ErhaiSelectAutoTarget(CONST UNIXNU_CONFIG *Config, OUT UINTN *OutIndex)
{
    if (Config == NULL || Config->EntryCount == 0 || OutIndex == NULL) {
        return FALSE;
    }
    CONST CHAR8 **Ids = AllocateZeroPool(Config->EntryCount * sizeof(CHAR8 *));
    if (Ids == NULL) {
        return FALSE;
    }
    for (UINTN i = 0; i < Config->EntryCount; ++i) {
        Ids[i] = Config->Entries[i].Id;
    }
    struct boot_auto_target Target = boot_select_auto_target(
        Ids, (unsigned)Config->EntryCount, (unsigned)Config->DefaultIndex,
        mFailedMask, mHaveGuard ? &mGuard : NULL, mHasMacosPrev ? 1 : 0, mInstalledOs);
    FreePool(Ids);

    if (Target.kind == BOOT_AUTO_ENTRY) {
        *OutIndex = (UINTN)Target.entry_index;
        return TRUE;
    }
    return FALSE;
}

UINTN ErhaiGetResumeCountdownSec(CONST UNIXNU_CONFIG *Config)
{
    (VOID)Config;
    return (mConfiguredTimeout > 0) ? (UINTN)mConfiguredTimeout : 0;
}

VOID ErhaiEnterTerminal(VOID)
{
    ErhaiEnterTerminalState(GetEntryMailbox(), "Menu");
}

EFI_STATUS ErhaiBootActionAndroid(VOID)
{
    if (mHandoffSeen && !mHaveAndroid) {
        MenuCheckpoint("Menu android unavailable: no Android kernel\n");
        return EFI_NOT_FOUND;
    }
    struct stage0_sdam_io Sdam;
    UINT16                Apid = 0;
    EFI_STATUS            Status = ErhaiSdamInit(&Sdam, &Apid);
    if (EFI_ERROR(Status)) {
        if (!mHandoffSeen) {
            MenuCheckpoint("Menu android: no Stage 0/SDAM2, cold resetting to Android\n");
            gRT->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
            return EFI_DEVICE_ERROR;
        }
        MenuCheckpoint("Menu android unavailable: no SDAM2\n");
        return EFI_UNSUPPORTED;
    }
    // Only stage 0 clears the one-shot request before jumping to Android.
    if (stage0_sdam_request_write(&Sdam, STAGE0_ID_ANDROID) != 0) {
        MenuCheckpoint("Menu android failed: SDAM2 read-back\n");
        return EFI_DEVICE_ERROR;
    }
    struct boot_guard_io Guard;
    if (!EFI_ERROR(ErhaiGuardInit(&Guard))) {
        (VOID)boot_guard_clear_launcher(&Guard);
    }
    MenuCheckpoint("Menu android request written\n");
    gRT->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
    return EFI_DEVICE_ERROR;
}

EFI_STATUS ErhaiBootActionFastboot(VOID)
{
    return ErhaiEnterFastboot(GetEntryMailbox(), "Menu");
}

STATIC stage0_u32 ProbeInstalledOs(
    CONST UNIXNU_CONFIG *Config,
    BOOLEAN HaveAndroid,
    BOOLEAN *HasMacosPrevOut)
{
    struct boot_os_probe Probe;
    ZeroMem(&Probe, sizeof(Probe));
    Probe.have_android  = (mHandoffSeen ? HaveAndroid : TRUE) ? 1 : 0;
    Probe.has_macos_ram = ErhaiHasEmbeddedDarwinBundle() ? 1 : 0;

    EFI_HANDLE MacosVol = Config->Volume;
    for (UINTN i = 0; i < Config->EntryCount; ++i) {
        CONST UNIXNU_ENTRY *Entry = &Config->Entries[i];
        if (Entry->Id == NULL) {
            continue;
        }
        if (AsciiStrCmp(Entry->Id, "macos") == 0 && Entry->Volume != NULL) {
            MacosVol = Entry->Volume;
        } else if (AsciiStrCmp(Entry->Id, "linux") == 0 && Entry->Type == UniXNUEntryLinux) {
            Probe.has_linux_part = (Entry->Volume != NULL) ? 1 : 0;
            if (Entry->Volume != NULL) {
                Probe.has_linux_kernel  = (Entry->Path != NULL && UniXNUFileExists(Entry->Volume, Entry->Path)) ? 1 : 0;
                Probe.has_linux_initrd  = (Entry->Initrd != NULL && UniXNUFileExists(Entry->Volume, Entry->Initrd)) ? 1 : 0;
                Probe.has_linux_dtb     = (Entry->Dtb != NULL && UniXNUFileExists(Entry->Volume, Entry->Dtb)) ? 1 : 0;
                Probe.has_linux_cmdline = (Entry->ArgsFile != NULL && UniXNUFileExists(Entry->Volume, Entry->ArgsFile)) ? 1 : 0;
            }
        }
    }

    if (MacosVol != NULL) {
        Probe.has_macos_bin  = UniXNUFileExists(MacosVol, DARWIN_BUNDLE_PATH) ? 1 : 0;
        Probe.has_macos_prev = UniXNUFileExists(MacosVol, DARWIN_PREV_BUNDLE_PATH) ? 1 : 0;
    }
    if (HasMacosPrevOut != NULL) {
        *HasMacosPrevOut = (Probe.has_macos_prev != 0);
    }
    return boot_compute_installed_os(&Probe);
}

STATIC VOID FilterUninstalledEntries(UNIXNU_CONFIG *Config, stage0_u32 InstalledOs)
{
    if (Config->EntryCount == 0) {
        return;
    }
    CONST CHAR8 **Ids = AllocateZeroPool(Config->EntryCount * sizeof(CHAR8 *));
    unsigned *Keep    = AllocateZeroPool(Config->EntryCount * sizeof(unsigned));
    if (Ids == NULL || Keep == NULL) {
        if (Ids != NULL) FreePool(Ids);
        if (Keep != NULL) FreePool(Keep);
        return;
    }
    for (UINTN i = 0; i < Config->EntryCount; ++i) {
        Ids[i] = Config->Entries[i].Id;
    }
    unsigned Default = (unsigned)Config->DefaultIndex;
    unsigned NewCount = boot_filter_installed_indices(
        Ids, (unsigned)Config->EntryCount, InstalledOs, &Default, Keep);
    if (NewCount > 0) {
        for (unsigned Out = 0; Out < NewCount; ++Out) {
            UINTN In = (UINTN)Keep[Out];
            if ((UINTN)Out != In) {
                CopyMem(&Config->Entries[Out], &Config->Entries[In], sizeof(Config->Entries[Out]));
            }
        }
        Config->EntryCount   = (UINTN)NewCount;
        Config->DefaultIndex = (UINTN)Default;
    }
    FreePool(Keep);
    FreePool(Ids);
}

VOID ErhaiApplyStage0Handoff(UNIXNU_CONFIG *Config)
{
    mConfiguredTimeout   = (Config != NULL) ? Config->Timeout : 0;
    mFailedMask          = 0;
    mCountedCurrentEntry = FALSE;
    mHaveGuard           = FALSE;
    mHandoffSeen         = FALSE;
    mHaveAndroid         = FALSE;
    mInstalledOs         = 0U;
    mHasMacosPrev        = FALSE;
    boot_guard_zero(&mGuard);

    struct stage0_record  Handoff;
    struct stage0_sdam_io Sdam;
    UINT16                SdamApid = 0;
    if (!EFI_ERROR(ErhaiSdamInit(&Sdam, &SdamApid))) {
        (VOID)stage0_sdam_stage_write(&Sdam, (stage0_u8)ERHAI_SDAM_STAGE_OFFSET, STAGE0_BOOT_STAGE_UEFI);
    }

    volatile void *Mailbox = ERHAI_MAILBOX_BASE != 0 ? (volatile void *)(UINTN)ERHAI_MAILBOX_BASE : NULL;
    if (Mailbox != NULL && stage0_handoff_consume(Mailbox, &Handoff)) {
        mHandoffSeen = TRUE;
        mHaveAndroid = (Handoff.flags & STAGE0_HF_HAVE_ANDROID) != 0;

        CHAR8 Line[144];
        AsciiSPrint(Line, sizeof(Line),
                    "Menu handoff target=%u request=%u keys=%02x flags=%02x mode=%u\n",
                    Handoff.target, Handoff.request_target, Handoff.keys, Handoff.flags, Handoff.boot_mode);
        MenuCheckpoint(Line);
        if (boot_handoff_wants_fastboot(&Handoff)) {
            MenuCheckpoint("Menu one-shot fastboot\n");
            (VOID)ErhaiEnterFastboot(GetEntryMailbox(), "OneShot");
        }
    } else {
        // Temporary RAM boots enter UEFI without Stage 0.
        MenuCheckpoint("Menu handoff absent\n");
    }

    if (Config == NULL || Config->EntryCount == 0) {
        return;
    }

    struct boot_guard_io Guard;
    if (!EFI_ERROR(ErhaiGuardInit(&Guard))) {
        boot_guard_read(&Guard, &mGuard);
        mHaveGuard = TRUE;
        CHAR8 Line[96];
        AsciiSPrint(Line, sizeof(Line), "Menu guard launcher=%u boot_bin=%u macos=%u linux=%u\n",
                    mGuard.launcher, mGuard.boot_bin, mGuard.macos, mGuard.linux_os);
        MenuCheckpoint(Line);
    } else {
        MenuCheckpoint("Menu guard unavailable: no macos_nvram\n");
    }

    mInstalledOs = ProbeInstalledOs(Config, mHaveAndroid, &mHasMacosPrev);
    {
        CHAR8 Line[96];
        AsciiSPrint(Line, sizeof(Line), "Menu installed%a%a%a%a (0x%x)\n",
                    stage0_os_installed(mInstalledOs, STAGE0_ID_MACOS)   ? " macos"   : "",
                    stage0_os_installed(mInstalledOs, STAGE0_ID_LINUX)   ? " linux"   : "",
                    stage0_os_installed(mInstalledOs, STAGE0_ID_ANDROID) ? " android" : "",
                    mInstalledOs == 0U                                   ? " none"    : "",
                    (UINT32)mInstalledOs);
        MenuCheckpoint(Line);
    }

    FilterUninstalledEntries(Config, mInstalledOs);

    CONST CHAR8 **Ids = AllocateZeroPool(Config->EntryCount * sizeof(CHAR8 *));
    if (Ids == NULL) {
        return;
    }
    for (UINTN i = 0; i < Config->EntryCount; ++i) {
        Ids[i] = Config->Entries[i].Id;
    }
    struct boot_menu_decision Decision = boot_apply_handoff_policy_ex(
        Ids, (unsigned)Config->EntryCount, (unsigned)Config->DefaultIndex,
        (int)Config->Timeout, mHandoffSeen ? &Handoff : NULL, mHaveGuard ? &mGuard : NULL,
        mHasMacosPrev ? 1 : 0);
    FreePool(Ids);

    Config->DefaultIndex = Decision.default_index;
    Config->Timeout      = (INTN)Decision.menu_countdown_sec;
    if (Decision.notice != NULL) {
        AsciiStrCpyS(Config->Notice, sizeof(Config->Notice), Decision.notice);
    }
}
