// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++20 charging management policy for Xiaomi Pad 7 Pro (muyu) over QTI BATTMGR.
// Freestanding: no libc, no locks, no I/O.
// Copyright (c) 2026, Muyu contributors. All rights reserved.
#pragma once
#include <stdint.h>
#include "protocol/BatteryBattmgr.h"
#include "MuyuChargeAuth.h"
#include "MuyuPowerValues.h"

#if defined(__APPLE__) && defined(KERNEL)
#define MUYU_CT_RO_CONST __attribute__((section("__DATA_CONST,__const")))
#else
#define MUYU_CT_RO_CONST
#endif

namespace muyupower {

constexpr uint32_t kMinChargeLimitPct = 20u;
constexpr uint32_t kMaxChargeLimitPct = 99u;
constexpr uint32_t kLimitHysteresisPct = 5u;
constexpr uint32_t kMinChargeCapMa = 500u;
constexpr uint32_t kMaxChargeCapMa = 12300u;  // live-fdt.dts mi,thermal ceiling
constexpr uint32_t kDefaultMaxChargeUa = 12300000u;
constexpr uint32_t kInputLimitUnrestricted = 0xffffffffu;
// Battery pack temperature hard safety cutoff (centidegrees C, 0.01 C):
// >= 55.00 C risks thermal runaway; < 0.00 C risks Li-ion lithium plating.
constexpr int32_t kTempCutoffHighCenti = 5500;
constexpr int32_t kTempCutoffHighClearCenti = 5200;
constexpr int32_t kTempCutoffLowCenti = 0;
constexpr int32_t kTempCutoffLowClearCenti = 200;
constexpr uint64_t kRetryBackoffMs = 4000ULL;
constexpr uint32_t kThermalIndexMaxProbe = 64u;
constexpr uint32_t kXiaomiAdapterSvid = 0x2717u;
constexpr uint8_t kUcsiPartnerDfp = 1u;
constexpr uint64_t kDrSwapSettleMs = 600ULL;
constexpr uint64_t kSvidRefreshDelayMs = 250ULL;
constexpr uint64_t kSvidPollDelayMs = 400ULL;
constexpr uint8_t kSvidPollMaxAttempts = 5u;
constexpr uint64_t kVdmShortStepMs = 50ULL;
constexpr uint64_t kVdmCmdStepMs = 80ULL;
constexpr uint64_t kVdmVerifyStepMs = 100ULL;
constexpr uint64_t kVdmSeedStepMs = 250ULL;
constexpr uint64_t kVdmRandomStepMs = 300ULL;
constexpr uint8_t kMaxXmVdmErrors = 3u;
// USB PD hard-reset recovery ceiling (Linux include/linux/usb/pd.h: tSafe0V + tSrcRecoverMax + tSrcTurnOn).
constexpr uint64_t kSourceResetMs = 650ULL + 1000ULL + 275ULL;
constexpr uint64_t kSourceBackoffInitMs = 15000ULL;  // first backoff after a source resets on a raised PD request
constexpr uint64_t kSourceBackoffMaxMs = 480000ULL;  // doubled up to 480 s on consecutive resets
constexpr int32_t kRaisedVbusUv = 7500000;           // >= 7.5 V confirms a 9 V contract established
// live-fdt.dts mi,thermal (mA) for thermal mitigation indices 0..15 on muyu QTI BATTMGR.
constexpr uint32_t kMuyuThermalMa[16] = {
    12300u, 10500u, 9000u, 8000u, 7000u, 6200u, 5500u, 5000u,
    4400u,  3600u,  3000u, 2500u, 2000u, 1500u, 1000u, 500u,
};

enum PolicyLever : uint32_t {
    kLeverNone = 0,
    kLeverChargeLimit = 1,
    kLeverInputLimit = 2,
    kLeverXmAuthentic = 3,
    kLeverXmSlaveAuthentic = 4,
    kLeverXmPdVerified = 5,
    kLeverXmVdm = 6,
    kLeverXmSmartChg = 7,
};

enum class XmVdmStage : uint8_t {
    Idle = 0,
    WaitDrSwap,
    CheckSvid,
    VerifyProcStart,
    Cmd1,
    Cmd2,
    Cmd3,
    Cmd4Seed,
    Cmd5Random,
    Cmd7RemoveComp,
    Cmd6Verify,
    VerifyProcEnd,
    SetPdVerified,
    Done,
};

struct ChargePolicyConfig {
    bool activeMode = false;       // muyu-power >= 2
    uint32_t chargeLimitPct = 0;   // 0 = disabled, or 20..99
    uint32_t chargeCapMa = 0;      // 0 = disabled, or 500..12300
    bool inputSuspend = false;
    bool bypassCharging = false;   // opt-in: halt battery charging while keeping USB input unrestricted
    bool xmFastChargeUnlock = false;
    bool useSmartChg = false;      // opt-in: hardware XM_PROP_SMART_CHG (0x70) bypass charging
    bool realMippsAuth = false;    // opt-in: HMAC-SHA256 MiPPS VDM auth (fallback when false)
    uint32_t chargeThermalCapMa = 0; // optional dynamic cap from ChargeThermalController (0 = unused)
};

// Random byte generator hook for MiPPS VDM challenge generation (e.g., XNU read_random).
using ChargeAuthRandomFn = void (*)(uint8_t *out, uint32_t len);

// Xiaomi XM_PROP_SMART_CHG (0x70) hardware bypass state machine.
// Clean-room adapted from UniXNU-sheng ShengBattmgr.c (BSD-2-Clause-Patent).
struct SmartChgState {
    uint8_t mode = 0;            // 0=unset, 1=nav (0x03/0x02), 2=global (0x11/0x10)
    uint8_t clearStage = 0;      // 0=none, 1=mode-disable, 2=zero-clear
    uint8_t appliedPct = 0;
    uint8_t targetPct = 0;
    bool suspendedByUs = false;
    bool faulted = false;
    int8_t wanted = -1;          // -1=none, 0=disable, 1=enable
    int8_t acked = -1;
    int8_t inFlight = -1;
    uint32_t inFlightVal = 0;
    uint8_t tries = 0;
    uint8_t verifyPending = 0;   // 1=verify on next cycle finish, 2=skip one stale cycle

    static uint32_t payloadFor(uint8_t m, uint8_t pct, int8_t action, uint8_t clrStage)
    {
        if (action == 1) {
            const uint32_t flag = (m == 2u) ? PbmSmartChgGlobalEnable : PbmSmartChgNavEnable;
            return (static_cast<uint32_t>(pct) << 16) | flag;
        }
        if (clrStage >= 2u) return 0u;
        return (m == 2u) ? PbmSmartChgGlobalDisable : PbmSmartChgNavDisable;
    }

    uint32_t payload(int8_t action) const
    {
        return payloadFor(mode, targetPct, action, clearStage);
    }

    void fallbackClear()
    {
        faulted = true;
        verifyPending = 0;
        wanted = 0;
        acked = -1;
        tries = 0;
        clearStage = 1;
    }

    void giveUpClear()
    {
        faulted = true;
        verifyPending = 0;
        wanted = -1;
        acked = -1;
        tries = 0;
        suspendedByUs = false;
        appliedPct = 0;
        clearStage = 0;
        mode = 0;
    }

    void setTarget(uint32_t limitPct)
    {
        if (limitPct != 0u && (limitPct < kMinChargeLimitPct || limitPct > kMaxChargeLimitPct))
            limitPct = 0u;
        if (targetPct == static_cast<uint8_t>(limitPct)) return;
        const bool wasFaulted = faulted;
        targetPct = static_cast<uint8_t>(limitPct);
        faulted = false;
        if (limitPct == 0u) {
            if (wanted == 0) {
                if (clearStage == 0) clearStage = 1;
            } else if (suspendedByUs || appliedPct != 0u || wanted == 1 || inFlight >= 0 || acked == 1) {
                wanted = 0;
                acked = -1;
                tries = 0;
                verifyPending = 0;
                clearStage = 1;
            } else {
                wanted = -1;
                acked = -1;
                tries = 0;
                verifyPending = 0;
                clearStage = 0;
                mode = 0;
            }
        } else {
            if (wasFaulted || mode == 0) mode = 1;
            clearStage = 0;
            wanted = 1;
            acked = -1;
            tries = 0;
            verifyPending = 0;
        }
    }

    bool nextWrite(uint32_t &valOut)
    {
        if (inFlight >= 0 || wanted < 0 || wanted == acked || tries >= PbmSmartChgMaxTries)
            return false;
        if (wanted == 1 && mode == 0) mode = 1;
        if (wanted == 0 && clearStage == 0) clearStage = 1;
        const uint32_t val = payload(wanted);
        inFlight = wanted;
        inFlightVal = val;
        acked = -1;
        ++tries;
        valOut = val;
        return true;
    }

