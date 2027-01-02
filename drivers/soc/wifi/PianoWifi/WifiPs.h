// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Portable 802.11 STA powersave state machine for WMI (no kernel headers; host tests: tests/ps_host.cpp).
//
// Strictly uses public WMI protocol IDs already defined in WifiHw.h:
//   - WMI_STA_POWERSAVE_MODE  (0x09001, tag 0x06c): vdev_id, mode (0 off, 1 on)
//   - WMI_STA_POWERSAVE_PARAM (0x09002, tag 0x06d): vdev_id, param, value
//       0 = RX_WAKE_POLICY     (0 = wake on TIM/DTIM/RX)
//       1 = TX_WAKE_THRESHOLD  (1 = always wake firmware on TX)
//       2 = PSPOLL_COUNT       (0 = no max)
//       3 = INACTIVITY_TIME    (ms without traffic before dozing)
//
// Enable sequence (one WMI command per worker turn, resilient to transport-busy):
//   step 0: WMI_VDEV_PARAM_DTIM_POLICY (0x47) = STICK (3) (ref: erhai bc04a876)
//   step 1: INACTIVITY_TIME = idleMs
//   step 2: RX_WAKE_POLICY  = kWmiStaPsRxWakePolicyWake (beacon/DTIM wake)
//   step 3: TX_WAKE_THRESHOLD = kWmiStaPsTxWakeThresholdAlways (FW wake on TX)
//   step 4: WMI_STA_POWERSAVE_MODE = kWmiStaPsOn
// 待对照 muyu 实时 FDT/厂商模块核实: confirm WCN7850 accepts WMI_VDEV_PARAM_DTIM_POLICY = 3 before PS on.
//
// Optional host-driven TX exit-PS (config.txExitPs = true):
//   - On TX activity while PS is active, immediately send WMI_STA_POWERSAVE_MODE(0)
//     and remain awake until `idleMs` has elapsed without further TX activity.
//   - Once idle, re-enter PS directly via WMI_STA_POWERSAVE_MODE(1) (skipping param
//     re-sends if parameters already match).
//
// Daily default: callers default `piano-wifi-ps` to 1 (preserving `piano-wifi-ps=0` opt-out and `paused` for AWDL).
#pragma once
#include <stdint.h>
#include "WifiAssoc.h"
#include "WifiHw.h"

namespace pianowifi {

constexpr uint32_t kStaPsIdleDefaultMs = 200;
constexpr uint32_t kStaPsIdleMaxMs = 10000;

inline uint32_t staPsSanitizeIdleMs(uint32_t ms)
{
  return (!ms || ms > kStaPsIdleMaxMs) ? kStaPsIdleDefaultMs : ms;
}

struct StaPsConfig {
  bool wanted = false;
  uint32_t idleMs = kStaPsIdleDefaultMs;
  bool txExitPs = false;
  bool paused = false;
};

enum class StaPsAction : uint8_t {
  None = 0,
  SendDtimPolicy,
  SendInactivityParam,
  SendRxWakePolicy,
  SendTxWakeThreshold,
  SendModeOn,
  SendModeOff,
};

struct StaPsState {
  uint32_t generation = 0;
  uint32_t applied = 0;         // 0 = off, 1 = on (firmware state)
  uint32_t appliedIdleMs = 0;   // last inactivity timeout sent successfully
  uint32_t step = 0;            // 0 = idle, 1 = DTIM policy sent, 2 = inactivity sent, 3 = rxWake sent, 4 = txWake sent
  bool paramsReady = false;     // rxWake + txWake pushed for current association generation
  bool txAwake = false;         // host exited PS due to TX burst (txExitPs mode)
  bool failed = false;          // suppress retry loop until config or generation changes
  uint32_t failedForWant = 0;
  uint32_t failedForIdleMs = 0;
  bool failedForTxExit = false;
  uint64_t lastTxMs = 0;
  bool hasTx = false;
  uint32_t changes = 0;
  uint32_t txExits = 0;
  uint32_t txReentries = 0;

  void syncGeneration(uint32_t gen) {
    if (generation == gen) return;
    generation = gen;
    applied = 0;
    appliedIdleMs = 0;
    step = 0;
    paramsReady = false;
    txAwake = false;
    failed = false;
    failedForWant = 0;
    failedForIdleMs = 0;
    failedForTxExit = false;
    lastTxMs = 0;
    hasTx = false;
  }

  void noteTx(uint64_t nowMs) {
    lastTxMs = nowMs;
    hasTx = true;
  }

  bool txActiveWithin(uint64_t nowMs, uint32_t idleMs) const {
    if (!hasTx) return false;
    // Monotonic guard: if clock moves backwards, stay conservative (active).
    if (nowMs < lastTxMs) return true;
    return (nowMs - lastTxMs) < uint64_t(idleMs);
  }

