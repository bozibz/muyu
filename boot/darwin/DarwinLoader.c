// SPDX-License-Identifier: BSD-2-Clause-Patent
// The DarwinBoot fileset loader behind UNIXNU_LOADER_PROTOCOL, linked into the
// boot manager application (UniXNU.efi) as a NULL library: its constructor
// installs the protocol and its destructor removes it when the application
// returns, so a boot manager started after it never finds a stale interface.
//
// The bundle comes from the SEC handoff when the boot image embeds one, or
// else from the entry's volume: EFI/DARWIN/BOOT.BIN by default, falling back
// to EFI/DARWIN/BOOT.PREV.BIN when BOOT.BIN failed twice in a row (the boot
// guard counters in macos_nvram) or cannot be read/validated. The firmware's
// UFS driver stops the controller at ExitBootServices.
#include <PiDxe.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/HobLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/MemoryMapHelperLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/PartitionInfo.h>
#include <Protocol/UniXNULoader.h>

#include "BootArgs.h"
#include "WindowSize.h"
#include "ErhaiMemory.h"
#include "muyu/MuyuCore.h"
#include "muyu/MuyuMemoryFdt.h"
#include "muyu/MuyuBoardReserved.h"
#include "muyu/MuyuMemoryHandoff.h"
#include "DarwinReaders.inc"
#include "MemoryHandoff.inc"
#include "Handoff.h"

#include "DarwinBundle.h"
#include "../BootManager/ErhaiBootBoard.h"
#include "../../../../package/UniXNUPkg/Library/UniXNULib/BootHandoff.h"
#include "../BootManager/ErhaiSdam.h"
#include "../BootManager/ErhaiGuardStore.h"
#include "trial_boot.h"

extern EFI_GUID gSiliciumEntryArgHobGuid;
extern UINT32 ErhaiGetInstalledOs(VOID);
VOID EFIAPI DarwinEnter(UINT64, UINT64, UINT64, UINT64, UINT64, UINT64);

STATIC EFI_HANDLE                mLoaderImage;
STATIC EFI_HANDLE                mLoaderHandle;
STATIC struct handoff           *mHandoff;
STATIC struct mm_fd_plan         mDynamicFdPlan;
STATIC struct muyu_mem_selection mMemorySelection;
STATIC struct mm_range           mReclaimRanges[MUYU_MAX_RECLAIM_RANGES];
STATIC mm_u32                    mReclaimCount;
STATIC struct muyu_mem_run       mStaticOutside[MM_MAX_OUTSIDE];
STATIC struct muyu_mem_run       mStaticEligible[MM_MAX_OUTSIDE];
STATIC struct muyu_core_config   mMuyuCoreCfg;
STATIC struct muyu_core_result   mMuyuCoreRes;
STATIC struct muyu_core_kc_view  mMuyuKcView;
STATIC CHAR8                     mMuyuBootArgsA[MUYU_CORE_MAX_BOOT_ARGS];
STATIC CHAR8                     mMuyuBootArgsB[MUYU_CORE_MAX_BOOT_ARGS];
STATIC CHAR8                     mMuyuReqBootArgs[1024];
STATIC CHAR8                     mMuyuTailBuf[MUYU_CORE_MAX_BOOT_ARGS];
STATIC CHAR8                     mMuyuAppliedBuf[MUYU_CORE_MAX_APPLIED_LEN];
STATIC UINT8                     mErhaiTrialSlot[TRIAL_BOOT_SLOT_BYTES];

STATIC int
ErhaiTrialRead(VOID *Ctx, unsigned Slot, trial_u8 Record[TRIAL_BOOT_RECORD_BYTES])
{
    EFI_BLOCK_IO_PROTOCOL *Block = (EFI_BLOCK_IO_PROTOCOL *)Ctx;
    if (!Block || Slot >= TRIAL_BOOT_SLOTS) return -1;
    EFI_LBA Lba = (EFI_LBA)TRIAL_BOOT_LBA_START + Slot;
    if (EFI_ERROR(Block->ReadBlocks(Block, Block->Media->MediaId, Lba,
                                    sizeof(mErhaiTrialSlot), mErhaiTrialSlot))) {
        return -1;
    }
    CopyMem(Record, mErhaiTrialSlot, TRIAL_BOOT_RECORD_BYTES);
    return 0;
}

STATIC int
ErhaiTrialWrite(VOID *Ctx, unsigned Slot, CONST trial_u8 Record[TRIAL_BOOT_RECORD_BYTES])
{
    EFI_BLOCK_IO_PROTOCOL *Block = (EFI_BLOCK_IO_PROTOCOL *)Ctx;
    if (!Block || Slot >= TRIAL_BOOT_SLOTS) return -1;
    EFI_LBA Lba = (EFI_LBA)TRIAL_BOOT_LBA_START + Slot;
    ZeroMem(mErhaiTrialSlot, sizeof(mErhaiTrialSlot));
    CopyMem(mErhaiTrialSlot, Record, TRIAL_BOOT_RECORD_BYTES);
    return EFI_ERROR(Block->WriteBlocks(Block, Block->Media->MediaId, Lba,
                                        sizeof(mErhaiTrialSlot), mErhaiTrialSlot)) ? -1 : 0;
}

STATIC BOOLEAN
ErhaiTrialInit(CONST struct boot_guard_io *GuardIo, struct trial_boot_io *Out)
{
    if (!GuardIo || !GuardIo->ctx || !Out) return FALSE;
    EFI_BLOCK_IO_PROTOCOL *Block = (EFI_BLOCK_IO_PROTOCOL *)GuardIo->ctx;
    if (Block->Media->ReadOnly || Block->Media->BlockSize != NVRAM_LAYOUT_BLOCK_BYTES ||
        Block->Media->LastBlock < (EFI_LBA)(NVRAM_LAYOUT_TRIAL_LBA_END - 1U)) {
        return FALSE;
    }
    Out->read = ErhaiTrialRead;
    Out->write = ErhaiTrialWrite;
    Out->ctx = Block;
    return TRUE;
}

static void checkpoint_u32(struct mailbox *box, UINT32 value);

static void checkpoint_muyucore_diags_from(struct mailbox *box, const struct muyu_core_result *res, UINT32 start)
{
    for (UINT32 i = start; i < res->diag_count && i < MUYU_CORE_MAX_DIAG_ENTRIES; ++i) {
        const struct muyu_core_diag_entry *d = &res->diags[i];
        const char *kind = (d->is_patch == 2U) ? "DarwinBoot dp[" : (d->is_patch ? "DarwinBoot kp[" : "DarwinBoot kb[");
        const char *st = (d->is_patch == 2U)
            ? muyu_core_devprop_status_str((enum muyu_core_devprop_status)d->status)
            : (d->is_patch
                ? muyu_core_patch_status_str((enum muyu_core_patch_status)d->status)
                : muyu_core_block_status_str((enum muyu_core_block_status)d->status));
        checkpoint(box, kind);
        checkpoint_u32(box, d->index);
        checkpoint(box, "]=");
        checkpoint(box, st);
        if (d->is_patch == 1U && d->status == MC_PATCH_APPLIED) {
            checkpoint(box, " x");
            checkpoint_u32(box, d->replacements);
        } else if (d->is_patch == 2U && d->status == MC_DEVPROP_CREATED_NODE) {
            checkpoint(box, " +");
            checkpoint_u32(box, d->replacements);
        }
        if (d->text[0] != '\0') {
            checkpoint(box, " ");
            checkpoint(box, d->text);
        }
        checkpoint(box, "\n");
    }
}

static void checkpoint_muyucore_diags(struct mailbox *box, const struct muyu_core_result *res)
{
    checkpoint_muyucore_diags_from(box, res, 0U);
}