    void abortWrite()
    {
        inFlight = -1;
        inFlightVal = 0u;
        if (tries > 0u) --tries;
    }

    void onWriteFinished(uint32_t val, int32_t result, bool passedField, bool &needRefresh)
    {
        if (inFlight < 0) return;
        const int8_t sent = inFlight;
        const uint32_t sentVal = inFlightVal ? inFlightVal : val;
        inFlight = -1;
        inFlightVal = 0;
        const bool matches = (wanted == sent && sentVal == payload(sent));
        if (result == 0) {
            if (matches) {
                acked = sent;
                verifyPending = passedField ? 2 : 1;
                if (passedField) needRefresh = true;
            } else {
                acked = -1;
                if (sent == 1) appliedPct = static_cast<uint8_t>(sentVal >> 16);
            }
            return;
        }
        acked = -1;
        if (matches && tries >= PbmSmartChgMaxTries) {
            if (sent == 1) {
                if (suspendedByUs || appliedPct != 0u) {
                    fallbackClear();
                } else {
                    faulted = true;
                    wanted = -1;
                    verifyPending = 0;
                    mode = 0;
                    clearStage = 0;
                }
            } else {
                giveUpClear();
            }
        }
    }

    void verifyReadback(const PbmState &b, bool externalOnline)
    {
        if (verifyPending > 1) {
            verifyPending = 1;
            return;
        }
        const bool readOk = pagani_bm_has(&b, PbmXmSmartChg) != 0;
        const uint32_t rb = readOk ? static_cast<uint32_t>(b.value[PbmXmSmartChg]) : 0u;
        if (verifyPending == 1) {
            verifyPending = 0;
            if (acked == 1) {
                if (readOk && rb != 0u) {
                    suspendedByUs = true;
                    appliedPct = targetPct;
                    clearStage = 0;
                    tries = 0;
                    if (wanted == 1) wanted = -1;
                } else if (readOk && rb == 0u && mode == 1) {
                    // ADSP ignored nav mode (0x03): fall back once to global mode (0x11).
                    mode = 2;
                    suspendedByUs = false;
                    appliedPct = 0;
                    acked = -1;
                    tries = 0;
                    wanted = 1;
                } else {
                    acked = -1;
                    if (tries >= PbmSmartChgMaxTries) fallbackClear();
                    else wanted = 1;
                }
                return;
            }
            if (acked == 0) {
                if (readOk && rb == 0u) {
                    suspendedByUs = false;
                    appliedPct = 0;
                    mode = 0;
                    clearStage = 0;
                    tries = 0;
                    if (wanted == 0) wanted = -1;
                } else if (readOk && rb != 0u && clearStage < 2) {
                    // Two-stage disable: follow up mode-disable (0x02/0x10) with 0x00.
                    clearStage = 2;
                    acked = -1;
                    tries = 0;
                    wanted = 0;
                } else {
                    acked = -1;
                    if (tries >= PbmSmartChgMaxTries) giveUpClear();
                    else wanted = 0;
                }
                return;
            }
        }

        if (targetPct == 0 || faulted) {
            if (suspendedByUs || appliedPct != 0u || wanted == 1) {
                if (wanted != 0) {
                    wanted = 0;
                    acked = -1;
                    tries = 0;
                    verifyPending = 0;
                    if (clearStage == 0) clearStage = 1;
                }
            }
            return;
        }
        if (inFlight >= 0 || wanted >= 0 || verifyPending > 0) return;
        if (appliedPct != targetPct) {
            if (mode == 0) mode = 1;
            clearStage = 0;
            wanted = 1;
            acked = -1;
            tries = 0;
            return;
        }
        // Do NOT clear on unplug. If ADSP resets 0x70 while externally powered, re-apply.
        if (externalOnline && suspendedByUs && readOk && rb == 0u) {
            if (mode == 0) mode = 1;
            suspendedByUs = false;
            clearStage = 0;
            wanted = 1;
            acked = -1;
            tries = 0;
        }
    }
};

struct ChargePolicyView {
    bool activeMode = false;
    bool baselineCaptured = false;
    bool thermalIndexMode = false;
    bool holdActive = false;
    bool bypassActive = false;
    bool tempCutoffActive = false;
    bool inputSuspended = false;
    bool modifiedChargeLimit = false;
    bool modifiedInputLimit = false;
    bool xmAuthenticOk = false;
    bool xmSlaveAuthenticOk = false;
    bool xmPdVerifiedOk = false;
    bool sourceBackoffActive = false;
    uint64_t sourceBackoffMs = 0;
    bool smartChgActive = false;
    bool smartChgFaulted = false;
    uint8_t smartChgMode = 0;
    uint8_t smartChgAppliedPct = 0;
    uint8_t xmVdmStage = 0;
    uint32_t chargeLimitPct = 0;
    uint32_t chargeCapMa = 0;
    uint32_t baselineChargeLimitUa = 0;
    uint32_t baselineMaxUa = 0;
    uint32_t appliedChargeLimitUa = 0;
    uint32_t appliedInputLimitUa = kInputLimitUnrestricted;
    uint32_t writesSucceeded = 0;
    uint32_t writesRefused = 0;
};

class MuyuChargePolicy {
  public:
    ChargePolicyConfig cfg = {};
    bool stopping = false;

    bool baselineCaptured = false;
    bool thermalIndexMode = false;
    uint32_t baselineChargeLimitUa = 0;
    uint32_t baselineMaxUa = kDefaultMaxChargeUa;

    bool holdActive = false;
    bool bypassActive = false;
    bool tempCutoffActive = false;
    bool modifiedChargeLimit = false;
    bool modifiedInputLimit = false;

    bool chargeKnown = false;
    uint32_t appliedChargeLimitUa = 0;
    bool inputKnown = false;
    uint32_t appliedInputLimitUa = kInputLimitUnrestricted;

    bool inFlight = false;
    PolicyLever inFlightLever = kLeverNone;
    uint32_t inFlightValue = 0;

    uint64_t chargeRetryAtMs = 0;
    uint64_t inputRetryAtMs = 0;

    bool xmAuthenticSent = false;
    bool xmSlaveAuthenticSent = false;
    bool xmPdVerifiedSent = false;
    uint64_t xmRetryAtMs = 0;
    XmVdmStage vdmStage = XmVdmStage::Idle;
    uint8_t svidChecks = 0;
    uint8_t xmVdmErrors = 0;
    bool xmVdmAbortAfterCleanup = false;
    bool wantDrSwapToHost = false;
    uint64_t xmNextStepMs = 0;
    bool needRefreshForSvid = false;

    // Source hard-reset backoff (erhai 5150f923): a source that drops VBUS before a raised
    // PD voltage arrives and returns within kSourceResetMs (1.925 s) backs off 15 s (doubling
    // up to 480 s) at 5 V instead of looping every ~1.8 s.
    bool sourceOnline = false;
    bool sourceVbusObserved = false;
    bool raisedRequestActive = false;
    bool raisedVbusRisen = false;
    uint64_t sourceLostAtMs = 0;
    uint64_t sourceBackoffMs = 0;
    uint64_t sourceBackoffUntilMs = 0;

    SmartChgState smartChg = {};
    ChargeAuthRandomFn randomFn = nullptr;
    uint8_t mippsSeedIndex = 0;
    bool mippsSeedPicked = false;
    uint8_t mippsChallenge[16] = {};
    uint8_t mippsReverseDigest[16] = {};
    bool mippsAdapterVerified = false;
    bool mippsAuthChecked = false;

    uint32_t writesSucceeded = 0;
    uint32_t writesRefused = 0;

    static bool validLimitPct(uint32_t pct)
    {
        return pct == 0 || (pct >= kMinChargeLimitPct && pct <= kMaxChargeLimitPct);
    }

    static bool validChargeCapMa(uint32_t ma)
    {
        return ma == 0 || (ma >= kMinChargeCapMa && ma <= kMaxChargeCapMa);
    }

    void resetAll()
    {
        const ChargePolicyConfig keep = cfg;
        *this = MuyuChargePolicy{};
        cfg = keep;
    }

    bool takeDrSwapToHost()
    {
        const bool want = wantDrSwapToHost;
        wantDrSwapToHost = false;
        return want;
    }

    bool takeNeedRefresh()
    {
        const bool need = needRefreshForSvid;
        needRefreshForSvid = false;
        return need;
    }

