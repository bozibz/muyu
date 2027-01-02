// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable PMIC GLINK BATTMGR (owner 0x800a) protocol client combining PbmState,
// MuyuPowerValues, CurrentSignTracker, Reserve, and MuyuChargePolicy.
// Freestanding: no libc, no locks, no allocation, no I/O.
#pragma once
#include <stdint.h>
#include "protocol/BatteryBattmgr.h"
#include "MuyuAdc5Gen3.h"
#include "MuyuPowerValues.h"
#include "MuyuChargePolicy.h"

namespace muyupower {

constexpr uint64_t kFastPeriodIdleMs = 5000ULL;
constexpr uint64_t kFastPeriodActiveMs = 2000ULL;
constexpr uint64_t kSlowPeriodMs = 60000ULL;
constexpr uint64_t kSubscribeTimeoutMs = 1000ULL;
constexpr uint64_t kGetTimeoutMs = 1000ULL;
constexpr uint64_t kSetTimeoutMs = 2500ULL;

struct BattmgrConfig {
    bool enabled = false;
    bool activeMode = false;
    uint32_t chargeLimitPct = 0;
    uint32_t chargeCapMa = 0;
    bool inputSuspend = false;
    bool bypassCharging = false;
    bool xmFastChargeUnlock = false;
    bool useSmartChg = false;
    bool realMippsAuth = false;
    bool chargeThermal = false;
    CurrentSignMode currentSignMode = CurrentSignMode::Auto;
};

struct MuyuBatterySnapshot {
    bool enabled = false;
    bool channelUp = false;
    bool valid = false;
    uint32_t generation = 0;
    uint8_t layout = PbmLayoutUnknown;
    bool layoutAssumed = false;
    bool notifySubscribed = false;
    uint32_t cyclesDone = 0;
    uint32_t responses = 0;
    uint32_t notifications = 0;
    uint32_t errors = 0;
    uint32_t timeouts = 0;
    uint32_t ignored = 0;
    int32_t rawStatus = 0;
    int32_t rawCurrentUa = 0;
    uint32_t rawAdapterType = 0;
    uint32_t rawUsbType = 0;
    uint32_t rawChargeLimitUa = 0;
    uint32_t rawInputLimitUa = 0;
    uint64_t validMask = 0;
    int32_t rawCap = 0;
    int32_t rawVoltUv = 0;
    int32_t rawTemp = 0;
    int32_t rawChargeCounter = 0;
    int32_t rawDesign = 0;
    int32_t rawFull = 0;
    int32_t rawCycles = 0;
    int32_t rawChargeLimitMax = 0;
    int32_t rawUsbOnline = 0;
    int32_t rawUsbVoltUv = 0;
    int32_t rawUsbCurrUa = 0;
    int32_t rawUsbMaxUa = 0;
    CurrentSignMode signMode = CurrentSignMode::Auto;
    bool signLocked = false;
    bool signChargePositive = false;
    uint32_t lastSetDone = 0;
    uint32_t lastSetTag = 0;
    uint32_t lastSetValue = 0;
    int32_t lastSetResult = 0;
    PowerValues power = {};
    ReserveView reserve = {};
    ChargePolicyView policy = {};
    ChargeThermalOutput thermalOut = {};
};

class MuyuBattmgrClient {
  public:
    BattmgrConfig config = {};
    PbmState bm = {};
    CurrentSignTracker sign = {};
    Reserve reserveState = {};
    MuyuChargePolicy policy = {};
    ChargeThermalController chargeThermal = {};
    adc5::BoardTherms boardTherms = {};
    bool boardThermsSet = false;
    bool panelOff = false;
    uint32_t gpuBusyPm = 0;
    uint64_t lastThermalStepMs = 0;
    PortHint portHint = {};

    bool channelUp = false;
    bool subscribeQueued = false;
    bool awaitingSubscribe = false;
    uint64_t subscribeDeadlineMs = 0;
    uint64_t requestDeadlineMs = 0;
    uint64_t nextRefreshMs = 0;
    uint64_t nextSlowMs = 0;
    uint64_t portHintMs = 0;

    uint32_t generation = 0;
    MuyuBatterySnapshot latest = {};

