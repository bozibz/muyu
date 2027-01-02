// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only SPMI observer physical button input driver for the UEFI boot menu.
// Hardware reference: Linux sm8750-erhai.dts, drivers/spmi/spmi-pmic-arb.c (v7),
// drivers/input/misc/pm8941-pwrkey.c and drivers/pinctrl/qcom/pinctrl-spmi-gpio.c.
#include <Uefi.h>
#include <Guid/ConsoleInDevice.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/DevicePath.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/SimpleTextInEx.h>

#include "ButtonsLogic.h"
#include "ErhaiBootBoard.h"

#define SPMI_APID_MAP_OFFSET  0x2000U
#define SPMI_MAX_APIDS        1024U
#define SPMI_OBSV_STRIDE      0x20U
#define SPMI_OBSV_CMD         0x00U
#define SPMI_OBSV_STATUS      0x08U
#define SPMI_OBSV_RDATA0      0x18U
#define SPMI_OP_EXT_READL     1U
#define SPMI_STATUS_DONE      0x01U
#define SPMI_STATUS_ERRORS    0x0EU
#define PMIC_REG_INT_RT_STS   0x10U

// Linux drivers/spmi/spmi-pmic-arb.c pmic_arb_wait_for_done (1000 us ceiling)
// and drivers/input/keyboard/gpio_keys.c 20 ms poll period (200000 100 ns units).
#define SPMI_POLL_LIMIT_US    1000U
#define BUTTON_POLL_100NS     (20ULL * 10000ULL)

#define KEY_QUEUE_CAP         16U
#define KEY_NOTIFY_CAP        8U

#pragma pack(1)
typedef struct {
    VENDOR_DEVICE_PATH       Vendor;
    EFI_DEVICE_PATH_PROTOCOL End;
} BUTTONS_DEVICE_PATH;
#pragma pack()

