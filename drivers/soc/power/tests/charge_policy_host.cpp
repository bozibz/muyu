// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline ASan/UBSan host tests for MuyuChargePolicy.h:
// - Read-only mode and unverified layout produce zero writes
// - 80%/75% hysteresis charge hold & resume
// - Charge current cap clamping (500..12300 mA)
// - USB input suspend (0 / 0xffffffff)
// - Per-lever 4000 ms retry backoff on refusal/timeout
// - Shutdown restore of modified levers
#include "MuyuChargePolicy.h"
#include <cstdio>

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

PbmState makeValidQti(int32_t socPct, int32_t baselineLimUa = 8000000, int32_t maxLimUa = 12300000)
{
    PbmState b;
    pagani_bm_init(&b);
    b.layout = PbmLayoutQti;
    b.cycles_done = 1;
    b.value[PbmChargeLimit] = baselineLimUa;
    b.valid |= pagani_bm_bit(PbmChargeLimit);
    b.value[PbmChargeLimitMax] = maxLimUa;
    b.valid |= pagani_bm_bit(PbmChargeLimitMax);
    b.value[PbmCapacity] = socPct * 100;
    b.valid |= pagani_bm_bit(PbmCapacity);
    return b;
}

PowerValues makeValidPower(int64_t socPct)
{
    PowerValues pv;
    pv.valid = true;
    pv.installed = true;
    pv.online = true;
    pv.percent = socPct;
    return pv;
}

void testReadOnlyAndUnverifiedGates()
{
    MuyuChargePolicy pol;
    pol.cfg.activeMode = false;
    pol.cfg.chargeLimitPct = 80u;
    pol.cfg.inputSuspend = true;
    PbmState b = makeValidQti(85);
    PowerValues pv = makeValidPower(85);
    pol.evaluate(b, pv, 1000ULL);
    CHECK(b.queued == 0u && !pol.inFlight);

    // Active mode with layout_assumed = 1 must also refuse writes
    pol.resetAll();
    pol.cfg.activeMode = true;
    pol.cfg.chargeLimitPct = 80u;
    b.layout_assumed = 1;
    pol.evaluate(b, pv, 1000ULL);
    CHECK(b.queued == 0u && !pol.inFlight);
}

void testHysteresisAndRestore()
{
    MuyuChargePolicy pol;
    pol.cfg.activeMode = true;
    pol.cfg.chargeLimitPct = 80u;

    PbmState b = makeValidQti(78, 8000000, 12300000);
    // Below 80%: baseline captured, no unnecessary write
    pol.evaluate(b, makeValidPower(78), 1000ULL);
    CHECK(pol.baselineCaptured && pol.baselineChargeLimitUa == 8000000u);
    CHECK(!pol.holdActive && b.queued == 0u);

    // Hits 80%: enters hold and queues 0 uA write
    pol.evaluate(b, makeValidPower(80), 2000ULL);
    CHECK(pol.holdActive && pol.inFlight && b.queued == 1u);
    CHECK(b.queue[0].opcode == PBM_OP_BATTERY_SET && b.queue[0].property == PbmPropChargeControlLimit && b.queue[0].value == 0u);

    uint8_t req[PBM_REQUEST_BYTES];
    CHECK(pagani_bm_next(&b, req) == 24u);
    pol.onWriteFinished(kLeverChargeLimit, 0u, 0, 2050ULL);
    b.set_in_flight = 0;
    b.queued = 0;
    CHECK(pol.modifiedChargeLimit && pol.appliedChargeLimitUa == 0u);

    // Drops to 76% (above 75% resume threshold): stays held
    pol.evaluate(b, makeValidPower(76), 3000ULL);
    CHECK(pol.holdActive && b.queued == 0u);

    // Drops to 75%: exits hold and restores baseline 8000000 uA
    pol.evaluate(b, makeValidPower(75), 4000ULL);
    CHECK(!pol.holdActive && pol.inFlight && b.queued == 1u);
    CHECK(b.queue[0].value == 8000000u);
    CHECK(pagani_bm_next(&b, req) == 24u);
    pol.onWriteFinished(kLeverChargeLimit, 8000000u, 0, 4050ULL);
    b.set_in_flight = 0;
    CHECK(!pol.modifiedChargeLimit && pol.appliedChargeLimitUa == 8000000u);

    // Charge cap (3000 mA) + stop restore
    pol.cfg.chargeCapMa = 3000u;
    pol.evaluate(b, makeValidPower(60), 5000ULL);
    CHECK(pol.inFlight && b.queue[0].value == 3000000u);
    CHECK(pagani_bm_next(&b, req) == 24u);
    pol.onWriteFinished(kLeverChargeLimit, 3000000u, 0, 5050ULL);
    b.set_in_flight = 0;
    CHECK(pol.modifiedChargeLimit);

    pol.stopping = true;
    pol.evaluate(b, makeValidPower(60), 6000ULL);
    CHECK(pol.inFlight && b.queue[0].value == 8000000u);
}

void testInputSuspendAndBackoff()
{
    MuyuChargePolicy pol;
    pol.cfg.activeMode = true;
    pol.cfg.inputSuspend = true;

    PbmState b = makeValidQti(50);
    PowerValues pv = makeValidPower(50);
    pol.evaluate(b, pv, 1000ULL);
    CHECK(pol.inFlight && pol.inFlightLever == kLeverInputLimit && b.queue[0].value == 0u);

    uint8_t req[PBM_REQUEST_BYTES];
    CHECK(pagani_bm_next(&b, req) == 24u);
    // Simulate firmware refusal (-5) -> 4000 ms backoff
    pol.onWriteFinished(kLeverInputLimit, 0u, -5, 1100ULL);
    b.set_in_flight = 0;
    CHECK(pol.writesRefused == 1u && pol.inputRetryAtMs == 5100ULL);

    pol.evaluate(b, pv, 5099ULL);
    CHECK(b.queued == 0u);
    pol.evaluate(b, pv, 5100ULL);
    CHECK(b.queued == 1u && b.queue[0].value == 0u);

    CHECK(pagani_bm_next(&b, req) == 24u);
    pol.onWriteFinished(kLeverInputLimit, 0u, 0, 5150ULL);
    b.set_in_flight = 0;
    CHECK(pol.modifiedInputLimit && pol.appliedInputLimitUa == 0u);

    // Stop restores 0xffffffff
    pol.stopping = true;
    pol.evaluate(b, pv, 6000ULL);
    CHECK(pol.inFlight && b.queue[0].opcode == PBM_OP_USB_SET && b.queue[0].value == kInputLimitUnrestricted);
}