static void copy_wide_to_ascii(CHAR8 *dst, UINTN cap, CONST CHAR16 *src)
{
    if (!dst || cap == 0) return;
    UINTN n = 0;
    if (src) {
        while (src[n] && n + 1 < cap) {
            CHAR16 c = src[n];
            dst[n] = (c >= 0x20 && c <= 0x7E) ? (CHAR8)c : ' ';
            ++n;
        }
    }
    dst[n] = '\0';
}

static void checkpoint_u32(struct mailbox *box, UINT32 value)
{
    CHAR8 buf[11];
    UINTN n = 0;
    if (value == 0) {
        buf[n++] = '0';
    } else {
        CHAR8 rev[10];
        UINTN r = 0;
        while (value > 0) {
            rev[r++] = (CHAR8)('0' + (value % 10U));
            value /= 10U;
        }
        while (r > 0) {
            buf[n++] = rev[--r];
        }
    }
    buf[n] = '\0';
    checkpoint(box, buf);
}

static void checkpoint_mem_diag(struct mailbox *box, const struct muyu_mem_diag *diag)
{
    checkpoint(box, "DarwinBoot mem ");
    checkpoint(box, muyu_mem_decision_string(diag->decision));
    checkpoint(box, " fdt=");
    checkpoint(box, mm_status_string(diag->parse_status));
    checkpoint(box, " ok=");
    checkpoint_u32(box, diag->dynamic_ok);
    checkpoint(box, " pre=");
    checkpoint_u32(box, diag->rejected_pre_injected);
    checkpoint(box, " pf=");
    checkpoint_u32(box, diag->parse_failed);
    checkpoint(box, " fb=");
    checkpoint_u32(box, diag->fallback_static);
    checkpoint(box, " fc=");
    checkpoint_u32(box, diag->fail_closed);
    if (diag->reason[0] != '\0') {
        checkpoint(box, " ");
        checkpoint(box, diag->reason);
    }
    checkpoint(box, "\n");
}

static BOOLEAN parse_adt_for_mode(
    const UINT8 *tree,
    UINTN tree_bytes,
    BOOLEAN use_dynamic,
    UINTN *seed,
    UINTN *trust,
    UINTN *addon,
    UINTN *policy,
    UINT64 *owned,
    BOOLEAN *packed)
{
    if (!use_dynamic) {
        UINTN pos = 0;
        *seed = *trust = *addon = *policy = MAX_UINTN;
        *owned = 0;
        *packed = FALSE;
        return AdtNode(tree, tree_bytes, &pos, 0, 3, seed, trust, addon, policy, owned, packed) &&
               pos == tree_bytes;
    }
    struct muyu_adt_scan scan;
    if (!muyu_mem_rescan_adt(tree, tree_bytes, &scan)) {
        return FALSE;
    }
    *seed = (scan.ramdisk_off == MUYU_SIZE_NONE) ? MAX_UINTN : (UINTN)scan.ramdisk_off;
    *trust = (scan.trust_off == MUYU_SIZE_NONE) ? MAX_UINTN : (UINTN)scan.trust_off;
    *addon = (scan.addon_off == MUYU_SIZE_NONE) ? MAX_UINTN : (UINTN)scan.addon_off;
    *policy = (scan.policy_off == MUYU_SIZE_NONE) ? MAX_UINTN : (UINTN)scan.policy_off;
    *owned = scan.window_size;
    *packed = (scan.keep_packed != 0U) ? TRUE : FALSE;
    return TRUE;
}

static void post_exit_failure(struct mailbox *box, const char *message)
{
    checkpoint(box, message);
    system_reset();
}

static void set_range(UINT8 *tree, UINTN offset, UINT64 base, UINT64 size)
{
    WriteUnaligned64((UINT64 *)(tree + offset), base);
    WriteUnaligned64((UINT64 *)(tree + offset + 8), size);
}

// Replace a /chosen value of the same length in place; the tree's layout does not change. The checkpoint names the
// property, not the value: these identify the tablet.
static void set_chosen(struct mailbox *box, UINT8 *tree, CONST CHAR8 *name, CONST UINT8 *value, UINTN size)
{
    UINTN pos = 0, bytes = 0;
    UINT8 *data = chosen_property(tree, &pos, 0, name, &bytes);
    checkpoint(box, "DarwinBoot ");
    checkpoint(box, name);
    if (!data || bytes != size) {
        checkpoint(box, data ? " kept: length differs\n" : " kept: not in /chosen\n");
        return;
    }
    CopyMem(data, value, size);
    checkpoint(box, " from ESP identity\n");
}

// FEAT_RNG (ID_AA64ISAR0_EL1.RNDR, bits 63:60). RNDR (S3_3_C2_C4_0) clears NZCV when it returns a number and sets Z
// when it has none.
static BOOLEAN hardware_random(UINT64 *value)
{
    UINT64 features, valid;
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(features));
    if (!(features >> 60)) return FALSE;
    __asm__ volatile("mrs %0, s3_3_c2_c4_0\n\tcset %1, ne" : "=r"(*value), "=r"(valid) :: "cc");
    return valid != 0;
}

static void refresh_seed(struct mailbox *box, UINT8 *tree)
{
    UINTN pos = 0, bytes = 0, fresh = 0;
    UINT8 *seed = chosen_property(tree, &pos, 0, "random-seed", &bytes);
    if (!seed) {
        checkpoint(box, "DarwinBoot random-seed missing\n");
        return;
    }
    for (UINTN at = 0; at + 8 <= bytes; at += 8) {
        UINT64 mix = counter(), random;
        if (hardware_random(&random)) {
            mix ^= random;
            ++fresh;
        }
        WriteUnaligned64((UINT64 *)(seed + at), ReadUnaligned64((UINT64 *)(seed + at)) ^ mix);
    }
    checkpoint(box, fresh && fresh == bytes / 8 ? "DarwinBoot random-seed from RNDR\n" :
                    fresh ? "DarwinBoot random-seed partly from RNDR\n" : "DarwinBoot random-seed without RNDR\n");
}

static void append_boot_args(struct mailbox *box, CHAR8 *dst, UINTN cap, CONST CHAR16 *extra)
{
    if (!cap) return;
    if (AsciiStrnLenS(dst, cap) == cap) {
        dst[cap - 1] = '\0';
        checkpoint(box, "DarwinBoot unterminated CommandLine truncated\n");
    }
    if (!extra || !extra[0]) return;
    UINTN cur = AsciiStrLen(dst);
    UINTN add = StrLen(extra);
    if (add >= cap - cur - (cur != 0)) {
        checkpoint(box, "DarwinBoot CommandLine full, extra arguments skipped\n");
        return;
    }
    if (cur > 0) {
        dst[cur++] = ' ';
    }
    for (UINTN i = 0; i < add; ++i) {
        CHAR16 c = extra[i];
        dst[cur++] = (c >= 0x20 && c <= 0x7E) ? (CHAR8)c : ' ';
    }
    dst[cur] = '\0';
}

