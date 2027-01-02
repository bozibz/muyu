// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8750 UFS sleep clock gating and optional GDSC collapse for NativeUfs.
// Hardware spec (facts only): Linux gcc-sm8750.c, clk-branch.c, gdsc.c, tcsrcc-sm8750.c,
// ufs-qcom.c, and sm8750.dtsi at commit 658c139dd9f3f51acd019545febb65f7a7956be2.
#ifndef NATIVE_UFS_SLEEP_CLOCKS_H
#define NATIVE_UFS_SLEEP_CLOCKS_H

#include <stdint.h>
#include "Muyu.h"

namespace ufs_sleep_clocks {

// GCC branch CBCR bits (drivers/clk/qcom/clk-branch.h).
constexpr uint32_t kCbcrEnable = 1U << 0, kCbcrHwCtl = 1U << 1, kCbcrClkOff = 1U << 31;
constexpr uint32_t kCbcrNocFsmShift = 28U, kCbcrNocFsmMask = 7U, kFsmStatusOn = 2U;
constexpr uint32_t kGdscSwCollapse = 1U << 0, kGdscRetainFf = 1U << 11, kGdscPwrOn = 1U << 31;
constexpr uint32_t kGdscCfgOffset = 0x4U, kGdscPwrDownDone = 1U << 15, kGdscPwrUpDone = 1U << 16;
// Linux drivers/clk/qcom/clk-branch.c clk_branch_wait(): 10 us delay, 200 us enable poll.
constexpr uint32_t kBranchDelayUs = 10U, kBranchPollUs = 200U;
// Linux drivers/clk/qcom/gdsc.c STATUS_POLL_TIMEOUT_US (2000 us) for POLL_CFG_GDSCR.
constexpr uint32_t kGdscPollUs = 2000U;
constexpr uint32_t kPhyGdscPageOff = GCC_UFS_PHY_GDSCR - GCC_UFS_PAGE_OFFSET;
// QMP v6 UFS PHY PCS power-down offsets (UfsPhyCold.h layout) applied before gating GCC branches / collapsing gcc_ufs_mem_phy_gdsc (0x19e000).
constexpr uint32_t kPhyStartControlOff = 0x0400U;
constexpr uint32_t kPhyPowerDownOff = 0x0404U;
constexpr uint32_t kPhySwResetOff = 0x0408U;
constexpr uint32_t kPhyPowerDownDelayUs = 10U;

// Bisect bitmask for optional Stage 2B collapse targets (native-ufs-gdsc-mask, default 7).
constexpr uint32_t kGdscMaskTcsr = 1U << 0;
constexpr uint32_t kGdscMaskMemPhy = 1U << 1;
constexpr uint32_t kGdscMaskPhy = 1U << 2;
constexpr uint32_t kGdscMaskAll = 7U;

struct Branch {
  const char *name;
  uint32_t pageOff;
  bool voted;  // gcc-sm8750.c: true = BRANCH_HALT_VOTED + hwcg bit 1; false = BRANCH_HALT_DELAY
};

// Suspend gate order (sm8750.dtsi, ufs-qcom.c, gcc-sm8750.c): HC symbols -> ICE/UniPro ->
// UFS AXI -> GCC_AGGRE_UFS_PHY_AXI_ENABLE -> AHB -> PHY aux. Wake restores strictly in reverse.
constexpr Branch kBranches[] = {
  { "tx_symbol_0",       GCC_UFS_PHY_TX_SYMBOL0_ENABLE - GCC_UFS_PAGE_OFFSET,  false },
  { "rx_symbol_0",       GCC_UFS_PHY_RX_SYMBOL0_ENABLE - GCC_UFS_PAGE_OFFSET,  false },
  { "rx_symbol_1",       GCC_UFS_PHY_RX_SYMBOL1_ENABLE - GCC_UFS_PAGE_OFFSET,  false },
  { "ice_core",          GCC_UFS_PHY_ICE_CORE_ENABLE - GCC_UFS_PAGE_OFFSET,    true  },
  { "unipro_core",       GCC_UFS_PHY_UNIPRO_CORE_ENABLE - GCC_UFS_PAGE_OFFSET, true  },
  { "ufs_phy_axi",       GCC_UFS_PHY_AXI_ENABLE - GCC_UFS_PAGE_OFFSET,         true  },
  { "aggre_ufs_phy_axi", GCC_AGGRE_UFS_PHY_AXI_ENABLE - GCC_UFS_PAGE_OFFSET,   true  },
  { "ufs_phy_ahb",       GCC_UFS_PHY_AHB_ENABLE - GCC_UFS_PAGE_OFFSET,         true  },
  { "phy_aux",           GCC_UFS_PHY_PHY_AUX_ENABLE - GCC_UFS_PAGE_OFFSET,     true  },
};
constexpr unsigned kBranchCount = sizeof (kBranches) / sizeof (kBranches[0]);

struct Io {
  void *ctx = nullptr;
  bool hasGcc = false, hasPhyGdsc = false, hasTcsr = false;
  uint32_t (*gccRead) (void *, uint32_t) = nullptr;     void (*gccWrite) (void *, uint32_t, uint32_t) = nullptr;
  uint32_t (*phyGdscRead) (void *, uint32_t) = nullptr; void (*phyGdscWrite) (void *, uint32_t, uint32_t) = nullptr;
  uint32_t (*tcsrRead) (void *) = nullptr;              void (*tcsrWrite) (void *, uint32_t) = nullptr;
  void (*delayUs) (void *, uint32_t) = nullptr;
  // Optional QMP PHY MMIO write hook (default off for backward compatibility with existing Io callers).
  bool hasPhy = false;
  void (*phyWrite) (void *, uint32_t, uint32_t) = nullptr;
};

struct State {
  bool active = false, tcsrGated = false, memPhyCollapsed = false, phyGdscCollapsed = false, phyGdscVotableBusy = false;
  // phyTornDown: QMP PHY POWER_DOWN_CONTROL=0 + SW_RESET=1 written and not yet restored by ungate().
  // phyResetPending: sticky across gate() rollback so caller forces cold PHY rebuild instead of assuming live state.
  bool phyTornDown = false, phyResetPending = false;
  uint32_t gatedMask = 0, failedReg = 0;
  const char *failedName = "";
};

inline bool branchEnabledReady (uint32_t v)
{ return !(v & kCbcrClkOff) || (((v >> kCbcrNocFsmShift) & kCbcrNocFsmMask) == kFsmStatusOn); }

// Follows Linux drivers/clk/qcom/clk-branch.c clk_branch_wait() + clk_branch2_check_halt():
// - HW_CTL (hwcg_bit = 1) skips halt polling on both enable and disable.
// - BRANCH_HALT_DELAY (both directions) and BRANCH_HALT_VOTED on disable wait 10 us without
//   polling CLK_OFF (another voter or FSM may hold CLK_OFF=0 after ENABLE clears, e.g. phy_aux).
// - BRANCH_HALT_VOTED on enable polls CLK_OFF==0 or NOC_FSM_STATUS==ON up to 200 us.
inline bool branchSet (const Io &io, const Branch &b, bool enable, uint32_t *lastVal)
{
  const uint32_t before = io.gccRead (io.ctx, b.pageOff);
  io.gccWrite (io.ctx, b.pageOff, enable ? (before | kCbcrEnable) : (before & ~kCbcrEnable));
  if (b.voted && (before & kCbcrHwCtl)) {
    *lastVal = io.gccRead (io.ctx, b.pageOff);
    return enable ? ((*lastVal & kCbcrEnable) != 0) : true;
  }
  if (!b.voted || !enable) {
    // drivers/clk/qcom/clk-branch.c: BRANCH_HALT_DELAY or (!enabling && BRANCH_VOTED) -> udelay(10).
    io.delayUs (io.ctx, kBranchDelayUs);
    *lastVal = io.gccRead (io.ctx, b.pageOff);
    return true;
  }
  // drivers/clk/qcom/clk-branch.c clk_branch_wait(): enabling && voted polls up to 200 us.
  for (uint32_t i = 0; i <= kBranchPollUs; ++i) {
    const uint32_t v = io.gccRead (io.ctx, b.pageOff);
    *lastVal = v;
    if (branchEnabledReady (v)) return true;
    if (i < kBranchPollUs) io.delayUs (io.ctx, 1U);
  }
  return false;
}

// Toggle a POLL_CFG_GDSCR domain (drivers/clk/qcom/gdsc.c gdsc_toggle_logic / STATUS_POLL_TIMEOUT_US).
inline bool gdscSet (const Io &io, bool isMemPhy, uint32_t off, bool collapse, uint32_t *lastVal)
{
  auto rd = [&] (uint32_t r) { return isMemPhy ? io.phyGdscRead (io.ctx, r) : io.gccRead (io.ctx, r); };
  auto wr = [&] (uint32_t r, uint32_t v) { if (isMemPhy) io.phyGdscWrite (io.ctx, r, v); else io.gccWrite (io.ctx, r, v); };
  const uint32_t v = rd (off) | kGdscRetainFf;
  wr (off, collapse ? (v | kGdscSwCollapse) : (v & ~kGdscSwCollapse));
  const uint32_t cfgMask = collapse ? kGdscPwrDownDone : kGdscPwrUpDone;
  for (uint32_t i = 0; i <= kGdscPollUs; ++i) {
    const uint32_t cfg = rd (off + kGdscCfgOffset);
    *lastVal = cfg;
    if (cfg & cfgMask) return true;
    if (i < kGdscPollUs) io.delayUs (io.ctx, 1U);
  }
  return false;
}

inline bool ungate (const Io &io, State &st, const char **why)
{
  if (!st.active && !st.gatedMask && !st.tcsrGated && !st.memPhyCollapsed && !st.phyGdscCollapsed && !st.phyTornDown) return true;
  if (!io.hasGcc) { st = State{}; return true; }
  uint32_t lastVal = 0;
  auto fail = [&] (const char *name, const char *reason) {
    st.failedName = name; st.failedReg = lastVal;
    if (why) *why = reason;
    return false;
  };
  // Wake order is PHY-first / controller-second: MX (gcc_ufs_mem_phy_gdsc 0x19e000) FIRST,
  // then CX (gcc_ufs_phy_gdsc 0x177004).
  if (st.memPhyCollapsed) {
    if (!io.hasPhyGdsc || !gdscSet (io, true, 0U, false, &lastVal)) return fail ("gcc_ufs_mem_phy_gdsc", "gcc_ufs_mem_phy_gdsc did not power up");
    st.memPhyCollapsed = false;
    __atomic_store_n (&st.phyResetPending, true, __ATOMIC_RELEASE);
  }
  if (st.phyGdscCollapsed) {
    if (!gdscSet (io, false, kPhyGdscPageOff, false, &lastVal)) return fail ("gcc_ufs_phy_gdsc", "gcc_ufs_phy_gdsc did not power up");
    st.phyGdscCollapsed = st.phyGdscVotableBusy = false;
  }
  if (st.tcsrGated) {
    if (io.hasTcsr && io.tcsrRead && io.tcsrWrite) {
      io.tcsrWrite (io.ctx, io.tcsrRead (io.ctx) | kCbcrEnable);
      // drivers/clk/qcom/tcsrcc-sm8750.c tcsr_ufs_clkref_en: BRANCH_HALT_DELAY (10 us).
      io.delayUs (io.ctx, kBranchDelayUs);
    }
    st.tcsrGated = false;
  }
  for (unsigned idx = kBranchCount; idx > 0; --idx) {
    const unsigned i = idx - 1;
    if (!(st.gatedMask & (1U << i))) continue;
    if (!branchSet (io, kBranches[i], true, &lastVal)) return fail (kBranches[i].name, "UFS GCC clock did not ungate");
    st.gatedMask &= ~(1U << i);
  }
  // Restore QMP PHY out of power-down/reset only after MX/CX GDSCs and GCC clocks are back up.
  // START_CONTROL remains 0 until cold PHY rebuild replays calibration (phyResetPending stays true).
  if (st.phyTornDown) {
    if (io.hasPhy && io.phyWrite) {
      io.phyWrite (io.ctx, kPhyPowerDownOff, 1U);
      io.phyWrite (io.ctx, kPhySwResetOff, 0U);
      if (io.delayUs) io.delayUs (io.ctx, kPhyPowerDownDelayUs);
    }
    st.phyTornDown = false;
    __atomic_store_n (&st.phyResetPending, true, __ATOMIC_RELEASE);
  }
  st.active = false; st.failedName = ""; st.failedReg = 0;
  return true;
}

inline bool gate (const Io &io, State &st, uint32_t collapseMask, const char **why)
{
  if (st.active || !io.hasGcc) return true;
  st = State{};
  uint32_t lastVal = 0;
  auto rollback = [&] (const char *name, uint32_t reg, const char *reason) {
    const bool tornDown = st.phyTornDown;
    const char *undoWhy = nullptr;
    (void) ungate (io, st, &undoWhy);
    if (tornDown) st.phyResetPending = true;
    st.failedName = name; st.failedReg = reg;
    if (why) *why = reason;
    return false;
  };
  // Power down QMP PHY BEFORE gating PHY AHB/aux clocks or collapsing CX GDSC (0x177004),
  // only when MX (gcc_ufs_mem_phy_gdsc 0x19e000) collapse is requested and currently powered on.
  if ((collapseMask & kGdscMaskMemPhy) && io.hasPhyGdsc && io.phyGdscRead && io.phyGdscWrite &&
      io.hasPhy && io.phyWrite) {
    const uint32_t cur = io.phyGdscRead (io.ctx, 0U);
    if (!(cur & kGdscSwCollapse) && (cur & kGdscPwrOn)) {
      io.phyWrite (io.ctx, kPhyStartControlOff, 0U);
      io.phyWrite (io.ctx, kPhyPowerDownOff, 0U);
      io.phyWrite (io.ctx, kPhySwResetOff, 1U);
      if (io.delayUs) io.delayUs (io.ctx, kPhyPowerDownDelayUs);
      st.phyTornDown = true;
    }
  }
  for (unsigned i = 0; i < kBranchCount; ++i) {
    if (!(io.gccRead (io.ctx, kBranches[i].pageOff) & kCbcrEnable)) continue;
    st.gatedMask |= (1U << i);
    if (!branchSet (io, kBranches[i], false, &lastVal)) return rollback (kBranches[i].name, lastVal, "UFS GCC clock did not halt");
  }
  if ((collapseMask & kGdscMaskTcsr) && io.hasTcsr && io.tcsrRead && io.tcsrWrite && (io.tcsrRead (io.ctx) & kCbcrEnable)) {
    io.tcsrWrite (io.ctx, io.tcsrRead (io.ctx) & ~kCbcrEnable);
    // drivers/clk/qcom/tcsrcc-sm8750.c tcsr_ufs_clkref_en: BRANCH_HALT_DELAY (10 us).
    io.delayUs (io.ctx, kBranchDelayUs);
    st.tcsrGated = true;
  }
  // Collapse order is controller-first / PHY-second: CX (gcc_ufs_phy_gdsc 0x177004) FIRST,
  // then MX (gcc_ufs_mem_phy_gdsc 0x19e000).
  if (collapseMask & kGdscMaskPhy) {
    const uint32_t phyCur = io.gccRead (io.ctx, kPhyGdscPageOff);
    if (!(phyCur & kGdscSwCollapse) && (phyCur & kGdscPwrOn)) {
      st.phyGdscCollapsed = true;
      // gcc_ufs_phy_gdsc is VOTABLE (gcc-sm8750.c): another voter may hold it on (gdsc.c).
      if (!gdscSet (io, false, kPhyGdscPageOff, true, &lastVal)) st.phyGdscVotableBusy = true;
    }
  }
  if ((collapseMask & kGdscMaskMemPhy) && !st.phyGdscVotableBusy &&
      io.hasPhyGdsc && io.phyGdscRead && io.phyGdscWrite) {
    const uint32_t cur = io.phyGdscRead (io.ctx, 0U);
    if (!(cur & kGdscSwCollapse) && (cur & kGdscPwrOn)) {
      st.memPhyCollapsed = true;
      if (!gdscSet (io, true, 0U, true, &lastVal)) return rollback ("gcc_ufs_mem_phy_gdsc", lastVal, "gcc_ufs_mem_phy_gdsc did not collapse");
    }
  }
  st.active = true;
  return true;
}

inline bool gate (const Io &io, State &st, bool collapseGdsc, const char **why)
{
  return gate (io, st, collapseGdsc ? kGdscMaskAll : 0U, why);
}

inline unsigned gatedCount (const State &st)
{
  unsigned n = 0;
  for (unsigned i = 0; i < kBranchCount; ++i) if (st.gatedMask & (1U << i)) ++n;
  return n;
}

inline void clearPhyResetPending (State &st)
{
  __atomic_store_n (&st.phyResetPending, false, __ATOMIC_RELEASE);
}

// Fail-closed gate for SM8635 native-ufs-gdsc-sleep=1: cut TCSR + dual GDSCs only if
// boot read-only probe mapped tcsr_ufs_clkref_en and observed bit 0 == 1.
inline bool tcsrClkrefBootOk (bool mapped, uint32_t raw)
{
  return mapped && (raw & kCbcrEnable) != 0U;
}

inline bool shouldCollapseGdsc (bool requested, bool tcsrBootOk)
{
  return requested && tcsrBootOk;
}

}  // namespace ufs_sleep_clocks

#endif  // NATIVE_UFS_SLEEP_CLOCKS_H