void testThermalIndexModeMuyu()
{
    MuyuChargePolicy pol;
    pol.cfg.activeMode = true;
    pol.cfg.chargeLimitPct = 80u;

    // Stage 1 muyu live values: clim=0, clmax=15 (thermal index 0..15)
    PbmState b = makeValidQti(78, 0, 15);
    pol.evaluate(b, makeValidPower(78), 1000ULL);
    CHECK(pol.baselineCaptured && pol.thermalIndexMode);
    CHECK(pol.baselineChargeLimitUa == 0u && pol.baselineMaxUa == 15u);
    CHECK(!pol.holdActive && b.queued == 0u);

    // Hit 80%: enters hold and writes thermal level 15 (minimum 500 mA)
    pol.evaluate(b, makeValidPower(80), 2000ULL);
    CHECK(pol.holdActive && pol.inFlight && b.queued == 1u);
    CHECK(b.queue[0].opcode == PBM_OP_BATTERY_SET && b.queue[0].property == PbmPropChargeControlLimit && b.queue[0].value == 15u);
    uint8_t req[PBM_REQUEST_BYTES];
    CHECK(pagani_bm_next(&b, req) == 24u);
    pol.onWriteFinished(kLeverChargeLimit, 15u, 0, 2050ULL);
    b.set_in_flight = 0;
    b.queued = 0;
    CHECK(pol.modifiedChargeLimit && pol.appliedChargeLimitUa == 15u);

    // Drop to 75%: resumes and restores baseline 0 (unthrottled)
    pol.evaluate(b, makeValidPower(75), 3000ULL);
    CHECK(!pol.holdActive && pol.inFlight && b.queued == 1u);
    CHECK(b.queue[0].value == 0u);
    CHECK(pagani_bm_next(&b, req) == 24u);
    pol.onWriteFinished(kLeverChargeLimit, 0u, 0, 3050ULL);
    b.set_in_flight = 0;
    CHECK(!pol.modifiedChargeLimit && pol.appliedChargeLimitUa == 0u);

    // Charge cap 3000 mA -> index 10; 5000 mA -> index 7
    pol.cfg.chargeCapMa = 3000u;
    pol.evaluate(b, makeValidPower(60), 4000ULL);
    CHECK(pol.inFlight && b.queue[0].value == 10u);
    CHECK(pagani_bm_next(&b, req) == 24u);
    pol.onWriteFinished(kLeverChargeLimit, 10u, 0, 4050ULL);
    b.set_in_flight = 0;

    pol.cfg.chargeCapMa = 5000u;
    pol.evaluate(b, makeValidPower(60), 5000ULL);
    CHECK(pol.inFlight && b.queue[0].value == 7u);
    CHECK(pagani_bm_next(&b, req) == 24u);
    pol.onWriteFinished(kLeverChargeLimit, 7u, 0, 5050ULL);
    b.set_in_flight = 0;
    CHECK(pol.modifiedChargeLimit);

    // Stop restores baseline index 0
    pol.stopping = true;
    pol.evaluate(b, makeValidPower(60), 6000ULL);
    CHECK(pol.inFlight && b.queue[0].value == 0u);
}

void testLiftInheritedInputCap()
{
    MuyuChargePolicy pol;
    pol.cfg.activeMode = true;

    // Offline (uon=0, icl=0) must not emit USB_SET
    PbmState b = makeValidQti(50, 0, 15);
    b.value[PbmUsbInputLimit] = 0;
    b.valid |= pagani_bm_bit(PbmUsbInputLimit);
    PowerValues pv = makeValidPower(50);
    pv.online = false;
    pol.evaluate(b, pv, 1000ULL);
    CHECK(b.queued == 0u && !pol.inFlight);

    // Online with inherited 1200000 uA (1.2 A) cap -> lifts once to 0xffffffff
    pv.online = true;
    b.value[PbmUsbInputLimit] = 1200000;
    pol.evaluate(b, pv, 2000ULL);
    CHECK(pol.inFlight && pol.inFlightLever == kLeverInputLimit && b.queued == 1u);
    CHECK(b.queue[0].opcode == PBM_OP_USB_SET && b.queue[0].property == PbmPropUsbInputLimit &&
          b.queue[0].value == kInputLimitUnrestricted);

    uint8_t req[PBM_REQUEST_BYTES];
    CHECK(pagani_bm_next(&b, req) == 24u);
    pol.onWriteFinished(kLeverInputLimit, kInputLimitUnrestricted, 0, 2050ULL);
    b.set_in_flight = 0;
    b.queued = 0;
    CHECK(pol.inputKnown && pol.appliedInputLimitUa == kInputLimitUnrestricted && !pol.modifiedInputLimit);

    // Even if firmware readback stays 1200000, policy must not loop-write in the same online session
    pol.evaluate(b, pv, 3000ULL);
    CHECK(b.queued == 0u && !pol.inFlight);

    // Unplugging resets inputKnown; replugging with 1200000 lifts again
    pv.online = false;
    b.value[PbmUsbInputLimit] = 0;
    pol.evaluate(b, pv, 4000ULL);
    CHECK(!pol.inputKnown && b.queued == 0u);

    // Replugging with >= 2A inherited cap (e.g. 2000000 or 3000000 uA) must also lift to 0xffffffff
    pv.online = true;
    b.value[PbmUsbInputLimit] = 2000000;
    pol.evaluate(b, pv, 5000ULL);
    CHECK(pol.inFlight && pol.inFlightLever == kLeverInputLimit && b.queued == 1u);
    CHECK(b.queue[0].value == kInputLimitUnrestricted);
}

void testLiftInheritedThermalThrottleAndLimitRange()
{
    CHECK(MuyuChargePolicy::validLimitPct(0u));
    CHECK(MuyuChargePolicy::validLimitPct(20u));
    CHECK(MuyuChargePolicy::validLimitPct(40u));
    CHECK(MuyuChargePolicy::validLimitPct(99u));
    CHECK(!MuyuChargePolicy::validLimitPct(19u));
    CHECK(!MuyuChargePolicy::validLimitPct(100u));

    // Booting in thermalIndexMode (clmax=15) with warm inherited prop 10 = 10 (3000 mA)
    // must keep baseline=0 and actively clear prop 10 to 0.
    MuyuChargePolicy pol;
    pol.cfg.activeMode = true;
    PbmState b = makeValidQti(50, 10, 15);
    PowerValues pv = makeValidPower(50);

    pol.evaluate(b, pv, 1000ULL);
    CHECK(pol.baselineCaptured && pol.thermalIndexMode && pol.baselineChargeLimitUa == 0u);
    CHECK(pol.inFlight && pol.inFlightLever == kLeverChargeLimit && b.queued == 1u);
    CHECK(b.queue[0].opcode == PBM_OP_BATTERY_SET && b.queue[0].property == PbmPropChargeControlLimit &&
          b.queue[0].value == 0u);

    uint8_t req[PBM_REQUEST_BYTES];
    CHECK(pagani_bm_next(&b, req) == PBM_REQUEST_BYTES);
    pol.onWriteFinished(kLeverChargeLimit, 0u, 0, 1020ULL);
    b.set_in_flight = 0;
    b.queued = 0;
    CHECK(pol.appliedChargeLimitUa == 0u && !pol.modifiedChargeLimit);
}