    void configure(const BattmgrConfig &c)
    {
        config = c;
        sign.configure(c.currentSignMode);
        policy.cfg.activeMode = c.activeMode;
        policy.cfg.chargeLimitPct = MuyuChargePolicy::validLimitPct(c.chargeLimitPct) ? c.chargeLimitPct : 0u;
        policy.cfg.chargeCapMa = MuyuChargePolicy::validChargeCapMa(c.chargeCapMa) ? c.chargeCapMa : 0u;
        policy.cfg.inputSuspend = c.inputSuspend;
        policy.cfg.bypassCharging = c.bypassCharging;
        policy.cfg.xmFastChargeUnlock = c.xmFastChargeUnlock;
        policy.cfg.useSmartChg = c.useSmartChg;
        policy.cfg.realMippsAuth = c.realMippsAuth;
    }

    void setAuthRandomFn(ChargeAuthRandomFn fn)
    {
        policy.randomFn = fn;
    }

    void updateBoardTherms(const adc5::BoardTherms &t)
    {
        boardTherms = t;
        boardThermsSet = true;
    }

    void setThermalContext(bool isPanelOff, uint32_t gpuPm)
    {
        panelOff = isPanelOff;
        gpuBusyPm = gpuPm > 1000u ? 1000u : gpuPm;
    }

    void setChargeLimit(uint32_t pct, uint64_t nowMs)
    {
        if (!MuyuChargePolicy::validLimitPct(pct)) return;
        config.chargeLimitPct = pct;
        policy.cfg.chargeLimitPct = pct;
        evaluatePolicy(nowMs);
        refreshSnapshot(nowMs);
    }

    void setChargeCapMa(uint32_t ma, uint64_t nowMs)
    {
        if (!MuyuChargePolicy::validChargeCapMa(ma)) return;
        config.chargeCapMa = ma;
        policy.cfg.chargeCapMa = ma;
        evaluatePolicy(nowMs);
        refreshSnapshot(nowMs);
    }

    void setInputSuspend(bool suspend, uint64_t nowMs)
    {
        config.inputSuspend = suspend;
        policy.cfg.inputSuspend = suspend;
        evaluatePolicy(nowMs);
        refreshSnapshot(nowMs);
    }

    void setBypassCharging(bool bypass, uint64_t nowMs)
    {
        config.bypassCharging = bypass;
        policy.cfg.bypassCharging = bypass;
        evaluatePolicy(nowMs);
        refreshSnapshot(nowMs);
    }

    bool takeDrSwapToHost()
    {
        return policy.takeDrSwapToHost();
    }

    void forceRefresh(uint64_t nowMs)
    {
        (void)nowMs;
        if (!config.enabled || !channelUp) return;
        pagani_bm_refresh(&bm, 1);
    }

    void setPortHint(const PortHint &hint, uint64_t nowMs)
    {
        const bool changed = portHint.known != hint.known ||
                             portHint.connected != hint.connected ||
                             portHint.sink != hint.sink ||
                             portHint.pd != hint.pd ||
                             portHint.powerMode != hint.powerMode ||
                             portHint.partnerType != hint.partnerType ||
                             portHint.rdo != hint.rdo;
        portHint = hint;
        if (changed) {
            portHintMs = nowMs;
            if (config.enabled && channelUp) {
                pagani_bm_refresh(&bm, 0);
            }
        }
    }

    // Clear battery reserve drain-settle latch on s2idle wake or ADSP/PMIC reset
    // (ref: onepluspad-2pro-macos v1.0.1 commit 1675322) so a negotiating charger gets
    // a fresh 30 s kDrainSettleMs window while offline <= 2% stays immediately critical.
    void wake()
    {
        reserveState.reset();
    }

    void onChannelState(bool up, uint64_t nowMs)
    {
        channelUp = up;
        pagani_bm_init(&bm);
        policy.resetAll();
        chargeThermal.reset();
        boardTherms = {};
        boardThermsSet = false;
        lastThermalStepMs = 0;
        reserveState.reset();
        sign.configure(config.currentSignMode);
        portHint = {};
        portHintMs = 0;
        subscribeQueued = false;
        awaitingSubscribe = false;
        subscribeDeadlineMs = 0;
        requestDeadlineMs = 0;
        nextRefreshMs = 0;
        nextSlowMs = 0;
        pendingIsSubscribe_ = false;
        pendingIsSet_ = false;
        lastSetDoneSeen_ = 0;
        if (!up || !config.enabled) {
            refreshSnapshot(nowMs);
            return;
        }
        subscribeQueued = true;
        refreshSnapshot(nowMs);
    }

    bool beginStop(uint64_t nowMs)
    {
        policy.stopping = true;
        if (!config.enabled || !channelUp) return false;
        policy.evaluate(bm, latest.power, portHint, nowMs);
        return hasPendingStopWork();
    }