    static uint32_t thermalLevelForMa(uint32_t capMa, uint32_t maxLevel)
    {
        const uint32_t limit = maxLevel < 15u ? maxLevel : 15u;
        for (uint32_t i = 0; i <= limit; ++i) {
            if (kMuyuThermalMa[i] <= capMa) return i;
        }
        return maxLevel;
    }

    void observeBaseline(const PbmState &b, const PowerValues &pv)
    {
        if (!pv.valid || b.cycles_done < 1) return;
        if (!modifiedChargeLimit) {
            if (pagani_bm_has(&b, PbmChargeLimitMax) &&
                b.value[PbmChargeLimitMax] > 0 &&
                static_cast<uint32_t>(b.value[PbmChargeLimitMax]) <= kThermalIndexMaxProbe) {
                thermalIndexMode = true;
                baselineMaxUa = static_cast<uint32_t>(b.value[PbmChargeLimitMax]);
                baselineChargeLimitUa = 0u;
                baselineCaptured = true;
                if (!chargeKnown) {
                    appliedChargeLimitUa =
                        (pagani_bm_has(&b, PbmChargeLimit) && b.value[PbmChargeLimit] >= 0)
                            ? static_cast<uint32_t>(b.value[PbmChargeLimit])
                            : 0u;
                    chargeKnown = true;
                }
            } else {
                thermalIndexMode = false;
                if (pagani_bm_has(&b, PbmChargeLimitMax) &&
                    static_cast<uint32_t>(b.value[PbmChargeLimitMax]) > kThermalIndexMaxProbe) {
                    baselineMaxUa = static_cast<uint32_t>(b.value[PbmChargeLimitMax]);
                } else {
                    baselineMaxUa = kDefaultMaxChargeUa;
                }
                if (pagani_bm_has(&b, PbmChargeLimit) && b.value[PbmChargeLimit] > 0) {
                    baselineChargeLimitUa = static_cast<uint32_t>(b.value[PbmChargeLimit]);
                } else {
                    baselineChargeLimitUa = baselineMaxUa ? baselineMaxUa : kDefaultMaxChargeUa;
                }
                baselineCaptured = true;
            }
            if (!chargeKnown) {
                appliedChargeLimitUa = baselineChargeLimitUa;
                chargeKnown = true;
            }
        }
    }

    bool canWrite(const PbmState &b, const PowerValues &pv) const
    {
        if (!cfg.activeMode) return false;
        if (b.layout == PbmLayoutUnknown || b.layout_assumed != 0) return false;
        if (!pv.valid || !baselineCaptured) return false;
        return true;
    }

    bool vdmSessionActive() const
    {
        return vdmStage >= XmVdmStage::Cmd1 && vdmStage <= XmVdmStage::VerifyProcEnd;
    }

    bool needsRestoreWrite() const
    {
        return cfg.activeMode && stopping &&
               (modifiedChargeLimit || modifiedInputLimit || vdmSessionActive() ||
                smartChg.suspendedByUs || smartChg.appliedPct != 0u || smartChg.inFlight >= 0);
    }

    bool inSourceBackoff(uint64_t nowMs) const
    {
        return sourceBackoffUntilMs != 0 && nowMs < sourceBackoffUntilMs;
    }

    void noteRaisedPdRequest(uint64_t nowMs)
    {
        (void)nowMs;
        raisedRequestActive = true;
    }

    uint64_t nextWakeMs(const PbmState &b, const PowerValues &pv, uint64_t nowMs) const
    {
        if (inFlight || !canWrite(b, pv)) return 0;
        uint64_t d = 0;
        auto pick = [&d](uint64_t t) {
            if (t && (!d || t < d)) d = t;
        };
        if (chargeRetryAtMs > nowMs) pick(chargeRetryAtMs);
        if (inputRetryAtMs > nowMs) pick(inputRetryAtMs);
        if (cfg.xmFastChargeUnlock && b.layout == PbmLayoutQti) {
            if (stopping) {
                if (vdmSessionActive()) {
                    pick(xmRetryAtMs > nowMs ? xmRetryAtMs : (nowMs ? nowMs : 1ULL));
                }
            } else if (xmRetryAtMs > nowMs) {
                pick(xmRetryAtMs);
            } else if (!xmAuthenticSent || !xmSlaveAuthenticSent) {
                pick(nowMs ? nowMs : 1ULL);
            } else if (pv.online && (pv.adapterKind == AdapterKind::UsbPd || pv.adapterKind == AdapterKind::UsbPdPps)) {
                if (vdmStage == XmVdmStage::Idle && sourceBackoffUntilMs > nowMs) {
                    pick(sourceBackoffUntilMs);
                } else if (vdmStage != XmVdmStage::Idle && vdmStage != XmVdmStage::Done) {
                    if (xmNextStepMs > nowMs) {
                        pick(xmNextStepMs);
                    } else if (xmNextStepMs) {
                        pick(nowMs ? nowMs : 1ULL);
                    }
                }
            }
        }
        return d;
    }

    void evaluate(PbmState &b, const PowerValues &pv, uint64_t nowMs)
    {
        evaluate(b, pv, PortHint{}, nowMs);
    }