void testXmFastChargeUnlock()
{
    // PbmLayoutOplus must refuse PBM_OP_XM_SET
    PbmState oplus = makeValidQti(50, 0, 15);
    oplus.layout = PbmLayoutOplus;
    CHECK(pagani_bm_set(&oplus, PBM_OP_XM_SET, PbmPropXmAuthentic, 1u, kLeverXmAuthentic) == -2);

    MuyuChargePolicy pol;
    pol.cfg.activeMode = true;
    pol.cfg.xmFastChargeUnlock = true;

    PbmState b = makeValidQti(50, 0, 15);
    PowerValues pv = makeValidPower(50);
    pv.online = true;
    pv.adapterKind = AdapterKind::UsbPd;
    PortHint port;
    port.known = true;
    port.connected = true;
    port.sink = true;
    port.pd = true;
    port.powerMode = 3u;
    port.partnerType = 1u;  // DFP

    uint8_t req[PBM_VDM_REQUEST_BYTES];
    auto finish24 = [&](PolicyLever lever, uint32_t expectProp, uint32_t expectVal, uint64_t t, int32_t res = 0) {
        CHECK(pol.inFlight && pol.inFlightLever == lever && b.queued == 1u);
        CHECK(b.queue[0].opcode == PBM_OP_XM_SET && b.queue[0].property == expectProp && b.queue[0].value == expectVal);
        CHECK(pagani_bm_next(&b, req) == PBM_REQUEST_BYTES);
        pol.onWriteFinished(lever, expectVal, res, t);
        b.set_in_flight = 0;
        b.queued = 0;
    };

    // 1. Primary + slave authentic=1
    pol.evaluate(b, pv, port, 1000ULL);
    finish24(kLeverXmAuthentic, PbmPropXmAuthentic, 1u, 1050ULL);
    pol.evaluate(b, pv, port, 1100ULL);
    finish24(kLeverXmSlaveAuthentic, PbmPropXmSlaveAuthentic, 1u, 1150ULL);
    CHECK(pol.xmAuthenticSent && pol.xmSlaveAuthenticSent);

    // 2. 5V-only / pre-PD (pdo2 == 0) stays Idle without DR_SWAP or VDM; once pdo2 != 0, starts DR_SWAP seamlessly
    b.value[PbmXmPdo2] = 0;
    b.valid |= pagani_bm_bit(PbmXmPdo2);
    pol.evaluate(b, pv, port, 1200ULL);
    CHECK(!pol.takeDrSwapToHost() && pol.vdmStage == XmVdmStage::Idle && b.queued == 0u);

    // Unplug resets vdmStage to Idle while keeping auth flags
    pv.online = false;
    pol.evaluate(b, pv, port, 1300ULL);
    CHECK(pol.xmAuthenticSent && pol.xmSlaveAuthenticSent && pol.vdmStage == XmVdmStage::Idle);

    // 3. Delayed PD negotiation: starts at pdo2 == 0, then updates to pdo2 != 0 without unplugging
    pv.online = true;
    b.value[PbmXmPdo2] = 0;
    pol.evaluate(b, pv, port, 1500ULL);
    CHECK(!pol.takeDrSwapToHost() && pol.vdmStage == XmVdmStage::Idle && b.queued == 0u);

    // 4. Xiaomi fast charger (pdo2 != 0, DFP partner, SVID=0x2717): DR_SWAP -> 10-step VDM
    b.value[PbmXmPdo2] = 0x0002d12c;
    pol.evaluate(b, pv, port, 2000ULL);
    CHECK(pol.takeDrSwapToHost() && pol.vdmStage == XmVdmStage::WaitDrSwap && b.queued == 0u);

    pol.evaluate(b, pv, port, 2600ULL);
    CHECK(pol.vdmStage == XmVdmStage::CheckSvid && pol.takeNeedRefresh() && b.queued == 0u);

    b.value[PbmXmAdapterSvid] = 0x2717;
    b.valid |= pagani_bm_bit(PbmXmAdapterSvid);
    uint64_t t = 2850ULL;
    pol.evaluate(b, pv, port, t);
    finish24(kLeverXmVdm, PbmPropXmVerifyProcess, 1u, t + 10);

    t += 60ULL;
    pol.evaluate(b, pv, port, t);
    finish24(kLeverXmVdm, PbmPropXmVdmCmd1, 0u, t + 10);

    t += 90ULL;
    pol.evaluate(b, pv, port, t);
    finish24(kLeverXmVdm, PbmPropXmVdmCmd2, 0u, t + 10);

    t += 90ULL;
    pol.evaluate(b, pv, port, t);
    finish24(kLeverXmVdm, PbmPropXmVdmCmd3, 0u, t + 10);

    // 32B SESSION_SEED
    t += 90ULL;
    pol.evaluate(b, pv, port, t);
    CHECK(pol.inFlight && pol.inFlightLever == kLeverXmVdm && b.queued == 1u);
    CHECK(b.queue[0].is_vdm_blob == 1 && b.queue[0].property == PbmPropXmVdmSeed);
    CHECK(pagani_bm_next(&b, req) == PBM_VDM_REQUEST_BYTES);
    pol.onWriteFinished(kLeverXmVdm, 0u, 0, t + 10);
    b.set_in_flight = 0;
    b.queued = 0;

    // 32B RANDOM
    t += 260ULL;
    pol.evaluate(b, pv, port, t);
    CHECK(pol.inFlight && pol.inFlightLever == kLeverXmVdm && b.queued == 1u);
    CHECK(b.queue[0].is_vdm_blob == 1 && b.queue[0].property == PbmPropXmVdmRandom);
    CHECK(pagani_bm_next(&b, req) == PBM_VDM_REQUEST_BYTES);
    pol.onWriteFinished(kLeverXmVdm, 0u, 0, t + 10);
    b.set_in_flight = 0;
    b.queued = 0;

    t += 310ULL;
    pol.evaluate(b, pv, port, t);
    finish24(kLeverXmVdm, PbmPropXmVdmRemoveComp, 1u, t + 10);

    t += 90ULL;
    pol.evaluate(b, pv, port, t);
    finish24(kLeverXmVdm, PbmPropXmVdmVerify, 1u, t + 10);

    t += 110ULL;
    pol.evaluate(b, pv, port, t);
    finish24(kLeverXmVdm, PbmPropXmVerifyProcess, 0u, t + 10);

    t += 60ULL;
    pol.evaluate(b, pv, port, t);
    finish24(kLeverXmPdVerified, PbmPropXmPdVerified, 1u, t + 10);
    CHECK(pol.vdmStage == XmVdmStage::Done && pol.xmPdVerifiedSent);

    // 5. Non-Xiaomi PD charger (svid=0 after 5 checks) skips VDM and sets pd_verifed=1
    pv.online = false;
    pol.evaluate(b, pv, port, t + 100);
    pv.online = true;
    b.value[PbmXmAdapterSvid] = 0;
    port.partnerType = 2u;  // already UFP, no DR_SWAP needed
    t += 200ULL;
    for (int i = 0; i < 5; ++i) {
        pol.evaluate(b, pv, port, t);
        CHECK(pol.vdmStage == XmVdmStage::CheckSvid && pol.takeNeedRefresh() && b.queued == 0u);
        t += 400ULL;
    }
    pol.evaluate(b, pv, port, t);
    finish24(kLeverXmPdVerified, PbmPropXmPdVerified, 1u, t + 10);
    CHECK(pol.vdmStage == XmVdmStage::Done && pol.xmPdVerifiedSent);
}