    bool hasPendingStopWork() const
    {
        return config.enabled && channelUp &&
               (bm.queued > 0 || bm.set_in_flight != 0 || policy.needsRestoreWrite());
    }

    bool takeRequest(uint8_t *out, uint32_t capacity, uint32_t &lengthOut, uint64_t nowMs)
    {
        (void)nowMs;
        lengthOut = 0;
        if (!config.enabled || !channelUp || !out) return false;
        if (subscribeQueued) {
            if (capacity < PBM_NOTIFY_REQUEST_BYTES) return false;
            lengthOut = pagani_bm_enable_request(out);
            pendingIsSubscribe_ = true;
            return true;
        }
        if (awaitingSubscribe) return false;
        if (capacity < PBM_VDM_REQUEST_BYTES) return false;
        const uint32_t n = pagani_bm_next(&bm, out);
        if (!n) return false;
        lengthOut = n;
        pendingIsSubscribe_ = false;
        pendingIsSet_ = (bm.set_in_flight != 0);
        return true;
    }

    void requestSent(bool ok, uint64_t nowMs)
    {
        if (pendingIsSubscribe_) {
            pendingIsSubscribe_ = false;
            if (!ok) return;  // retry on next pump
            subscribeQueued = false;
            awaitingSubscribe = true;
            subscribeDeadlineMs = nowMs + kSubscribeTimeoutMs;
            return;
        }
        if (!ok) {
            pagani_bm_timeout(&bm);
            requestDeadlineMs = 0;
            if (bm.last_set_done != lastSetDoneSeen_) {
                lastSetDoneSeen_ = bm.last_set_done;
                policy.onWriteFinished(bm.last_set.tag, bm.last_set.value, bm.last_set_result, nowMs);
                refreshSnapshot(nowMs);
            }
            return;
        }
        requestDeadlineMs = nowMs + (pendingIsSet_ ? kSetTimeoutMs : kGetTimeoutMs);
    }

    bool receive(const uint8_t *data, uint32_t length, uint64_t nowMs)
    {
        if (!config.enabled || !channelUp) return false;
        const int r = pagani_bm_receive(&bm, data, length);
        if (r == PbmIgnored) return false;

        if (r == PbmEnabled) {
            awaitingSubscribe = false;
            subscribeDeadlineMs = 0;
            pagani_bm_refresh(&bm, 1);
            return false;
        }

        if (r == PbmSetDone) {
            requestDeadlineMs = 0;
            lastSetDoneSeen_ = bm.last_set_done;
            policy.onWriteFinished(bm.last_set.tag, bm.last_set.value, bm.last_set_result, nowMs);
            evaluatePolicy(nowMs);
            refreshSnapshot(nowMs);
            return true;
        }

        if (r == PbmNotified) {
            return false;
        }

        if (r == PbmAnswer || r == PbmCycleDone) {
            requestDeadlineMs = 0;
            if (r == PbmCycleDone) {
                if (pagani_bm_has(&bm, PbmStatus) && pagani_bm_has(&bm, PbmCurrent)) {
                    sign.observe(bm.value[PbmStatus], bm.value[PbmCurrent]);
                }
                refreshSnapshot(nowMs);
                policy.smartChg.verifyReadback(bm, latest.power.online);
                evaluateChargeThermal(nowMs);
                evaluatePolicy(nowMs);
                // Re-snapshot if policy updated hold state.
                refreshSnapshot(nowMs);
                scheduleNextRefresh(nowMs, bm.slow_due != 0 && pagani_bm_has(&bm, PbmDesign) &&
                                           pagani_bm_has(&bm, PbmFull));
                return true;
            }
        }
        return false;
    }

