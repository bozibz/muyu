// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real AppleSMC + AppleSMCClient IOKit service for Xiaomi Pad 7 Pro (muyu, SM8635).
//
// Clean-room BSD/MIT synthesis from:
//   - yzddmr6/onepluspad-2pro-macos (drivers/soc/power/AppleSMCBridge.cpp, SmcChargeLimit.h, BSD-2-Clause-Patent)
//   - sqlsec/Snapdragon-Hackintosh (tools/stage1-kc/native-display/X1EAppleSmc.h, MIT)
//   - limingerf/UniXNU-tb710fu (package/Tb710fuPower/Tb710fuSmc.cpp, BSD-2-Clause-Patent)
//   - mccding/UniXNU-xiaomipad6spro (patches/board/03-smc-standin.patch, BSD-2-Clause-Patent)
//
// Intended to compile directly into ARMPlatformStandIn (uses only com.apple.kpi.iokit,
// com.apple.kpi.libkern, com.apple.kpi.bsd; AppleSMCFamily is already provided by
// PianoUsbHostStandIn.cpp so it is NOT redefined here).
//
// Wiring note for integration (tools/build-support/drivers.py + ARMPlatformStandIn.json):
//   - Source file: drivers/common/platform/MuyuAppleSmc.cpp
//   - Personality:
//       "AppleSMC": {
//         "CFBundleIdentifier": "com.unixnu.driver.ARMPlatformStandIn",
//         "IOClass": "AppleSMC",
//         "IOMatchCategory": "AppleSMC",
//         "IOProviderClass": "IOResources",
//         "IOResourceMatch": "IOKit",
//         "IOUserClientClass": "AppleSMCClient"
//       }
#include "SmcStandIn.h"

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
void proc_selfname(char *buf, int size);
}

namespace {

// Fallback atomic state used before/without MuyuPower hooks.
uint64_t gFallbackChargeState = muyu_smc::packSmcChargeState(0u, 0u, true);
uint32_t gFallbackGaugeSnapshot = 0u;

IOLock *gHooksLock = nullptr;
MuyuSmcPowerHooks gRegisteredHooks{};

bool holdsEntitlement(task_t task, const char *name)
{
    if (!task || !name) return false;
    OSObject *value = IOUserClient::copyClientEntitlement(task, name);
    const bool held = (value == kOSBooleanTrue);
    OSSafeReleaseNULL(value);
    return held;
}

uint32_t parseBootArgU32(const char *name, uint32_t fallback)
{
    uint32_t v = fallback;
    return PE_parse_boot_argn(name, &v, sizeof(v)) ? v : fallback;
}

bool hasAdtUsbCSmcPower()
{
    IORegistryEntry *prod = IORegistryEntry::fromPath("IODeviceTree:/product");
    if (!prod) return false;
    OSObject *prop = prod->copyProperty("usb-c-smc-pwr");
    prod->release();
    if (!prop) return false;
    prop->release();
    return true;
}

IOReturn toIoReturn(muyu_smc::SmcCallStatus status)
{
    switch (status) {
        case muyu_smc::SmcCallStatus::Ok:            return kIOReturnSuccess;
        case muyu_smc::SmcCallStatus::BadArgument:   return kIOReturnBadArgument;
        case muyu_smc::SmcCallStatus::NotPrivileged: return kIOReturnNotPrivileged;
        case muyu_smc::SmcCallStatus::NotWritable:   return kIOReturnNotWritable;
        case muyu_smc::SmcCallStatus::NotReady:      return kIOReturnNotReady;
        case muyu_smc::SmcCallStatus::Unsupported:
        default:                                     return kIOReturnUnsupported;
    }
}

MuyuSmcPowerHooks copyHooks()
{
    MuyuSmcPowerHooks out{};
    IOLock *lk = __atomic_load_n(&gHooksLock, __ATOMIC_ACQUIRE);
    if (lk) {
        IOLockLock(lk);
        out = gRegisteredHooks;
        IOLockUnlock(lk);
    }
    return out;
}

muyu_smc::SmcRuntimeState readRuntimeState(bool mshpEnabled)
{
    muyu_smc::SmcRuntimeState st{};
    st.mshpEnabled = mshpEnabled;

    const MuyuSmcPowerHooks hooks = copyHooks();
    uint64_t chargePacked = 0ull;
    if (hooks.read_charge_state) {
        chargePacked = hooks.read_charge_state();
    } else {
        chargePacked = __atomic_load_n(&gFallbackChargeState, __ATOMIC_ACQUIRE);
    }
    const muyu_smc::SmcChargeState ch = muyu_smc::unpackSmcChargeState(chargePacked);
    if (ch.valid) {
        st.chargeLimit = ch.limit;
        st.chargeFlags = ch.flags;
    } else {
        const muyu_smc::SmcChargeState fb =
            muyu_smc::unpackSmcChargeState(__atomic_load_n(&gFallbackChargeState, __ATOMIC_ACQUIRE));
        st.chargeLimit = fb.limit;
        st.chargeFlags = fb.flags;
    }

    uint32_t gaugePacked = 0u;
    if (hooks.read_gauge_snapshot) {
        gaugePacked = hooks.read_gauge_snapshot();
    } else {
        gaugePacked = __atomic_load_n(&gFallbackGaugeSnapshot, __ATOMIC_ACQUIRE);
    }
    muyu_smc::SmcGaugeSnapshot gauge = muyu_smc::unpackSmcGaugeSnapshot(gaugePacked);
    if (!gauge.valid) {
        gauge = muyu_smc::unpackSmcGaugeSnapshot(
            __atomic_load_n(&gFallbackGaugeSnapshot, __ATOMIC_ACQUIRE));
    }
    st.gaugeValid = gauge.valid;
    st.externalCharger = gauge.externalCharger;
    st.voltageMv = gauge.voltageMv;
    return st;
}

bool applyChargeLimit(const muyu_smc::SmcChargeLimit &next)
{
    const uint32_t policyPct = muyu_smc::normalizeChargeLimitForPolicy(next.limit);
    const MuyuSmcPowerHooks hooks = copyHooks();
    bool accepted = true;
    if (hooks.set_charge_limit) {
        accepted = hooks.set_charge_limit(policyPct, next.flags);
    }
    if (accepted) {
        __atomic_store_n(&gFallbackChargeState,
                         muyu_smc::packSmcChargeState(next.limit, next.flags, true),
                         __ATOMIC_RELEASE);
    }
    return accepted;
}

}  // namespace