void testXmVdmErrorRecoveryAndBackoff()
{
    MuyuChargePolicy pol;
    pol.cfg.activeMode = true;
    pol.cfg.xmFastChargeUnlock = true;
    pol.xmAuthenticSent = true;
    pol.xmSlaveAuthenticSent = true;
    pol.vdmStage = XmVdmStage::Cmd2;
    pol.xmNextStepMs = 1000ULL;

    PbmState b = makeValidQti(50, 0, 15);
    PowerValues pv = makeValidPower(50);
    pv.online = true;
    pv.adapterKind = AdapterKind::UsbPdPps;
    PortHint port;

    uint8_t req[PBM_VDM_REQUEST_BYTES];
    uint64_t t = 1000ULL;
    for (uint8_t err = 1u; err <= kMaxXmVdmErrors; ++err) {
        pol.evaluate(b, pv, port, t);
        CHECK(pol.inFlight && pol.inFlightLever == kLeverXmVdm && b.queued == 1u);
        CHECK(b.queue[0].property == PbmPropXmVdmCmd2);
        CHECK(pagani_bm_next(&b, req) == PBM_REQUEST_BYTES);
        pol.onWriteFinished(kLeverXmVdm, 0u, -5, t + 10ULL);
        b.set_in_flight = 0;
        b.queued = 0;
        CHECK(pol.xmNextStepMs == 0ULL);
        if (err < kMaxXmVdmErrors) {
            CHECK(pol.xmRetryAtMs == t + 10ULL + kRetryBackoffMs && pol.vdmStage == XmVdmStage::Cmd2);
            t += 10ULL + kRetryBackoffMs;
        }
    }
    // After 3 errors in Cmd2, cleans up via VerifyProcEnd (verify_process=0) and completes at Done.
    CHECK(pol.vdmStage == XmVdmStage::VerifyProcEnd && pol.xmVdmAbortAfterCleanup && pol.xmRetryAtMs == 0ULL);
    pol.evaluate(b, pv, port, t + 20ULL);
    CHECK(pol.inFlight && pol.inFlightLever == kLeverXmVdm && b.queued == 1u);
    CHECK(b.queue[0].property == PbmPropXmVerifyProcess && b.queue[0].value == 0u);
    CHECK(pagani_bm_next(&b, req) == PBM_REQUEST_BYTES);
    pol.onWriteFinished(kLeverXmVdm, 0u, 0, t + 30ULL);
    b.set_in_flight = 0;
    b.queued = 0;
    CHECK(pol.vdmStage == XmVdmStage::Done && !pol.xmVdmAbortAfterCleanup && !pol.xmPdVerifiedSent);
}

void testMidVdmStopCleanupAndNextWake()
{
    MuyuChargePolicy pol;
    pol.cfg.activeMode = true;
    pol.cfg.xmFastChargeUnlock = true;
    pol.xmAuthenticSent = true;
    pol.xmSlaveAuthenticSent = true;
    pol.vdmStage = XmVdmStage::Cmd2;
    pol.xmNextStepMs = 1500ULL;

    PbmState b = makeValidQti(50, 0, 15);
    PowerValues pv = makeValidPower(50);
    pv.online = true;
    pv.adapterKind = AdapterKind::UsbPd;
    pol.observeBaseline(b, pv);
    CHECK(pol.baselineCaptured);

    // Must not busy-spin if adapter kind drops away from PD during VDM.
    pv.adapterKind = AdapterKind::TypeC;
    CHECK(pol.nextWakeMs(b, pv, 2000ULL) == 0ULL);

    // Stopping mid-VDM session requires restore write, wakes immediately, and emits verify_process=0.
    pv.adapterKind = AdapterKind::UsbPd;
    pol.vdmStage = XmVdmStage::Cmd4Seed;
    pol.xmNextStepMs = 2500ULL;
    pol.stopping = true;
    CHECK(pol.vdmSessionActive());
    CHECK(pol.needsRestoreWrite());
    CHECK(pol.nextWakeMs(b, pv, 2100ULL) == 2100ULL);

    pol.evaluate(b, pv, PortHint{}, 2100ULL);
    CHECK(pol.inFlight && pol.inFlightLever == kLeverXmVdm && b.queued == 1u);
    CHECK(b.queue[0].opcode == PBM_OP_XM_SET && b.queue[0].property == PbmPropXmVerifyProcess && b.queue[0].value == 0u);

    uint8_t req[PBM_REQUEST_BYTES];
    CHECK(pagani_bm_next(&b, req) == PBM_REQUEST_BYTES);
    pol.onWriteFinished(kLeverXmVdm, 0u, 0, 2120ULL);
    b.set_in_flight = 0;
    b.queued = 0;
    CHECK(pol.vdmStage == XmVdmStage::Done && !pol.vdmSessionActive() && !pol.needsRestoreWrite());
}

void testBypassChargingOptIn()
{
    // Opt-in bypass halts battery charging via BATT_CHG_CTRL_LIM without suspending USB input.
    MuyuChargePolicy pol;
    pol.cfg.activeMode = true;
    pol.cfg.bypassCharging = false;
    PbmState b = makeValidQti(50, 0, 15);
    PowerValues pv = makeValidPower(50);

    pol.evaluate(b, pv, 1000ULL);
    CHECK(!pol.bypassActive && !pol.holdActive && b.queued == 0u);

    // Enable bypass while online: thermal index mode writes baselineMaxUa (15), leaves USB input untouched.
    pol.cfg.bypassCharging = true;
    pol.evaluate(b, pv, 2000ULL);
    CHECK(pol.bypassActive && !pol.holdActive && pol.view().bypassActive);
    CHECK(pol.inFlight && pol.inFlightLever == kLeverChargeLimit && b.queued == 1u);
    CHECK(b.queue[0].opcode == PBM_OP_BATTERY_SET && b.queue[0].property == PbmPropChargeControlLimit &&
          b.queue[0].value == 15u);

    uint8_t req[PBM_REQUEST_BYTES];
    CHECK(pagani_bm_next(&b, req) == PBM_REQUEST_BYTES);
    pol.onWriteFinished(kLeverChargeLimit, 15u, 0, 2050ULL);
    b.set_in_flight = 0;
    b.queued = 0;

    // USB input stays unrestricted (no USB_SET queued).
    pol.evaluate(b, pv, 3000ULL);
    CHECK(b.queued == 0u && !pol.modifiedInputLimit);

    // Disable bypass: restores baseline thermal level 0.
    pol.cfg.bypassCharging = false;
    pol.evaluate(b, pv, 4000ULL);
    CHECK(!pol.bypassActive && pol.inFlight && b.queue[0].value == 0u);
    CHECK(pagani_bm_next(&b, req) == PBM_REQUEST_BYTES);
    pol.onWriteFinished(kLeverChargeLimit, 0u, 0, 4050ULL);
    b.set_in_flight = 0;
    b.queued = 0;
    CHECK(!pol.modifiedChargeLimit);

    // Unplugging while bypass enabled clears bypassActive.
    pol.cfg.bypassCharging = true;
    pv.online = false;
    pol.evaluate(b, pv, 5000ULL);
    CHECK(!pol.bypassActive && b.queued == 0u);
}

