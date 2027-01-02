// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable 2.4 GHz Wi-Fi/AWDL & Bluetooth LE scan coexistence helper for Sm8750Bluetooth (WCN7850).
// Adapted from UniXNU/QcaBluetooth PR #7 (7489751) and sqlsec/Snapdragon-Hackintosh
// tools/stage1-kc/native-bt/X1EBtH4.c (eaa3489, BSD-2-Clause-Patent).
//
// When 2.4 GHz Wi-Fi/AWDL coexistence is active:
// - Caps LE scan window to 10 ms (16 * 0.625 ms); preserves nonzero HCI minimum 4 (2.5 ms).
// - Enforces <= 10% passive duty cycle (interval >= 10 * window) and <= 20% active duty
//   cycle (interval >= 5 * window), for both legacy HCI_LE_Set_Scan_Parameters (0x200B)
//   and extended HCI_LE_Set_Extended_Scan_Parameters (0x2041, 1M and Coded PHYs).
// - Caches the host's last unclamped H4 scan-params and scan-enable commands and runs a
//   3-step COEX_FSM when an LE scan is active (disable scan -> send 0x200B/0x2041 ->
//   resume scan), swallowing each synthetic Command Complete/Status event so WCN7850
//   never rejects LE_Set_Scan_Parameters with Command Disallowed (0x0C) mid-scan.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace sm8750bt {

inline constexpr uint16_t kHciOpLeSetScanParams = 0x200bu;
inline constexpr uint16_t kHciOpLeSetScanEnable = 0x200cu;
inline constexpr uint16_t kHciOpLeSetExtScanParams = 0x2041u;
inline constexpr uint16_t kHciOpLeSetExtScanEnable = 0x2042u;
inline constexpr uint16_t kCoexMaxScanWindowSlots = 16u;    // 10 ms in 0.625 ms units
inline constexpr uint16_t kCoexMinScanWindowSlots = 4u;     // 2.5 ms in 0.625 ms units
inline constexpr uint16_t kCoexLegacyMaxInterval = 0x4000u; // 10.24 s
inline constexpr uint16_t kCoexExtMaxInterval = 0xffffu;    // 40.96 s
inline constexpr size_t kCoexSavedCmdMax = 32u;             // H4 type + 2B op + 1B plen + <= 13B payload

enum CoexFsmState : uint8_t {
  kCoexFsmIdle = 0u,
  kCoexFsmSendDisable = 1u,
  kCoexFsmWaitDisableCc = 2u,
  kCoexFsmSendParams = 3u,
  kCoexFsmWaitParamsCc = 4u,
  kCoexFsmSendEnable = 5u,
  kCoexFsmWaitEnableCc = 6u,
};

// Clamp one (scan_type, interval_le, window_le) tuple in place.
// Returns true iff either interval or window was modified.
inline bool coexClampLeScanEntry(uint8_t scanType, uint8_t *intervalLe, uint8_t *windowLe, uint16_t maxInterval)
{
  if (!intervalLe || !windowLe) return false;
  const uint16_t origInt = uint16_t(intervalLe[0] | (uint16_t(intervalLe[1]) << 8));
  const uint16_t origWin = uint16_t(windowLe[0] | (uint16_t(windowLe[1]) << 8));
  uint16_t win = origWin;
  uint16_t ivl = origInt;

  if (win > kCoexMaxScanWindowSlots) win = kCoexMaxScanWindowSlots;
  if (win > 0u && win < kCoexMinScanWindowSlots) win = kCoexMinScanWindowSlots;

  uint32_t minIvl = (scanType == 0u) ? (uint32_t(win) * 10u) : (uint32_t(win) * 5u);
  if (minIvl > maxInterval) minIvl = maxInterval;
  if (ivl < minIvl) ivl = uint16_t(minIvl);
  if (win > ivl) win = ivl;

  if (ivl == origInt && win == origWin) return false;
  intervalLe[0] = uint8_t(ivl & 0xffu);
  intervalLe[1] = uint8_t(ivl >> 8);
  windowLe[0] = uint8_t(win & 0xffu);
  windowLe[1] = uint8_t(win >> 8);
  return true;
}