  StaPsAction nextAction(uint32_t gen, const StaPsConfig &cfg, uint64_t nowMs) {
    syncGeneration(gen);
    const uint32_t idleMs = staPsSanitizeIdleMs(cfg.idleMs);
    const uint32_t want = (cfg.wanted && !cfg.paused) ? 1u : 0u;

    // Clear suppression when user changes desired mode, idle timeout, or txExitPs.
    if (failed && (failedForWant != want || failedForIdleMs != idleMs || failedForTxExit != cfg.txExitPs)) {
      failed = false;
    }
    if (failed) return StaPsAction::None;

    if (!want) {
      step = 0;
      txAwake = false;
      if (!applied) return StaPsAction::None;
      return StaPsAction::SendModeOff;
    }

    // Host-driven TX exit-PS: exit immediately on recent TX, re-enter once idleMs elapses.
    if (cfg.txExitPs && txActiveWithin(nowMs, idleMs)) {
      step = 0;
      if (applied) return StaPsAction::SendModeOff;
      txAwake = true;
      return StaPsAction::None;
    }

    // Already on: only push a dynamic inactivity update if idleMs changed.
    if (applied) {
      txAwake = false;
      if (appliedIdleMs != idleMs) return StaPsAction::SendInactivityParam;
      return StaPsAction::None;
    }

    // Re-entering directly after a TX-triggered exit when parameters are already current.
    if (paramsReady && appliedIdleMs == idleMs && step == 0) {
      return StaPsAction::SendModeOn;
    }

    switch (step) {
    case 0: return StaPsAction::SendDtimPolicy;
    case 1: return StaPsAction::SendInactivityParam;
    case 2: return StaPsAction::SendRxWakePolicy;
    case 3: return StaPsAction::SendTxWakeThreshold;
    default: return StaPsAction::SendModeOn;
    }
  }

  // Record command outcome: rc == 0 (transport busy), rc > 0 (sent), rc < 0 (error).
  // Returns true when the radio PS mode (on/off) completed a transition.
  bool completeAction(StaPsAction action, const StaPsConfig &cfg, int rc) {
    if (action == StaPsAction::None || rc == 0) return false;
    const uint32_t idleMs = staPsSanitizeIdleMs(cfg.idleMs);
    const uint32_t want = (cfg.wanted && !cfg.paused) ? 1u : 0u;
    if (rc < 0) {
      step = 0;
      failed = true;
      failedForWant = want;
      failedForIdleMs = idleMs;
      failedForTxExit = cfg.txExitPs;
      return false;
    }
    switch (action) {
    case StaPsAction::SendDtimPolicy:
      step = want ? 1u : 0u;
      if (!want) txAwake = false;
      return false;
    case StaPsAction::SendInactivityParam:
      appliedIdleMs = idleMs;
      if (!want) {
        step = 0;
        txAwake = false;
      } else if (!applied) {
        step = 2;
      }
      return false;
    case StaPsAction::SendRxWakePolicy:
      step = want ? 3u : 0u;
      if (!want) txAwake = false;
      return false;
    case StaPsAction::SendTxWakeThreshold:
      paramsReady = true;
      step = want ? 4u : 0u;
      if (!want) txAwake = false;
      return false;
    case StaPsAction::SendModeOn:
      step = 0;
      applied = 1;
      ++changes;
      if (txAwake) {
        txAwake = false;
        ++txReentries;
      }
      return true;
    case StaPsAction::SendModeOff:
      step = 0;
      applied = 0;
      ++changes;
      if (want && cfg.txExitPs) {
        txAwake = true;
        ++txExits;
      } else {
        txAwake = false;
      }
      return true;
    case StaPsAction::None:
      return false;
    }
    return false;
  }
};

inline const char *staPsTransitionReason(StaPsAction action, const StaPsConfig &cfg, bool wasTxAwake)
{
  if (action == StaPsAction::SendModeOff && !cfg.paused && cfg.wanted && cfg.txExitPs) return "TX exit-PS";
  if (action == StaPsAction::SendModeOn && wasTxAwake) return "idle re-entry";
  return "machdep.piano_wifi_ps";
}

inline uint32_t staPsBuildAction(StaPsAction action, WmiWriter &w, uint8_t *buffer, uint32_t capacity,
                                 uint32_t vdevId, uint32_t idleMs)
{
  const uint32_t cleanIdle = staPsSanitizeIdleMs(idleMs);
  switch (action) {
  case StaPsAction::SendDtimPolicy:
    return assocBuildVdevSetParam(w, buffer, capacity, vdevId, kWmiVdevParamDtimPolicy, kWmiDtimPolicyStick);
  case StaPsAction::SendInactivityParam:
    return assocBuildStaPsParam(w, buffer, capacity, vdevId, kWmiStaPsParamInactivityTime, cleanIdle);
  case StaPsAction::SendRxWakePolicy:
    return assocBuildStaPsParam(w, buffer, capacity, vdevId, kWmiStaPsParamRxWakePolicy, kWmiStaPsRxWakePolicyWake);
  case StaPsAction::SendTxWakeThreshold:
    return assocBuildStaPsParam(w, buffer, capacity, vdevId, kWmiStaPsParamTxWakeThreshold, kWmiStaPsTxWakeThresholdAlways);
  case StaPsAction::SendModeOn:
    return assocBuildPowersaveMode(w, buffer, capacity, vdevId, kWmiStaPsOn);
  case StaPsAction::SendModeOff:
    return assocBuildPowersaveMode(w, buffer, capacity, vdevId, kWmiStaPsOff);
  case StaPsAction::None:
    return 0;
  }
  return 0;
}

}  // namespace pianowifi