extern "C" void muyu_smc_register_power_hooks(const MuyuSmcPowerHooks *hooks)
{
    IOLock *lk = __atomic_load_n(&gHooksLock, __ATOMIC_ACQUIRE);
    if (!lk) {
        IOLock *fresh = IOLockAlloc();
        if (!fresh) return;
        IOLock *expected = nullptr;
        if (!__atomic_compare_exchange_n(&gHooksLock, &expected, fresh, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            IOLockFree(fresh);
            lk = expected;
        } else {
            lk = fresh;
        }
    }
    IOLockLock(lk);
    if (hooks) gRegisteredHooks = *hooks;
    else memset(&gRegisteredHooks, 0, sizeof(gRegisteredHooks));
    IOLockUnlock(lk);
}

extern "C" void muyu_smc_update_gauge(bool present, bool external, int32_t voltage_mv)
{
    const uint32_t packed = muyu_smc::packSmcGaugeSnapshot(true, external, present ? voltage_mv : 0);
    __atomic_store_n(&gFallbackGaugeSnapshot, packed, __ATOMIC_RELEASE);
}

class AppleSMC : public IOService {
    OSDeclareDefaultStructors(AppleSMC)
public:
    bool init(OSDictionary *dictionary = nullptr) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties,
                           LIBKERN_RETURNS_RETAINED IOUserClient **handler) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           LIBKERN_RETURNS_RETAINED IOUserClient **handler) override;

    bool mshpEnabled() const { return fMshpEnabled; }
    void recordCall(const muyu_smc::SmcEndpointResult &res, IOReturn ioStatus, const char *caller);

private:
    IOReturn openClient(task_t owningTask, void *securityID, UInt32 type,
                        OSDictionary *properties, IOUserClient **handler);

    IOLock  *fLock = nullptr;
    bool     fMshpEnabled = true;
    uint32_t fCalls = 0u;
    uint32_t fKeyEnumCount = 0u;
    uint32_t fRefusedClients = 0u;
    bool     fLoggedEnum = false;
};

class AppleSMCClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleSMCClient)
public:
    void setClientAccess(const muyu_smc::SmcClientAccess &access) { fAccess = access; }
    bool start(IOService *provider) override;
    IOReturn clientClose() override;
    void free() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target,
                            void *reference) override;

private:
    AppleSMC *fOwner = nullptr;
    muyu_smc::SmcClientAccess fAccess{};
};

OSDefineMetaClassAndStructors(AppleSMC, IOService)
OSDefineMetaClassAndStructors(AppleSMCClient, IOUserClient)

bool AppleSMC::init(OSDictionary *dictionary)
{
    if (!IOService::init(dictionary)) return false;
    fLock = IOLockAlloc();
    if (!fLock) return false;
    fMshpEnabled = true;
    fCalls = 0u;
    fKeyEnumCount = 0u;
    fRefusedClients = 0u;
    fLoggedEnum = false;
    return true;
}

void AppleSMC::free()
{
    if (fLock) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
    IOService::free();
}

bool AppleSMC::start(IOService *provider)
{
    if (parseBootArgU32("muyu-smc", 1u) == 0u) {
        IOLog("MuyuAppleSmc: disabled via muyu-smc=0\n");
        return false;
    }
    if (muyu_smc::shouldSkipSmcStandIn(hasAdtUsbCSmcPower())) {
        IOLog("MuyuAppleSmc: skipped due to usb-c-smc-pwr in ADT /product\n");
        return false;
    }
    if (!IOService::start(provider)) return false;

    fMshpEnabled = (parseBootArgU32("muyu-smc-mshp", 1u) != 0u);
    setProperty("IOUserClientClass", "AppleSMCClient");
    setProperty("MuyuSmcReady", kOSBooleanTrue);
    setProperty("MuyuSmcKeyCount",
                static_cast<unsigned long long>(muyu_smc::smcKeyCount(fMshpEnabled)), 32u);
    if (fMshpEnabled) {
        setProperty("MSHP", 1ULL, 32u);
    }
    registerService();
    IOLog("MuyuAppleSmc: published AppleSMC (%u keys, MSHP=%u)\n",
          static_cast<unsigned int>(muyu_smc::smcKeyCount(fMshpEnabled)),
          fMshpEnabled ? 1u : 0u);
    return true;
}

void AppleSMC::stop(IOService *provider)
{
    IOService::stop(provider);
}

void AppleSMC::recordCall(const muyu_smc::SmcEndpointResult &res, IOReturn ioStatus, const char *caller)
{
    bool log = res.applyChls;
    if (fLock) {
        IOLockLock(fLock);
        ++fCalls;
        if (res.isKeyEnum) {
            ++fKeyEnumCount;
            if (!fLoggedEnum) {
                fLoggedEnum = true;
                log = true;
            }
        }
        IOLockUnlock(fLock);
    }
    if (res.applyChls && ioStatus == kIOReturnSuccess) {
        setProperty("MuyuSmcChlsLimit", static_cast<unsigned long long>(res.chls.limit), 32u);
        setProperty("MuyuSmcChlsFlags", static_cast<unsigned long long>(res.chls.flags), 32u);
    }
    if (log) {
        char fourcc[5] = {};
        muyu_smc::formatSmcFourCC(res.key, fourcc);
        IOLog("MuyuAppleSmc: caller=%s key='%s' cmd=%u smc=0x%02x io=0x%x\n",
              (caller && caller[0]) ? caller : "unknown",
              fourcc, res.cmd, res.smcResult, ioStatus);
    }
}

