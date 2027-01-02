/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Shared Fastboot reboot-reason and bounded terminal state helpers for
 * UniXNULaunchDxe and UniXNULib (ErhaiBootBridge.c).
 *
 * Requires Checkpoint.h, ErhaiBootBoard.h, BootHandoff.h, ErhaiSdam.h,
 * ErhaiGuardStore.h and UefiRuntimeServicesTableLib.h to be included beforehand.
 */
#ifndef ERHAI_BOOT_TERMINAL_H
#define ERHAI_BOOT_TERMINAL_H

static inline VOID
ErhaiTerminalCheckpoint(struct mailbox *Box, CONST CHAR8 *Tag, CONST CHAR8 *Message)
{
    if (Box != NULL && Box->base != 0) {
        checkpoint(Box, Tag);
        checkpoint(Box, " ");
        checkpoint(Box, Message);
        checkpoint(Box, "\n");
    }
}

static inline EFI_STATUS
ErhaiWriteFastbootRebootReason(struct mailbox *Box, CONST CHAR8 *Tag)
{
    // The reboot-reason cell Linux nvmem-reboot-mode writes for `reboot bootloader`.
    if (ERHAI_REBOOT_REASON_PPID == 0) {
        ErhaiTerminalCheckpoint(Box, Tag, "fastboot unavailable: no reboot-reason cell");
        return EFI_UNSUPPORTED;
    }
    UINT16     Apid   = 0;
    UINT8      Old    = 0;
    EFI_STATUS Status = ErhaiSdamFindEe0Apid(ERHAI_REBOOT_REASON_PPID, &Apid);
    if (!EFI_ERROR(Status)) {
        Status = ErhaiSdamRead8(Apid, ERHAI_REBOOT_REASON_OFFSET, &Old);
    }
#ifndef ERHAI_REBOOT_REASON_MASK
#define ERHAI_REBOOT_REASON_MASK 0x07U
#endif
    if (!EFI_ERROR(Status)) {
        UINT8 FieldMask = (UINT8)(ERHAI_REBOOT_REASON_MASK << ERHAI_REBOOT_REASON_SHIFT);
        UINT8 Value     = (UINT8)((ERHAI_REBOOT_MODE_BOOTLOADER & ERHAI_REBOOT_REASON_MASK) << ERHAI_REBOOT_REASON_SHIFT);
        UINT8 Next      = (UINT8)((Old & (UINT8)~FieldMask) | Value);
        Status = ErhaiSdamWriteVerified8(Apid, ERHAI_REBOOT_REASON_OFFSET, Next);
    }
    if (EFI_ERROR(Status)) {
        ErhaiTerminalCheckpoint(Box, Tag, "fastboot failed: reboot-reason write");
        return Status;
    }
    struct boot_guard_io Guard;
    if (!EFI_ERROR(ErhaiGuardInit(&Guard))) {
        (VOID)boot_guard_clear(&Guard);
    }
    ErhaiTerminalCheckpoint(Box, Tag, "fastboot reason written");
    return EFI_SUCCESS;
}

static inline EFI_STATUS
ErhaiEnterFastboot(struct mailbox *Box, CONST CHAR8 *Tag)
{
    EFI_STATUS Status = ErhaiWriteFastbootRebootReason(Box, Tag);
    if (EFI_ERROR(Status)) {
        return Status;
    }
    gRT->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
    return EFI_DEVICE_ERROR;
}

static inline enum boot_vbus_state
ErhaiProbeVbusState(VOID)
{
    /*
     * On SM8750/PMIH0108, Linux exposes no HLOS SPMI USBIN/VBUS status
     * peripheral (arch/arm64/boot/dts/qcom/pmih0108.dtsi only has temp-alarm,
     * gpios, and eusb2-repeater; USB VBUS telemetry lives on ADSP charger_pd
     * via drivers/power/supply/qcom_battmgr.c). Without a documented SPMI
     * observer register, return UNKNOWN so terminal recovery enters Fastboot.
     */
#if defined(ERHAI_VBUS_PPID) && (ERHAI_VBUS_PPID != 0)
    UINT16 Apid = 0;
    UINT8  Val  = 0;
    if (EFI_ERROR(ErhaiSdamFindEe0Apid(ERHAI_VBUS_PPID, &Apid)) ||
        EFI_ERROR(ErhaiSdamRead8(Apid, ERHAI_VBUS_OFFSET, &Val))) {
        return BOOT_VBUS_UNKNOWN;
    }
    return ((Val & ERHAI_VBUS_MASK) != 0U) ? BOOT_VBUS_PRESENT : BOOT_VBUS_ABSENT;
#else
    return BOOT_VBUS_UNKNOWN;
#endif
}

static inline VOID
ErhaiEnterTerminalState(struct mailbox *Box, CONST CHAR8 *Tag)
{
    enum boot_terminal_action Action = boot_terminal_action_for(ErhaiProbeVbusState());
    if (Action == BOOT_TERMINAL_SHUTDOWN) {
        ErhaiTerminalCheckpoint(Box, Tag, "terminal shutdown (no VBUS)");
        gRT->ResetSystem(EfiResetShutdown, EFI_SUCCESS, 0, NULL);
        return;
    }
    (VOID)ErhaiEnterFastboot(Box, Tag);
    ErhaiTerminalCheckpoint(Box, Tag, "terminal fastboot failed; shutting down");
    gRT->ResetSystem(EfiResetShutdown, EFI_SUCCESS, 0, NULL);
}

#endif /* ERHAI_BOOT_TERMINAL_H */