// Clamp an H4-stripped HCI command [op_lo, op_hi, plen, params...] in place when coexActive is true.
// Handles legacy 0x200B and extended 0x2041 (1M=0x01 and Coded=0x04 PHYs).
// Unknown PHY bits or malformed lengths are ignored safely and return false.
inline bool coexClampLeScanCmd(uint8_t *cmd, size_t len, bool coexActive)
{
  if (!coexActive || !cmd || len < 3u) return false;
  const uint16_t op = uint16_t(cmd[0] | (uint16_t(cmd[1]) << 8));
  const uint8_t plen = cmd[2];
  if (len != size_t(plen) + 3u) return false;

  if (op == kHciOpLeSetScanParams) {
    // type(1), interval(2), window(2), own(1), filter(1)
    if (plen != 7u) return false;
    return coexClampLeScanEntry(cmd[3], cmd + 4, cmd + 6, kCoexLegacyMaxInterval);
  }
  if (op == kHciOpLeSetExtScanParams) {
    // own(1), filter(1), phys(1), then 5 B per PHY bit (0x01=1M, 0x04=Coded)
    if (plen < 3u) return false;
    const uint8_t phys = cmd[5];
    if ((phys & ~0x05u) != 0u) return false;
    const unsigned count = ((phys & 0x01u) ? 1u : 0u) + ((phys & 0x04u) ? 1u : 0u);
    if (plen != 3u + count * 5u) return false;
    bool changed = false;
    size_t off = 6u;
    for (unsigned i = 0; i < count; ++i, off += 5u) {
      if (coexClampLeScanEntry(cmd[off], cmd + off + 1u, cmd + off + 3u, kCoexExtMaxInterval)) {
        changed = true;
      }
    }
    return changed;
  }
  return false;
}

// Tracks the host's last unclamped LE scan params + active scan enable state and drives
// either a 1-step params update (scan inactive) or the 3-step COEX_FSM (scan active:
// stop scan -> update 0x200B/0x2041 -> resume scan) with synthetic CC/CS swallowing.
struct BtCoexState {
  bool wifiCoex = false;
  bool updatePending = false;
  uint16_t swallowOpcode = 0;
  uint8_t savedCmd[kCoexSavedCmdMax] = {};  // includes H4 indicator byte 0x01
  size_t savedLen = 0;
  uint32_t clamps = 0;
  uint32_t restores = 0;