    void evaluate(PbmState &b, const PowerValues &pv, const PortHint &port, uint64_t nowMs)
    {
        observeBaseline(b, pv);

        if (!stopping) {
            if (cfg.activeMode && validLimitPct(cfg.chargeLimitPct) && cfg.chargeLimitPct > 0 && pv.valid) {
                if (!holdActive && pv.percent >= int64_t(cfg.chargeLimitPct)) {
                    holdActive = true;
                } else if (holdActive && pv.percent <= int64_t(cfg.chargeLimitPct - kLimitHysteresisPct)) {
                    holdActive = false;
                }
            } else {
                holdActive = false;
            }
            bypassActive = cfg.activeMode && cfg.bypassCharging && pv.valid && pv.online;
            if (cfg.activeMode && pv.valid && pv.temperatureValid) {
                if (pv.temperatureCenti >= kTempCutoffHighCenti || pv.temperatureCenti < kTempCutoffLowCenti) {
                    tempCutoffActive = true;
                } else if (tempCutoffActive &&
                           pv.temperatureCenti <= kTempCutoffHighClearCenti &&
                           pv.temperatureCenti >= kTempCutoffLowClearCenti) {
                    tempCutoffActive = false;
                }
            } else if (!cfg.activeMode) {
                tempCutoffActive = false;
            }
        } else {
            holdActive = false;
            bypassActive = false;
            tempCutoffActive = false;
        }

        if (!canWrite(b, pv)) return;
        observeSourceTransition(b, pv, nowMs);
        if (cfg.useSmartChg && b.layout == PbmLayoutQti) {
            const uint32_t bypassPct =
                (pv.percent < int64_t(kMinChargeLimitPct))
                    ? kMinChargeLimitPct
                    : (pv.percent > int64_t(kMaxChargeLimitPct)
                           ? kMaxChargeLimitPct
                           : static_cast<uint32_t>(pv.percent));
            const uint32_t wantPct =
                stopping ? 0u
                         : (cfg.bypassCharging
                                ? bypassPct
                                : (validLimitPct(cfg.chargeLimitPct) ? cfg.chargeLimitPct : 0u));
            smartChg.setTarget(wantPct);
        } else if (smartChg.suspendedByUs || smartChg.appliedPct != 0u || smartChg.wanted == 1) {
            smartChg.setTarget(0u);
        }
        if (!pv.online) {
            xmPdVerifiedSent = false;
            vdmStage = XmVdmStage::Idle;
            svidChecks = 0;
            xmVdmErrors = 0;
            xmVdmAbortAfterCleanup = false;
            wantDrSwapToHost = false;
            xmNextStepMs = 0;
            needRefreshForSvid = false;
            mippsSeedPicked = false;
            mippsAdapterVerified = false;
            mippsAuthChecked = false;
            mippsauth::secureZero(mippsChallenge, sizeof mippsChallenge);
            mippsauth::secureZero(mippsReverseDigest, sizeof mippsReverseDigest);
        }
        if (inFlight || b.set_in_flight != 0 || b.queued > 0) return;

        // Lever 0: Xiaomi OEM fast-charge unlock & PD VDM handshake (opcode 0x51 on verified PbmLayoutQti).
        if (evaluateXmFastCharge(b, pv, port, nowMs)) return;

        // Lever 0.5: Opt-in Xiaomi hardware bypass charging (XM_PROP_SMART_CHG = 0x70).
        if (b.layout == PbmLayoutQti && (cfg.useSmartChg || smartChg.wanted == 0)) {
            uint32_t scVal = 0u;
            if (smartChg.nextWrite(scVal)) {
                if (pagani_bm_set(&b, PBM_OP_XM_SET, PbmPropXmSmartChg, scVal, kLeverXmSmartChg) == 0) {
                    inFlight = true;
                    inFlightLever = kLeverXmSmartChg;
                    inFlightValue = scVal;
                    return;
                }
                smartChg.abortWrite();
            }
        }

        // Lever 1: Battery charge control limit (BATT_CHG_CTRL_LIM, property 10).
        // On muyu QTI BATTMGR (clmax <= 64), prop 10 is a thermal mitigation index (0..clmax);
        // otherwise it is microamperes.
        if (nowMs >= chargeRetryAtMs) {
            uint32_t wantChargeVal = baselineChargeLimitUa;
            const bool smartBypassOwnsHold = !tempCutoffActive && cfg.useSmartChg && b.layout == PbmLayoutQti &&
                                             !smartChg.faulted && smartChg.suspendedByUs &&
                                             smartChg.appliedPct > 0u &&
                                             smartChg.appliedPct == smartChg.targetPct;
            const bool stopCharging = tempCutoffActive || (!smartBypassOwnsHold && (holdActive || bypassActive));
            uint32_t effectiveCapMa = validChargeCapMa(cfg.chargeCapMa) ? cfg.chargeCapMa : 0u;
            if (validChargeCapMa(cfg.chargeThermalCapMa) && cfg.chargeThermalCapMa > 0u &&
                (effectiveCapMa == 0u || cfg.chargeThermalCapMa < effectiveCapMa)) {
                effectiveCapMa = cfg.chargeThermalCapMa;
            }
            if (!stopping) {
                if (thermalIndexMode) {
                    if (stopCharging) {
                        wantChargeVal = baselineMaxUa;
                    } else if (effectiveCapMa > 0u) {
                        wantChargeVal = thermalLevelForMa(effectiveCapMa, baselineMaxUa);
                    }
                } else {
                    if (stopCharging) {
                        wantChargeVal = 0u;
                    } else if (effectiveCapMa > 0u) {
                        const uint32_t capUa = effectiveCapMa * 1000u;
                        wantChargeVal = (baselineMaxUa && capUa > baselineMaxUa) ? baselineMaxUa : capUa;
                    }
                }
            }
            const bool liftInheritedThermalCap =
                !stopping && thermalIndexMode && chargeKnown && appliedChargeLimitUa != 0u && wantChargeVal == 0u;
            const bool needChargeWrite =
                stopping ? modifiedChargeLimit
                         : (modifiedChargeLimit || liftInheritedThermalCap || wantChargeVal != baselineChargeLimitUa);
            if (needChargeWrite && (!chargeKnown || appliedChargeLimitUa != wantChargeVal)) {
                if (pagani_bm_set(&b, PBM_OP_BATTERY_SET, PbmPropChargeControlLimit, wantChargeVal, kLeverChargeLimit) == 0) {
                    inFlight = true;
                    inFlightLever = kLeverChargeLimit;
                    inFlightValue = wantChargeVal;
                    return;
                }
            }
        }

        // Lever 2: USB input current limit (USB_INPUT_CURR_LIMIT, property 5).
        // Also enforces true 0 mA hard cutoff on battery temperature extremes (>= 55 C / < 0 C),
        // because SM8635 thermal-index prop 10 level 15 still allows 500 mA charging.
        if (!pv.online && !cfg.inputSuspend && !tempCutoffActive && !modifiedInputLimit) {
            inputKnown = false;
        }
        if (nowMs >= inputRetryAtMs) {
            const bool wantSuspend = !stopping && (cfg.inputSuspend || tempCutoffActive);
            const bool liftInheritedInputCap =
                !stopping && !wantSuspend && pv.online && !inputKnown &&
                pagani_bm_has(&b, PbmUsbInputLimit) &&
                static_cast<uint32_t>(b.value[PbmUsbInputLimit]) != kInputLimitUnrestricted;
            const uint32_t wantInputUa = wantSuspend ? 0u : kInputLimitUnrestricted;
            const bool needInputWrite =
                stopping ? modifiedInputLimit : (modifiedInputLimit || wantSuspend || liftInheritedInputCap);
            if (needInputWrite && (!inputKnown || appliedInputLimitUa != wantInputUa)) {
                if (pagani_bm_set(&b, PBM_OP_USB_SET, PbmPropUsbInputLimit, wantInputUa, kLeverInputLimit) == 0) {
                    inFlight = true;
                    inFlightLever = kLeverInputLimit;
                    inFlightValue = wantInputUa;
                    return;
                }
            }
        }
    }

    void onWriteFinished(uint32_t tag, uint32_t value, int32_t result, uint64_t nowMs)
    {
        const bool knownTag = (tag == kLeverChargeLimit || tag == kLeverInputLimit ||
                               tag == kLeverXmAuthentic || tag == kLeverXmSlaveAuthentic ||
                               tag == kLeverXmPdVerified || tag == kLeverXmVdm ||
                               tag == kLeverXmSmartChg);
        const PolicyLever lever = knownTag ? static_cast<PolicyLever>(tag) : inFlightLever;
        const uint32_t val = inFlight ? inFlightValue : value;
        inFlight = false;
        inFlightLever = kLeverNone;
        inFlightValue = 0;

        if (lever == kLeverXmSmartChg) {
            if (result == 0) ++writesSucceeded;
            else ++writesRefused;
            smartChg.onWriteFinished(val, result, true, needRefreshForSvid);
            return;
        }

        if (result == 0) {
            ++writesSucceeded;
            if (lever == kLeverChargeLimit) {
                appliedChargeLimitUa = val;
                chargeKnown = true;
                modifiedChargeLimit = (val != baselineChargeLimitUa);
                chargeRetryAtMs = 0;
            } else if (lever == kLeverInputLimit) {
                appliedInputLimitUa = val;
                inputKnown = true;
                modifiedInputLimit = (val != kInputLimitUnrestricted);
                inputRetryAtMs = 0;
            } else if (lever == kLeverXmAuthentic) {
                xmAuthenticSent = true;
                xmRetryAtMs = 0;
            } else if (lever == kLeverXmSlaveAuthentic) {
                xmSlaveAuthenticSent = true;
                xmRetryAtMs = 0;
            } else if (lever == kLeverXmVdm) {
                xmRetryAtMs = 0;
                xmVdmErrors = 0;
                switch (vdmStage) {
                    case XmVdmStage::VerifyProcStart:
                        vdmStage = XmVdmStage::Cmd1;
                        xmNextStepMs = nowMs + kVdmShortStepMs;
                        break;
                    case XmVdmStage::Cmd1:
                        vdmStage = XmVdmStage::Cmd2;
                        xmNextStepMs = nowMs + kVdmCmdStepMs;
                        break;
                    case XmVdmStage::Cmd2:
                        vdmStage = XmVdmStage::Cmd3;
                        xmNextStepMs = nowMs + kVdmCmdStepMs;
                        break;
                    case XmVdmStage::Cmd3:
                        vdmStage = XmVdmStage::Cmd4Seed;
                        xmNextStepMs = nowMs + kVdmCmdStepMs;
                        break;
                    case XmVdmStage::Cmd4Seed:
                        vdmStage = XmVdmStage::Cmd5Random;
                        xmNextStepMs = nowMs + kVdmSeedStepMs;
                        break;
                    case XmVdmStage::Cmd5Random:
                        vdmStage = XmVdmStage::Cmd7RemoveComp;
                        xmNextStepMs = nowMs + kVdmRandomStepMs;
                        break;
                    case XmVdmStage::Cmd7RemoveComp:
                        vdmStage = XmVdmStage::Cmd6Verify;
                        xmNextStepMs = nowMs + kVdmCmdStepMs;
                        break;
                    case XmVdmStage::Cmd6Verify:
                        vdmStage = XmVdmStage::VerifyProcEnd;
                        xmNextStepMs = nowMs + kVdmVerifyStepMs;
                        break;
                    case XmVdmStage::VerifyProcEnd:
                        if (xmVdmAbortAfterCleanup) {
                            xmVdmAbortAfterCleanup = false;
                            vdmStage = XmVdmStage::Done;
                            xmNextStepMs = 0;
                        } else {
                            vdmStage = XmVdmStage::SetPdVerified;
                            xmNextStepMs = nowMs + kVdmShortStepMs;
                        }
                        break;
                    default: break;
                }
            } else if (lever == kLeverXmPdVerified) {
                xmPdVerifiedSent = true;
                vdmStage = XmVdmStage::Done;
                xmVdmErrors = 0;
                xmVdmAbortAfterCleanup = false;
                xmRetryAtMs = 0;
                xmNextStepMs = 0;
            }
        } else {
            ++writesRefused;
            if (lever == kLeverChargeLimit) {
                chargeRetryAtMs = nowMs + kRetryBackoffMs;
            } else if (lever == kLeverInputLimit) {
                inputRetryAtMs = nowMs + kRetryBackoffMs;
            } else if (lever == kLeverXmAuthentic || lever == kLeverXmSlaveAuthentic) {
                xmNextStepMs = 0;
                xmRetryAtMs = nowMs + kRetryBackoffMs;
            } else if (lever == kLeverXmPdVerified || lever == kLeverXmVdm) {
                xmNextStepMs = 0;
                if (++xmVdmErrors >= kMaxXmVdmErrors) {
                    xmVdmErrors = 0;
                    xmRetryAtMs = 0;
                    if (vdmStage >= XmVdmStage::Cmd1 && vdmStage <= XmVdmStage::Cmd6Verify) {
                        xmVdmAbortAfterCleanup = true;
                        vdmStage = XmVdmStage::VerifyProcEnd;
                    } else {
                        xmVdmAbortAfterCleanup = false;
                        vdmStage = XmVdmStage::Done;
                    }
                } else {
                    xmRetryAtMs = nowMs + kRetryBackoffMs;
                }
            }
        }
    }