STATIC BUTTONS_DEVICE_PATH mDevicePath = {
    {
        { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { sizeof(VENDOR_DEVICE_PATH), 0 } },
        { 0x8d4c7a91, 0x2f18, 0x4d3a, { 0x9b, 0x61, 0x7c, 0x50, 0x42, 0xe8, 0x19, 0xa4 } }
    },
    { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof(EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

STATIC CONST struct erhai_btn_board mBoardConfig = {
    ERHAI_INPUT_PON_POWER_BIT,
    ERHAI_INPUT_PON_VOL_UP_BIT,
    ERHAI_INPUT_PON_VOL_DOWN_BIT,
    ERHAI_INPUT_GPIO_VOL_DOWN_BIT,
    ERHAI_INPUT_GPIO_VOL_UP_BIT
};

STATIC EFI_SIMPLE_TEXT_INPUT_PROTOCOL    mInput;
STATIC EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL mInputEx;
STATIC EFI_HANDLE                        mHandle;
STATIC EFI_EVENT                         mPollEvent;
STATIC EFI_EVENT                         mExitBsEvent;
STATIC UINT16                            mPonApid;
STATIC UINT16                            mGpioApid;
STATIC struct erhai_btn_state            mBtnState;
STATIC EFI_INPUT_KEY                     mQueue[KEY_QUEUE_CAP];
STATIC UINTN                             mHead;
STATIC UINTN                             mTail;
STATIC volatile BOOLEAN                  mStopped;
STATIC UINT8                             mSampleFailures;
#define SAMPLE_FAILURE_LIMIT             5U

STATIC struct {
    EFI_KEY_DATA            Key;
    EFI_KEY_NOTIFY_FUNCTION Function;
} mNotifies[KEY_NOTIFY_CAP];

STATIC EFI_STATUS FindEe0Apid(UINT16 Ppid, UINT32 Count, UINT16 *OutApid)
{
    BOOLEAN Found = FALSE;
    BOOLEAN Owned = FALSE;
    for (UINT32 i = 0; i < Count; ++i) {
        UINT32 Map = MmioRead32(ERHAI_SPMI_CORE + SPMI_APID_MAP_OFFSET + 4U * i);
        if (Map == 0 || ((Map >> 8) & 0xFFFU) != Ppid) {
            continue;
        }
        UINT32 Owner = MmioRead32(ERHAI_SPMI_CONFIG + 4U * i) & 0x7U;
        if (!Found || Owner == 0) {
            *OutApid = (UINT16)i;
            Found    = TRUE;
            Owned    = (Owner == 0);
        }
    }
    return (Found && Owned) ? EFI_SUCCESS : EFI_ACCESS_DENIED;
}

STATIC EFI_STATUS SpmiObserverRead8(UINT16 Apid, UINT8 Reg, UINT8 *Value)
{
    if (Apid >= SPMI_MAX_APIDS) {
        return EFI_INVALID_PARAMETER;
    }
    UINTN Channel = ERHAI_SPMI_OBSERVER + (UINTN)SPMI_OBSV_STRIDE * Apid;
    MmioWrite32(Channel + SPMI_OBSV_CMD, (SPMI_OP_EXT_READL << 27) | ((UINT32)Reg << 4));
    // Polling ceiling matches Linux drivers/spmi/spmi-pmic-arb.c pmic_arb_wait_for_done.
    for (UINTN us = 0; us < SPMI_POLL_LIMIT_US; ++us) {
        UINT32 Status = MmioRead32(Channel + SPMI_OBSV_STATUS);
        if ((Status & SPMI_STATUS_DONE) != 0) {
            if ((Status & SPMI_STATUS_ERRORS) != 0) {
                return EFI_DEVICE_ERROR;
            }
            *Value = (UINT8)MmioRead32(Channel + SPMI_OBSV_RDATA0);
            return EFI_SUCCESS;
        }
        gBS->Stall(1);
    }
    return EFI_TIMEOUT;
}

STATIC EFI_STATUS SampleHardwareKeys(UINT8 *OutKeys)
{
    UINT8 Pon  = 0;
    UINT8 Gpio = 0xFFU;
    EFI_STATUS Status = SpmiObserverRead8(mPonApid, PMIC_REG_INT_RT_STS, &Pon);
    if (EFI_ERROR(Status)) {
        return Status;
    }
    if (ERHAI_INPUT_GPIO_VOL_DOWN_BIT != 0 || ERHAI_INPUT_GPIO_VOL_UP_BIT != 0) {
        Status = SpmiObserverRead8(mGpioApid, PMIC_REG_INT_RT_STS, &Gpio);
        if (EFI_ERROR(Status)) {
            return Status;
        }
    }
    *OutKeys = erhai_buttons_decode(Pon, Gpio, &mBoardConfig);
    return EFI_SUCCESS;
}

STATIC VOID PushKey(UINT16 ScanCode, CHAR16 UnicodeChar)
{
    EFI_KEY_NOTIFY_FUNCTION Callbacks[KEY_NOTIFY_CAP];
    UINTN                   CallbackCount = 0;
    BOOLEAN                 Queued        = FALSE;

    EFI_TPL OldTpl = gBS->RaiseTPL(TPL_NOTIFY);
    UINTN Next = (mTail + 1U) % KEY_QUEUE_CAP;
    if (Next != mHead) {
        mQueue[mTail].ScanCode    = ScanCode;
        mQueue[mTail].UnicodeChar = UnicodeChar;
        mTail                     = Next;
        Queued                    = TRUE;
        for (UINTN i = 0; i < KEY_NOTIFY_CAP; ++i) {
            if (mNotifies[i].Function != NULL &&
                mNotifies[i].Key.Key.ScanCode == ScanCode &&
                mNotifies[i].Key.Key.UnicodeChar == UnicodeChar) {
                Callbacks[CallbackCount++] = mNotifies[i].Function;
            }
        }
    }
    gBS->RestoreTPL(OldTpl);

    if (!Queued) {
        return;
    }
    gBS->SignalEvent(mInput.WaitForKey);

    EFI_KEY_DATA Data;
    ZeroMem(&Data, sizeof(Data));
    Data.Key.ScanCode    = ScanCode;
    Data.Key.UnicodeChar = UnicodeChar;
    for (UINTN i = 0; i < CallbackCount; ++i) {
        Callbacks[i](&Data);
    }
}

STATIC VOID EFIAPI PollButtons(EFI_EVENT Event, VOID *Context)
{
    (VOID)Event;
    (VOID)Context;
    if (mStopped) {
        return;
    }
    UINT8 Keys = 0;
    if (EFI_ERROR(SampleHardwareKeys(&Keys))) {
        if (++mSampleFailures >= SAMPLE_FAILURE_LIMIT) {
            mStopped = TRUE;
            gBS->SetTimer(mPollEvent, TimerCancel, 0);
        }
        return;
    }
    mSampleFailures = 0;
    enum erhai_btn_event Ev = erhai_buttons_step(&mBtnState, Keys);
    switch (Ev) {
        case ERHAI_BTN_EVENT_UP:
            PushKey(SCAN_UP, 0);
            break;
        case ERHAI_BTN_EVENT_DOWN:
            PushKey(SCAN_DOWN, 0);
            break;
        case ERHAI_BTN_EVENT_ENTER:
            PushKey(0, CHAR_CARRIAGE_RETURN);
            break;
        case ERHAI_BTN_EVENT_ESC:
            PushKey(SCAN_ESC, 0);
            break;
        default:
            break;
    }
}

STATIC VOID EFIAPI WaitForKeyCallback(EFI_EVENT Event, VOID *Context)
{
    (VOID)Context;
    if (!mStopped && mHead != mTail) {
        gBS->SignalEvent(Event);
    }
}

STATIC VOID EFIAPI OnExitBootServices(EFI_EVENT Event, VOID *Context)
{
    (VOID)Event;
    (VOID)Context;
    mStopped = TRUE;
}

STATIC EFI_STATUS EFIAPI ButtonsReset(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *This, BOOLEAN ExtendedVerification)
{
    (VOID)ExtendedVerification;
    if (This != &mInput) {
        return EFI_INVALID_PARAMETER;
    }
    EFI_TPL OldTpl = gBS->RaiseTPL(TPL_NOTIFY);
    mHead = 0;
    mTail = 0;
    gBS->RestoreTPL(OldTpl);
    return mStopped ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI ButtonsReadKeyStroke(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *This, EFI_INPUT_KEY *Key)
{
    if (This != &mInput || Key == NULL) {
        return EFI_INVALID_PARAMETER;
    }
    EFI_TPL OldTpl = gBS->RaiseTPL(TPL_NOTIFY);
    EFI_STATUS Status = mStopped ? EFI_DEVICE_ERROR : EFI_NOT_READY;
    if (mHead != mTail) {
        *Key   = mQueue[mHead];
        mHead  = (mHead + 1U) % KEY_QUEUE_CAP;
        Status = EFI_SUCCESS;
    }
    gBS->RestoreTPL(OldTpl);
    return Status;
}

STATIC EFI_STATUS EFIAPI ButtonsResetEx(EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL *This, BOOLEAN ExtendedVerification)
{
    if (This != &mInputEx) {
        return EFI_INVALID_PARAMETER;
    }
    return ButtonsReset(&mInput, ExtendedVerification);
}

STATIC EFI_STATUS EFIAPI ButtonsReadKeyStrokeEx(EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL *This, EFI_KEY_DATA *KeyData)
{
    if (This != &mInputEx || KeyData == NULL) {
        return EFI_INVALID_PARAMETER;
    }
    ZeroMem(KeyData, sizeof(*KeyData));
    return ButtonsReadKeyStroke(&mInput, &KeyData->Key);
}

STATIC EFI_STATUS EFIAPI ButtonsSetState(EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL *This, EFI_KEY_TOGGLE_STATE *KeyToggleState)
{
    if (This != &mInputEx || KeyToggleState == NULL) {
        return EFI_INVALID_PARAMETER;
    }
    return EFI_UNSUPPORTED;
}

STATIC EFI_STATUS EFIAPI ButtonsRegisterKeyNotify(
    EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL *This,
    EFI_KEY_DATA                      *KeyData,
    EFI_KEY_NOTIFY_FUNCTION            KeyNotificationFunction,
    VOID                             **NotifyHandle)
{
    if (This != &mInputEx || KeyData == NULL || KeyNotificationFunction == NULL || NotifyHandle == NULL) {
        return EFI_INVALID_PARAMETER;
    }
    *NotifyHandle  = NULL;
    EFI_TPL OldTpl = gBS->RaiseTPL(TPL_NOTIFY);
    EFI_STATUS Status = EFI_OUT_OF_RESOURCES;
    for (UINTN i = 0; i < KEY_NOTIFY_CAP; ++i) {
        if (mNotifies[i].Function == NULL) {
            mNotifies[i].Key      = *KeyData;
            mNotifies[i].Function = KeyNotificationFunction;
            *NotifyHandle         = &mNotifies[i];
            Status                = EFI_SUCCESS;
            break;
        }
    }
    gBS->RestoreTPL(OldTpl);
    return Status;
}

STATIC EFI_STATUS EFIAPI ButtonsUnregisterKeyNotify(EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL *This, VOID *NotificationHandle)
{
    if (This != &mInputEx || NotificationHandle == NULL) {
        return EFI_INVALID_PARAMETER;
    }
    EFI_TPL OldTpl = gBS->RaiseTPL(TPL_NOTIFY);
    EFI_STATUS Status = EFI_INVALID_PARAMETER;
    for (UINTN i = 0; i < KEY_NOTIFY_CAP; ++i) {
        if (&mNotifies[i] == NotificationHandle && mNotifies[i].Function != NULL) {
            ZeroMem(&mNotifies[i], sizeof(mNotifies[i]));
            Status = EFI_SUCCESS;
            break;
        }
    }
    gBS->RestoreTPL(OldTpl);
    return Status;
}

EFI_STATUS EFIAPI ErhaiButtonsEntry(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable)
{
    (VOID)ImageHandle;
    UINT32 Version = MmioRead32(ERHAI_SPMI_CORE);
    UINT32 Count   = MmioRead32(ERHAI_SPMI_CORE + 4U) & 0x7FFU;
    if ((Version >> 28) != 7U || Count == 0 || Count > SPMI_MAX_APIDS) {
        return EFI_UNSUPPORTED;
    }

    EFI_STATUS Status = FindEe0Apid(ERHAI_INPUT_PON_PPID, Count, &mPonApid);
    if (EFI_ERROR(Status)) {
        return Status;
    }
    if (ERHAI_INPUT_GPIO_VOL_DOWN_BIT != 0 || ERHAI_INPUT_GPIO_VOL_UP_BIT != 0) {
        Status = FindEe0Apid(ERHAI_INPUT_GPIO_PPID, Count, &mGpioApid);
        if (EFI_ERROR(Status)) {
            return Status;
        }
    }

    UINT8 Initial = 0;
    Status = SampleHardwareKeys(&Initial);
    if (EFI_ERROR(Status)) {
        return Status;
    }
    erhai_buttons_init(&mBtnState, Initial);

    mInput.Reset                 = ButtonsReset;
    mInput.ReadKeyStroke         = ButtonsReadKeyStroke;
    mInputEx.Reset               = ButtonsResetEx;
    mInputEx.ReadKeyStrokeEx     = ButtonsReadKeyStrokeEx;
    mInputEx.SetState            = ButtonsSetState;
    mInputEx.RegisterKeyNotify   = ButtonsRegisterKeyNotify;
    mInputEx.UnregisterKeyNotify = ButtonsUnregisterKeyNotify;

    Status = gBS->CreateEvent(EVT_NOTIFY_WAIT, TPL_NOTIFY, WaitForKeyCallback, NULL, &mInput.WaitForKey);
    if (EFI_ERROR(Status)) {
        return Status;
    }
    mInputEx.WaitForKeyEx = mInput.WaitForKey;

    Status = gBS->InstallMultipleProtocolInterfaces(
        &mHandle,
        &gEfiSimpleTextInProtocolGuid, &mInput,
        &gEfiSimpleTextInputExProtocolGuid, &mInputEx,
        &gEfiConsoleInDeviceGuid, NULL,
        &gEfiDevicePathProtocolGuid, &mDevicePath,
        NULL);
    if (EFI_ERROR(Status)) {
        gBS->CloseEvent(mInput.WaitForKey);
        return Status;
    }

    Status = gBS->CreateEvent(EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_CALLBACK, PollButtons, NULL, &mPollEvent);
    if (EFI_ERROR(Status)) {
        mPollEvent = NULL;
    } else {
        Status = gBS->SetTimer(mPollEvent, TimerPeriodic, BUTTON_POLL_100NS);
    }
    if (EFI_ERROR(Status)) {
        if (mPollEvent != NULL) {
            gBS->CloseEvent(mPollEvent);
            mPollEvent = NULL;
        }
        gBS->UninstallMultipleProtocolInterfaces(
            mHandle,
            &gEfiSimpleTextInProtocolGuid, &mInput,
            &gEfiSimpleTextInputExProtocolGuid, &mInputEx,
            &gEfiConsoleInDeviceGuid, NULL,
            &gEfiDevicePathProtocolGuid, &mDevicePath,
            NULL);
        gBS->CloseEvent(mInput.WaitForKey);
        return Status;
    }

    gBS->CreateEvent(EVT_SIGNAL_EXIT_BOOT_SERVICES, TPL_NOTIFY, OnExitBootServices, NULL, &mExitBsEvent);
    gBS->ConnectController(mHandle, NULL, NULL, TRUE);

    if (SystemTable->ConIn == NULL) {
        SystemTable->ConsoleInHandle = mHandle;
        SystemTable->ConIn           = &mInput;
        SystemTable->Hdr.CRC32       = 0;
        gBS->CalculateCrc32(&SystemTable->Hdr, SystemTable->Hdr.HeaderSize, &SystemTable->Hdr.CRC32);
    }

    return EFI_SUCCESS;
}
