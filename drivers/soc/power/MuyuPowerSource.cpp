// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS IOPMPowerSource publisher ("AppleSmartBattery") for Xiaomi Pad 7 Pro (muyu).
// Translates MuyuBatterySnapshot into the IORegistry power-source contract expected by powerd
// and the macOS menu-bar battery indicator.
#include "MuyuPowerSource.h"
#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>

namespace {

class AppleSmartBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(AppleSmartBattery)

    bool telemetryLive_ = false;
    bool lastExternal_ = false;
    bool lastCharging_ = false;
    bool lastCritical_ = false;
    bool loggedOnce_ = false;

    // Record only completed BATTMGR reads. A policy change may republish a
    // snapshot with a new generation without a new gauge measurement.
    struct GaugeSample {
        uint64_t epochMs = 0;
        uint32_t cycle = 0, chargeUah = 0, voltageUv = 0;
        muyupower::GaugePort port = muyupower::GaugePort::Unknown;
        bool battery = false;
    };
    GaugeSample latestGauge_, entryGauge_, resumeGauge_;
    uint32_t wakeSequence_ = 0;
    bool waitingResume_ = false;

    void property(const char *name, OSObject *value)
    {
        const OSSymbol *key = OSSymbol::withCString(name);
        if (key && value) setPSProperty(key, value);
        OSSafeReleaseNULL(key);
    }

    void flag(const char *name, bool value)
    {
        property(name, value ? kOSBooleanTrue : kOSBooleanFalse);
    }

    void number32(const char *name, int64_t value)
    {
        OSNumber *n = OSNumber::withNumber(static_cast<uint64_t>(value), 32);
        property(name, n);
        OSSafeReleaseNULL(n);
    }

    void number64(const char *name, int64_t value)
    {
        OSNumber *n = OSNumber::withNumber(static_cast<uint64_t>(value), 64);
        property(name, n);
        OSSafeReleaseNULL(n);
    }

    void text(const char *name, const char *value)
    {
        OSString *s = OSString::withCString(value);
        property(name, s);
        OSSafeReleaseNULL(s);
    }

    static void dictNumber32(OSDictionary *dict, const char *name, uint32_t value)
    {
        OSNumber *n = OSNumber::withNumber(value, 32);
        if (n) {
            dict->setObject(name, n);
            n->release();
        }
    }

    static void dictNumber64(OSDictionary *dict, const char *name, int64_t value)
    {
        OSNumber *n = OSNumber::withNumber(static_cast<uint64_t>(value), 64);
        if (n) {
            dict->setObject(name, n);
            n->release();
        }
    }

    static uint32_t familyCode(muyupower::AdapterKind k)
    {
        switch (k) {
            case muyupower::AdapterKind::UsbHost: return kIOPSFamilyCodeUSBHost;
            case muyupower::AdapterKind::UsbCdp: return kIOPSFamilyCodeUSBChargingPortDownstream;
            case muyupower::AdapterKind::Dedicated:
            case muyupower::AdapterKind::QuickCharge: return kIOPSFamilyCodeUSBChargingPortDedicated;
            case muyupower::AdapterKind::UsbPd:
            case muyupower::AdapterKind::UsbPdPps: return kIOPSFamilyCodeUSBCPD;
            case muyupower::AdapterKind::TypeC: return kIOPSFamilyCodeUSBCTypeC;
            case muyupower::AdapterKind::None:
            default: return kIOPSFamilyCodeDisconnected;
        }
    }