    ChargePolicyView view() const
    {
        ChargePolicyView v;
        v.activeMode = cfg.activeMode;
        v.baselineCaptured = baselineCaptured;
        v.thermalIndexMode = thermalIndexMode;
        v.holdActive = holdActive;
        v.bypassActive = bypassActive;
        v.tempCutoffActive = tempCutoffActive;
        v.inputSuspended = inputKnown && appliedInputLimitUa == 0u;
        v.modifiedChargeLimit = modifiedChargeLimit;
        v.modifiedInputLimit = modifiedInputLimit;
        v.xmAuthenticOk = xmAuthenticSent;
        v.xmSlaveAuthenticOk = xmSlaveAuthenticSent;
        v.xmPdVerifiedOk = xmPdVerifiedSent;
        v.sourceBackoffActive = sourceBackoffUntilMs != 0;
        v.sourceBackoffMs = sourceBackoffMs;
        v.smartChgActive = smartChg.suspendedByUs;
        v.smartChgFaulted = smartChg.faulted;
        v.smartChgMode = smartChg.mode;
        v.smartChgAppliedPct = smartChg.appliedPct;
        v.xmVdmStage = static_cast<uint8_t>(vdmStage);
        v.chargeLimitPct = cfg.chargeLimitPct;
        v.chargeCapMa = cfg.chargeCapMa;
        v.baselineChargeLimitUa = baselineChargeLimitUa;
        v.baselineMaxUa = baselineMaxUa;
        v.appliedChargeLimitUa = appliedChargeLimitUa;
        v.appliedInputLimitUa = appliedInputLimitUa;
        v.writesSucceeded = writesSucceeded;
        v.writesRefused = writesRefused;
        return v;
    }

    bool verifyAdapterChallenge(uint32_t adapterId, const uint8_t expectedDigest[16])
    {
        mippsAuthChecked = true;
        mippsAdapterVerified = mippsauth::verifyAdapterDigest(
            mippsSeedIndex, mippsChallenge, adapterId, expectedDigest, mippsReverseDigest);
        return mippsAdapterVerified;
    }

  private:
    void makeVdmWords(bool isRandom, uint64_t nowMs, uint32_t out[4])
    {
        if (!mippsSeedPicked) {
            uint8_t pick = static_cast<uint8_t>(nowMs & 0xffu);
            if (randomFn) randomFn(&pick, 1u);
            mippsSeedIndex = static_cast<uint8_t>(pick % mippsauth::kSeedCount);
            mippsSeedPicked = true;
        }
        if (isRandom) {
            if (randomFn) {
                randomFn(mippsChallenge, 16u);
            } else {
                // Safe non-secret fallback entropy when no CSPRNG hook is installed.
                uint8_t seedBuf[24] = {};
                for (uint32_t i = 0u; i < 8u; ++i) seedBuf[i] = static_cast<uint8_t>(nowMs >> (i * 8u));
                mippsauth::sessionSeedBytes(mippsSeedIndex, seedBuf + 8u);
                uint8_t digest[32];
                mippsauth::sha256(seedBuf, sizeof seedBuf, digest);
                for (uint32_t i = 0u; i < 16u; ++i) mippsChallenge[i] = digest[i];
                mippsauth::secureZero(seedBuf, sizeof seedBuf);
                mippsauth::secureZero(digest, sizeof digest);
            }
            mippsauth::vdmBytesToWords(mippsChallenge, out);
        } else {
            mippsauth::sessionSeedVdmWords(mippsSeedIndex, out);
        }
    }

    void observeSourceTransition(const PbmState &b, const PowerValues &pv, uint64_t nowMs)
    {
        const bool vbusKnown = pagani_bm_has(&b, PbmUsbVoltage) || pv.mv > 0u;
        const bool vbusHigh = pv.online &&
            ((pagani_bm_has(&b, PbmUsbVoltage) && b.value[PbmUsbVoltage] >= kRaisedVbusUv) ||
             pv.mv >= 7500u);

        if (pv.online && !sourceOnline) {
            sourceOnline = true;
            sourceVbusObserved = vbusKnown;
            raisedRequestActive = false;
            raisedVbusRisen = vbusHigh;
            // A source back after > kSourceResetMs (1.925 s) is a new attachment: clear backoff.
            if (sourceLostAtMs == 0 || nowMs < sourceLostAtMs || (nowMs - sourceLostAtMs) > kSourceResetMs) {
                sourceBackoffMs = 0;
                sourceBackoffUntilMs = 0;
            }
        } else if (!pv.online && sourceOnline) {
            sourceOnline = false;
            sourceLostAtMs = nowMs;
            // A source that drops VBUS before raised voltage arrived may have hard-reset on the request.
            if (raisedRequestActive && sourceVbusObserved && !raisedVbusRisen) {
                sourceBackoffMs = sourceBackoffMs
                    ? (sourceBackoffMs * 2ULL < kSourceBackoffMaxMs ? sourceBackoffMs * 2ULL : kSourceBackoffMaxMs)
                    : kSourceBackoffInitMs;
                sourceBackoffUntilMs = nowMs + sourceBackoffMs;
            }
            sourceVbusObserved = false;
            raisedRequestActive = false;
            raisedVbusRisen = false;
        }

        if (sourceOnline && pv.online) {
            if (vbusKnown) sourceVbusObserved = true;
            if (vbusHigh) {
                raisedVbusRisen = true;
                sourceBackoffMs = 0;
                sourceBackoffUntilMs = 0;
            }
        }
    }

