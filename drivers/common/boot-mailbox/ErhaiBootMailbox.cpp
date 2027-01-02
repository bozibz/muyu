// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: erhai @ 190aa67, drivers/common/boot-mailbox/ErhaiBootMailbox.cpp
// ErhaiBootMailbox: the boot mailbox service for macOS at EL1: the one-shot request in PMIC SDAM2 and the boot guard
// counters in macos_nvram (boot/guard/boot_guard.h, through NativeUfs).
//
// Reads board parameters from /chosen/erhai-boot in gIODTPlane:
//   - sdam-ppid (u64, required, 0x001..0xFFF)
//   - sdam-offset (u64, required, 0x40..0x78)
//   - sdam-stage-offset (u64, optional, 0x45..0x7E): 2-byte boot-stage marker (+0 current, +1 previous)
//   - installed-os (u32 LE, optional, default 0): bit STAGE0_ID_* bitmap written
//     by UEFI DarwinLoader once per boot.
//
// Actions via IORegistryEntrySetCFProperties:
//   - "request-next" = "macos" | "linux" | "android" | "menu" | "fastboot" | "none"
//     (root or the console user, CallerPrivilege.h): rejects OS targets not
//     present in installed-os, writes the Stage 0 one-shot request to PMIC
//     SDAM2 via serialized kernel SPMI helpers and clears the guard, or clears
//     the one-shot request when given "none". A pending "fastboot" request is
//     cleared on kIOMessageSystemWillPowerOff so powering off never enters
//     fastboot on the next cold boot.
//   - "clear-attempts" = true (root or the console user, for the
//     LoginWindow/Aqua LaunchAgent): clears the boot guard counters once
//     macOS reaches the login window or desktop.
//
// Read-only IORegistry properties:
//   - "have-android" (boolean): STAGE0_ID_ANDROID bit from installed-os.
//   - "have-linux" (boolean): STAGE0_ID_LINUX bit from installed-os.
//   - "pending-next" (string, present only while a valid SDAM2 request exists):
//     "macos" | "linux" | "android" | "menu" | "fastboot".

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>

#include "../../../boot/stage0/handoff.h"
#include "../../../boot/guard/boot_guard.h"
#include "../../../boot/guard/nvram_layout.h"
#include "BootInventory.h"
#include <Sm8750PowerContract.h>
#include "../privilege/CallerPrivilege.h"

extern "C" {
// This repository's XNU queue exports serialized PMIC SDAM helpers under piano_sdam_*.
int piano_sdam_read8(uint16_t ppid, uint8_t reg, uint8_t *val);
int piano_sdam_write8(uint16_t ppid, uint8_t reg, uint8_t val);
int native_ufs_nvram_read(uint32_t slot, void *record);
int native_ufs_nvram_write(uint32_t slot, const void *record);
}

namespace {

unsigned parseTargetName(const char *s)
{
    if (!s) return STAGE0_ID_NONE;
    if (strcasecmp(s, "android") == 0) return STAGE0_ID_ANDROID;
    if (strcasecmp(s, "macos") == 0) return STAGE0_ID_MACOS;
    if (strcasecmp(s, "linux") == 0 || strcasecmp(s, "ubuntu") == 0) return STAGE0_ID_LINUX;
    if (strcasecmp(s, "menu") == 0) return STAGE0_ID_MENU;
    if (strcasecmp(s, "fastboot") == 0) return STAGE0_ID_FASTBOOT;
    return STAGE0_ID_NONE;
}

int guardRead(void *, unsigned slot, boot_guard_u8 record[BOOT_GUARD_RECORD_BYTES])
{
    return native_ufs_nvram_read(slot, record) ? 0 : -1;
}

int guardWrite(void *, unsigned slot, const boot_guard_u8 record[BOOT_GUARD_RECORD_BYTES])
{
    return native_ufs_nvram_write(slot, record) ? 0 : -1;
}

const struct boot_guard_io kGuardIo = { guardRead, guardWrite, nullptr };

const char *targetName(unsigned id)
{
    switch (id) {
    case STAGE0_ID_ANDROID:  return "android";
    case STAGE0_ID_MACOS:    return "macos";
    case STAGE0_ID_LINUX:    return "linux";
    case STAGE0_ID_MENU:     return "menu";
    case STAGE0_ID_FASTBOOT: return "fastboot";
    default:                 return nullptr;
    }
}

bool readDtU32(IORegistryEntry *node, const char *name, uint32_t &out)
{
    auto *data = OSDynamicCast(OSData, node->getProperty(name));
    if (!data) return false;
    return erhai_boot_decode_installed_os(
        static_cast<const uint8_t *>(data->getBytesNoCopy()),
        data->getLength(),
        &out);
}

bool readDtU64(IORegistryEntry *node, const char *name, uint64_t &out)
{
    auto *data = OSDynamicCast(OSData, node->getProperty(name));
    if (!data || data->getLength() != 8) return false;
    const auto *b = static_cast<const uint8_t *>(data->getBytesNoCopy());
    out = 0;
    for (unsigned i = 0; i < 8; ++i) {
        out |= static_cast<uint64_t>(b[i]) << (i * 8);
    }
    return true;
}

}  // namespace

