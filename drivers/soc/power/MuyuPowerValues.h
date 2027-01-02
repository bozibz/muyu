// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++20 battery telemetry mapping, current-sign auto-detection, adapter classification,
// PowerTelemetryData calculation, and low-battery / weak-adapter Reserve policy for Xiaomi Pad 7 Pro (muyu).
// Freestanding: no libc, no locks, no I/O.
#pragma once
#include <stdint.h>
#include "protocol/BatteryBattmgr.h"

namespace muyupower {

constexpr unsigned kTimeUnknown = 65535u;
constexpr int64_t kWarnPercent = 10;
constexpr int64_t kCriticalPercent = 2;
constexpr uint64_t kDrainSettleMs = 30000ULL;
constexpr int32_t kCurrentSignThresholdUa = 50000;  // 50 mA minimum magnitude to infer current sign

enum class AdapterKind : uint8_t {
    None = 0,
    UsbHost,
    UsbCdp,
    Dedicated,
    QuickCharge,
    TypeC,
    UsbPd,
    UsbPdPps,
};

// Describes raw GLINK PbmCurrent polarity (same as Linux power_supply sysfs on muyu: DischargePositive,
// >0 discharging, <0 charging). Default on muyu is 1 (DischargePositive); toMacOsMicroamps() flips to
// AppleSmartBattery convention (+ charging, - discharging) for telemetry and muyu-power-status.
enum class CurrentSignMode : uint8_t {
    Auto = 0,
    DischargePositive = 1,
    ChargePositive = 2,
};

inline const char *currentSignTag(CurrentSignMode mode, bool locked)
{
    switch (mode) {
        case CurrentSignMode::ChargePositive: return "cp";
        case CurrentSignMode::DischargePositive: return "dp";
        case CurrentSignMode::Auto:
        default: return locked ? "auto-l" : "auto-u";
    }
}

struct PortHint {
    bool known = false;
    bool connected = false;
    bool sink = false;
    bool pd = false;
    uint8_t powerMode = 0;  // UCSI PowerMode: 0=none, 1=default, 2=BC, 3=PD, 4=Type-C 1.5A, 5=Type-C 3.0A
    uint8_t partnerType = 0;  // UCSI PartnerType: 1=DFP, 2=UFP, ...
    uint32_t rdo = 0;
    unsigned pdos = 0;
    uint32_t pdo[7] = {};
    uint32_t mv = 0;
    uint32_t ma = 0;
};

struct UsbHvcEntry {
    uint32_t maxMv = 0;
    uint32_t maxMa = 0;
};

constexpr unsigned kMaxHvcEntries = 7u;

// USB PD 3.0 Source_Capabilities decoder (Fixed 00b, Variable 10b, PPS APDO 1100b).
inline unsigned decodeUsbHvcMenu(const uint32_t *pdos, unsigned count,
                                 UsbHvcEntry out[kMaxHvcEntries],
                                 uint32_t selectedObject = 0, uint32_t *selectedIndex = nullptr)
{
    unsigned n = 0;
    if (selectedIndex) *selectedIndex = 0;
    if (!pdos) return 0;
    for (unsigned i = 0; i < count && i < kMaxHvcEntries; ++i) {
        const uint32_t pdo = pdos[i];
        uint32_t mv = 0, ma = 0;
        if ((pdo >> 30) == 0u) {
            mv = ((pdo >> 10) & 0x3ffu) * 50u;
            ma = (pdo & 0x3ffu) * 10u;
        } else if ((pdo >> 30) == 2u) {
            mv = ((pdo >> 20) & 0x3ffu) * 50u;
            ma = (pdo & 0x3ffu) * 10u;
        } else if ((pdo >> 28) == 0xcu) {
            mv = ((pdo >> 17) & 0xffu) * 100u;
            ma = (pdo & 0x7fu) * 50u;
        }
        if (mv && ma) {
            if (selectedIndex && selectedObject == i + 1u) *selectedIndex = n;
            out[n++] = {mv, ma};
        }
    }
    return n;
}

inline int64_t divRoundSigned(int64_t num, int64_t den)
{
    return num >= 0 ? (num + den / 2) / den : (num - den / 2) / den;
}

struct CurrentSignTracker {
    CurrentSignMode mode = CurrentSignMode::Auto;
    bool locked = false;
    bool chargePositive = false;  // false = QTI standard (discharge > 0, charge < 0)