void testChargeThermalGlitchAndFallback()
{
    ChargeThermalController ct;
    ChargeThermalInput in{};
    in.external = true;
    in.boardValid = false;  // fallback to batteryMc
    in.batteryMc = 30000;

    ChargeThermalOutput out = ct.step(in);
    CHECK(out.sensorFallback && out.virtualMc == 30000);
    CHECK(out.fccUa == kCtFccDefaultUa && out.thermalLevel == 0u);

    // Exact 10.000 C jump is accepted (threshold is >= 10.001 C).
    in.batteryMc = 40000;
    out = ct.step(in);
    CHECK(out.virtualMc == 40000 && ct.glitchStreak == 0u);

    // 10.001 C jump is rejected for 2 consecutive ticks, accepted on 3rd.
    in.batteryMc = 50001;
    out = ct.step(in);
    CHECK(out.virtualMc == 40000 && ct.glitchStreak == 1u);
    out = ct.step(in);
    CHECK(out.virtualMc == 40000 && ct.glitchStreak == 2u);
    out = ct.step(in);
    CHECK(out.virtualMc == 50001 && ct.glitchStreak == 0u);

    // Missing battery sensor returns kCtTempNone without crashing.
    ct.reset();
    in.batteryMc = kCtTempNone;
    out = ct.step(in);
    CHECK(out.virtualMc == kCtTempNone && !out.writeDue);

    // Virtual skin temp weights match odm/etc/thermal-chg-only.conf:
    // (408*batt + 175*quiet - 29*chg0 + 204*wifi + 200*cpu) / 1000 + 1100 mC.
    bool fb = true;
    ChargeThermalInput vin{};
    vin.boardValid = true;
    vin.batteryMc = 35000;
    vin.quietMc = 32000;
    vin.charger0Mc = 40000;
    vin.wifiMc = 30000;
    vin.cpuMc = 38000;
    CHECK(ChargeThermalController::virtualRawMc(vin, &fb) == 33540 && !fb);

    // Negative weighted sum (-29 * chg0 dominant) stays exact with no overflow/wraparound.
    vin.batteryMc = 0;
    vin.quietMc = 0;
    vin.charger0Mc = 100000;
    vin.wifiMc = 0;
    vin.cpuMc = 0;
    CHECK(ChargeThermalController::virtualRawMc(vin, &fb) == -1800 && !fb);

    // All-zero inputs return pure compensation offset (+1100 mC).
    vin.charger0Mc = 0;
    CHECK(ChargeThermalController::virtualRawMc(vin, &fb) == 1100 && !fb);

    // High-end NTC range (110 C across all channels) produces no overflow.
    vin.batteryMc = 110000;
    vin.quietMc = 110000;
    vin.charger0Mc = 110000;
    vin.wifiMc = 110000;
    vin.cpuMc = 110000;
    CHECK(ChargeThermalController::virtualRawMc(vin, &fb) == 106480 && !fb);
}

void testChargeThermalJeitaUsbAndDisconnect()
{
    ChargeThermalController ct;
    ChargeThermalInput in{};
    in.external = true;
    in.boardValid = false;
    in.batteryMc = 34999;
    in.usbValid = true;
    in.usbMc = 40000;

    ChargeThermalOutput out = ct.step(in);
    CHECK(out.jeitaTier == 0u && !out.usbHot);

    // Single raw battery spike to 45 C (10.001 C jump) triggers JEITA tier 1 IMMEDIATELY
    // even though virtual sensor glitch filter ignores the spike for 1 tick!
    in.batteryMc = 45000;
    out = ct.step(in);
    CHECK(out.virtualMc == 34999);  // glitch filtered
    CHECK(out.jeitaTier == 1u && out.fccUa <= 1000000u && out.thermalLevel >= 14u && out.writeDue);

    // Tier 2 (46 C) -> <= 500 mA, level 15.
    in.batteryMc = 46000;
    out = ct.step(in);
    CHECK(out.jeitaTier == 2u && out.fccUa == 500000u && out.thermalLevel == 15u);

    // Hysteresis (matches batteryMc < kClr[i]): stays tier 2 at 44.5 C, drops to tier 1 at 44.499 C, clears below 43.5 C.
    in.batteryMc = 44500;
    out = ct.step(in);
    CHECK(out.jeitaTier == 2u);
    in.batteryMc = 44499;
    out = ct.step(in);
    CHECK(out.jeitaTier == 1u);
    in.batteryMc = 43499;
    out = ct.step(in);
    CHECK(out.jeitaTier == 0u);

    // USB-C NTC hot backstop: 60 C enter -> cap 1000 mA; stays at 55.1 C; clears at 55.0 C.
    in.batteryMc = 30000;
    in.usbMc = 60000;
    out = ct.step(in);
    CHECK(out.usbHot && out.fccUa <= 1000000u);
    in.usbMc = 55100;
    out = ct.step(in);
    CHECK(out.usbHot);
    in.usbMc = 55000;
    out = ct.step(in);
    CHECK(!out.usbHot);

    // Disconnect emits single reset write (level=0, fcc=12.3 A), subsequent disconnect ticks quiet.
    in.external = false;
    out = ct.step(in);
    CHECK(out.writeDue && out.thermalLevel == 0u && out.fccUa == kCtFccDefaultUa);
    out = ct.step(in);
    CHECK(!out.writeDue);
}

void testChargeThermalDeadbandAndProfiles()
{
    ChargeThermalController ct;
    ChargeThermalInput in{};
    in.external = true;
    in.boardValid = false;
    in.batteryMc = 36000;
    in.dtMs = 2000u;

    ChargeThermalOutput out = ct.step(in);
    CHECK(out.profile == ChargeThermalProfile::Normal);

    // Deadband check: quantizeFcc rounds to 100 mA and respects bounds.
    CHECK(ChargeThermalController::quantizeFcc(5140000u, kCtFccMinUa, kCtFccDefaultUa) == 5100000u);
    CHECK(ChargeThermalController::quantizeFcc(5150000u, kCtFccMinUa, kCtFccDefaultUa) == 5200000u);
    CHECK(ChargeThermalController::quantizeFcc(100000u, kCtFccMinUa, kCtFccDefaultUa) == kCtFccMinUa);
    CHECK(ChargeThermalController::quantizeFcc(25000000u, kCtFccMinUa, kCtFccDefaultUa) == kCtFccDefaultUa);

    // Panel off switches immediately to ChgOnly.
    in.panelOff = true;
    out = ct.step(in);
    CHECK(out.profile == ChargeThermalProfile::ChgOnly);

    // Panel on + sustained GPU busy >= 450 pm enters Tgame after 30 s dwell.
    in.panelOff = false;
    in.gpuBusyPm = 500u;
    in.dtMs = 15000u;
    out = ct.step(in);
    CHECK(out.profile == ChargeThermalProfile::Normal);
    out = ct.step(in);
    CHECK(out.profile == ChargeThermalProfile::Tgame);

    // GPU busy in hysteresis band (300 pm) stays in Tgame indefinitely.
    in.gpuBusyPm = 300u;
    in.dtMs = 60000u;
    out = ct.step(in);
    CHECK(out.profile == ChargeThermalProfile::Tgame);

    // GPU busy < 250 pm exits Tgame after 30 s dwell.
    in.gpuBusyPm = 200u;
    in.dtMs = 30000u;
    out = ct.step(in);
    CHECK(out.profile == ChargeThermalProfile::Normal);
}