class ErhaiBootMailbox : public IOService {
    OSDeclareDefaultStructors(ErhaiBootMailbox)

private:
    IOLock   *fLock;
    uint16_t  fSdamPpid;
    uint8_t   fSdamOffset;
    uint32_t  fInstalledOs;
    bool      fPmJoined;

    static int sdamRead8(void *ctx, stage0_u8 reg, stage0_u8 *val);
    static int sdamWrite8(void *ctx, stage0_u8 reg, stage0_u8 val);
    struct stage0_sdam_io sdamIo();

    void publishPendingLocked();

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;
    void systemWillShutdown(IOOptionBits specifier) override;
    IOReturn setProperties(OSObject *properties) override;
};

OSDefineMetaClassAndStructors(ErhaiBootMailbox, IOService)

int ErhaiBootMailbox::sdamRead8(void *ctx, stage0_u8 reg, stage0_u8 *val)
{
    auto *self = static_cast<ErhaiBootMailbox *>(ctx);
    uint8_t v = 0;
    if (piano_sdam_read8(self->fSdamPpid, reg, &v) != 0) return -1;
    *val = v;
    return 0;
}

int ErhaiBootMailbox::sdamWrite8(void *ctx, stage0_u8 reg, stage0_u8 val)
{
    auto *self = static_cast<ErhaiBootMailbox *>(ctx);
    return piano_sdam_write8(self->fSdamPpid, reg, val) == 0 ? 0 : -1;
}

struct stage0_sdam_io ErhaiBootMailbox::sdamIo()
{
    struct stage0_sdam_io io = { sdamRead8, sdamWrite8, this, fSdamOffset };
    return io;
}