    void configure(CurrentSignMode m)
    {
        mode = m;
        if (m == CurrentSignMode::DischargePositive) {
            locked = true;
            chargePositive = false;
        } else if (m == CurrentSignMode::ChargePositive) {
            locked = true;
            chargePositive = true;
        } else {
            locked = false;
            chargePositive = false;
        }
    }

    void observe(int32_t status, int32_t rawCurrentUa)
    {
        if (mode != CurrentSignMode::Auto || locked) return;
        const int64_t absUa = rawCurrentUa < 0 ? -int64_t(rawCurrentUa) : int64_t(rawCurrentUa);
        if (absUa < kCurrentSignThresholdUa) return;
        // Only infer sign from POWER_SUPPLY_STATUS_DISCHARGING (status == 2): on weak USB ports
        // firmware reports status == 1 (CHARGING) even while the battery suffers net discharge.
        if (status == 2) {  // POWER_SUPPLY_STATUS_DISCHARGING
            chargePositive = rawCurrentUa < 0;
            locked = true;
        }
    }

    // Returns macOS-signed current in uA: positive when charging, negative when discharging.
    int64_t toMacOsMicroamps(int32_t rawCurrentUa) const
    {
        return chargePositive ? int64_t(rawCurrentUa) : -int64_t(rawCurrentUa);
    }