void testChargeThermalDeadbandSuppressesSmallDelta()
{
    ChargeThermalController ct;
    ChargeThermalInput in{};
    in.external = true;
    in.boardValid = false;
    in.batteryMc = 39600;  // inside Normal SIC step [39500, target=40000, min=3600, max=9000]
    (void)ct.step(in);
    ct.appliedFccUa = 6000000u;
    ct.sicFccUa = 6000000u;
    // Set temp slightly above target so incremental PID drops FCC by ~67 mA (under 200 mA deadband).
    in.batteryMc = 40100;
    ct.histMc[0] = 40000;
    ct.histMc[1] = 40000;
    ct.histMc[2] = 40000;
    ChargeThermalOutput out = ct.step(in);
    // Applied FCC must not chatter when quantized change is < 200 mA and not at a bound.
    CHECK(ct.appliedFccUa == 6000000u ||
          ((ct.appliedFccUa > 6000000u ? ct.appliedFccUa - 6000000u : 6000000u - ct.appliedFccUa) >=
           kCtFccDeadbandUa));
    CHECK(out.fccUa == ct.appliedFccUa);
    CHECK(out.mappedLevel >= out.thermalLevel);
}

void testSmartChgBypassAndFallback()
{
    PbmState b = makeValidQti(50);
    // Verified QTI permits XM_PROP_SMART_CHG (0x70); OPLUS and assumed QTI refuse.
    CHECK(pagani_bm_set(&b, PBM_OP_XM_SET, PbmPropXmSmartChg, (80u << 16) | PbmSmartChgNavEnable, kLeverXmSmartChg) == 0);
    PbmState op = b;
    op.layout = PbmLayoutOplus;
    CHECK(pagani_bm_set(&op, PBM_OP_XM_SET, PbmPropXmSmartChg, 0x03u, kLeverXmSmartChg) == -2);
    PbmState assumed = b;
    assumed.layout_assumed = 1;
    CHECK(pagani_bm_set(&assumed, PBM_OP_XM_SET, PbmPropXmSmartChg, 0x03u, kLeverXmSmartChg) == -2);

    // State machine: enable nav mode (0x03), readback 0 -> auto fallback to global mode (0x11).
    SmartChgState sc;
    sc.setTarget(80u);
    uint32_t val = 0u;
    CHECK(sc.nextWrite(val) && val == ((80u << 16) | PbmSmartChgNavEnable));
    bool needRefresh = false;
    sc.onWriteFinished(val, 0, false, needRefresh);
    b.value[PbmXmSmartChg] = 0;
    b.valid |= pagani_bm_bit(PbmXmSmartChg);
    sc.verifyReadback(b, true);
    CHECK(sc.mode == 2u && !sc.suspendedByUs);
    CHECK(sc.nextWrite(val) && val == ((80u << 16) | PbmSmartChgGlobalEnable));
    sc.onWriteFinished(val, 0, false, needRefresh);
    b.value[PbmXmSmartChg] = static_cast<int32_t>((80u << 16) | PbmSmartChgGlobalEnable);
    sc.verifyReadback(b, true);
    CHECK(sc.suspendedByUs && sc.appliedPct == 80u && !sc.faulted);

    // Unplug must NOT clear smart_chg; ADSP reset to 0 while online triggers re-apply.
    b.value[PbmXmSmartChg] = 0;
    sc.verifyReadback(b, false);
    CHECK(sc.suspendedByUs && sc.wanted == -1);
    sc.verifyReadback(b, true);
    CHECK(!sc.suspendedByUs && sc.wanted == 1);

    // Two-stage clean disable: 0x10 leaves non-zero -> follows up with 0x00.
    sc.setTarget(0u);
    CHECK(sc.nextWrite(val) && val == PbmSmartChgGlobalDisable);
    sc.onWriteFinished(val, 0, false, needRefresh);
    b.value[PbmXmSmartChg] = 1;
    sc.verifyReadback(b, true);
    CHECK(sc.clearStage == 2u && sc.wanted == 0);
    CHECK(sc.nextWrite(val) && val == 0u);
    sc.onWriteFinished(val, 0, false, needRefresh);
    b.value[PbmXmSmartChg] = 0;
    sc.verifyReadback(b, true);
    CHECK(!sc.suspendedByUs && sc.appliedPct == 0u && sc.mode == 0u && sc.clearStage == 0u);

    // Global failure after 3 tries marks faulted so policy falls back cleanly.
    sc = SmartChgState{};
    sc.setTarget(75u);
    for (int i = 0; i < PbmSmartChgMaxTries; ++i) {
        CHECK(sc.nextWrite(val));
        sc.onWriteFinished(val, -5, false, needRefresh);
    }
    CHECK(sc.faulted && sc.wanted == -1);

    // Enqueue failure rollback via abortWrite() must not burn smartChg.tries.
    SmartChgState rb;
    rb.setTarget(80u);
    CHECK(rb.nextWrite(val) && rb.tries == 1u && rb.inFlight == 1);
    rb.abortWrite();
    CHECK(rb.tries == 0u && rb.inFlight == -1 && rb.inFlightVal == 0u);
    CHECK(rb.nextWrite(val) && rb.tries == 1u && rb.inFlight == 1);
}

void testRealMippsAuthAndThermalCapComposition()
{
    PbmState b = makeValidQti(50);
    b.value[PbmXmAdapterSvid] = kXiaomiAdapterSvid;
    b.valid |= pagani_bm_bit(PbmXmAdapterSvid);
    b.value[PbmXmPdo2] = 0x0002d12c;
    b.valid |= pagani_bm_bit(PbmXmPdo2);
    PowerValues pv = makeValidPower(50);
    pv.adapterKind = AdapterKind::UsbPdPps;

    MuyuChargePolicy pol;
    pol.cfg.activeMode = true;
    pol.cfg.xmFastChargeUnlock = true;
    pol.cfg.realMippsAuth = true;
    pol.xmAuthenticSent = true;
    pol.xmSlaveAuthenticSent = true;
    pol.vdmStage = XmVdmStage::Cmd4Seed;
    pol.xmNextStepMs = 100ULL;
    pol.evaluate(b, pv, 100ULL);
    CHECK(b.queued == 1u && b.queue[0].property == PbmPropXmVdmSeed);
    // Must use real public session seed bytes, never legacy dummy 0x11223344.
    CHECK(b.queue[0].blob[0] != 0x11223344u && b.queue[0].blob[1] != 0x55667788u);

    // Failed adapter HMAC verification must block SetPdVerified.
    uint8_t badDigest[16] = {};
    CHECK(!pol.verifyAdapterChallenge(0x01020304u, badDigest));
    b.queued = 0;
    pol.inFlight = false;
    pol.vdmStage = XmVdmStage::SetPdVerified;
    pol.evaluate(b, pv, 500ULL);
    CHECK(b.queued == 0u && !pol.xmPdVerifiedSent && pol.vdmStage == XmVdmStage::Done);

    // ChargeThermalController cap composes with manual chargeCapMa by picking tighter limit.
    PbmState tb = makeValidQti(50, 0, 15);
    MuyuChargePolicy tpol;
    tpol.cfg.activeMode = true;
    tpol.cfg.chargeCapMa = 5000u;
    tpol.cfg.chargeThermalCapMa = 1000u;  // USB-C hot / JEITA tighter limit
    tpol.evaluate(tb, pv, 1000ULL);
    CHECK(tb.queued == 1u && tb.queue[0].property == PbmPropChargeControlLimit);
    CHECK(tb.queue[0].value == MuyuChargePolicy::thermalLevelForMa(1000u, 15u));
}