STATIC
EFI_STATUS
EFIAPI
DarwinLoaderBoot(
    IN UNIXNU_LOADER_PROTOCOL          *This,
    IN CONST UNIXNU_LOADER_BOOT_REQUEST *Request)
{
    (VOID)This;
    if (!mHandoff || !Request) return EFI_INVALID_PARAMETER;

    struct mailbox *box = &mHandoff->console;
    checkpoint(box, "DarwinBoot enter\n");
    panel_reset_checkpoint(mHandoff);

    const struct boot_bundle *input = NULL;
    const struct boot_bundle *allocated = NULL;
    UINTN allocatedPages = 0;
    DEVICE_IDENTITY identity;
    EFI_STATUS status = EFI_SUCCESS;
    BOOLEAN embedded = mHandoff->bundle != NULL &&
        (Request->Volume == NULL || (Request->KernelPath != NULL && StrCmp(Request->KernelPath, L"\\ram:bundle") == 0));
    BOOLEAN usedPrev = FALSE;
    BOOLEAN usingTrial = FALSE;
    struct trial_boot_io trialIo;
    struct trial_boot_record trialRec;
    ZeroMem(&trialIo, sizeof(trialIo));
    ZeroMem(&trialRec, sizeof(trialRec));
    struct stage0_sdam_io sdam;
    UINT16 sdamApid = 0;
    BOOLEAN haveSdam = !EFI_ERROR(ErhaiSdamInit(&sdam, &sdamApid));
    if (haveSdam) {
        (VOID)stage0_sdam_stage_write(&sdam, (stage0_u8)ERHAI_SDAM_STAGE_OFFSET, STAGE0_BOOT_STAGE_DARWINBOOT);
    }
    struct boot_guard_io guardIo;
    BOOLEAN haveGuard = !EFI_ERROR(ErhaiGuardInit(&guardIo));
    BOOLEAN haveTrial = haveGuard && ErhaiTrialInit(&guardIo, &trialIo);
    if (!embedded && haveTrial) {
        // Durably clear pending=0 (state=CONSUMED) with FUA BEFORE loading or jumping to BOOT.NEXT.BIN.
        if (trial_boot_consume_on_boot(&trialIo, &trialRec) == TRIAL_BOOT_USE_NEXT) {
            usingTrial = TRUE;
            checkpoint(box, "DarwinBoot trial boot armed; one-shot flag consumed, loading BOOT.NEXT.BIN\n");
        }
    }
    if (!embedded && haveGuard && !usingTrial) {
        struct boot_guard guard;
        boot_guard_read(&guardIo, &guard);
        usedPrev = boot_darwin_select_bundle(guard.boot_bin) == BOOT_DARWIN_USE_PREV;
        if (usedPrev) {
            checkpoint(box, "DarwinBoot BOOT.BIN failed twice; loading BOOT.PREV.BIN\n");
        }
    }

TryBundle:
    identity.Present = FALSE;
    if (embedded) {
        input = mHandoff->bundle;
        DarwinReadIdentity(box, Request->Volume, &identity);
    } else {
        CONST CHAR16 *bundlePath = usingTrial
            ? DARWIN_NEXT_BUNDLE_PATH
            : (usedPrev ? DARWIN_PREV_BUNDLE_PATH : Request->KernelPath);
        EFI_STATUS loadStatus = DarwinReadBundle(
            box,
            Request->Volume,
            bundlePath,
            &allocated,
            &allocatedPages,
            &identity);
        if (EFI_ERROR(loadStatus)) {
            checkpoint(box, usingTrial ? "Trial bundle unavailable\n" : "ESP bundle unavailable\n");
            status = loadStatus;
            goto FailBeforeExit;
        }
        input = allocated;
        if (usingTrial) {
            UINT64 actualBytes = (UINT64)sizeof(struct boot_bundle) + input->kernel_bytes +
                input->tree_bytes + input->seed_bytes + input->trust_bytes;
            BOOLEAN hashOk = FALSE;
            if (actualBytes == (UINT64)trialRec.bundle_bytes && trialRec.bundle_bytes != 0U) {
                DARWIN_SHA256_CTX sha;
                UINT8 digest[32];
                const UINT8 *src = (const UINT8 *)input;
                UINTN rem = (UINTN)actualBytes;
                UINT64 pingAt = counter(), interval = frequency() * 10;
                BOOLEAN haveWatchdog = !EFI_ERROR(DarwinPingWatchdog());
                darwin_sha256_init(&sha);
                while (rem > 0) {
                    UINTN chunk = (rem > SIZE_1MB) ? SIZE_1MB : rem;
                    darwin_sha256_update(&sha, src, chunk);
                    src += chunk;
                    rem -= chunk;
                    if (haveWatchdog && counter() - pingAt >= interval) {
                        if (EFI_ERROR(DarwinPingWatchdog())) haveWatchdog = FALSE;
                        pingAt = counter();
                    }
                }
                darwin_sha256_final(&sha, digest);
                UINT8 diff = 0;
                for (UINTN i = 0; i < TRIAL_BOOT_SHA256_PREFIX_BYTES; ++i) {
                    diff |= (UINT8)(digest[i] ^ trialRec.sha256_prefix[i]);
                }
                hashOk = (diff == 0);
            }
            if (!hashOk) {
                checkpoint(box, "DarwinBoot BOOT.NEXT.BIN SHA-256/length mismatch; aborting trial\n");
                (VOID)trial_boot_abort(&trialIo);
                status = EFI_COMPROMISED_DATA;
                goto FailBeforeExit;
            }
            checkpoint(box, "DarwinBoot BOOT.NEXT.BIN verified\n");
        }
    }

    UINT8 *cfgData = NULL;
    UINTN cfgBytes = 0;
    EFI_STATUS cfgStatus = DarwinReadConfigPlist(
        box, Request->Volume, MUYU_CORE_MAX_PLIST_BYTES, &cfgData, &cfgBytes);
    ZeroMem(&mMuyuCoreRes, sizeof(mMuyuCoreRes));
    if (!EFI_ERROR(cfgStatus) && cfgData != NULL) {
        int ok = muyu_core_parse_plist(cfgData, cfgBytes, &mMuyuCoreCfg);
        FreePool(cfgData);
        cfgData = NULL;
        if (ok) {
            checkpoint(box, "DarwinBoot config.plist loaded\n");
        } else {
            checkpoint(box, "DarwinBoot config.plist corrupt (");
            checkpoint(box, muyu_core_parse_status_str(mMuyuCoreCfg.parse_status));
            checkpoint(box, "); using defaults\n");
        }
    } else {
        muyu_core_init_defaults(&mMuyuCoreCfg);
        mMuyuCoreCfg.fallback_used = 1;
        checkpoint(box, cfgStatus == EFI_NOT_FOUND
            ? "DarwinBoot config.plist absent; using defaults\n"
            : "DarwinBoot config.plist unreadable; using defaults\n");
    }
    mMuyuCoreRes.loaded_from_plist = mMuyuCoreCfg.loaded_from_plist;
    mMuyuCoreRes.fallback_used = mMuyuCoreCfg.fallback_used;
    mMuyuCoreRes.parse_status = mMuyuCoreCfg.parse_status;
    mMuyuCoreRes.dev_proxy = mMuyuCoreCfg.dev_proxy;

    KERNEL kernel;
    status = ParseKernel(input->data, input->kernel_bytes, &kernel);
    if (EFI_ERROR(status)) {
        checkpoint(box, "KC parse failed\n");
        goto FailBeforeExit;
    }

    EFI_MEMORY_REGION_DESCRIPTOR ram, display;
    if (EFI_ERROR(LocateMemoryRegionByName("XNU_RAM", &ram)) ||
        EFI_ERROR(LocateMemoryRegionByName("Display_Reserved", &display))) {
        checkpoint(box, "board map missing\n");
        status = EFI_NOT_FOUND;
        goto FailBeforeExit;
    }

    if (ARRAY_SIZE(OutsideInput) > MM_MAX_OUTSIDE || ARRAY_SIZE(OutsideEligible) > MM_MAX_OUTSIDE) {
        checkpoint(box, "static outside map exceeds capacity\n");
        status = EFI_COMPROMISED_DATA;
        goto FailBeforeExit;
    }
    for (UINTN i = 0; i < ARRAY_SIZE(OutsideInput); ++i) {
        mStaticOutside[i].base = OutsideInput[i].base;
        mStaticOutside[i].size = OutsideInput[i].size;
    }
    for (UINTN i = 0; i < ARRAY_SIZE(OutsideEligible); ++i) {
        mStaticEligible[i].base = OutsideEligible[i].base;
        mStaticEligible[i].size = OutsideEligible[i].size;
    }

    struct muyu_adt_scan preScan;
    mm_u64 adtWindowSize = 0ULL;
    if (input->tree_bytes != 0U &&
        muyu_mem_rescan_adt(input->data + input->kernel_bytes, input->tree_bytes, &preScan)) {
        adtWindowSize = preScan.window_size;
    }

    BOOLEAN haveFdt = HANDOFF_HAS(mHandoff, fdt) && mHandoff->fdt != NULL;
    struct mm_range fdtMappedRange;
    fdtMappedRange.start = 0ULL;
    fdtMappedRange.end = 0ULL;
    UINTN mappedFdtCap = 0;
    if (haveFdt) {
        EFI_MEMORY_DESCRIPTOR *fdtMap = NULL;
        UINTN fdtMapCap = 0, fdtMapSize = 0, fdtMapKey = 0, fdtMapStride = 0;
        if (!EFI_ERROR(GetMap(&fdtMap, &fdtMapCap, &fdtMapSize, &fdtMapKey, &fdtMapStride))) {
            mappedFdtCap = mapped_fdt_cap_from_efi_map(
                (UINT64)(UINTN)mHandoff->fdt,
                fdtMap,
                fdtMapSize,
                fdtMapStride,
                MM_MAX_FDT_SIZE);
        }
        if (fdtMap != NULL) {
            FreePool(fdtMap);
        }
        if (mappedFdtCap > 0) {
            fdtMappedRange.start = (mm_u64)(UINTN)mHandoff->fdt;
            fdtMappedRange.end = fdtMappedRange.start + (mm_u64)mappedFdtCap;
        }
    }
    struct muyu_mem_config memCfg;
    ZeroMem(&memCfg, sizeof(memCfg));
    memCfg.dynamic_enabled = MUYU_DYNAMIC_MEMORY_ENABLED;
    memCfg.fallback_policy = MUYU_DYNAMIC_MEMORY_ALLOW_STATIC_FALLBACK
        ? MUYU_MEM_FALLBACK_PRE_INJECTED
        : MUYU_MEM_FALLBACK_NONE;
    memCfg.has_fdt = haveFdt ? 1 : 0;
    memCfg.fdt = haveFdt ? mHandoff->fdt : NULL;
    memCfg.fdt_cap = (haveFdt && mappedFdtCap > 0) ? (mm_size)mappedFdtCap : MM_MAX_FDT_SIZE;
    if (haveFdt) {
        memCfg.mapped_ranges = &fdtMappedRange;
        memCfg.mapped_range_count = 1U;
    }
    memCfg.board_reserved = kMuyuBoardReserved;
    memCfg.board_reserved_count = MUYU_BOARD_RESERVED_COUNT;
    memCfg.ramoops_start = MUYU_RAMOOPS_BASE;
    memCfg.ramoops_end = MUYU_RAMOOPS_BASE + MUYU_RAMOOPS_SIZE;
    memCfg.ram_region_base = ram.Address;
    memCfg.ram_region_size = ram.Length;
    memCfg.adt_window_size = adtWindowSize;
    memCfg.static_outside = mStaticOutside;
    memCfg.static_outside_count = (mm_u32)ARRAY_SIZE(OutsideInput);
    memCfg.static_eligible = mStaticEligible;
    memCfg.static_eligible_count = (mm_u32)ARRAY_SIZE(OutsideEligible);
    memCfg.static_main_base = MAIN_BASE;
    memCfg.static_main_span = MAIN_SPAN;
    memCfg.static_main_usable = MAIN_USABLE;

    if (!muyu_mem_select(&memCfg, &mDynamicFdPlan, &mMemorySelection)) {
        checkpoint_mem_diag(box, &mMemorySelection.diag);
        status = EFI_COMPROMISED_DATA;
        goto FailBeforeExit;
    }
    checkpoint_mem_diag(box, &mMemorySelection.diag);

    BOOLEAN use_dynamic = mMemorySelection.use_dynamic != 0U;
    UINT64 main_base = mMemorySelection.main_base;
    UINT64 main_span = mMemorySelection.main_span;
    UINT64 main_usable = mMemorySelection.main_usable;

    STATIC_ASSERT(SIZE_32MB == DARWINBOOT_BLOCK_SIZE, "SIZE_32MB must match WindowSize.h");
    UINT64 slide_in_block = kernel.Base & (SIZE_32MB - 1);
    UINT64 address = ram.Address + slide_in_block;
    UINT64 kernel_span = kernel.End - kernel.Base;
    UINT64 args_pa = ALIGN_VALUE(address + kernel_span, SIZE_16KB);
    UINT8 *tree = (UINT8 *)(UINTN)(args_pa + EFI_PAGE_SIZE);
    UINTN tree_bytes = input->tree_bytes;
    UINTN tree_cap = tree_bytes + DARWIN_ADT_EXTRA_BYTES + MUYU_CORE_ADT_EXTRA_BYTES;
    UINT64 seed_pa = ALIGN_VALUE((UINTN)tree + tree_cap, EFI_PAGE_SIZE);
    UINT64 trust_pa = ALIGN_VALUE(seed_pa + input->seed_bytes, EFI_PAGE_SIZE);
    UINT64 top = ALIGN_VALUE(trust_pa + input->trust_bytes, SIZE_16KB);
    if (ram.Address != main_base || (ram.Address & (SIZE_32MB - 1)) != 0 ||
        ram.Address + ram.Length < ram.Address ||
        address < ram.Address || address + kernel_span < address ||
        args_pa < address + kernel_span || (UINTN)tree < args_pa || tree_cap < tree_bytes ||
        (UINTN)tree + tree_cap < (UINTN)tree || seed_pa < (UINTN)tree + tree_cap ||
        seed_pa + input->seed_bytes < seed_pa || trust_pa < seed_pa + input->seed_bytes ||
        trust_pa + input->trust_bytes < trust_pa || top < trust_pa + input->trust_bytes ||
        top < address || top + main_span / 64 < top ||
        top + main_span / 64 > ram.Address + ram.Length) {
        checkpoint(box, "KC window full\n");
        status = EFI_OUT_OF_RESOURCES;
        goto FailBeforeExit;
    }

    // Sort segment indices by virtual address so we zero only inter-segment gaps,
    // segment tail BSS, and the post-kernel metadata region (never the loaded payload).
    UINTN segOrder[MAX_SEGMENTS];
    for (UINTN i = 0; i < kernel.Count; ++i) segOrder[i] = i;
    for (UINTN i = 1; i < kernel.Count; ++i) {
        UINTN keyIdx = segOrder[i];
        UINT64 keyAddr = kernel.Segments[keyIdx].Address;
        UINTN j = i;
        while (j > 0 && kernel.Segments[segOrder[j - 1]].Address > keyAddr) {
            segOrder[j] = segOrder[j - 1];
            --j;
        }
        segOrder[j] = keyIdx;
    }
    UINT64 zeroCursor = address;
    for (UINTN i = 0; i < kernel.Count; ++i) {
        SEGMENT *seg = &kernel.Segments[segOrder[i]];
        UINT64 segStart = address + (seg->Address - kernel.Base);
        UINT64 segFileEnd = segStart + seg->FileSize;
        UINT64 segEnd = segStart + seg->Size;
        if (segStart > zeroCursor) {
            ZeroMem((VOID *)(UINTN)zeroCursor, (UINTN)(segStart - zeroCursor));
        }
        if (seg->FileSize > 0) {
            CopyMem((VOID *)(UINTN)segStart, input->data + seg->FileOffset, (UINTN)seg->FileSize);
        }
        if (segEnd > segFileEnd) {
            ZeroMem((VOID *)(UINTN)segFileEnd, (UINTN)(segEnd - segFileEnd));
        }
        zeroCursor = segEnd;
    }
    if (top > zeroCursor) {
        ZeroMem((VOID *)(UINTN)zeroCursor, (UINTN)(top - zeroCursor));
    }
    checkpoint(box, "DarwinBoot KC loaded\n");

    ZeroMem(&mMuyuKcView, sizeof(mMuyuKcView));
    mMuyuKcView.mem = (mc_u8 *)(UINTN)address;
    mMuyuKcView.mem_size = (mc_size)kernel_span;
    mMuyuKcView.base_va = kernel.Base;
    mMuyuKcView.segment_count = (kernel.Count <= MUYU_CORE_MAX_KC_SEGMENTS)
        ? (mc_u32)kernel.Count
        : MUYU_CORE_MAX_KC_SEGMENTS;
    for (UINT32 i = 0; i < mMuyuKcView.segment_count; ++i) {
        mMuyuKcView.segments[i].address = kernel.Segments[i].Address;
        mMuyuKcView.segments[i].size = kernel.Segments[i].Size;
        mMuyuKcView.segments[i].file_offset = kernel.Segments[i].FileOffset;
        mMuyuKcView.segments[i].file_size = kernel.Segments[i].FileSize;
        mMuyuKcView.segments[i].protection = kernel.Segments[i].Protection;
    }
    if (mMuyuCoreCfg.loaded_from_plist &&
        (mMuyuCoreCfg.block_count > 0 || mMuyuCoreCfg.patch_count > 0)) {
        muyu_core_apply_kernel_ops(&mMuyuKcView, &mMuyuCoreCfg, &mMuyuCoreRes);
        checkpoint_muyucore_diags(box, &mMuyuCoreRes);
    }

    const UINT8 *adt = input->data + input->kernel_bytes;
    CopyMem(tree, adt, input->tree_bytes);
    UINTN seed = MAX_UINTN, trust = MAX_UINTN, addon = MAX_UINTN, policy = MAX_UINTN;
    UINT64 owned = 0;
    BOOLEAN packed = FALSE;
    if (!parse_adt_for_mode(tree, tree_bytes, use_dynamic, &seed, &trust, &addon,
                            &policy, &owned, &packed)) {
        checkpoint(box, "ADT parse failed\n");
        status = EFI_COMPROMISED_DATA;
        goto FailBeforeExit;
    }
    DEVICE_IDENTITY effectiveId = identity;
    BOOLEAN hasEcid = identity.Present;
    BOOLEAN hasMac = identity.Present;
    BOOLEAN hasSerial = identity.Present;
    BOOLEAN hasMlb = identity.Present;
    if (mMuyuCoreCfg.loaded_from_plist && mMuyuCoreCfg.platform.present) {
        if (!identity.Present) ZeroMem(&effectiveId, sizeof(effectiveId));
        if (mMuyuCoreCfg.platform.has_ecid) {
            CopyMem(effectiveId.Ecid, mMuyuCoreCfg.platform.ecid, sizeof(effectiveId.Ecid));
            hasEcid = TRUE;
        }
        if (mMuyuCoreCfg.platform.has_rom) {
            CopyMem(effectiveId.WifiMac, mMuyuCoreCfg.platform.rom, sizeof(effectiveId.WifiMac));
            hasMac = TRUE;
        }
        if (mMuyuCoreCfg.platform.has_serial) {
            CopyMem(effectiveId.Serial, mMuyuCoreCfg.platform.serial, DARWIN_SERIAL_LEN + 1U);
            hasSerial = TRUE;
        }
        if (mMuyuCoreCfg.platform.has_mlb) {
            CopyMem(effectiveId.Mlb, mMuyuCoreCfg.platform.mlb, DARWIN_MLB_LEN + 1U);
            hasMlb = TRUE;
        }
        effectiveId.Present = (hasEcid || hasMac || hasSerial || hasMlb);
        mMuyuCoreRes.identity_source = MC_IDENTITY_CONFIG_PLIST;
    } else if (identity.Present) {
        mMuyuCoreRes.identity_source = MC_IDENTITY_IDENTITY_BIN;
    } else {
        mMuyuCoreRes.identity_source = MC_IDENTITY_NONE;
    }

    if (effectiveId.Present) {
        if (hasEcid) {
            set_chosen(box, tree, "unique-chip-id", effectiveId.Ecid, sizeof(effectiveId.Ecid));
        }
        if (hasMac) {
            set_chosen(box, tree, "mac-address-wifi0", effectiveId.WifiMac, sizeof(effectiveId.WifiMac));
        }
        if (hasMlb || hasMac) {
            UINTN npos = 0, nlen = 0;
            UINT8 *nvram = chosen_property(tree, &npos, 0, "nvram-proxy-data", &nlen);
            BOOLEAN nv_ok = nvram != NULL;
            if (nv_ok && hasMlb) {
                nv_ok = darwin_nvram_set_var(nvram, nlen, "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:MLB",
                                             (const UINT8 *)effectiveId.Mlb, DARWIN_MLB_LEN) && nv_ok;
            }
            if (nv_ok && hasMac) {
                nv_ok = darwin_nvram_set_var(nvram, nlen, "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:ROM",
                                             effectiveId.WifiMac, DARWIN_ROM_LEN) && nv_ok;
            }
            checkpoint(box, nv_ok ? "DarwinBoot NVRAM MLB/ROM applied\n" : "DarwinBoot NVRAM MLB/ROM skipped\n");
        }
        if (hasSerial &&
            darwin_adt_set_root_property(tree, &tree_bytes, tree_cap, "serial-number",
                                         (const UINT8 *)effectiveId.Serial, DARWIN_SERIAL_LEN + 1U))
            checkpoint(box, "DarwinBoot serial-number applied\n");
        if (hasMlb &&
            darwin_adt_set_root_property(tree, &tree_bytes, tree_cap, "mlb-serial-number",
                                         (const UINT8 *)effectiveId.Mlb, DARWIN_MLB_LEN + 1U))
            checkpoint(box, "DarwinBoot mlb-serial-number applied\n");
        if (tree_bytes != input->tree_bytes) {
            if (!parse_adt_for_mode(tree, tree_bytes, use_dynamic, &seed, &trust, &addon,
                                    &policy, &owned, &packed)) {
                checkpoint(box, "ADT identity update failed\n");
                status = EFI_COMPROMISED_DATA;
                goto FailBeforeExit;
            }
        }
    }

    if (mMuyuCoreCfg.loaded_from_plist &&
        (mMuyuCoreCfg.nvram_del_count > 0 || mMuyuCoreCfg.nvram_add_count > 0)) {
        UINTN npos = 0, nlen = 0;
        UINT8 *nvram = chosen_property(tree, &npos, 0, "nvram-proxy-data", &nlen);
        if (nvram) {
            for (UINT32 i = 0; i < mMuyuCoreCfg.nvram_del_count; ++i) {
                if (muyu_core_is_boot_args_del_entry(mMuyuCoreCfg.nvram_del[i].name)) {
                    continue;
                }
                if (darwin_nvram_delete_var(nvram, nlen, mMuyuCoreCfg.nvram_del[i].name)) {
                    mMuyuCoreRes.nvram_deleted++;
                }
            }
            for (UINT32 i = 0; i < mMuyuCoreCfg.nvram_add_count; ++i) {
                const struct muyu_core_nvram_var *v = &mMuyuCoreCfg.nvram_add[i];
                if (darwin_nvram_set_var(nvram, nlen, v->name, v->data, v->len)) {
                    mMuyuCoreRes.nvram_added++;
                }
            }
        } else {
            checkpoint(box, "DarwinBoot nvram-proxy-data missing; NVRAM ops skipped\n");
        }
    }
    UINT8 *outside = NULL;
    if (use_dynamic) {
        mm_size outside_off = MUYU_SIZE_NONE;
        enum muyu_mem_decision patch_err = MUYU_MEM_DECISION_DYNAMIC_OK;
        if (!muyu_mem_patch_adt_chosen(tree, &tree_bytes, tree_cap, &mMemorySelection.layout,
                                       &outside_off, &patch_err)) {
            checkpoint(box, "DarwinBoot dynamic ADT patch failed: ");
            checkpoint(box, muyu_mem_decision_string(patch_err));
            checkpoint(box, "\n");
            status = (patch_err == MUYU_MEM_DECISION_FAIL_ADT_SPACE)
                ? EFI_OUT_OF_RESOURCES
                : EFI_COMPROMISED_DATA;
            goto FailBeforeExit;
        }
        if (!parse_adt_for_mode(tree, tree_bytes, TRUE, &seed, &trust, &addon,
                                &policy, &owned, &packed) || owned != main_span) {
            checkpoint(box, "ADT dynamic memory update failed\n");
            status = EFI_COMPROMISED_DATA;
            goto FailBeforeExit;
        }
        outside = tree + outside_off;
        checkpoint(box, "DarwinBoot dynamic FDT memory applied\n");
    } else {
        outside = match_chosen(tree, "darwinboot-memory-outside", OutsideInput, sizeof(OutsideInput),
                               128 * sizeof(struct memory_run));
        if (owned != MAIN_SPAN || !outside ||
            !match_chosen(tree, "darwinboot-dram-banks", DdrBanks, sizeof(DdrBanks), sizeof(DdrBanks)) ||
            !match_chosen(tree, "darwinboot-memory-excluded", MainHoles, sizeof(MainHoles), sizeof(MainHoles))) {
            checkpoint(box, "FD and ADT memory maps differ\n");
            status = EFI_COMPROMISED_DATA;
            goto FailBeforeExit;
        }
    }

    refresh_seed(box, tree);
    {
        UINT32 installed = ErhaiGetInstalledOs();
        UINTN ipos = 0, ibytes = 0;
        UINT8 *slot = chosen_child_property(tree, &ipos, 0, FALSE, "erhai-boot", "installed-os", &ibytes);
        if (slot && ibytes == sizeof(installed)) {
            WriteUnaligned32((UINT32 *)slot, installed);
            checkpoint(box, "DarwinBoot installed-os applied\n");
        } else if (slot) {
            checkpoint(box, "DarwinBoot installed-os kept: length differs\n");
        }
    }
    const UINT8 *seed_data = adt + input->tree_bytes;
    if (input->seed_bytes) {
        if (!packed || seed == MAX_UINTN) {
            checkpoint(box, "ADT missing PackedRAMDisk\n");
            status = EFI_COMPROMISED_DATA;
            goto FailBeforeExit;
        }
        CopyMem((VOID *)(UINTN)seed_pa, seed_data, input->seed_bytes);
        set_range(tree, seed, seed_pa, input->seed_bytes);
    }
    if (input->trust_bytes) {
        if (trust == MAX_UINTN) {
            checkpoint(box, "ADT missing TrustCache\n");
            status = EFI_COMPROMISED_DATA;
            goto FailBeforeExit;
        }
        CopyMem((VOID *)(UINTN)trust_pa, seed_data + input->seed_bytes, input->trust_bytes);
        set_range(tree, trust, trust_pa, input->trust_bytes);
    }

    DARWIN_BOOT_ARGS *args = (VOID *)(UINTN)args_pa;
    args->Revision = 2;
    args->Version = 2;
    args->PhysicalBase = ram.Address;
    args->VirtualBase = kernel.Base - slide_in_block;
    args->MemorySize = main_span;
    args->MemorySizeActual = main_usable;
    args->TopOfKernelData = top;
    args->DeviceTree = args->VirtualBase + (UINTN)tree - ram.Address;
    CopyMem(args->CommandLine, input->command_line, sizeof(args->CommandLine));
    BOOLEAN bootArgsOk = TRUE;
    if (mMuyuCoreCfg.loaded_from_plist) {
        const struct muyu_core_profile *prof =
            muyu_core_find_profile(&mMuyuCoreCfg, mMuyuCoreCfg.profile_name);
        if (prof) {
            UINTN plen = AsciiStrLen(prof->name);
            if (plen >= sizeof(mMuyuCoreRes.active_profile)) plen = sizeof(mMuyuCoreRes.active_profile) - 1U;
            CopyMem(mMuyuCoreRes.active_profile, prof->name, plen);
            mMuyuCoreRes.active_profile[plen] = '\0';
            mMuyuCoreRes.profile_found = 1;
        }
        // Build combined baseline from CommandLine head + existing /chosen/piano-boot-args tail.
        ZeroMem(mMuyuBootArgsA, sizeof(mMuyuBootArgsA));
        ZeroMem(mMuyuBootArgsB, sizeof(mMuyuBootArgsB));
        UINTN headLen = AsciiStrnLenS(input->command_line, sizeof(input->command_line));
        if (headLen >= sizeof(mMuyuBootArgsA)) headLen = sizeof(mMuyuBootArgsA) - 1U;
        CopyMem(mMuyuBootArgsA, input->command_line, headLen);
        mMuyuBootArgsA[headLen] = '\0';
        {
            UINTN tpos = 0, tlen = 0;
            UINT8 *tailProp = chosen_property(tree, &tpos, 0, "piano-boot-args", &tlen);
            if (tailProp && tlen > 0) {
                UINTN copyLen = tlen;
                while (copyLen > 0 && tailProp[copyLen - 1] == 0) copyLen--;
                if (copyLen > 0) {
                    UINTN sep = (headLen > 0) ? 1U : 0U;
                    if (headLen + sep < sizeof(mMuyuBootArgsA) &&
                        copyLen < sizeof(mMuyuBootArgsA) - headLen - sep) {
                        if (sep) mMuyuBootArgsA[headLen++] = ' ';
                        CopyMem(mMuyuBootArgsA + headLen, tailProp, copyLen);
                        mMuyuBootArgsA[headLen + copyLen] = '\0';
                    } else {
                        checkpoint(box, "DarwinBoot piano-boot-args truncated (exceeds buffer)\n");
                    }
                }
            }
        }

        // Merge order:
        //   1. NVRAM.Delete.<APPLE_COMMON|APPLE_SYSTEM> "boot-args:<key>"
        //   2. NVRAM.Add.boot-args (supports inline "!key" deletion)
        //   3. active profile BootArgs (supports inline "!key" deletion)
        //   4. Request->BootArgs (supports inline "!key" deletion)
        mc_u32 ov = 0, add = 0, del = 0;
        const CHAR8 *cur = mMuyuBootArgsA;
        BOOLEAN hasBaDel = FALSE;
        for (UINT32 i = 0; i < mMuyuCoreCfg.nvram_del_count; ++i) {
            if (muyu_core_is_boot_args_del_entry(mMuyuCoreCfg.nvram_del[i].name)) {
                hasBaDel = TRUE;
                break;
            }
        }
        if (hasBaDel) {
            if (muyu_core_apply_boot_args_deletes(cur, &mMuyuCoreCfg, mMuyuBootArgsB,
                                                  sizeof(mMuyuBootArgsB), &del)) {
                mMuyuCoreRes.ba_deleted += del;
                cur = mMuyuBootArgsB;
            }
        }
        if (mMuyuCoreCfg.has_boot_args) {
            CHAR8 *dst = (cur == mMuyuBootArgsA) ? mMuyuBootArgsB : mMuyuBootArgsA;
            if (muyu_core_merge_boot_args_ex(cur, mMuyuCoreCfg.boot_args, dst,
                                             MUYU_CORE_MAX_BOOT_ARGS, &ov, &add, &del)) {
                mMuyuCoreRes.ba_overridden += ov;
                mMuyuCoreRes.ba_added += add;
                mMuyuCoreRes.ba_deleted += del;
                cur = dst;
            }
        }
        if (prof && prof->boot_args[0]) {
            CHAR8 *dst = (cur == mMuyuBootArgsA) ? mMuyuBootArgsB : mMuyuBootArgsA;
            if (muyu_core_merge_boot_args_ex(cur, prof->boot_args, dst,
                                             MUYU_CORE_MAX_BOOT_ARGS, &ov, &add, &del)) {
                mMuyuCoreRes.ba_overridden += ov;
                mMuyuCoreRes.ba_added += add;
                mMuyuCoreRes.ba_deleted += del;
                cur = dst;
            }
        }
        if (Request->BootArgs && Request->BootArgs[0]) {
            copy_wide_to_ascii(mMuyuReqBootArgs, sizeof(mMuyuReqBootArgs), Request->BootArgs);
            CHAR8 *dst = (cur == mMuyuBootArgsA) ? mMuyuBootArgsB : mMuyuBootArgsA;
            if (muyu_core_merge_boot_args_ex(cur, mMuyuReqBootArgs, dst,
                                             MUYU_CORE_MAX_BOOT_ARGS, &ov, &add, &del)) {
                mMuyuCoreRes.ba_overridden += ov;
                mMuyuCoreRes.ba_added += add;
                mMuyuCoreRes.ba_deleted += del;
                cur = dst;
            }
        }

        ZeroMem(args->CommandLine, sizeof(args->CommandLine));
        ZeroMem(mMuyuTailBuf, sizeof(mMuyuTailBuf));
        if (muyu_core_split_boot_args(cur, args->CommandLine, MUYU_CORE_HEAD_CAP,
                                      mMuyuTailBuf, sizeof(mMuyuTailBuf))) {
            UINTN tailBytes = AsciiStrLen(mMuyuTailBuf);
            UINTN epos = 0, elen = 0;
            BOOLEAN hadTail = chosen_property(tree, &epos, 0, "piano-boot-args", &elen) != NULL;
            BOOLEAN tailOk = TRUE;
            if (tailBytes > 0) {
                tailOk = muyu_adt_set_chosen_property(
                    tree, &tree_bytes, tree_cap, "piano-boot-args",
                    (const mm_u8 *)mMuyuTailBuf, tailBytes + 1U) != 0;
            } else if (hadTail) {
                static const mm_u8 kEmptyTail[1] = { 0 };
                tailOk = muyu_adt_set_chosen_property(
                    tree, &tree_bytes, tree_cap, "piano-boot-args",
                    kEmptyTail, sizeof(kEmptyTail)) != 0;
            }
            if (!tailOk) {
                checkpoint(box, "DarwinBoot piano-boot-args update failed; keeping bundle args\n");
                CopyMem(args->CommandLine, input->command_line, sizeof(args->CommandLine));
                append_boot_args(box, args->CommandLine, sizeof(args->CommandLine), Request->BootArgs);
                bootArgsOk = FALSE;
            }
        } else {
            checkpoint(box, "DarwinBoot boot-args split overflow; keeping bundle args\n");
            CopyMem(args->CommandLine, input->command_line, sizeof(args->CommandLine));
            append_boot_args(box, args->CommandLine, sizeof(args->CommandLine), Request->BootArgs);
            bootArgsOk = FALSE;
        }
    } else {
        append_boot_args(box, args->CommandLine, sizeof(args->CommandLine), Request->BootArgs);
    }

    // Inject DeviceProperties.Add entries (and Misc.Debug.DevProxy when enabled).
    if (bootArgsOk && mMuyuCoreCfg.loaded_from_plist && mMuyuCoreCfg.devprop_count > 0) {
        UINT32 diagStart = mMuyuCoreRes.diag_count;
        (VOID)muyu_core_apply_device_properties(tree, &tree_bytes, tree_cap, &mMuyuCoreCfg, &mMuyuCoreRes);
        checkpoint_muyucore_diags_from(box, &mMuyuCoreRes, diagStart);
    }
    if (mMuyuCoreCfg.loaded_from_plist && mMuyuCoreCfg.dev_proxy) {
        static const mm_u8 kDevProxyOn[4] = { 1, 0, 0, 0 };
        (VOID)muyu_adt_set_chosen_property(
            tree, &tree_bytes, tree_cap, "Misc.Debug.DevProxy",
            kDevProxyOn, sizeof(kDevProxyOn));
    }

    // Publish /chosen/piano-extra-ram (verified 12 GB muyu 2 MiB outside-window pools),
    // excluding kMuyuBoardReserved and probed FDT reservations; skip non-12 GB SKUs.
    {
        mm_u32 xramCount = 0;
        const BOOLEAN is12G = use_dynamic && mMemorySelection.layout.dram_size == MM_MUYU_12G_DRAM_SIZE;
        if (!is12G) {
            checkpoint(box, "DarwinBoot piano-extra-ram emit skipped (non-12G DRAM)\n");
        } else if (muyu_mem_emit_extra_ram_checked(
                       tree, &tree_bytes, tree_cap,
                       main_base, main_span,
                       kMuyuBoardReserved, MUYU_BOARD_RESERVED_COUNT,
                       use_dynamic ? mMemorySelection.layout.reserved : NULL,
                       use_dynamic ? mMemorySelection.layout.reserved_count : 0U,
                       &xramCount)) {
            checkpoint(box, "DarwinBoot piano-extra-ram emitted\n");
        } else {
            checkpoint(box, "DarwinBoot piano-extra-ram emit skipped\n");
        }
    }

    // Publish /chosen/muyucore-applied and emit concise DBGC summary.
    {
        mc_size appLen = muyu_core_format_applied(
            &mMuyuCoreCfg, &mMuyuCoreRes, mMuyuAppliedBuf, sizeof(mMuyuAppliedBuf));
        if (appLen > 0) {
            (VOID)muyu_adt_set_chosen_property(
                tree, &tree_bytes, tree_cap, "muyucore-applied",
                (const mm_u8 *)mMuyuAppliedBuf, appLen + 1U);
            checkpoint(box, "DarwinBoot muyucore ");
            checkpoint(box, mMuyuAppliedBuf);
            checkpoint(box, "\n");
        }
        // Re-scan ADT offsets after piano-boot-args / muyucore-applied updates.
        if (!parse_adt_for_mode(tree, tree_bytes, use_dynamic, &seed, &trust, &addon,
                                &policy, &owned, &packed)) {
            checkpoint(box, "ADT muyucore update failed\n");
            status = EFI_COMPROMISED_DATA;
            goto FailBeforeExit;
        }
        UINTN opos = 0, olen = 0;
        UINT8 *newOutside = chosen_property(tree, &opos, 0, "darwinboot-memory-outside", &olen);
        if (!newOutside || olen != 128 * sizeof(struct memory_run)) {
            checkpoint(box, "ADT darwinboot-memory-outside missing or wrong size\n");
            status = EFI_COMPROMISED_DATA;
            goto FailBeforeExit;
        }
        outside = newOutside;
    }
    args->DeviceTreeLength = (UINT32)tree_bytes;
    args->Video[0] = display.Address;
    args->Video[1] = 1;
    args->Video[3] = FixedPcdGet32(PcdFrameBufferWidth);
    args->Video[4] = FixedPcdGet32(PcdFrameBufferHeight);
    args->Video[5] = FixedPcdGet32(PcdFrameBufferColorDepth);
    args->Video[2] = args->Video[3] * args->Video[5] / 8;

    // Opt-in safe memory reclaim (both default 0): outside-splash-tail=1 and outside-unused-pil=1.
    // Strictly excludes active framebuffer guard, cvp_region@9919c000 (Stage 0 mailbox page 0),
    // active VPU/ADSP/Wi-Fi PILs, and non-splash board-reserved windows.
    mReclaimCount = 0;
    {
        CHAR8 *fullArgs = mMuyuBootArgsA;
        ZeroMem(mMuyuBootArgsA, sizeof(mMuyuBootArgsA));
        UINTN headLen = AsciiStrnLenS(args->CommandLine, sizeof(args->CommandLine));
        if (headLen >= sizeof(mMuyuBootArgsA)) headLen = sizeof(mMuyuBootArgsA) - 1U;
        CopyMem(mMuyuBootArgsA, args->CommandLine, headLen);
        mMuyuBootArgsA[headLen] = '\0';
        UINTN tpos = 0, tlen = 0;
        UINT8 *tailProp = chosen_property(tree, &tpos, 0, "piano-boot-args", &tlen);
        if (tailProp && tlen > 0) {
            UINTN copyLen = tlen;
            while (copyLen > 0 && tailProp[copyLen - 1] == 0) copyLen--;
            UINTN sep = (headLen > 0 && copyLen > 0) ? 1U : 0U;
            if (copyLen > 0 && headLen + sep < sizeof(mMuyuBootArgsA) &&
                copyLen < sizeof(mMuyuBootArgsA) - headLen - sep) {
                if (sep) mMuyuBootArgsA[headLen++] = ' ';
                CopyMem(mMuyuBootArgsA + headLen, tailProp, copyLen);
                mMuyuBootArgsA[headLen + copyLen] = '\0';
            }
        }
        int wantSplashTail = muyu_mem_boot_arg_enabled(fullArgs, "outside-splash-tail");
        int wantUnusedPil = muyu_mem_boot_arg_enabled(fullArgs, "outside-unused-pil");
        if (wantSplashTail || wantUnusedPil) {
            UINT64 videoBytes = (args->Video[2] != 0 && args->Video[4] != 0 &&
                                 args->Video[2] <= MAX_UINT64 / args->Video[4])
                ? (UINT64)args->Video[2] * (UINT64)args->Video[4]
                : 0ULL;
            struct muyu_reclaim_config rcfg;
            struct muyu_reclaim_stats rstats;
            ZeroMem(&rcfg, sizeof(rcfg));
            rcfg.enable_splash_tail = wantSplashTail;
            rcfg.enable_unused_pil = wantUnusedPil;
            rcfg.splash_base = display.Address;
            rcfg.splash_end = (display.Length > 0 && display.Address <= MAX_UINT64 - display.Length)
                ? display.Address + display.Length
                : 0ULL;
            rcfg.video_base = args->Video[0];
            rcfg.video_bytes = videoBytes;
            rcfg.guard_align = MUYU_SPLASH_GUARD_ALIGN;
            rcfg.main_base = main_base;
            rcfg.main_span = main_span;
            rcfg.board_reserved = kMuyuBoardReserved;
            rcfg.board_reserved_count = MUYU_BOARD_RESERVED_COUNT;
            if (muyu_mem_compute_reclaim_ranges(&rcfg, mReclaimRanges, MUYU_MAX_RECLAIM_RANGES,
                                                &mReclaimCount, &rstats) &&
                mReclaimCount > 0U) {
                if (!muyu_mem_append_reclaim_eligible(mMemorySelection.eligible, MM_MAX_OUTSIDE,
                                                      &mMemorySelection.eligible_count,
                                                      mReclaimRanges, mReclaimCount)) {
                    mReclaimCount = 0;
                    checkpoint(box, "DarwinBoot reclaim skipped (eligible full)\n");
                } else {
                    checkpoint(box, "DarwinBoot reclaim splash-tail=");
                    checkpoint_u32(box, rstats.splash_tail_ranges);
                    checkpoint(box, " unused-pil=");
                    checkpoint_u32(box, rstats.unused_pil_ranges);
                    checkpoint(box, "\n");
                }
            } else {
                mReclaimCount = 0;
                checkpoint(box, "DarwinBoot reclaim skipped (none or rejected)\n");
            }
        }
    }
    checkpoint(box, "DarwinBoot ADT ready\n");

    if (allocated != NULL) {
        FreePages((VOID *)allocated, allocatedPages);
        allocated = NULL;
    }

    if (haveGuard) {
        if (embedded || usingTrial) {
            (VOID)boot_guard_clear_launcher(&guardIo);
        } else {
            (VOID)boot_darwin_record_attempt(&guardIo, usedPrev ? 1 : 0);
        }
    }

    // XNU takes the watchdog over; the copies above took time since the last feed.
    checkpoint(box, EFI_ERROR(DarwinPingWatchdog()) ? "DarwinBoot final ping failed\n" : "DarwinBoot final ping\n");

    EFI_MEMORY_DESCRIPTOR *map = NULL;
    UINTN capacity = 0, size, key, stride;
    checkpoint(box, "DarwinBoot before ExitBootServices\n");
    panel_reset_checkpoint(mHandoff);
    do {
        status = GetMap(&map, &capacity, &size, &key, &stride);
        if (EFI_ERROR(status)) post_exit_failure(box, "memory map failed\n");
        status = gBS->ExitBootServices(mLoaderImage, key);
    } while (status == EFI_INVALID_PARAMETER);
    if (EFI_ERROR(status)) post_exit_failure(box, "ExitBootServices failed\n");
    if (!finalize_outside_ex(outside, mMemorySelection.eligible, mMemorySelection.eligible_count,
                             mReclaimRanges, mReclaimCount, map, size, stride))
        post_exit_failure(box, "outside memory map full or invalid\n");
    checkpoint(box, "DarwinBoot XNU entry\n");
    DarwinEnter(args_pa, address + kernel.Entry - kernel.Base, address, top - address,
                args->Video[0], args->Video[2] * args->Video[4]);
    system_reset();

FailBeforeExit:
    if (allocated != NULL) {
        FreePages((VOID *)allocated, allocatedPages);
        allocated = NULL;
    }
    if (!embedded && usingTrial) {
        if (haveTrial) (VOID)trial_boot_abort(&trialIo);
        usingTrial = FALSE;
        usedPrev = FALSE;
        if (haveGuard) {
            struct boot_guard guard;
            boot_guard_read(&guardIo, &guard);
            usedPrev = boot_darwin_select_bundle(guard.boot_bin) == BOOT_DARWIN_USE_PREV;
        }
        checkpoint(box, usedPrev
            ? "DarwinBoot trial bundle failed; BOOT.BIN failed twice, falling back to BOOT.PREV.BIN\n"
            : "DarwinBoot trial bundle failed; falling back to BOOT.BIN\n");
        goto TryBundle;
    }
    if (!embedded && !usedPrev) {
        checkpoint(box, "DarwinBoot primary bundle failed; trying BOOT.PREV.BIN\n");
        usedPrev = TRUE;
        goto TryBundle;
    }
    return status;
}