  // 3-step COEX_FSM state (ref: X1EBtH4.c COEX_FSM)
  CoexFsmState fsm = kCoexFsmIdle;
  bool scanActive = false;
  bool scanIsExt = false;
  bool haveLegacyEnable = false;
  bool haveExtEnable = false;
  bool resumeScanAfterParams = false;
  bool reconfigWanted = false;
  uint8_t lastLegacyEnableCmd[6] = {0x01u, 0x0cu, 0x20u, 0x02u, 0x01u, 0x00u};
  uint8_t lastExtEnableCmd[10] = {0x01u, 0x42u, 0x20u, 0x06u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
  uint32_t reconfigs = 0;

  bool isExtScan() const
  {
    if (savedLen >= 4u) {
      const uint16_t op = uint16_t(savedCmd[1] | (uint16_t(savedCmd[2]) << 8));
      if (op == kHciOpLeSetExtScanParams) return true;
      if (op == kHciOpLeSetScanParams) return false;
    }
    return scanIsExt;
  }

  bool needsClampOnSaved() const
  {
    if (savedLen < 4u || savedLen > sizeof(savedCmd)) return false;
    uint8_t tmp[kCoexSavedCmdMax] = {};
    memcpy(tmp, savedCmd, savedLen);
    return coexClampLeScanCmd(tmp + 1, savedLen - 1u, true);
  }

  // Self-heal if the caller cleared swallowOpcode externally (e.g., UART TX error in
  // Sm8750Bluetooth.cpp) while COEX_FSM was parked waiting on a synthetic CC/CS.
  void healAbandonedWait()
  {
    if (swallowOpcode != 0u) return;
    if (fsm == kCoexFsmWaitDisableCc || fsm == kCoexFsmWaitParamsCc || fsm == kCoexFsmWaitEnableCc) {
      fsm = kCoexFsmIdle;
      resumeScanAfterParams = false;
      updatePending = false;
    }
  }

  void armUpdateForCurrentState()
  {
    if (savedLen < 4u) return;
    if (scanActive) {
      // Avoid interrupting an active LE scan if enabling coex on already-compliant parameters.
      if (wifiCoex && !needsClampOnSaved()) return;
      fsm = kCoexFsmSendDisable;
      updatePending = true;
    } else {
      fsm = kCoexFsmSendParams;
      updatePending = true;
    }
  }

  void setWifiCoex(bool active)
  {
    healAbandonedWait();
    if (wifiCoex == active) {
      if (reconfigWanted && fsm == kCoexFsmIdle && swallowOpcode == 0u && savedLen >= 4u) {
        reconfigWanted = false;
        armUpdateForCurrentState();
      }
      return;
    }
    wifiCoex = active;
    if (savedLen < 4u) return;
    if (fsm != kCoexFsmIdle || swallowOpcode != 0u) {
      reconfigWanted = true;
      return;
    }
    reconfigWanted = false;
    armUpdateForCurrentState();
  }

  // Filter one complete outgoing H4 packet [type, payload...] in place before UART TX.
  // Returns true iff a scan-params command was clamped.
  bool filterHostTx(uint8_t *h4, size_t len)
  {
    healAbandonedWait();
    if (!h4 || len < 4u || h4[0] != 0x01u) return false;
    const uint16_t op = uint16_t(h4[1] | (uint16_t(h4[2]) << 8));
    if (op == kHciOpLeSetScanEnable && h4[3] == 2u && len == 6u) {
      scanActive = (h4[4] != 0u);
      scanIsExt = false;
      if (scanActive) {
        memcpy(lastLegacyEnableCmd, h4, sizeof(lastLegacyEnableCmd));
        haveLegacyEnable = true;
        if (fsm == kCoexFsmSendParams && updatePending) {
          if (wifiCoex && !needsClampOnSaved()) {
            fsm = kCoexFsmIdle;
            updatePending = false;
          } else {
            fsm = kCoexFsmSendDisable;
          }
        }
      } else {
        resumeScanAfterParams = false;
        reconfigWanted = false;
        if (fsm == kCoexFsmSendDisable || fsm == kCoexFsmSendEnable) {
          fsm = kCoexFsmIdle;
          updatePending = false;
        }
      }
      return false;
    }
    if (op == kHciOpLeSetExtScanEnable && h4[3] == 6u && len == 10u) {
      scanActive = (h4[4] != 0u);
      scanIsExt = true;
      if (scanActive) {
        memcpy(lastExtEnableCmd, h4, sizeof(lastExtEnableCmd));
        haveExtEnable = true;
        if (fsm == kCoexFsmSendParams && updatePending) {
          if (wifiCoex && !needsClampOnSaved()) {
            fsm = kCoexFsmIdle;
            updatePending = false;
          } else {
            fsm = kCoexFsmSendDisable;
          }
        }
      } else {
        resumeScanAfterParams = false;
        reconfigWanted = false;
        if (fsm == kCoexFsmSendDisable || fsm == kCoexFsmSendEnable) {
          fsm = kCoexFsmIdle;
          updatePending = false;
        }
      }
      return false;
    }
    if (op != kHciOpLeSetScanParams && op != kHciOpLeSetExtScanParams) return false;
    if (len <= sizeof(savedCmd)) {
      memcpy(savedCmd, h4, len);
      savedLen = len;
    }
    scanIsExt = (op == kHciOpLeSetExtScanParams);
    // Host issued a fresh explicit scan-params command, superseding any unstarted update.
    reconfigWanted = false;
    if (fsm == kCoexFsmSendDisable || fsm == kCoexFsmSendParams || fsm == kCoexFsmIdle) {
      fsm = kCoexFsmIdle;
      updatePending = false;
    }
    if (wifiCoex && coexClampLeScanCmd(h4 + 1, len - 1u, true)) {
      ++clamps;
      return true;
    }
    return false;
  }

  // Build the next pending synthetic H4 command (1-step params update when scan inactive,
  // or 3-step COEX_FSM: disable scan -> update 0x200B/0x2041 -> resume scan when scan active).
  // Returns bytes written to out (0 if no update needed or waiting for a Command Complete).
  size_t buildPendingUpdate(uint8_t *out, size_t cap)
  {
    healAbandonedWait();
    if (!updatePending || !out || swallowOpcode != 0u) return 0u;

    if (fsm == kCoexFsmSendDisable) {
      updatePending = false;
      const bool ext = isExtScan();
      if (ext) {
        static constexpr uint8_t kExtDis[10] = {0x01u, 0x42u, 0x20u, 0x06u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
        if (cap < sizeof(kExtDis)) {
          fsm = kCoexFsmIdle;
          return 0u;
        }
        memcpy(out, kExtDis, sizeof(kExtDis));
        swallowOpcode = kHciOpLeSetExtScanEnable;
        fsm = kCoexFsmWaitDisableCc;
        resumeScanAfterParams = true;
        return sizeof(kExtDis);
      }
      static constexpr uint8_t kLegDis[6] = {0x01u, 0x0cu, 0x20u, 0x02u, 0x00u, 0x00u};
      if (cap < sizeof(kLegDis)) {
        fsm = kCoexFsmIdle;
        return 0u;
      }
      memcpy(out, kLegDis, sizeof(kLegDis));
      swallowOpcode = kHciOpLeSetScanEnable;
      fsm = kCoexFsmWaitDisableCc;
      resumeScanAfterParams = true;
      return sizeof(kLegDis);
    }

    if (fsm == kCoexFsmSendEnable) {
      updatePending = false;
      resumeScanAfterParams = false;
      if (!scanActive) {
        fsm = kCoexFsmIdle;
        return 0u;
      }
      const bool ext = isExtScan();
      if (ext) {
        if (cap < sizeof(lastExtEnableCmd)) {
          fsm = kCoexFsmIdle;
          return 0u;
        }
        memcpy(out, lastExtEnableCmd, sizeof(lastExtEnableCmd));
        swallowOpcode = kHciOpLeSetExtScanEnable;
        fsm = kCoexFsmWaitEnableCc;
        return sizeof(lastExtEnableCmd);
      }
      if (cap < sizeof(lastLegacyEnableCmd)) {
        fsm = kCoexFsmIdle;
        return 0u;
      }
      memcpy(out, lastLegacyEnableCmd, sizeof(lastLegacyEnableCmd));
      swallowOpcode = kHciOpLeSetScanEnable;
      fsm = kCoexFsmWaitEnableCc;
      return sizeof(lastLegacyEnableCmd);
    }

    // kCoexFsmSendParams (or direct legacy trigger from kCoexFsmIdle)
    updatePending = false;
    if (savedLen < 4u || cap < savedLen) {
      fsm = kCoexFsmIdle;
      resumeScanAfterParams = false;
      return 0u;
    }
    memcpy(out, savedCmd, savedLen);
    const uint16_t op = uint16_t(out[1] | (uint16_t(out[2]) << 8));
    if (wifiCoex) {
      if (!coexClampLeScanCmd(out + 1, savedLen - 1u, true)) {
        if (!resumeScanAfterParams) {
          fsm = kCoexFsmIdle;
          return 0u;
        }
      } else {
        ++clamps;
      }
    } else {
      ++restores;
    }
    swallowOpcode = op;
    fsm = resumeScanAfterParams ? kCoexFsmWaitParamsCc : kCoexFsmIdle;
    return savedLen;
  }

  // Returns true iff an incoming HCI event (without H4 indicator, starting at event code)
  // is the synthetic Command Complete (0x0e) or Command Status (0x0f) to swallow.
  // Advances the 3-step COEX_FSM and re-arms updatePending for the next step.
  bool shouldSwallowEvent(const uint8_t *ev, size_t len)
  {
    healAbandonedWait();
    if (swallowOpcode == 0u || !ev || len < 6u || len != 2u + ev[1]) return false;
    if (ev[0] != 0x0eu && !(ev[0] == 0x0fu && len == 6u)) return false;
    const size_t at = (ev[0] == 0x0eu) ? 3u : 4u;
    const uint16_t op = uint16_t(ev[at] | (uint16_t(ev[at + 1u]) << 8));
    if (op != swallowOpcode) return false;
    swallowOpcode = 0u;

    const uint8_t status = (ev[0] == 0x0eu) ? ev[5] : ev[2];
    if (fsm == kCoexFsmWaitDisableCc) {
      if (status != 0x00u) {
        fsm = kCoexFsmIdle;
        resumeScanAfterParams = false;
        reconfigWanted = false;
        updatePending = false;
      } else {
        fsm = kCoexFsmSendParams;
        updatePending = true;
      }
    } else if (fsm == kCoexFsmWaitParamsCc) {
      if (scanActive && resumeScanAfterParams) {
        fsm = kCoexFsmSendEnable;
        updatePending = true;
      } else {
        fsm = kCoexFsmIdle;
        resumeScanAfterParams = false;
        if (reconfigWanted && savedLen >= 4u) {
          reconfigWanted = false;
          armUpdateForCurrentState();
        }
      }
    } else if (fsm == kCoexFsmWaitEnableCc) {
      fsm = kCoexFsmIdle;
      if (!status) ++reconfigs;
      if (reconfigWanted && savedLen >= 4u) {
        reconfigWanted = false;
        armUpdateForCurrentState();
      }
    } else if (reconfigWanted && savedLen >= 4u) {
      reconfigWanted = false;
      armUpdateForCurrentState();
    }
    return true;
  }

  void reset()
  {
    wifiCoex = false;
    updatePending = false;
    swallowOpcode = 0u;
    savedLen = 0u;
    memset(savedCmd, 0, sizeof(savedCmd));
    fsm = kCoexFsmIdle;
    scanActive = false;
    scanIsExt = false;
    haveLegacyEnable = false;
    haveExtEnable = false;
    resumeScanAfterParams = false;
    reconfigWanted = false;
    static constexpr uint8_t kDefLegEn[6] = {0x01u, 0x0cu, 0x20u, 0x02u, 0x01u, 0x00u};
    static constexpr uint8_t kDefExtEn[10] = {0x01u, 0x42u, 0x20u, 0x06u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
    memcpy(lastLegacyEnableCmd, kDefLegEn, sizeof(lastLegacyEnableCmd));
    memcpy(lastExtEnableCmd, kDefExtEn, sizeof(lastExtEnableCmd));
  }
};

}  // namespace sm8750bt