IOReturn AppleSMC::openClient(task_t owningTask, void *securityID, UInt32 type,
                              OSDictionary *properties, IOUserClient **handler)
{
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;

    muyu_smc::SmcClientAccess access{};
    if (owningTask && muyu_smc::validSmcClientType(type)) {
        access.hasSmcEntitlement = holdsEntitlement(owningTask, muyu_smc::kSmcEntitlementAccess);
        access.hasSocLimitEntitlement = holdsEntitlement(owningTask, muyu_smc::kSmcEntitlementSocLimit);
        void *token = securityID ? securityID : reinterpret_cast<void *>(owningTask);
        access.isAdmin =
            (IOUserClient::clientHasPrivilege(token, kIOClientPrivilegeAdministrator) == kIOReturnSuccess);
    }

    const muyu_smc::SmcOpenStatus st = muyu_smc::smcOpenStatus(type, access);
    if (st != muyu_smc::SmcOpenStatus::Allowed) {
        char caller[24] = {};
        proc_selfname(caller, sizeof(caller));
        if (fLock) {
            IOLockLock(fLock);
            ++fRefusedClients;
            const uint32_t refused = fRefusedClients;
            IOLockUnlock(fLock);
            setProperty("MuyuSmcRefusedClients", static_cast<unsigned long long>(refused), 32u);
        }
        IOLog("MuyuAppleSmc: refused client type=%u caller=%s status=%u\n",
              static_cast<unsigned int>(type),
              caller[0] ? caller : "unknown",
              static_cast<unsigned int>(st));
        return st == muyu_smc::SmcOpenStatus::Unsupported
            ? kIOReturnUnsupported
            : kIOReturnNotPrivileged;
    }

    AppleSMCClient *client = OSTypeAlloc(AppleSMCClient);
    if (!client) return kIOReturnNoMemory;
    client->setClientAccess(access);
    if (!client->initWithTask(owningTask, securityID, type, properties) || !client->attach(this)) {
        client->release();
        return kIOReturnError;
    }
    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnError;
    }
    *handler = client;
    return kIOReturnSuccess;
}

IOReturn AppleSMC::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                 OSDictionary *properties,
                                 LIBKERN_RETURNS_RETAINED IOUserClient **handler)
{
    return openClient(owningTask, securityID, type, properties, handler);
}

IOReturn AppleSMC::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                 LIBKERN_RETURNS_RETAINED IOUserClient **handler)
{
    return openClient(owningTask, securityID, type, nullptr, handler);
}

bool AppleSMCClient::start(IOService *provider)
{
    AppleSMC *owner = OSDynamicCast(AppleSMC, provider);
    if (!owner || !IOUserClient::start(provider)) return false;
    __atomic_store_n(&fOwner, owner, __ATOMIC_RELEASE);
    setProperty("IOUserClientDefaultLocking", kOSBooleanTrue);
    return true;
}

IOReturn AppleSMCClient::clientClose()
{
    __atomic_store_n(&fOwner, nullptr, __ATOMIC_RELEASE);
    if (!isInactive()) terminate();
    return kIOReturnSuccess;
}

void AppleSMCClient::free()
{
    __atomic_store_n(&fOwner, nullptr, __ATOMIC_RELEASE);
    IOUserClient::free();
}

IOReturn AppleSMCClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                        IOExternalMethodDispatch *, OSObject *, void *)
{
    if (!args) return kIOReturnBadArgument;
    AppleSMC *owner = __atomic_load_n(&fOwner, __ATOMIC_ACQUIRE);
    const muyu_smc::SmcRuntimeState state = readRuntimeState(owner ? owner->mshpEnabled() : true);
    const muyu_smc::SmcEndpointArgs req = {
        selector,
        args->structureInput,
        args->structureInputSize,
        args->structureOutput,
        args->structureOutputSize,
        args->scalarInputCount,
        args->scalarOutputCount,
        args->structureInputDescriptor != nullptr,
        args->structureOutputDescriptor != nullptr,
        !isInactive() && owner != nullptr,
    };

    const muyu_smc::SmcEndpointResult res = muyu_smc::smcEndpointCall(req, state, fAccess);
    IOReturn ioStatus = toIoReturn(res.status);
    if (ioStatus == kIOReturnSuccess && res.applyChls) {
        if (!applyChargeLimit(res.chls)) {
            ioStatus = kIOReturnBadArgument;
        } else {
            memset(args->structureOutput, 0, res.outputSize);
            memcpy(args->structureOutput, &res.out, sizeof(res.out));
        }
    }
    if (ioStatus == kIOReturnSuccess && selector == muyu_smc::kSmcSelCall) {
        args->structureOutputSize = res.outputSize;
    }
    if (owner && selector == muyu_smc::kSmcSelCall) {
        char caller[24] = {};
        proc_selfname(caller, sizeof(caller));
        owner->recordCall(res, ioStatus, caller);
    }
    return ioStatus;
}