    bool evaluateXmFastCharge(PbmState &b, const PowerValues &pv, const PortHint &port, uint64_t nowMs)
    {
        if (cfg.xmFastChargeUnlock && stopping && b.layout == PbmLayoutQti && vdmSessionActive() && nowMs >= xmRetryAtMs) {
            xmVdmAbortAfterCleanup = true;
            vdmStage = XmVdmStage::VerifyProcEnd;
            if (pagani_bm_set(&b, PBM_OP_XM_SET, PbmPropXmVerifyProcess, 0u, kLeverXmVdm) == 0) {
                inFlight = true;
                inFlightLever = kLeverXmVdm;
                inFlightValue = 0u;
                return true;
            }
            return false;
        }
        if (!cfg.xmFastChargeUnlock || stopping || b.layout != PbmLayoutQti || nowMs < xmRetryAtMs) {
            return false;
        }
        if (!xmAuthenticSent) {
            if (pagani_bm_set(&b, PBM_OP_XM_SET, PbmPropXmAuthentic, 1u, kLeverXmAuthentic) == 0) {
                inFlight = true;
                inFlightLever = kLeverXmAuthentic;
                inFlightValue = 1u;
                return true;
            }
            return false;
        }
        if (!xmSlaveAuthenticSent) {
            if (pagani_bm_set(&b, PBM_OP_XM_SET, PbmPropXmSlaveAuthentic, 1u, kLeverXmSlaveAuthentic) == 0) {
                inFlight = true;
                inFlightLever = kLeverXmSlaveAuthentic;
                inFlightValue = 1u;
                return true;
            }
            return false;
        }
        const bool pdAttached =
            pv.online && (pv.adapterKind == AdapterKind::UsbPd || pv.adapterKind == AdapterKind::UsbPdPps);
        if (!pdAttached || vdmStage == XmVdmStage::Done || nowMs < xmNextStepMs) {
            return false;
        }

        if (vdmStage == XmVdmStage::Idle) {
            if (inSourceBackoff(nowMs)) {
                return false;
            }
            if (pagani_bm_has(&b, PbmXmPdo2) && b.value[PbmXmPdo2] == 0) {
                // Keep Idle while pdo2 == 0: avoids DR_SWAP on 5V-only hosts, while still starting VDM if PD updates.
                return false;
            }
            raisedRequestActive = true;
            if (port.known && port.connected && port.sink && port.pd && port.partnerType == kUcsiPartnerDfp) {
                wantDrSwapToHost = true;
                vdmStage = XmVdmStage::WaitDrSwap;
                xmNextStepMs = nowMs + kDrSwapSettleMs;
                return false;
            }
            vdmStage = XmVdmStage::CheckSvid;
            svidChecks = 0;
        } else if (vdmStage == XmVdmStage::WaitDrSwap) {
            wantDrSwapToHost = false;
            vdmStage = XmVdmStage::CheckSvid;
            svidChecks = 0;
            needRefreshForSvid = true;
            xmNextStepMs = nowMs + kSvidRefreshDelayMs;
            return false;
        }

        if (vdmStage == XmVdmStage::CheckSvid) {
            const uint32_t svid = pagani_bm_has(&b, PbmXmAdapterSvid)
                                      ? (static_cast<uint32_t>(b.value[PbmXmAdapterSvid]) & 0xffffu)
                                      : 0u;
            if (svid == kXiaomiAdapterSvid) {
                vdmStage = XmVdmStage::VerifyProcStart;
            } else if (svidChecks < kSvidPollMaxAttempts) {
                ++svidChecks;
                needRefreshForSvid = true;
                xmNextStepMs = nowMs + kSvidPollDelayMs;
                return false;
            } else {
                vdmStage = XmVdmStage::SetPdVerified;
            }
        }

        if (vdmStage == XmVdmStage::Cmd4Seed || vdmStage == XmVdmStage::Cmd5Random) {
            uint32_t words[4] = {};
            const bool isRandom = (vdmStage == XmVdmStage::Cmd5Random);
            makeVdmWords(isRandom, nowMs, words);
            const uint32_t prop = isRandom ? PbmPropXmVdmRandom : PbmPropXmVdmSeed;
            if (pagani_bm_set_vdm(&b, prop, words, kLeverXmVdm) == 0) {
                inFlight = true;
                inFlightLever = kLeverXmVdm;
                inFlightValue = 0u;
                return true;
            }
            return false;
        }

        uint32_t xmProp = 0;
        uint32_t xmVal = 0;
        PolicyLever xmLever = kLeverXmVdm;
        switch (vdmStage) {
            case XmVdmStage::VerifyProcStart: xmProp = PbmPropXmVerifyProcess; xmVal = 1u; break;
            case XmVdmStage::Cmd1:            xmProp = PbmPropXmVdmCmd1; xmVal = 0u; break;
            case XmVdmStage::Cmd2:            xmProp = PbmPropXmVdmCmd2; xmVal = 0u; break;
            case XmVdmStage::Cmd3:            xmProp = PbmPropXmVdmCmd3; xmVal = 0u; break;
            case XmVdmStage::Cmd7RemoveComp:  xmProp = PbmPropXmVdmRemoveComp; xmVal = 1u; break;
            case XmVdmStage::Cmd6Verify:      xmProp = PbmPropXmVdmVerify; xmVal = 1u; break;
            case XmVdmStage::VerifyProcEnd:   xmProp = PbmPropXmVerifyProcess; xmVal = 0u; break;
            case XmVdmStage::SetPdVerified:
                if (cfg.realMippsAuth && mippsAuthChecked && !mippsAdapterVerified) {
                    xmPdVerifiedSent = false;
                    vdmStage = XmVdmStage::Done;
                    xmNextStepMs = 0;
                    return false;
                }
                xmProp = PbmPropXmPdVerified;
                xmVal = 1u;
                xmLever = kLeverXmPdVerified;
                break;
            default: xmLever = kLeverNone; break;
        }
        if (xmLever != kLeverNone && pagani_bm_set(&b, PBM_OP_XM_SET, xmProp, xmVal, xmLever) == 0) {
            inFlight = true;
            inFlightLever = xmLever;
            inFlightValue = xmVal;
            return true;
        }
        return false;
    }
};

// ---- Pure integer charging thermal PID controller (clean-room adapted for muyu SM8635) ----
//   - Weighted virtual skin temperature with 10 C glitch rejection (up to 2 skips) and
//     fail-safe fallback to ADSP battery temperature.
//   - Incremental PID with 100 mA quantization and 200 mA deadband to prevent GLINK chatter.
//   - Pack JEITA safety backstop (45/46/47 C enter, 1.5 C hysteresis) on raw battery_mc.
//   - USB-C connector NTC safety backstop (60 C enter / 55 C exit -> 1000 mA cap).
//   - Disconnect reset (level=0, fccUa=12300000 uA) emitted once when exiting control.
//   - Scaled to muyu live-fdt mi,thermal range: 500..12300 mA (prop 10 index 0..15).

constexpr int32_t kCtTempNone = static_cast<int32_t>(-2147483647 - 1);
constexpr uint32_t kCtPollMs = 2000u;
constexpr uint32_t kCtFccDefaultUa = kMaxChargeCapMa * 1000u;  // 12,300,000 uA
constexpr uint32_t kCtFccMinUa = kMinChargeCapMa * 1000u;      //    500,000 uA
constexpr uint32_t kCtFccQuantUa = 100000u;                    //    100 mA quantization step
constexpr uint32_t kCtFccDeadbandUa = 200000u;                 //    200 mA GLINK deadband
constexpr int32_t kCtGlitchDeltaMc = 10001;                    // reject >= 10.001 C jump
constexpr uint8_t kCtGlitchMaxSkips = 2u;
constexpr uint32_t kCtTgameGpuEnterPm = 450u;
constexpr uint32_t kCtTgameGpuExitPm = 250u;
constexpr uint32_t kCtTgameDwellMs = 30000u;
constexpr uint32_t kCtMaxThermalLevel = 15u;
constexpr int32_t kCtUsbHotEnterMc = 60000;
constexpr int32_t kCtUsbHotExitMc = 55000;
constexpr int32_t kCtTempCutoffHighMc = 55000;       // >= 55.0 C hard cutoff
constexpr int32_t kCtTempCutoffHighClearMc = 52000;  // <= 52.0 C hysteresis clear
constexpr int32_t kCtTempCutoffLowMc = 0;            // <  0.0 C hard cutoff
constexpr int32_t kCtTempCutoffLowClearMc = 2000;    // >= 2.0 C hysteresis clear

enum class ChargeThermalProfile : uint8_t {
    Normal = 0,   // screen ON, normal use
    ChgOnly = 1,  // screen OFF, charging only
    Tgame = 2,    // screen ON + sustained 3D load
};

struct CtMonitorStep {
    int32_t trigMc;
    int32_t clrMc;
    uint16_t levelNormal;  // prop 10 thermal index (0..15) when screen on
};

struct CtSicStep {
    int32_t trigMc;
    int32_t clrMc;
    int32_t targetMc;
    int32_t ks;
    int32_t ki;
    int32_t kc;
    uint32_t maxMa;
    uint32_t minMa;
};

static constexpr uint32_t kCtMonitorLevels = 12u;
static constexpr uint32_t kCtSicNormalLevels = 9u;
static constexpr uint32_t kCtSicChgOnlyLevels = 9u;
static constexpr uint32_t kCtSicTgameLevels = 10u;

static const CtMonitorStep kCtMonitorTable[kCtMonitorLevels] MUYU_CT_RO_CONST = {
    { 33000, 31000,  3u },
    { 34000, 33000,  7u },
    { 35000, 34000,  7u },
    { 37000, 35000,  8u },
    { 38500, 37000,  9u },
    { 39000, 38500, 10u },
    { 39500, 39300, 10u },
    { 41000, 40000, 11u },
    { 42000, 41000, 13u },
    { 43000, 42000, 14u },
    { 44500, 43000, 14u },
    { 45000, 44500, 15u },
};

static const CtSicStep kCtSicNormal[kCtSicNormalLevels] MUYU_CT_RO_CONST = {
    { 15000, 14000,     0,        0,      0, 0, 12300u, 12300u },
    { 33500, 29000, 34700,        0,      0, 0, 12300u, 12300u },
    { 35500, 34500, 36000, 10650000, 670000, 0, 12300u,  5000u },
    { 38500, 37500, 39200, 10650000, 670000, 0, 10500u,  4400u },
    { 39500, 39000, 40000, 10650000, 670000, 0,  9000u,  3600u },
    { 40500, 39700, 43000, 10650000, 670000, 0,  6200u,  2500u },
    { 44000, 43500, 44000, 10650000, 670000, 0,  1000u,  1000u },
    { 45000, 44500, 45000, 10650000, 670000, 0,   500u,   500u },
    { 45500, 45000, 45500, 10650000, 670000, 0,   500u,   500u },
};

static const CtSicStep kCtSicChgOnly[kCtSicChgOnlyLevels] MUYU_CT_RO_CONST = {
    { 15000, 14000,     0,        0,      0, 0, 12300u, 12300u },
    { 33500, 29000, 34500,        0,      0, 0, 10500u, 10500u },
    { 35500, 34500, 37100, 10650000, 670000, 0,  9000u,  4400u },
    { 38500, 37500, 39200, 10650000, 670000, 0,  7000u,  3600u },
    { 39500, 39000, 40000, 10650000, 670000, 0,  5000u,  2500u },
    { 40500, 39700, 42800, 10650000, 670000, 0,  3000u,  2000u },
    { 44000, 43500, 44000, 10650000, 670000, 0,  1000u,  1000u },
    { 45000, 44500, 45000, 10650000, 670000, 0,   500u,   500u },
    { 45500, 45000, 45500, 10650000, 670000, 0,   500u,   500u },
};

static const CtSicStep kCtSicTgame[kCtSicTgameLevels] MUYU_CT_RO_CONST = {
    { 15000, 14000,     0,        0,      0, 0, 12300u, 12300u },
    { 28000, 25000,     0,        0,      0, 0, 12300u, 12300u },
    { 30000, 29000,     0,        0,      0, 0, 12300u, 12300u },
    { 34000, 32500, 35500,        0,      0, 0, 12300u, 12300u },
    { 36000, 35000, 37500, 10650000, 670000, 0, 12300u,  9000u },
    { 38000, 37500, 39000, 10650000, 670000, 0,  9000u,  1000u },
    { 41000, 40000, 42500, 10650000, 670000, 0,  4000u,  2500u },
    { 45500, 44500, 45500, 10650000, 670000, 0,  2800u,  2000u },
    { 46500, 46000, 46500, 10650000, 670000, 0,  2000u,  1000u },
    { 47000, 46700, 47000,  6650000, 670000, 0,   500u,   500u },
};

struct ChargeThermalInput {
    int32_t batteryMc = kCtTempNone;
    int32_t quietMc = 0;
    int32_t cpuMc = 0;
    int32_t wifiMc = 0;
    int32_t charger0Mc = 0;
    int32_t usbMc = kCtTempNone;
    bool boardValid = false;
    bool usbValid = false;
    bool external = false;
    bool panelOff = false;
    uint32_t gpuBusyPm = 0;
    uint32_t dtMs = kCtPollMs;
    uint32_t maxLevel = kCtMaxThermalLevel;
};

struct ChargeThermalOutput {
    int32_t virtualMc = kCtTempNone;
    ChargeThermalProfile profile = ChargeThermalProfile::Normal;
    bool sensorFallback = false;
    uint8_t jeitaTier = 0;
    bool usbHot = false;
    bool tempCutoff = false;
    uint8_t thermalLevel = 0;          // 0..15 for BATT_CHG_CTRL_LIM (prop 10)
    uint32_t fccUa = kCtFccDefaultUa;  // 500000..12300000 uA
    uint8_t mappedLevel = 0;           // max(thermalLevel, thermalLevelForMa(fccUa/1000))
    bool writeDue = false;
};

class ChargeThermalController {
  public:
    bool active = false;
    ChargeThermalProfile profile = ChargeThermalProfile::Normal;
    bool hasVirtual = false;
    bool sensorFallback = false;
    uint8_t glitchStreak = 0;
    bool sicHistValid = false;
    uint8_t jeitaTier = 0;
    bool usbHot = false;
    bool tempCutoff = false;
    int32_t virtualMc = kCtTempNone;
    int32_t histMc[3] = {};
    uint16_t monitorFlags = 0;
    uint16_t sicFlags = 0;
    uint32_t gameEnterMs = 0;
    uint32_t gameExitMs = 0;
    uint32_t sicFccUa = kCtFccDefaultUa;
    uint32_t appliedFccUa = kCtFccDefaultUa;
    uint8_t appliedLevel = 0;
    bool needResetSend = false;