    const char *modeTag() const
    {
        return currentSignTag(mode, locked);
    }
};

struct PowerValues {
    bool valid = false;
    bool installed = false;
    bool online = false;
    bool charging = false;
    bool full = false;
    bool contractKnown = false;
    int64_t percent = 0;
    int64_t fullMah = 0;
    int64_t designMah = 0;
    int64_t rawMah = 0;
    int64_t voltageMv = 0;
    int amperageMa = 0;
    int32_t temperatureCenti = 0;
    bool temperatureValid = false;
    int32_t cycles = -1;
    unsigned toEmpty = kTimeUnknown;
    unsigned toFull = kTimeUnknown;
    uint32_t mv = 0;
    uint32_t ma = 0;
    uint32_t watts = 0;
    AdapterKind adapterKind = AdapterKind::None;
    const char *description = nullptr;
    unsigned hvcCount = 0;
    uint32_t hvcIndex = 0;
    UsbHvcEntry hvcMenu[kMaxHvcEntries] = {};
    uint32_t systemVoltageInMv = 0;
    uint32_t systemCurrentInMa = 0;
    uint64_t systemPowerInMw = 0;
    uint64_t systemLoadMw = 0;
    int64_t batteryPowerMw = 0;
};

inline unsigned firmwareMinutes(bool has, int32_t seconds)
{
    if (!has || seconds <= 0) return kTimeUnknown;
    const uint64_t m = (uint64_t(seconds) + 30u) / 60u;
    return m == 0 ? 1u : m > 65534u ? 65534u : unsigned(m);
}

inline AdapterKind classifyAdapter(const PbmState &b, const PortHint &port, bool contractKnown)
{
    const uint32_t adap = pagani_bm_has(&b, PbmUsbAdapter) ? uint32_t(b.value[PbmUsbAdapter]) : 0;
    const uint32_t real = pagani_bm_has(&b, PbmUsbRealType) ? uint32_t(b.value[PbmUsbRealType]) : 0;
    const uint32_t type = adap ? adap : (pagani_bm_has(&b, PbmUsbType) ? uint32_t(b.value[PbmUsbType]) : 0);

    if (type == 8u || real == 8u) return AdapterKind::UsbPdPps;
    if (contractKnown || (port.known && port.connected && port.sink && port.pd) ||
        type == 6u || type == 7u || type == 17u) {
        return AdapterKind::UsbPd;
    }
    if ((adap >= 0x80u && adap <= 0x82u) || (real >= 0x80u && real <= 0x82u)) return AdapterKind::QuickCharge;
    switch (type) {
        case 2: case 9: return AdapterKind::Dedicated;
        case 3: return AdapterKind::UsbCdp;
        case 5: return AdapterKind::TypeC;
        case 1: return AdapterKind::UsbHost;
        default: break;
    }
    if (port.known && port.connected && port.sink) {
        if (port.powerMode == 4u || port.powerMode == 5u) return AdapterKind::TypeC;
        if (port.powerMode == 2u) return AdapterKind::Dedicated;
    }
    return AdapterKind::UsbHost;
}

inline const char *adapterDescription(AdapterKind k)
{
    switch (k) {
        case AdapterKind::UsbPdPps: return "PD PPS";
        case AdapterKind::UsbPd: return "PD";
        case AdapterKind::QuickCharge: return "QC";
        case AdapterKind::Dedicated: return "USB DCP";
        case AdapterKind::UsbCdp: return "USB CDP";
        case AdapterKind::TypeC: return "USB-C";
        case AdapterKind::UsbHost: return "USB";
        case AdapterKind::None:
        default: return nullptr;
    }
}

inline PowerValues mapPower(const PbmState &b, const PortHint &port, const CurrentSignTracker &sign,
                           bool chargeHoldActive)
{
    PowerValues p = {};
    static const int kRequired[] = {
        PbmStatus, PbmPresent, PbmCapacity, PbmVoltage, PbmCurrent,
        PbmTemperature, PbmDesign, PbmFull, PbmUsbOnline
    };
    for (int f : kRequired) {
        if (!pagani_bm_has(&b, f)) return p;
    }

    const int32_t *v = b.value;
    p.installed = v[PbmPresent] != 0;
    const int32_t rawCap = v[PbmCapacity];
    p.percent = rawCap < 0 ? -1 : rawCap > 10000 ? 100 : (int64_t(rawCap) + 50) / 100;
    p.fullMah = int64_t(v[PbmFull]) / 1000;
    p.designMah = int64_t(v[PbmDesign]) / 1000;
    p.rawMah = (pagani_bm_has(&b, PbmChargeCounter) && v[PbmChargeCounter] >= 0)
                   ? int64_t(v[PbmChargeCounter]) / 1000
                   : (p.percent >= 0 ? (p.fullMah * p.percent) / 100 : -1);
    p.voltageMv = int64_t(v[PbmVoltage]) / 1000;
    p.temperatureCenti = v[PbmTemperature];
    p.temperatureValid = p.temperatureCenti >= -4000 && p.temperatureCenti <= 9000;

    // 1S2P dual-parallel pack on Xiaomi Pad 7 Pro (~8850 mAh combined, single-cell 2.5 V - 4.8 V).
    p.valid = rawCap >= 0 && rawCap <= 10500 &&
              p.percent >= 0 && p.percent <= 100 &&
              p.fullMah >= 2000 && p.fullMah <= 15000 &&
              p.designMah >= 2000 && p.designMah <= 15000 &&
              p.rawMah >= 0 && p.rawMah <= 25000 &&
              p.voltageMv >= 2500 && p.voltageMv <= 4800 &&
              p.temperatureValid;
    if (!p.valid) return p;

    const bool usbOnline = v[PbmUsbOnline] != 0;
    p.online = usbOnline && !(port.known && port.connected && !port.sink);

    const int64_t macOsUa = sign.toMacOsMicroamps(v[PbmCurrent]);
    p.amperageMa = int(divRoundSigned(macOsUa, 1000));

    const int32_t status = v[PbmStatus];
    p.full = p.online && (status == 4 || p.percent >= 100);
    p.charging = p.online && !p.full && (p.amperageMa > 0 || (!chargeHoldActive && status == 1 && p.amperageMa >= 0));

    if (pagani_bm_has(&b, PbmCycles) && v[PbmCycles] >= 0) {
        p.cycles = v[PbmCycles];
    }

    p.toEmpty = p.amperageMa < 0 ? firmwareMinutes(pagani_bm_has(&b, PbmTimeToEmpty) != 0, v[PbmTimeToEmpty]) : kTimeUnknown;
    p.toFull = p.charging ? firmwareMinutes(pagani_bm_has(&b, PbmTimeToFull) != 0, v[PbmTimeToFull]) : kTimeUnknown;

    p.contractKnown = p.online && port.known && port.connected && port.sink && port.pd && (port.mv > 0 && port.ma > 0);
    if (p.online) {
        p.adapterKind = classifyAdapter(b, port, p.contractKnown);
        p.description = adapterDescription(p.adapterKind);
        if (port.pdos > 0) {
            const uint32_t selectedObj = (port.rdo >> 28) & 0xfu;
            p.hvcCount = decodeUsbHvcMenu(port.pdo, port.pdos, p.hvcMenu, selectedObj, &p.hvcIndex);
        }
        if (p.contractKnown) {
            p.mv = port.mv;
            p.ma = port.ma;
        } else {
            const uint32_t vbusMv = (pagani_bm_has(&b, PbmUsbVoltage) && v[PbmUsbVoltage] >= 3500000)
                                        ? uint32_t(v[PbmUsbVoltage] / 1000)
                                        : 5000u;
            uint32_t iclMa = 500u;
            if (pagani_bm_has(&b, PbmUsbCurrentMax) && v[PbmUsbCurrentMax] > 0) {
                iclMa = uint32_t(v[PbmUsbCurrentMax] / 1000);
            } else if (pagani_bm_has(&b, PbmUsbInputLimit) && v[PbmUsbInputLimit] > 0) {
                iclMa = uint32_t(v[PbmUsbInputLimit] / 1000);
            } else if (port.known && port.connected && port.sink) {
                if (port.powerMode == 5u) iclMa = 3000u;
                else if (port.powerMode == 4u) iclMa = 1500u;
            }
            p.mv = vbusMv;
            p.ma = iclMa;
        }
        p.watts = uint32_t((uint64_t(p.mv) * uint64_t(p.ma) + 500000ULL) / 1000000ULL);

        p.systemVoltageInMv = (pagani_bm_has(&b, PbmUsbVoltage) && v[PbmUsbVoltage] > 0)
                                  ? uint32_t(v[PbmUsbVoltage] / 1000)
                                  : 0u;
        // Note: during 2:1 smb1393 charge-pump direct charging, PbmUsbCurrent only meters the PM7550BA
        // buck USBIN (~75 mA); systemLoadMw safely clamps to 0.
        p.systemCurrentInMa = (pagani_bm_has(&b, PbmUsbCurrent) && v[PbmUsbCurrent] > 0)
                                  ? uint32_t(v[PbmUsbCurrent] / 1000)
                                  : 0u;
        p.systemPowerInMw = (uint64_t(p.systemVoltageInMv) * uint64_t(p.systemCurrentInMa) + 500ULL) / 1000ULL;
    }

    p.batteryPowerMw = divRoundSigned(p.voltageMv * int64_t(p.amperageMa), 1000);
    const int64_t loadMw = int64_t(p.systemPowerInMw) - p.batteryPowerMw;
    p.systemLoadMw = loadMw > 0 ? uint64_t(loadMw) : 0ULL;
    return p;
}

struct Reserve {
    bool draining = false;
    uint64_t drainSince = 0;
    bool drawn = false;

    void reset()
    {
        draining = false;
        drainSince = 0;
        drawn = false;
    }
};

struct ReserveView {
    bool external = false;
    bool warn = false;
    bool critical = false;
    unsigned remaining = kTimeUnknown;
};

inline ReserveView reserve(Reserve &r, const PowerValues &p, uint64_t nowMs)
{
    const bool draining = p.online && !p.charging && p.amperageMa < 0;
    if (draining && !r.draining) r.drainSince = nowMs;
    r.draining = draining;
    const bool settled = draining && nowMs >= r.drainSince && (nowMs - r.drainSince >= kDrainSettleMs);
    if (!p.online || p.charging) r.drawn = false;
    else if (settled && p.percent <= kWarnPercent) r.drawn = true;

    ReserveView v;
    v.external = p.online && !r.drawn;
    v.warn = !v.external && p.percent <= kWarnPercent;
    v.critical = p.percent <= kCriticalPercent && (!p.online || settled);
    v.remaining = p.charging ? p.toFull : v.external ? kTimeUnknown : p.toEmpty;
    return v;
}

}  // namespace muyupower