void testSourceResetBackoff()
{
    // Erhai #785 / 5150f923 replay: a monitor that cuts VBUS 0.75 s after a raised PD
    // request and returns 1.1 s later (<= 1.925 s) gets a 15 s backoff, then 30 s, at 5 V.
    // A plug absent > 1.925 s clears the backoff; once 9 V arrives, a later cut does not back off.
    MuyuChargePolicy pol;
    pol.cfg.activeMode = true;
    pol.cfg.xmFastChargeUnlock = true;

    PbmState b = makeValidQti(99, 0, 15);
    b.value[PbmXmPdo2] = 0x0002d12c;
    b.valid |= pagani_bm_bit(PbmXmPdo2);
    b.value[PbmUsbVoltage] = 5000000;
    b.valid |= pagani_bm_bit(PbmUsbVoltage);

    PowerValues pv = makeValidPower(99);
    pv.adapterKind = AdapterKind::UsbPd;
    pv.mv = 5000u;

    PortHint port;
    port.known = true;
    port.connected = true;
    port.sink = true;
    port.pd = true;
    port.partnerType = kUcsiPartnerDfp;

    uint8_t req[PBM_VDM_REQUEST_BYTES] = {};
    uint64_t now = 1000ULL;

    // Complete initial battery auth writes first.
    pol.evaluate(b, pv, port, now);
    CHECK(pagani_bm_next(&b, req) == PBM_REQUEST_BYTES);
    pol.onWriteFinished(kLeverXmAuthentic, 1u, 0, now + 10ULL);
    b.set_in_flight = 0; b.queued = 0;
    now += 50ULL;
    pol.evaluate(b, pv, port, now);
    CHECK(pagani_bm_next(&b, req) == PBM_REQUEST_BYTES);
    pol.onWriteFinished(kLeverXmSlaveAuthentic, 1u, 0, now + 10ULL);
    b.set_in_flight = 0; b.queued = 0;

    // First attempt starts DR_SWAP at 5 V.
    now += 50ULL;
    pol.evaluate(b, pv, port, now);
    CHECK(pol.takeDrSwapToHost() && pol.vdmStage == XmVdmStage::WaitDrSwap);

    // Consecutive resets: 15 s, then 30 s.
    const uint64_t expectedBackoffs[2] = {15000ULL, 30000ULL};
    for (uint64_t expectedBackoff : expectedBackoffs) {
        now += 750ULL;
        const uint64_t cutAt = now;
        pv.online = false;
        pv.mv = 45u;
        b.value[PbmUsbVoltage] = 45000;
        pol.evaluate(b, pv, port, now);
        CHECK(pol.vdmStage == XmVdmStage::Idle);
        CHECK(pol.sourceBackoffMs == expectedBackoff);
        CHECK(pol.sourceBackoffUntilMs == cutAt + expectedBackoff);

        // Source back 1.1 s later (<= 1.925 s): backoff must continue at 5 V.
        now += 1100ULL;
        pv.online = true;
        pv.mv = 5000u;
        b.value[PbmUsbVoltage] = 5000000;
        pol.evaluate(b, pv, port, now);
        CHECK(pol.inSourceBackoff(now));
        CHECK(pol.vdmStage == XmVdmStage::Idle && !pol.takeDrSwapToHost());
        CHECK(pol.nextWakeMs(b, pv, now) == cutAt + expectedBackoff);

        // Still held 1 ms before backoff expiry.
        pol.evaluate(b, pv, port, cutAt + expectedBackoff - 1ULL);
        CHECK(pol.vdmStage == XmVdmStage::Idle && !pol.takeDrSwapToHost());

        // At backoff expiry, retries immediately.
        now = cutAt + expectedBackoff;
        pol.evaluate(b, pv, port, now);
        CHECK(!pol.inSourceBackoff(now));
        CHECK(pol.takeDrSwapToHost() && pol.vdmStage == XmVdmStage::WaitDrSwap);
    }

    // Cut VBUS and stay away for 3.0 s (> 1.925 s): treated as a new plug, backoff cleared.
    now += 750ULL;
    pv.online = false;
    pv.mv = 45u;
    b.value[PbmUsbVoltage] = 45000;
    pol.evaluate(b, pv, port, now);
    CHECK(pol.sourceBackoffMs == 60000ULL);
    now += 3000ULL;
    pv.online = true;
    pv.mv = 5000u;
    b.value[PbmUsbVoltage] = 5000000;
    pol.evaluate(b, pv, port, now);
    CHECK(!pol.inSourceBackoff(now) && pol.sourceBackoffMs == 0ULL);
    CHECK(pol.takeDrSwapToHost() && pol.vdmStage == XmVdmStage::WaitDrSwap);

    // 9 V arrives: cut + return 1.1 s later is a normal removal and does not arm backoff.
    now += 500ULL;
    pv.mv = 9000u;
    b.value[PbmUsbVoltage] = 9000000;
    pol.evaluate(b, pv, port, now);
    CHECK(pol.raisedVbusRisen && pol.sourceBackoffMs == 0ULL);

    now += 500ULL;
    pv.online = false;
    pv.mv = 45u;
    b.value[PbmUsbVoltage] = 45000;
    pol.evaluate(b, pv, port, now);
    CHECK(pol.sourceBackoffMs == 0ULL && pol.sourceBackoffUntilMs == 0ULL);

    now += 1100ULL;
    pv.online = true;
    pv.mv = 5000u;
    b.value[PbmUsbVoltage] = 5000000;
    pol.evaluate(b, pv, port, now);
    CHECK(!pol.inSourceBackoff(now));
    CHECK(pol.takeDrSwapToHost() && pol.vdmStage == XmVdmStage::WaitDrSwap);
}

void testBypassLowSocClampAndSmartChgTargetMatch()
{
    // Regression: enabling bypassCharging with useSmartChg when SoC < 20% must clamp
    // smartChg.targetPct to kMinChargeLimitPct (20%), NOT kMaxChargeLimitPct (99%)!
    MuyuChargePolicy pol;
    pol.cfg.activeMode = true;
    pol.cfg.useSmartChg = true;
    pol.cfg.bypassCharging = true;

    PbmState b = makeValidQti(15, 0, 15);
    PowerValues pv = makeValidPower(15);
    pol.evaluate(b, pv, 1000ULL);
    CHECK(pol.smartChg.targetPct == kMinChargeLimitPct);
    CHECK(pol.inFlight && pol.inFlightLever == kLeverXmSmartChg);
    CHECK(b.queue[0].value == ((kMinChargeLimitPct << 16) | PbmSmartChgNavEnable));

    // SoC == 100% clamps to kMaxChargeLimitPct (99%).
    uint8_t req[PBM_REQUEST_BYTES];
    CHECK(pagani_bm_next(&b, req) == PBM_REQUEST_BYTES);
    pol.onWriteFinished(kLeverXmSmartChg, b.queue[0].value, 0, 1050ULL);
    b.set_in_flight = 0;
    b.queued = 0;

    pol.evaluate(b, makeValidPower(100), 2000ULL);
    CHECK(pol.smartChg.targetPct == kMaxChargeLimitPct);

    // Lowering chargeLimitPct from 85 -> 70 while at 75% must not claim smartBypassOwnsHold
    // until ADSP confirms appliedPct == 70.
    MuyuChargePolicy pol2;
    pol2.cfg.activeMode = true;
    pol2.cfg.useSmartChg = true;
    pol2.cfg.chargeLimitPct = 85u;
    PbmState b2 = makeValidQti(75, 0, 15);
    PowerValues pv2 = makeValidPower(75);
    pol2.observeBaseline(b2, pv2);
    pol2.smartChg.suspendedByUs = true;
    pol2.smartChg.appliedPct = 85u;
    pol2.smartChg.targetPct = 85u;
    pol2.cfg.chargeLimitPct = 70u;
    // Trigger smartChg retarget (70%), then mark smartChg write in-flight done but unverified (appliedPct still 85).
    pol2.evaluate(b2, pv2, 3000ULL);
    CHECK(pol2.inFlightLever == kLeverXmSmartChg && pol2.smartChg.targetPct == 70u);
    CHECK(pagani_bm_next(&b2, req) == PBM_REQUEST_BYTES);
    pol2.onWriteFinished(kLeverXmSmartChg, b2.queue[0].value, 0, 3050ULL);
    b2.set_in_flight = 0;
    b2.queued = 0;
    // Before verifyReadback updates appliedPct to 70, Lever 1 backstops hold (prop 10 -> 15).
    pol2.evaluate(b2, pv2, 3100ULL);
    CHECK(pol2.holdActive && pol2.inFlight && pol2.inFlightLever == kLeverChargeLimit);
    CHECK(b2.queue[0].property == PbmPropChargeControlLimit && b2.queue[0].value == 15u);
}