IOService *ErhaiBootMailbox::probe(IOService *provider, SInt32 *score)
{
    if (!OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
    IORegistryEntry *node = IORegistryEntry::fromPath("/chosen/erhai-boot", gIODTPlane);
    if (!node) return nullptr;
    node->release();
    return IOService::probe(provider, score);
}

bool ErhaiBootMailbox::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;

    IORegistryEntry *node = IORegistryEntry::fromPath("/chosen/erhai-boot", gIODTPlane);
    if (!node) return false;

    uint64_t ppid = 0;
    uint64_t offset = 0;
    uint64_t stageOffset = 0;
    uint32_t installedOs = 0;
    const bool hasPpid = readDtU64(node, "sdam-ppid", ppid);
    const bool hasOffset = readDtU64(node, "sdam-offset", offset);
    const bool hasStageOffset = readDtU64(node, "sdam-stage-offset", stageOffset);
    (void)readDtU32(node, "installed-os", installedOs);
    node->release();

    if (!hasPpid || !hasOffset || !erhai_boot_sdam_params_valid(ppid, offset)) {
        IOLog("ErhaiBootMailbox: invalid /chosen/erhai-boot SDAM2 parameters\n");
        return false;
    }

    fLock = IOLockAlloc();
    if (!fLock) return false;

    fSdamPpid = static_cast<uint16_t>(ppid);
    fSdamOffset = static_cast<uint8_t>(offset);
    fInstalledOs = installedOs;
    setProperty("have-android", erhai_boot_have_android(fInstalledOs) ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("have-linux", erhai_boot_have_linux(fInstalledOs) ? kOSBooleanTrue : kOSBooleanFalse);
    IOLockLock(fLock);
    if (hasStageOffset && stageOffset <= 0xFFULL &&
        stage0_sdam_stage_valid_offset(static_cast<stage0_u8>(stageOffset))) {
        const struct stage0_sdam_io io = sdamIo();
        if (stage0_sdam_stage_write(&io, static_cast<stage0_u8>(stageOffset), STAGE0_BOOT_STAGE_XNU) == 0) {
            IOLog("ErhaiBootMailbox: boot-stage 0x%02x -> 0x%02x\n",
                  static_cast<unsigned>(stageOffset), static_cast<unsigned>(STAGE0_BOOT_STAGE_XNU));
        }
    }
    publishPendingLocked();
    IOLockUnlock(fLock);
    fPmJoined = true;
    const IOReturn pmStatus = sm8750power::join(this);
    if (pmStatus != kIOReturnSuccess) {
        IOLog("ErhaiBootMailbox: power tree join failed: 0x%x\n", pmStatus);
    }
    IOLog("ErhaiBootMailbox: started (ppid=0x%x offset=0x%x installed=0x%x)\n",
          static_cast<unsigned>(fSdamPpid),
          static_cast<unsigned>(fSdamOffset),
          static_cast<unsigned>(fInstalledOs));
    registerService();
    return true;
}

void ErhaiBootMailbox::stop(IOService *provider)
{
    if (fPmJoined) {
        fPmJoined = false;
        PMstop();
    }
    IOService::stop(provider);
}

IOReturn ErhaiBootMailbox::setPowerState(unsigned long, IOService *)
{
    return sm8750power::kAckNow;
}

void ErhaiBootMailbox::systemWillShutdown(IOOptionBits specifier)
{
    if (specifier == kIOMessageSystemWillPowerOff && fLock && fSdamPpid != 0 && fSdamOffset != 0) {
        IOLockLock(fLock);
        const struct stage0_sdam_io io = sdamIo();
        unsigned pending = STAGE0_ID_NONE;
        if (stage0_sdam_request_read(&io, &pending) && erhai_boot_clear_on_poweroff(pending)) {
            (void)stage0_sdam_request_clear(&io);
            publishPendingLocked();
        }
        IOLockUnlock(fLock);
    }
    IOService::systemWillShutdown(specifier);
}

void ErhaiBootMailbox::publishPendingLocked()
{
    unsigned target = STAGE0_ID_NONE;
    const struct stage0_sdam_io io = sdamIo();
    const char *name = stage0_sdam_request_read(&io, &target) ? targetName(target) : nullptr;
    if (name) {
        setProperty("pending-next", name);
    } else {
        removeProperty("pending-next");
    }
}

void ErhaiBootMailbox::free()
{
    fSdamPpid = 0;
    fSdamOffset = 0;
    fInstalledOs = 0;
    if (fLock) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
    IOService::free();
}

IOReturn ErhaiBootMailbox::setProperties(OSObject *properties)
{
    OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
    if (!dict || dict->getCount() != 1) return kIOReturnBadArgument;
    if (!fLock || fSdamPpid == 0 || fSdamOffset == 0) return kIOReturnNotReady;

    const bool isConsole = callerPrivilege(current_task()) != CallerPrivilege::None;

    if (OSObject *reqObj = dict->getObject("request-next")) {
        if (!isConsole) return kIOReturnNotPrivileged;
        auto *str = OSDynamicCast(OSString, reqObj);
        const char *name = str ? str->getCStringNoCopy() : nullptr;
        if (!name) return kIOReturnBadArgument;

        if (strcasecmp(name, "none") == 0) {
            IOLockLock(fLock);
            const struct stage0_sdam_io io = sdamIo();
            const int cleared = stage0_sdam_request_clear(&io);
            publishPendingLocked();
            IOLockUnlock(fLock);
            return cleared ? kIOReturnSuccess : kIOReturnIOError;
        }

        const unsigned target = parseTargetName(name);
        if (!stage0_id_is_request_target(target)) return kIOReturnBadArgument;
        if (!erhai_boot_request_allowed(fInstalledOs, target)) return kIOReturnNotFound;

        IOLockLock(fLock);
        const struct stage0_sdam_io io = sdamIo();
        const int wrote = stage0_sdam_request_write(&io, target);
        if (wrote == 0) (void)boot_guard_clear(&kGuardIo);
        publishPendingLocked();
        IOLockUnlock(fLock);
        return wrote == 0 ? kIOReturnSuccess : kIOReturnIOError;
    }

    if (OSObject *clearObj = dict->getObject("clear-attempts")) {
        if (!isConsole) return kIOReturnNotPrivileged;
        auto *b = OSDynamicCast(OSBoolean, clearObj);
        if (!b || !b->isTrue()) return kIOReturnBadArgument;

        IOLockLock(fLock);
        const int rc = boot_guard_clear(&kGuardIo);
        IOLockUnlock(fLock);
        if (rc == 0) {
            IOLog("ErhaiBootMailbox: clear-attempts ok\n");
            return kIOReturnSuccess;
        }
        IOLog("ErhaiBootMailbox: clear-attempts failed (rc=%d)\n", rc);
        return kIOReturnIOError;
    }

    return kIOReturnUnsupported;
}