    void publishAdapter(const muyupower::PowerValues &p)
    {
        OSDictionary *details = OSDictionary::withCapacity(10);
        if (!details) return;
        if (p.online) {
            dictNumber32(details, kIOPMPSAdapterDetailsFamilyKey, familyCode(p.adapterKind));
            dictNumber32(details, kIOPMPSAdapterDetailsVoltage, p.mv);
            dictNumber32(details, kIOPMPSAdapterDetailsAmperageKey, p.ma);
            dictNumber32(details, kIOPMPSAdapterDetailsWattsKey, p.watts);
            dictNumber32(details, kIOPMPSAdapterDetailsPMUConfigurationKey, p.ma);
            dictNumber32(details, kIOPMPSAdapterDetailsIDKey, 0u);
            details->setObject("IsWireless", kOSBooleanFalse);
            if (p.description && p.description[0]) {
                if (OSString *desc = OSString::withCString(p.description)) {
                    details->setObject(kIOPMPSAdapterDetailsDescriptionKey, desc);
                    desc->release();
                }
            }
            if (p.hvcCount > 0) {
                if (OSArray *menu = OSArray::withCapacity(p.hvcCount)) {
                    for (unsigned i = 0; i < p.hvcCount; ++i) {
                        if (OSDictionary *entry = OSDictionary::withCapacity(3)) {
                            dictNumber32(entry, "Index", i);
                            dictNumber32(entry, "MaxCurrent", p.hvcMenu[i].maxMa);
                            dictNumber32(entry, "MaxVoltage", p.hvcMenu[i].maxMv);
                            menu->setObject(entry);
                            entry->release();
                        }
                    }
                    details->setObject("UsbHvcMenu", menu);
                    dictNumber32(details, "UsbHvcHvcIndex", p.hvcIndex);
                    menu->release();
                }
            }
        }
        flag("AdapterContractKnown", p.contractKnown);
        property(kIOPMPSAdapterDetailsKey, details);
        if (OSArray *raw = OSArray::withCapacity(p.online ? 1u : 0u)) {
            if (p.online) raw->setObject(details);
            property("AppleRawAdapterDetails", raw);
            raw->release();
        }
        details->release();
    }

    void publishTelemetry(const muyupower::PowerValues &p)
    {
        OSDictionary *telemetry = OSDictionary::withCapacity(5);
        if (!telemetry) return;
        if (p.valid) {
            dictNumber64(telemetry, "SystemVoltageIn", static_cast<int64_t>(p.systemVoltageInMv));
            dictNumber64(telemetry, "SystemCurrentIn", static_cast<int64_t>(p.systemCurrentInMa));
            dictNumber64(telemetry, "SystemPowerIn", static_cast<int64_t>(p.systemPowerInMw));
            dictNumber64(telemetry, "BatteryPower", p.batteryPowerMw);
            dictNumber64(telemetry, "SystemLoad", static_cast<int64_t>(p.systemLoadMw));
        }
        property("PowerTelemetryData", telemetry);
        telemetry->release();
    }

    void publishStandbyGauge(const muyupower::MuyuBatterySnapshot &s, uint64_t epochMs, muyupower::GaugePort port)
    {
        const uint64_t mask = pagani_bm_bit(PbmChargeCounter) | pagani_bm_bit(PbmVoltage) |
                              pagani_bm_bit(PbmUsbOnline) | pagani_bm_bit(PbmStatus);
        if (s.cyclesDone && s.cyclesDone != latestGauge_.cycle) {
            const bool valid = epochMs && s.channelUp && s.power.installed && !s.layoutAssumed &&
                               (s.validMask & mask) == mask && s.rawChargeCounter > 0 &&
                               s.rawChargeCounter <= 25000000 && s.rawVoltUv >= 2500000 && s.rawVoltUv <= 4800000;
            latestGauge_ = {valid ? epochMs : 0, s.cyclesDone,
                            valid ? uint32_t(s.rawChargeCounter) : 0, valid ? uint32_t(s.rawVoltUv) : 0,
                            port, valid && !s.rawUsbOnline && !s.power.online && !s.reserve.external && !s.power.charging};
            if (waitingResume_) {
                // The first cycle can have started before sleep. Keep the next
                // complete one even if invalid, never replace it with a late read.
                if (s.cyclesDone > entryGauge_.cycle && s.cyclesDone - entryGauge_.cycle >= 2) {
                    resumeGauge_ = latestGauge_;
                    waitingResume_ = false;
                }
            }
        }
        OSDictionary *g = OSDictionary::withCapacity(19);
        if (!g) return;
        dictNumber32(g, "Sequence", wakeSequence_);
        dictNumber32(g, "NowPort", uint32_t(latestGauge_.port));
        dictNumber32(g, "EntryPort", uint32_t(entryGauge_.port));
        dictNumber32(g, "ResumePort", uint32_t(resumeGauge_.port));
        auto put = [&](const GaugeSample &sample, const char *ms, const char *cycle,
                       const char *charge, const char *voltage, const char *battery) {
            dictNumber64(g, ms, sample.epochMs);
            dictNumber32(g, cycle, sample.cycle);
            dictNumber32(g, charge, sample.chargeUah);
            dictNumber32(g, voltage, sample.voltageUv);
            dictNumber32(g, battery, sample.battery);
        };
        put(latestGauge_, "NowMs", "NowCycle", "NowUah", "NowUv", "NowBattery");
        put(entryGauge_, "EntryMs", "EntryCycle", "EntryUah", "EntryUv", "EntryBattery");
        put(resumeGauge_, "ResumeMs", "ResumeCycle", "ResumeUah", "ResumeUv", "ResumeBattery");
        property("MuyuStandbyGauge", g);
        g->release();
    }