    bool tick(uint64_t nowMs)
    {
        if (!config.enabled || !channelUp) return false;
        bool updated = false;

        if (awaitingSubscribe && subscribeDeadlineMs && nowMs >= subscribeDeadlineMs) {
            awaitingSubscribe = false;
            subscribeDeadlineMs = 0;
            pagani_bm_refresh(&bm, 1);
        }

        if (requestDeadlineMs && nowMs >= requestDeadlineMs && pagani_bm_busy(&bm)) {
            requestDeadlineMs = 0;
            const uint32_t prevCycles = bm.cycles_done;
            pagani_bm_timeout(&bm);
            if (bm.last_set_done != lastSetDoneSeen_) {
                lastSetDoneSeen_ = bm.last_set_done;
                policy.onWriteFinished(bm.last_set.tag, bm.last_set.value, bm.last_set_result, nowMs);
                updated = true;
            }
            if (bm.cycles_done != prevCycles) {
                if (pagani_bm_has(&bm, PbmStatus) && pagani_bm_has(&bm, PbmCurrent)) {
                    sign.observe(bm.value[PbmStatus], bm.value[PbmCurrent]);
                }
                refreshSnapshot(nowMs);
                evaluatePolicy(nowMs);
                refreshSnapshot(nowMs);
                scheduleNextRefresh(nowMs, bm.slow_due != 0 && pagani_bm_has(&bm, PbmDesign) &&
                                           pagani_bm_has(&bm, PbmFull));
                updated = true;
            }
        }

        if (!subscribeQueued && !awaitingSubscribe && !pagani_bm_busy(&bm)) {
            const bool needSlow = !nextSlowMs || nowMs >= nextSlowMs ||
                                  !pagani_bm_has(&bm, PbmDesign) || !pagani_bm_has(&bm, PbmFull);
            if (!policy.stopping && bm.cursor >= PbmFields && (!nextRefreshMs || nowMs >= nextRefreshMs)) {
                pagani_bm_refresh(&bm, needSlow ? 1 : 0);
                scheduleNextRefresh(nowMs, needSlow);
            }
            evaluatePolicy(nowMs);
        }

        return updated;
    }

    uint64_t deadline(uint64_t nowMs) const
    {
        if (!config.enabled || !channelUp) return 0;
        uint64_t d = 0;
        auto pick = [&d](uint64_t t) {
            if (t && (!d || t < d)) d = t;
        };
        if (subscribeQueued) {
            pick(nowMs ? nowMs : 1ULL);
        } else if (awaitingSubscribe) {
            pick(subscribeDeadlineMs);
        } else if (pagani_bm_busy(&bm)) {
            pick(requestDeadlineMs);
        } else {
            if (bm.queued > 0 || bm.cursor < PbmFields) {
                pick(nowMs ? nowMs : 1ULL);
            } else {
                pick(nextRefreshMs);
            }
            pick(policy.nextWakeMs(bm, latest.power, nowMs));
        }
        return d;
    }

    void refreshSnapshot(uint64_t nowMs)
    {
        MuyuBatterySnapshot s;
        s.enabled = config.enabled;
        s.channelUp = channelUp;
        s.layout = bm.layout;
        s.layoutAssumed = bm.layout_assumed != 0;
        s.notifySubscribed = bm.enabled != 0;
        s.cyclesDone = bm.cycles_done;
        s.responses = bm.responses;
        s.notifications = bm.notifications;
        s.errors = bm.errors;
        s.timeouts = bm.timeouts;
        s.ignored = bm.ignored;
        s.rawStatus = pagani_bm_has(&bm, PbmStatus) ? bm.value[PbmStatus] : 0;
        s.rawCurrentUa = pagani_bm_has(&bm, PbmCurrent) ? bm.value[PbmCurrent] : 0;
        s.rawAdapterType = pagani_bm_has(&bm, PbmUsbAdapter) ? uint32_t(bm.value[PbmUsbAdapter]) : 0u;
        s.rawUsbType = pagani_bm_has(&bm, PbmUsbType) ? uint32_t(bm.value[PbmUsbType]) : 0u;
        s.rawChargeLimitUa = pagani_bm_has(&bm, PbmChargeLimit) ? uint32_t(bm.value[PbmChargeLimit]) : 0u;
        s.rawInputLimitUa = pagani_bm_has(&bm, PbmUsbInputLimit) ? uint32_t(bm.value[PbmUsbInputLimit]) : 0u;
        s.validMask = bm.valid;
        s.rawCap = pagani_bm_has(&bm, PbmCapacity) ? bm.value[PbmCapacity] : 0;
        s.rawVoltUv = pagani_bm_has(&bm, PbmVoltage) ? bm.value[PbmVoltage] : 0;
        s.rawTemp = pagani_bm_has(&bm, PbmTemperature) ? bm.value[PbmTemperature] : 0;
        s.rawChargeCounter = pagani_bm_has(&bm, PbmChargeCounter) ? bm.value[PbmChargeCounter] : 0;
        s.rawDesign = pagani_bm_has(&bm, PbmDesign) ? bm.value[PbmDesign] : 0;
        s.rawFull = pagani_bm_has(&bm, PbmFull) ? bm.value[PbmFull] : 0;
        s.rawCycles = pagani_bm_has(&bm, PbmCycles) ? bm.value[PbmCycles] : 0;
        s.rawChargeLimitMax = pagani_bm_has(&bm, PbmChargeLimitMax) ? bm.value[PbmChargeLimitMax] : 0;
        s.rawUsbOnline = pagani_bm_has(&bm, PbmUsbOnline) ? bm.value[PbmUsbOnline] : 0;
        s.rawUsbVoltUv = pagani_bm_has(&bm, PbmUsbVoltage) ? bm.value[PbmUsbVoltage] : 0;
        s.rawUsbCurrUa = pagani_bm_has(&bm, PbmUsbCurrent) ? bm.value[PbmUsbCurrent] : 0;
        s.rawUsbMaxUa = pagani_bm_has(&bm, PbmUsbCurrentMax) ? bm.value[PbmUsbCurrentMax] : 0;
        s.signMode = sign.mode;
        s.signLocked = sign.locked;
        s.signChargePositive = sign.chargePositive;
        s.lastSetDone = bm.last_set_done;
        s.lastSetTag = bm.last_set.tag;
        s.lastSetValue = bm.last_set.value;
        s.lastSetResult = bm.last_set_result;

        s.power = mapPower(bm, portHint, sign, policy.holdActive);
        s.valid = s.power.valid;
        if (s.valid) {
            s.reserve = reserve(reserveState, s.power, nowMs);
        }
        s.policy = policy.view();
        s.thermalOut = lastThermalOut_;
        ++generation;
        s.generation = generation;
        latest = s;
    }