STATIC UNIXNU_LOADER_PROTOCOL mLoaderProtocol = {
    UNIXNU_LOADER_REVISION_1,
    DarwinLoaderBoot
};

EFI_STATUS EFIAPI DarwinLoaderConstructor(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
    (VOID)st;
    // Without the SEC handoff there is no console and no memory layout to boot with: offer no loader, so the menu
    // reports the macOS entry as unbootable instead of failing here.
    VOID *hob = GetFirstGuidHob(&gSiliciumEntryArgHobGuid);
    if (!hob || GET_GUID_HOB_DATA_SIZE(hob) < sizeof(UINT64)) {
        return EFI_SUCCESS;
    }
    struct handoff *cand = (VOID *)(UINTN)*(UINT64 *)GET_GUID_HOB_DATA(hob);
    if (!HANDOFF_HAS(cand, panel_gpio)) {
        return EFI_SUCCESS;
    }
    mLoaderImage = image;
    mHandoff     = cand;
    if (EFI_ERROR(gBS->InstallMultipleProtocolInterfaces(&mLoaderHandle, &gUniXNULoaderProtocolGuid, &mLoaderProtocol,
                                                         NULL))) {
        mLoaderHandle = NULL;
    }
    return EFI_SUCCESS;
}

EFI_STATUS EFIAPI DarwinLoaderDestructor(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
    (VOID)image;
    (VOID)st;
    if (mLoaderHandle != NULL) {
        gBS->UninstallMultipleProtocolInterfaces(mLoaderHandle, &gUniXNULoaderProtocolGuid, &mLoaderProtocol, NULL);
        mLoaderHandle = NULL;
    }
    return EFI_SUCCESS;
}