    void reset()
    {
        *this = ChargeThermalController{};
    }

    static int32_t virtualRawMc(const ChargeThermalInput &in, bool *fallbackOut)
    {
        if (in.batteryMc == kCtTempNone) {
            if (fallbackOut) *fallbackOut = true;
            return kCtTempNone;
        }
        if (!in.boardValid) {
            if (fallbackOut) *fallbackOut = true;
            return in.batteryMc;
        }
        if (fallbackOut) *fallbackOut = false;
        // Virtual skin sensor weights from odm/etc/thermal-chg-only.conf [VIRTUAL-SENSOR]:
        //   sensors: battery, quiet_therm, charger_therm0, wifi_therm, cpu_therm
        //   weight:  408, 175, -29, 204, 200; weight_sum: 1000; compensation: 1100 mC
        const int64_t weighted =
            408LL * static_cast<int64_t>(in.batteryMc) +
            175LL * static_cast<int64_t>(in.quietMc) -
            29LL  * static_cast<int64_t>(in.charger0Mc) +
            204LL * static_cast<int64_t>(in.wifiMc) +
            200LL * static_cast<int64_t>(in.cpuMc);
        return static_cast<int32_t>(weighted / 1000LL + 1100LL);
    }

    static uint8_t updateJeita(uint8_t curTier, int32_t batteryMc)
    {
        static const int32_t kTrig[3] MUYU_CT_RO_CONST = { 45000, 46000, 47000 };
        static const int32_t kClr[3]  MUYU_CT_RO_CONST = { 43500, 44500, 45500 };
        if (batteryMc == kCtTempNone) return 0u;
        uint8_t tier = 0u;
        for (uint32_t i = 0; i < 3u; ++i) {
            const int32_t thr = (curTier > i) ? kClr[i] : kTrig[i];
            if (batteryMc < thr) break;
            tier = static_cast<uint8_t>(i + 1u);
        }
        return tier;
    }

    static uint32_t quantizeFcc(uint32_t ua, uint32_t minUa, uint32_t maxUa)
    {
        if (ua <= minUa) return minUa;
        if (ua >= maxUa) return maxUa;
        uint32_t q = ((ua + kCtFccQuantUa / 2u) / kCtFccQuantUa) * kCtFccQuantUa;
        if (q < minUa) q = minUa;
        if (q > maxUa) q = maxUa;
        return q;
    }