  private:
    void evaluateChargeThermal(uint64_t nowMs)
    {
        if (!config.chargeThermal) {
            policy.cfg.chargeThermalCapMa = 0u;
            lastThermalOut_ = {};
            return;
        }
        ChargeThermalInput in{};
        in.external = latest.power.online;
        in.panelOff = panelOff;
        in.gpuBusyPm = gpuBusyPm;
        in.dtMs = (lastThermalStepMs && nowMs >= lastThermalStepMs)
                      ? static_cast<uint32_t>(nowMs - lastThermalStepMs)
                      : kCtPollMs;
        lastThermalStepMs = nowMs;
        in.maxLevel = (latest.rawChargeLimitMax >= 1 && latest.rawChargeLimitMax <= 15)
                          ? static_cast<uint32_t>(latest.rawChargeLimitMax)
                          : kCtMaxThermalLevel;
        // rawTemp is in 0.01 C; ChargeThermalController uses millidegrees C (0.001 C).
        in.batteryMc = (pagani_bm_has(&bm, PbmTemperature) && latest.power.temperatureValid)
                           ? latest.rawTemp * 10
                           : kCtTempNone;
        if (boardThermsSet) {
            in.boardValid = boardTherms.boardValid();
            in.quietMc = boardTherms.quietMc;
            in.cpuMc = boardTherms.cpuMc;
            in.wifiMc = boardTherms.wifiMc;
            in.charger0Mc = boardTherms.charger0Mc;
            in.usbValid = boardTherms.usbValid();
            in.usbMc = boardTherms.usbMc;
        }
        lastThermalOut_ = chargeThermal.step(in);
        if (!in.external || (!lastThermalOut_.tempCutoff && lastThermalOut_.fccUa >= kCtFccDefaultUa &&
                             lastThermalOut_.jeitaTier == 0u && !lastThermalOut_.usbHot)) {
            policy.cfg.chargeThermalCapMa = 0u;
        } else {
            const uint32_t capMa = lastThermalOut_.fccUa / 1000u;
            policy.cfg.chargeThermalCapMa = (capMa < kMinChargeCapMa) ? kMinChargeCapMa : capMa;
        }
    }

    void scheduleNextRefresh(uint64_t nowMs, bool refreshedSlow = false)
    {
        const bool fastActive = (latest.power.online && (latest.power.charging || policy.holdActive)) ||
                                (portHintMs && nowMs >= portHintMs && nowMs - portHintMs < 10000ULL);
        nextRefreshMs = nowMs + (fastActive ? kFastPeriodActiveMs : kFastPeriodIdleMs);
        if (refreshedSlow) nextSlowMs = nowMs + kSlowPeriodMs;
    }

    void evaluatePolicy(uint64_t nowMs)
    {
        policy.evaluate(bm, latest.power, portHint, nowMs);
        if (policy.takeNeedRefresh()) pagani_bm_refresh(&bm, 0);
    }

    bool pendingIsSubscribe_ = false;
    bool pendingIsSet_ = false;
    uint32_t lastSetDoneSeen_ = 0;
    ChargeThermalOutput lastThermalOut_ = {};
};

}  // namespace muyupower