  public:
    void apply(const muyupower::MuyuBatterySnapshot &snap, const muyupower::PublishOptions &opts)
    {
        const muyupower::PowerValues &p = snap.power;
        const muyupower::ReserveView &r = snap.reserve;
        const muyupower::ChargePolicyView &pol = snap.policy;

        setBatteryInstalled(p.installed);
        setExternalConnected(r.external);
        setExternalChargeCapable(p.online);
        setIsCharging(p.charging);
        setAtWarnLevel(r.warn);
        setAtCriticalLevel(r.critical);
        setCurrentCapacity(static_cast<unsigned>(p.percent));
        setMaxCapacity(100u);
        setVoltage(static_cast<unsigned>(p.voltageMv));
        setAmperage(p.amperageMa);
        if (p.cycles >= 0) setCycleCount(static_cast<unsigned>(p.cycles));
        setTimeRemaining(static_cast<int>(r.remaining));

        text("DeviceName", "muyu-battmgr");
        text("Manufacturer", "Xiaomi");
        number64("InstantAmperage", p.amperageMa);
        if (p.temperatureValid) number32("Temperature", p.temperatureCenti);
        number32("DesignCapacity", p.designMah);
        number32("AppleRawCurrentCapacity", p.rawMah);
        number32("AppleRawMaxCapacity", p.fullMah);
        number32("NominalChargeCapacity", p.fullMah);
        number32("AvgTimeToEmpty", p.toEmpty);
        number32("AvgTimeToFull", p.toFull);
        flag("FullyCharged", p.full);
        flag("AppleRawExternalConnected", p.online);
        flag("built-in", true);
        flag("TelemetryValid", true);
        telemetryLive_ = true;

        flag("MuyuPowerActiveMode", pol.activeMode);
        number32("MuyuChargeLimit", pol.chargeLimitPct);
        flag("MuyuChargeHold", pol.holdActive);
        number32("MuyuChargeCapMa", pol.chargeCapMa);
        flag("MuyuInputSuspend", pol.inputSuspended);

        if (OSDictionary *batteryData = OSDictionary::withCapacity(11)) {
            dictNumber32(batteryData, "Temperature", static_cast<uint32_t>(p.temperatureCenti));
            dictNumber32(batteryData, "VirtualTemperature", static_cast<uint32_t>(p.temperatureCenti));
            dictNumber32(batteryData, "Voltage", static_cast<uint32_t>(p.voltageMv));
            dictNumber32(batteryData, "StateOfCharge", static_cast<uint32_t>(p.percent));
            dictNumber32(batteryData, "DesignCapacity", static_cast<uint32_t>(p.designMah));
            dictNumber32(batteryData, "FullChargeCapacity", static_cast<uint32_t>(p.fullMah));
            dictNumber32(batteryData, "RemainingCapacity", static_cast<uint32_t>(p.rawMah));
            dictNumber32(batteryData, "NominalChargeCapacity", static_cast<uint32_t>(p.fullMah));
            dictNumber32(batteryData, "AppleRawCurrentCapacity", static_cast<uint32_t>(p.rawMah));
            dictNumber32(batteryData, "AppleRawMaxCapacity", static_cast<uint32_t>(p.fullMah));
            dictNumber32(batteryData, "AvgTimeToEmpty", p.toEmpty);
            property("BatteryData", batteryData);
            batteryData->release();
        }

        publishAdapter(p);
        publishTelemetry(p);

        clock_sec_t sec = 0;
        clock_usec_t usec = 0;
        clock_get_calendar_microtime(&sec, &usec);
        if (sec > 0) number32("UpdateTime", sec);
        if (opts.standbyGauge)
            publishStandbyGauge(snap, sec > 0 ? uint64_t(sec) * 1000u + usec / 1000u : 0u, opts.port);

        const bool becameCritical = r.critical && !lastCritical_;
        if (!loggedOnce_ || r.external != lastExternal_ || p.charging != lastCharging_ || r.critical != lastCritical_) {
            IOLog("MuyuPower: battery %lld%%, %d mV, %d mA (%s%s)\n",
                  static_cast<long long>(p.percent), static_cast<int>(p.voltageMv), p.amperageMa,
                  r.external ? (p.charging ? "external, charging" : p.full ? "external, full" : "external, not charging")
                             : "on battery",
                  r.critical ? ", critical" : "");
            loggedOnce_ = true;
            lastExternal_ = r.external;
            lastCharging_ = p.charging;
            lastCritical_ = r.critical;
        }

        if (opts.emergencySleep && becameCritical) {
            if (IOPMrootDomain *root = getPMRootDomain()) {
                root->receivePowerNotification(kIOPMPowerEmergency);
            }
        }
    }