    ChargeThermalOutput step(const ChargeThermalInput &in)
    {
        ChargeThermalOutput out{};
        out.profile = profile;
        out.sensorFallback = sensorFallback;

        if (!in.external) {
            const bool hadControl = active || needResetSend || appliedLevel != 0u || appliedFccUa != kCtFccDefaultUa;
            reset();
            if (hadControl) {
                out.thermalLevel = 0u;
                out.fccUa = kCtFccDefaultUa;
                out.mappedLevel = 0u;
                out.writeDue = true;
            }
            return out;
        }

        bool fallback = false;
        const int32_t rawVirtual = virtualRawMc(in, &fallback);
        if (rawVirtual == kCtTempNone) return out;

        if (hasVirtual) {
            int64_t diff = static_cast<int64_t>(rawVirtual) - static_cast<int64_t>(virtualMc);
            if (diff < 0) diff = -diff;
            if (diff >= kCtGlitchDeltaMc && glitchStreak < kCtGlitchMaxSkips) {
                ++glitchStreak;
            } else {
                virtualMc = rawVirtual;
                sensorFallback = fallback;
                glitchStreak = 0u;
            }
        } else {
            virtualMc = rawVirtual;
            sensorFallback = fallback;
            hasVirtual = true;
            glitchStreak = 0u;
        }

        const ChargeThermalProfile nextProfile = selectProfile(in);
        if (!active || nextProfile != profile) {
            profile = nextProfile;
            sicFlags = 0u;
            sicHistValid = false;
            active = true;
        }

        const int monIdx = hystMonitor(virtualMc);
        const uint32_t maxLvl = (in.maxLevel >= 1u && in.maxLevel <= kCtMaxThermalLevel)
                                    ? in.maxLevel
                                    : kCtMaxThermalLevel;
        uint32_t level = 0u;
        if (monIdx >= 0 && profile == ChargeThermalProfile::Normal) {
            level = kCtMonitorTable[monIdx].levelNormal;
        }

        const CtSicStep *sicTable = kCtSicNormal;
        uint32_t sicCount = kCtSicNormalLevels;
        if (profile == ChargeThermalProfile::ChgOnly) {
            sicTable = kCtSicChgOnly;
            sicCount = kCtSicChgOnlyLevels;
        } else if (profile == ChargeThermalProfile::Tgame) {
            sicTable = kCtSicTgame;
            sicCount = kCtSicTgameLevels;
        }

        if (!sicHistValid) {
            histMc[0] = histMc[1] = histMc[2] = virtualMc;
            sicHistValid = true;
        } else {
            histMc[2] = histMc[1];
            histMc[1] = histMc[0];
            histMc[0] = virtualMc;
        }

        const int sicIdx = hystSic(sicTable, sicCount, virtualMc);
        uint32_t minUa = kCtFccDefaultUa;
        uint32_t maxUa = kCtFccDefaultUa;
        if (sicIdx < 0) {
            sicFccUa = kCtFccDefaultUa;
        } else {
            const CtSicStep &s = sicTable[sicIdx];
            minUa = s.minMa * 1000u;
            maxUa = s.maxMa * 1000u;
            if (minUa < kCtFccMinUa) minUa = kCtFccMinUa;
            if (maxUa > kCtFccDefaultUa) maxUa = kCtFccDefaultUa;
            int64_t next = static_cast<int64_t>(sicFccUa);
            if (s.ks != 0 || s.ki != 0 || s.kc != 0) {
                const int64_t ek = static_cast<int64_t>(s.targetMc) - static_cast<int64_t>(histMc[0]);
                const int64_t ek1 = static_cast<int64_t>(s.targetMc) - static_cast<int64_t>(histMc[1]);
                const int64_t ek2 = static_cast<int64_t>(s.targetMc) - static_cast<int64_t>(histMc[2]);
                const int64_t delta = ((ek - ek1) * static_cast<int64_t>(s.ks) +
                                       ek * static_cast<int64_t>(s.ki) +
                                       (ek - 2LL * ek1 + ek2) * static_cast<int64_t>(s.kc)) /
                                      1000LL;
                next += delta;
            }
            if (next < static_cast<int64_t>(minUa)) next = static_cast<int64_t>(minUa);
            if (next > static_cast<int64_t>(maxUa)) next = static_cast<int64_t>(maxUa);
            sicFccUa = static_cast<uint32_t>(next);
        }

        // Safety backstops always inspect raw battery_mc / usb_mc (never glitch-filtered).
        if (in.batteryMc >= kCtTempCutoffHighMc || in.batteryMc < kCtTempCutoffLowMc) {
            tempCutoff = true;
        } else if (tempCutoff && in.batteryMc <= kCtTempCutoffHighClearMc && in.batteryMc >= kCtTempCutoffLowClearMc) {
            tempCutoff = false;
        }
        jeitaTier = updateJeita(jeitaTier, in.batteryMc);
        if (in.usbValid && in.usbMc != kCtTempNone) {
            if (in.usbMc >= kCtUsbHotEnterMc) usbHot = true;
            else if (in.usbMc <= kCtUsbHotExitMc) usbHot = false;
        } else {
            usbHot = false;
        }

        uint32_t effFcc = sicFccUa;
        if (tempCutoff) {
            effFcc = 0u;
            level = maxLvl;
        } else if (jeitaTier >= 3u) {
            if (effFcc > 500000u) effFcc = 500000u;
            if (profile == ChargeThermalProfile::Normal && level < 15u) level = 15u;
        } else if (jeitaTier == 2u) {
            if (effFcc > 500000u) effFcc = 500000u;
            if (profile == ChargeThermalProfile::Normal && level < 15u) level = 15u;
        } else if (jeitaTier == 1u) {
            if (effFcc > 1000000u) effFcc = 1000000u;
            if (profile == ChargeThermalProfile::Normal && level < 14u) level = 14u;
        }
        if (!tempCutoff && usbHot && effFcc > 1000000u) effFcc = 1000000u;

        if (level > maxLvl) level = maxLvl;
        uint32_t qFcc = 0u;
        if (tempCutoff) {
            qFcc = 0u;
        } else {
            if (effFcc < kCtFccMinUa) effFcc = kCtFccMinUa;
            if (effFcc > kCtFccDefaultUa) effFcc = kCtFccDefaultUa;
            qFcc = quantizeFcc(effFcc, kCtFccMinUa, kCtFccDefaultUa);
        }
        const uint32_t fccDiff = (qFcc >= appliedFccUa) ? (qFcc - appliedFccUa) : (appliedFccUa - qFcc);
        const bool atBound = (tempCutoff || qFcc == minUa || qFcc == maxUa ||
                              qFcc == kCtFccDefaultUa || qFcc == kCtFccMinUa ||
                              jeitaTier != 0u || usbHot);
        const bool fccChanged = (fccDiff >= kCtFccDeadbandUa) || (atBound && qFcc != appliedFccUa);
        const bool lvlChanged = static_cast<uint8_t>(level) != appliedLevel;

        if (fccChanged) appliedFccUa = qFcc;
        if (lvlChanged) appliedLevel = static_cast<uint8_t>(level);
        needResetSend = true;

        uint32_t mapped = tempCutoff ? maxLvl : MuyuChargePolicy::thermalLevelForMa(appliedFccUa / 1000u, maxLvl);
        if (appliedLevel > mapped) mapped = appliedLevel;
        if (mapped > maxLvl) mapped = maxLvl;

        out.virtualMc = virtualMc;
        out.profile = profile;
        out.sensorFallback = sensorFallback;
        out.jeitaTier = jeitaTier;
        out.usbHot = usbHot;
        out.tempCutoff = tempCutoff;
        out.thermalLevel = appliedLevel;
        out.fccUa = appliedFccUa;
        out.mappedLevel = static_cast<uint8_t>(mapped);
        out.writeDue = fccChanged || lvlChanged;
        return out;
    }

  private:
    ChargeThermalProfile selectProfile(const ChargeThermalInput &in)
    {
        const uint32_t dt = (in.dtMs > 60000u) ? 60000u : in.dtMs;
        if (in.panelOff) {
            gameEnterMs = 0u;
            gameExitMs = 0u;
            return ChargeThermalProfile::ChgOnly;
        }
        if (profile == ChargeThermalProfile::Tgame) {
            if (in.gpuBusyPm < kCtTgameGpuExitPm) {
                gameExitMs += dt;
                if (gameExitMs >= kCtTgameDwellMs) {
                    gameEnterMs = 0u;
                    gameExitMs = 0u;
                    return ChargeThermalProfile::Normal;
                }
            } else {
                gameExitMs = 0u;
            }
            return ChargeThermalProfile::Tgame;
        }
        if (in.gpuBusyPm >= kCtTgameGpuEnterPm) {
            gameEnterMs += dt;
            gameExitMs = 0u;
            if (gameEnterMs >= kCtTgameDwellMs) {
                gameEnterMs = 0u;
                return ChargeThermalProfile::Tgame;
            }
        } else {
            gameEnterMs = 0u;
        }
        return ChargeThermalProfile::Normal;
    }

    int hystMonitor(int32_t tempMc)
    {
        uint16_t f = monitorFlags;
        for (int i = static_cast<int>(kCtMonitorLevels) - 1; i >= 0; --i) {
            if (tempMc >= kCtMonitorTable[i].trigMc)
                f |= static_cast<uint16_t>(1u << static_cast<unsigned>(i));
            else if (tempMc <= kCtMonitorTable[i].clrMc)
                f &= static_cast<uint16_t>(~(1u << static_cast<unsigned>(i)));
        }
        monitorFlags = f;
        for (int i = static_cast<int>(kCtMonitorLevels) - 1; i >= 0; --i) {
            if (f & static_cast<uint16_t>(1u << static_cast<unsigned>(i))) return i;
        }
        return -1;
    }

    int hystSic(const CtSicStep *table, uint32_t count, int32_t tempMc)
    {
        uint16_t f = sicFlags;
        for (int i = static_cast<int>(count) - 1; i >= 0; --i) {
            if (tempMc >= table[i].trigMc)
                f |= static_cast<uint16_t>(1u << static_cast<unsigned>(i));
            else if (tempMc <= table[i].clrMc)
                f &= static_cast<uint16_t>(~(1u << static_cast<unsigned>(i)));
        }
        sicFlags = f;
        for (int i = static_cast<int>(count) - 1; i >= 0; --i) {
            if (f & static_cast<uint16_t>(1u << static_cast<unsigned>(i))) return i;
        }
        return -1;
    }
};

}  // namespace muyupower
