// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline ASan/UBSan host tests for MuyuPowerValues.h:
// - muyu single-cell 8850 mAh bounds & validation
// - CurrentSignTracker auto-detection (discharge-positive and charge-positive)
// - AdapterKind classification, PowerTelemetryData, Reserve low-battery & weak-adapter policy
#include "MuyuPowerValues.h"
#include <cstdio>
#include <cstring>

static int failures = 0;
#define CHECK(c)                                                        \
    do {                                                                \
        if (!(c)) {                                                     \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);    \
            ++failures;                                                 \
        }                                                               \
    } while (0)

using namespace muyupower;

namespace {

PbmState makeQtiState(int32_t status, int32_t socCenti, int32_t voltUv, int32_t currUa,
                      bool online, int32_t vbusUv = 0, int32_t ibusUa = 0, uint32_t adap = 0)
{
    PbmState b = {};
    pagani_bm_init(&b);
    b.layout = PbmLayoutQti;
    auto set = [&](int f, int32_t val) {
        b.value[f] = val;
        b.valid |= pagani_bm_bit(f);
    };
    set(PbmStatus, status);
    set(PbmPresent, 1);
    set(PbmCapacity, socCenti);
    set(PbmVoltage, voltUv);
    set(PbmCurrent, currUa);
    set(PbmTemperature, 2920);
    set(PbmChargeCounter, 7963000);
    set(PbmDesign, 8850000);
    set(PbmFull, 8700000);
    set(PbmCycles, 15);
    set(PbmTimeToEmpty, 14400);
    set(PbmTimeToFull, 1800);
    set(PbmUsbOnline, online ? 1 : 0);
    if (online) {
        set(PbmUsbVoltage, vbusUv);
        set(PbmUsbCurrent, ibusUa);
        set(PbmUsbAdapter, int32_t(adap));
        set(PbmUsbCurrentMax, 3000000);
        set(PbmUsbInputLimit, 2000000);
    }
    return b;
}

void testMuyuBoundsAndTelemetry()
{
    CurrentSignTracker sign;
    sign.configure(CurrentSignMode::DischargePositive);
    PortHint port;

    // 99% at 4410 mV, 7963 mAh (matches dumpsys-battery.txt), discharging 1200 mA
    PbmState b = makeQtiState(2, 9900, 4410000, 1200000, false);
    PowerValues p = mapPower(b, port, sign, false);
    CHECK(p.valid && p.installed && !p.online && !p.charging);
    CHECK(p.percent == 99 && p.voltageMv == 4410 && p.rawMah == 7963);
    CHECK(p.designMah == 8850 && p.fullMah == 8700 && p.cycles == 15);
    CHECK(p.amperageMa == -1200);
    CHECK(p.toEmpty == 240 && p.toFull == kTimeUnknown);
    CHECK(p.batteryPowerMw == -5292 && p.systemLoadMw == 5292);

    // Out-of-bounds voltage (5200 mV > 4800 mV) rejected
    PbmState badV = makeQtiState(2, 9900, 5200000, 1200000, false);
    CHECK(!mapPower(badV, port, sign, false).valid);

    // Out-of-bounds capacity (16000 mAh > 15000 mAh) rejected
    PbmState badCap = makeQtiState(2, 9900, 4410000, 1200000, false);
    badCap.value[PbmFull] = 16000000;
    CHECK(!mapPower(badCap, port, sign, false).valid);

    // Negative raw SoC (-10 centi-percent) must be rejected before rounding
    PbmState negSoc = makeQtiState(2, -10, 4410000, 1200000, false);
    CHECK(!mapPower(negSoc, port, sign, false).valid);

    // Full-charge overshoot (rawCap=10050 -> clamped 100%, rawMah > fullMah * 1.05, or missing ChargeCounter)
    // must remain valid rather than freezing AppleSmartBattery and disabling policy writes.
    PbmState overFull = makeQtiState(4, 10050, 4450000, 0, true, 9000000, 100000, 6u);
    overFull.value[PbmChargeCounter] = 9500000;  // 9500 mAh vs 8700 mAh full
    PowerValues pOver = mapPower(overFull, port, sign, false);
    CHECK(pOver.valid && pOver.percent == 100 && pOver.rawMah == 9500 && pOver.full);

    PbmState noCc = makeQtiState(2, 5000, 3900000, 500000, false);
    noCc.valid &= ~pagani_bm_bit(PbmChargeCounter);
    PowerValues pNoCc = mapPower(noCc, port, sign, false);
    CHECK(pNoCc.valid && pNoCc.rawMah == 4350);

    // Online must stay true when PbmUsbOnline=1 and UCSI merely reports disconnected/lagging,
    // while explicit OTG sourcing (connected && !sink) suppresses online.
    PortHint ucsiLag;
    ucsiLag.known = true;
    ucsiLag.connected = false;
    ucsiLag.sink = false;
    PbmState usbOn = makeQtiState(1, 5000, 4000000, -1500000, true, 5000000, 1000000, 5u);
    CHECK(mapPower(usbOn, ucsiLag, sign, false).online);
    PortHint otgSrc;
    otgSrc.known = true;
    otgSrc.connected = true;
    otgSrc.sink = false;
    CHECK(!mapPower(usbOn, otgSrc, sign, false).online);

    // Active hold must still report charging=true when real battery net amperage > 0, and false at <= 0.
    CHECK(mapPower(usbOn, port, sign, true).charging);
    PbmState zeroChg = makeQtiState(1, 5000, 4000000, 0, true, 5000000, 200000, 5u);
    CHECK(!mapPower(zeroChg, port, sign, true).charging);
}

void testCurrentSignAutoDetect()
{
    CurrentSignTracker sign;
    sign.configure(CurrentSignMode::Auto);
    PortHint port;

    // Below 50 mA threshold should not lock sign
    sign.observe(2, 20000);
    CHECK(!sign.locked);

    // Weak USB port: status=1 (CHARGING) with positive net discharge current must NOT mis-lock ChargePositive!
    sign.observe(1, 1111000);
    CHECK(!sign.locked && !sign.chargePositive);
    PbmState fastAfterWeak = makeQtiState(1, 5000, 4155000, -9540000, true, 8813000, 75000, 8u);
    PowerValues pFast = mapPower(fastAfterWeak, port, sign, false);
    CHECK(pFast.valid && pFast.charging && pFast.amperageMa == 9540);

    // QTI standard: status=2 (discharging) with positive raw current -> DischargePositive
    sign.observe(2, 2500000);
    CHECK(sign.locked && !sign.chargePositive);
    PbmState b = makeQtiState(1, 6000, 4000000, -2500000, true, 9000000, 1500000, 6u);
    PowerValues p = mapPower(b, port, sign, false);
    CHECK(p.valid && p.charging && p.amperageMa == 2500);

    // Alternate firmware: status=2 (discharging) with negative raw current -> ChargePositive
    CurrentSignTracker sign2;
    sign2.configure(CurrentSignMode::Auto);
    sign2.observe(2, -2500000);
    CHECK(sign2.locked && sign2.chargePositive);
    PbmState b2 = makeQtiState(1, 6000, 4000000, 2500000, true, 9000000, 1500000, 6u);
    PowerValues p2 = mapPower(b2, port, sign2, false);
    CHECK(p2.valid && p2.charging && p2.amperageMa == 2500);
}

void testAdapterClassificationAndHvc()
{
    CurrentSignTracker sign;
    sign.configure(CurrentSignMode::DischargePositive);
    PortHint port;
    port.known = true;
    port.connected = true;
    port.sink = true;
    port.pd = true;
    port.powerMode = 3u;
    port.rdo = 2u << 28;
    port.pdos = 3u;
    port.pdo[0] = (100u << 10) | 300u;                    // 5V 3A
    port.pdo[1] = (180u << 10) | 300u;                    // 9V 3A
    port.pdo[2] = (0xcu << 28) | (110u << 17) | (33u << 8) | 80u; // PPS 3.3-11V 4A
    port.mv = 9000;
    port.ma = 3000;

    PbmState b = makeQtiState(1, 7500, 4100000, -4000000, true, 9000000, 2200000, 6u);
    PowerValues p = mapPower(b, port, sign, false);
    CHECK(p.valid && p.online && p.contractKnown);
    CHECK(p.adapterKind == AdapterKind::UsbPd);
    CHECK(std::strcmp(p.description, "PD") == 0);
    CHECK(p.watts == 27 && p.hvcCount == 3u && p.hvcIndex == 1u);
    CHECK(p.systemVoltageInMv == 9000 && p.systemCurrentInMa == 2200 && p.systemPowerInMw == 19800);
    CHECK(p.batteryPowerMw == 16400 && p.systemLoadMw == 3400);

    // QuickCharge via USB_ADAP_TYPE 0x81 without PD
    PortHint noPd;
    PbmState bQc = makeQtiState(1, 7500, 4100000, -3000000, true, 9000000, 1800000, 0x81u);
    PowerValues pQc = mapPower(bQc, noPd, sign, false);
    CHECK(pQc.adapterKind == AdapterKind::QuickCharge && std::strcmp(pQc.description, "QC") == 0);

    // PD PPS (type=8) stays UsbPdPps even with port.pd=true and QC real_type=0x81
    PbmState bPps = makeQtiState(1, 7500, 4100000, -4000000, true, 9000000, 2200000, 8u);
    bPps.value[PbmUsbRealType] = 0x81;
    bPps.valid |= pagani_bm_bit(PbmUsbRealType);
    PowerValues pPps = mapPower(bPps, port, sign, false);
    CHECK(pPps.adapterKind == AdapterKind::UsbPdPps && std::strcmp(pPps.description, "PD PPS") == 0);

    // USB PD (type=6) is not downgraded to QuickCharge by PbmUsbRealType=0x81
    PbmState bPdQc = makeQtiState(1, 7500, 4100000, -4000000, true, 9000000, 2200000, 6u);
    bPdQc.value[PbmUsbRealType] = 0x81;
    bPdQc.valid |= pagani_bm_bit(PbmUsbRealType);
    PowerValues pPdQc = mapPower(bPdQc, noPd, sign, false);
    CHECK(pPdQc.adapterKind == AdapterKind::UsbPd && std::strcmp(pPdQc.description, "PD") == 0);
}

void testReserveWeakAdapterAndCritical()
{
    Reserve r;
    PowerValues p = {};
    p.valid = true;
    p.percent = 10;
    p.online = true;
    p.charging = false;
    p.amperageMa = -500;
    p.toEmpty = 45;
    p.toFull = kTimeUnknown;

    // Below 30 s drain settle: still reported as external power
    ReserveView v = reserve(r, p, 1000ULL);
    CHECK(v.external && !v.warn && !v.critical);
    v = reserve(r, p, 30999ULL);
    CHECK(v.external && !v.warn);

    // At 30 s drain settle: drops external and warns
    v = reserve(r, p, 31000ULL);
    CHECK(!v.external && v.warn && !v.critical && v.remaining == 45u);

    // Critical at <= 2% on battery (immediate)
    r.reset();
    p.online = false;
    p.percent = 2;
    v = reserve(r, p, 40000ULL);
    CHECK(!v.external && v.warn && v.critical);
}

void testStage1WeakHostPortReplay()
{
    // Stage 1 live wire values: uon=1, st=1 (Charging), ibat=+1111000 (DischargePositive),
    // vbus=5079 mV, icl=1200 mA, uadap=6 (USB PD), 43%, 3834 mV, 30.4 C, 70 cycles.
    CurrentSignTracker sign;
    sign.configure(CurrentSignMode::Auto);
    sign.observe(2, 330000);  // Stage 1 cycle 2: st=2, ibat=+330000 -> DischargePositive locked
    CHECK(sign.locked && !sign.chargePositive);

    PortHint port;
    PbmState b = makeQtiState(1, 4300, 3834000, 1111000, true, 5079000, 541000, 6u);
    b.value[PbmChargeCounter] = 3381000;
    b.value[PbmFull] = 8221000;
    b.value[PbmTemperature] = 3040;
    b.value[PbmCycles] = 70;
    b.value[PbmUsbCurrentMax] = 1200000;
    b.value[PbmUsbInputLimit] = 1200000;

    PowerValues p = mapPower(b, port, sign, false);
    CHECK(p.valid && p.online && !p.charging && p.amperageMa == -1111);
    CHECK(p.percent == 43 && p.voltageMv == 3834 && p.cycles == 70);

    // Reserve should treat net drain at <= 10% as draining and warn after 30 s settle.
    Reserve r;
    p.percent = 10;
    ReserveView rv = reserve(r, p, 1000ULL);
    CHECK(rv.external && !rv.warn);
    rv = reserve(r, p, 31000ULL);
    CHECK(!rv.external && rv.warn);
}

void testMuyuDischargePositiveRegression()
{
    // Live winZ6 (sign=cp) and stock Android power_supply current_now proof:
    // On muyu (SM8635 battmgr), rawCurrentUa is DischargePositive (>0 discharging, <0 charging),
    // matching Linux sysfs current_now (-540 mA charging, +106 mA discharging).
    // toMacOsMicroamps() converts it to AppleSmartBattery convention (+ charging, - discharging).
    CurrentSignTracker dp;
    dp.configure(CurrentSignMode::DischargePositive);
    CHECK(dp.locked && !dp.chargePositive && std::strcmp(dp.modeTag(), "dp") == 0);

    CurrentSignTracker cp;
    cp.configure(CurrentSignMode::ChargePositive);
    CHECK(cp.locked && cp.chargePositive && std::strcmp(cp.modeTag(), "cp") == 0);

    CurrentSignTracker autoSign;
    autoSign.configure(CurrentSignMode::Auto);
    CHECK(!autoSign.locked && std::strcmp(autoSign.modeTag(), "auto-u") == 0);
    autoSign.observe(2, 505000);
    CHECK(autoSign.locked && !autoSign.chargePositive && std::strcmp(autoSign.modeTag(), "auto-l") == 0);

    PortHint port;
    // winZ6 boot storm (99/100/100% CPU, soc=79.2 C): raw=+1050 mA @ 4416 mV, SystemPowerIn=5556 mW.
    // DischargePositive gives SystemLoad=10,193 mW; wrong ChargePositive gave impossible 919 mW.
    PbmState storm = makeQtiState(1, 9900, 4416000, 1050000, true, 5051000, 1100000, 6u);
    PowerValues pStorm = mapPower(storm, port, dp, false);
    CHECK(pStorm.valid && pStorm.online && !pStorm.charging);
    CHECK(pStorm.amperageMa == -1050 && pStorm.batteryPowerMw == -4637);
    CHECK(pStorm.systemPowerInMw == 5556 && pStorm.systemLoadMw == 10193);

    PowerValues pStormWrong = mapPower(storm, port, cp, false);
    CHECK(pStormWrong.amperageMa == 1050 && pStormWrong.batteryPowerMw == 4637);
    CHECK(pStormWrong.systemLoadMw == 919);

    // BL=0.85 -> BL=0.15 step (DischargePositive raw):
    // BL=0.85: raw=+505 mA @ 4413 mV, SystemPowerIn=5556 mW -> SystemLoad=7785 mW.
    PbmState bright = makeQtiState(1, 9900, 4413000, 505000, true, 5051000, 1100000, 6u);
    PowerValues pBright = mapPower(bright, port, dp, false);
    CHECK(pBright.valid && pBright.online && !pBright.charging);
    CHECK(pBright.amperageMa == -505 && pBright.batteryPowerMw == -2229);
    CHECK(pBright.systemPowerInMw == 5556 && pBright.systemLoadMw == 7785);

    // BL=0.15: raw=-542 mA @ 4430 mV (+17 mV), SystemPowerIn=5559 mW -> SystemLoad=3158 mW.
    PbmState dim = makeQtiState(1, 9900, 4430000, -542000, true, 5054000, 1100000, 6u);
    PowerValues pDim = mapPower(dim, port, dp, false);
    CHECK(pDim.valid && pDim.online && pDim.charging);
    CHECK(pDim.amperageMa == 542 && pDim.batteryPowerMw == 2401);
    CHECK(pDim.systemPowerInMw == 5559 && pDim.systemLoadMw == 3158);

    // Physical sanity: dimming 70% must strictly lower SystemLoad and raise terminal voltage.
    CHECK(pDim.systemLoadMw < pBright.systemLoadMw);
    CHECK(pDim.voltageMv > pBright.voltageMv);

    // Confirm inverted ChargePositive reproduced the impossible sign-flip (3327 vs 7960 mW).
    PowerValues pBrightInv = mapPower(bright, port, cp, false);
    PowerValues pDimInv = mapPower(dim, port, cp, false);
    CHECK(pBrightInv.amperageMa == 505 && pBrightInv.systemLoadMw == 3327);
    CHECK(pDimInv.amperageMa == -542 && pDimInv.systemLoadMw == 7960);
    CHECK(pDimInv.systemLoadMw > pBrightInv.systemLoadMw);
}

}  // namespace

int main()
{
    testMuyuBoundsAndTelemetry();
    testCurrentSignAutoDetect();
    testAdapterClassificationAndHvc();
    testReserveWeakAdapterAndCritical();
    testStage1WeakHostPortReplay();
    testMuyuDischargePositiveRegression();
    if (failures) {
        std::printf("power_values_host: %d FAILURE(S)\n", failures);
        return 1;
    }
    std::printf("power_values_host: all passed\n");
    return 0;
}