    void markStale(bool disconnected = true)
    {
        // An incomplete PMIC cycle can arrive with the transport still open.
        // Withdraw once, without treating a transient miss as a disconnect or
        // re-arming an already reported critical battery condition.
        if (!disconnected && !telemetryLive_) return;
        telemetryLive_ = false;
        setIsCharging(false);
        // Ref: sqlsec/Snapdragon-Hackintosh 2a97348 (MIT) — withdraw stale current/time readings on disconnect.
        // Ref: onepluspad-2pro-macos v1.0.1 1675322 — clear critical latch on invalidate/wake.
        if (disconnected) lastCritical_ = false;
        setAmperage(0);
        setTimeRemaining(static_cast<int>(muyupower::kTimeUnknown));
        number64("InstantAmperage", 0);
        number32("AvgTimeToEmpty", muyupower::kTimeUnknown);
        number32("AvgTimeToFull", muyupower::kTimeUnknown);
        flag("TelemetryValid", false);
        latestGauge_ = entryGauge_ = resumeGauge_ = {};
        waitingResume_ = false;
        publishAdapter({});
        publishTelemetry({});
        updateStatus();
    }

    void wake()
    {
        lastCritical_ = false;
        ++wakeSequence_;
        entryGauge_ = latestGauge_;
        resumeGauge_ = {};
        waitingResume_ = entryGauge_.epochMs != 0;
    }
};

// XNU's typed allocator emits an unused __zalloc__AppleSmartBattery_ktv__type_name.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-variable"
OSDefineMetaClassAndStructors(AppleSmartBattery, IOPMPowerSource)
#pragma clang diagnostic pop

AppleSmartBattery *gBattery = nullptr;

}  // namespace

namespace muyupower {

bool publishPowerSource(IOService *owner, const MuyuBatterySnapshot &snap, const PublishOptions &opts)
{
    if (!snap.valid || !snap.power.valid) {
        if (gBattery) gBattery->markStale(false);
        return gBattery != nullptr;
    }
    if (!gBattery) {
        if (!owner) return false;
        AppleSmartBattery *b = OSTypeAlloc(AppleSmartBattery);
        if (!b || !b->init()) {
            IOLog("MuyuPower: FAILED to create AppleSmartBattery\n");
            OSSafeReleaseNULL(b);
            return false;
        }
        if (!b->attach(owner)) {
            IOLog("MuyuPower: FAILED to attach AppleSmartBattery\n");
            b->release();
            return false;
        }
        b->apply(snap, opts);
        b->updateStatus();
        gBattery = b;
        b->registerService();
        return true;
    }
    gBattery->apply(snap, opts);
    gBattery->updateStatus();
    return true;
}

void invalidatePowerSource()
{
    if (gBattery) gBattery->markStale();
}

void wakePowerSource()
{
    if (gBattery) gBattery->wake();
}

}  // namespace muyupower