void testBatteryTempHardCutoffAndHysteresis()
{
    // Both >= 55.00 C and < 0.00 C must hard-cut charging to 0 mA (Lever 1 + Lever 2 USB input suspend),
    // even on SM8635 thermalIndexMode where prop 10 level 15 alone still permits 500 mA.
    MuyuChargePolicy pol;
    pol.cfg.activeMode = true;
    PbmState b = makeValidQti(50, 0, 15);
    PowerValues pv = makeValidPower(50);
    pv.temperatureValid = true;
    pv.temperatureCenti = 3000;  // 30.00 C: normal

    pol.evaluate(b, pv, 1000ULL);
    CHECK(!pol.tempCutoffActive && b.queued == 0u);

    uint8_t req[PBM_REQUEST_BYTES];
    // Hit 55.00 C: triggers tempCutoffActive -> Lever 1 (prop 10 = 15) then Lever 2 (USB input = 0 uA).
    pv.temperatureCenti = 5500;
    pol.evaluate(b, pv, 2000ULL);
    CHECK(pol.tempCutoffActive && pol.view().tempCutoffActive);
    CHECK(pol.inFlight && pol.inFlightLever == kLeverChargeLimit && b.queue[0].value == 15u);
    CHECK(pagani_bm_next(&b, req) == PBM_REQUEST_BYTES);
    pol.onWriteFinished(kLeverChargeLimit, 15u, 0, 2050ULL);
    b.set_in_flight = 0;
    b.queued = 0;

    pol.evaluate(b, pv, 2100ULL);
    CHECK(pol.inFlight && pol.inFlightLever == kLeverInputLimit && b.queue[0].value == 0u);
    CHECK(pagani_bm_next(&b, req) == PBM_REQUEST_BYTES);
    pol.onWriteFinished(kLeverInputLimit, 0u, 0, 2150ULL);
    b.set_in_flight = 0;
    b.queued = 0;
    CHECK(pol.view().inputSuspended);

    // Hysteresis: stays cut off at 52.01 C, clears at 52.00 C and restores both levers.
    pv.temperatureCenti = 5201;
    pol.evaluate(b, pv, 3000ULL);
    CHECK(pol.tempCutoffActive && b.queued == 0u);

    pv.temperatureCenti = 5200;
    pol.evaluate(b, pv, 4000ULL);
    CHECK(!pol.tempCutoffActive && pol.inFlight && pol.inFlightLever == kLeverChargeLimit && b.queue[0].value == 0u);
    CHECK(pagani_bm_next(&b, req) == PBM_REQUEST_BYTES);
    pol.onWriteFinished(kLeverChargeLimit, 0u, 0, 4050ULL);
    b.set_in_flight = 0;
    b.queued = 0;

    pol.evaluate(b, pv, 4100ULL);
    CHECK(pol.inFlight && pol.inFlightLever == kLeverInputLimit && b.queue[0].value == kInputLimitUnrestricted);
    CHECK(pagani_bm_next(&b, req) == PBM_REQUEST_BYTES);
    pol.onWriteFinished(kLeverInputLimit, kInputLimitUnrestricted, 0, 4150ULL);
    b.set_in_flight = 0;
    b.queued = 0;

    // Cold cutoff: < 0.00 C (-0.01 C) cuts off; stays cut off at 1.99 C; clears at 2.00 C.
    pv.temperatureCenti = -1;
    pol.evaluate(b, pv, 5000ULL);
    CHECK(pol.tempCutoffActive);
    pv.temperatureCenti = 199;
    pol.evaluate(b, pv, 5100ULL);
    CHECK(pol.tempCutoffActive);
    pv.temperatureCenti = 200;
    pol.evaluate(b, pv, 5200ULL);
    CHECK(!pol.tempCutoffActive);

    // ChargeThermalController hard cutoff at >= 55 C and < 0 C reports fccUa == 0 and tempCutoff == true.
    ChargeThermalController ct;
    ChargeThermalInput in{};
    in.external = true;
    in.boardValid = false;
    in.batteryMc = 55000;
    ChargeThermalOutput out = ct.step(in);
    CHECK(out.tempCutoff && out.fccUa == 0u && out.thermalLevel == 15u && out.mappedLevel == 15u);

    in.batteryMc = 52000;
    out = ct.step(in);
    CHECK(!out.tempCutoff && out.fccUa >= kCtFccMinUa);

    in.batteryMc = -100;
    out = ct.step(in);
    CHECK(out.tempCutoff && out.fccUa == 0u && out.thermalLevel == 15u);

    in.batteryMc = 1999;
    out = ct.step(in);
    CHECK(out.tempCutoff && out.fccUa == 0u);

    in.batteryMc = 2000;
    out = ct.step(in);
    CHECK(!out.tempCutoff && out.fccUa >= kCtFccMinUa);
}

}  // namespace

int main()
{
    testReadOnlyAndUnverifiedGates();
    testHysteresisAndRestore();
    testInputSuspendAndBackoff();
    testThermalIndexModeMuyu();
    testLiftInheritedInputCap();
    testXmFastChargeUnlock();
    testXmVdmErrorRecoveryAndBackoff();
    testMidVdmStopCleanupAndNextWake();
    testLiftInheritedThermalThrottleAndLimitRange();
    testBypassChargingOptIn();
    testChargeThermalGlitchAndFallback();
    testChargeThermalJeitaUsbAndDisconnect();
    testChargeThermalDeadbandAndProfiles();
    testChargeThermalDeadbandSuppressesSmallDelta();
    testSmartChgBypassAndFallback();
    testRealMippsAuthAndThermalCapComposition();
    testSourceResetBackoff();
    testBypassLowSocClampAndSmartChgTargetMatch();
    testBatteryTempHardCutoffAndHysteresis();
    if (failures) {
        std::printf("charge_policy_host: %d FAILURE(S)\n", failures);
        return 1;
    }
    std::printf("charge_policy_host: all passed\n");
    return 0;
}
