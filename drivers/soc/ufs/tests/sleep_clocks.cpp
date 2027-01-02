// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for SM8750 UFS sleep clock gating and optional GDSC collapse (UfsSleepClocks.h).
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

#include "UfsSleepClocks.h"

namespace {

using namespace ufs_sleep_clocks;

enum class OpKind : uint8_t { GccOff, GccOn, PhyGdscDown, PhyGdscUp, MemGdscDown, MemGdscUp, TcsrOff, TcsrOn, PhyWrite };

struct Op {
  OpKind kind;
  uint32_t off;
  uint32_t val;
};

struct MockHw {
  uint32_t gccRegs[0x400] = {};
  uint32_t memGdscRegs[4] = {};
  uint32_t tcsrReg = 1U;
  uint32_t totalDelayUs = 0;

  // Fault/behavior injection hooks
  uint32_t noClkOffOnDisableOff = 0xffffffffU;  // stays CLK_OFF=0 on disable (real board phy_aux: 0x08000000)
  uint32_t fsmOnOnlyOnEnableOff = 0xffffffffU;  // keeps CLK_OFF=1 but sets NOC_FSM_STATUS=ON (2) on enable
  uint32_t stuckOnBranchOff = 0xffffffffU;      // never clears CLK_OFF on enable
  unsigned stuckOnRemaining = 0;
  bool stuckMemGdscDown = false;
  bool stuckMemGdscUp = false;
  bool phyGdscOtherVoter = false;
  bool stuckPhyGdscUp = false;
  unsigned delayCfgDownPolls = 0;  // polls where GDSCR.PWR_ON=0 (0x5222f801) before CFG_GDSCR bit15 sets
  unsigned delayCfgUpPolls = 0;    // polls where GDSCR.PWR_ON=1 (0xfa22f800) before CFG_GDSCR bit16 sets
  mutable unsigned cfgDownLeft = 0;
  mutable unsigned cfgUpLeft = 0;

  std::vector<Op> ops;

  MockHw ()
  {
    gccRegs[kPhyGdscPageOff >> 2] = 0xfa22f800U;
    gccRegs[(kPhyGdscPageOff + kGdscCfgOffset) >> 2] = kGdscPwrUpDone;
    memGdscRegs[0] = 0xfa222800U;
    memGdscRegs[1] = kGdscPwrUpDone;

    for (unsigned i = 0; i < kBranchCount; ++i) {
      gccRegs[kBranches[i].pageOff >> 2] = 0x08000001U;
    }
    gccRegs[(GCC_UFS_PHY_AHB_ENABLE - GCC_UFS_PAGE_OFFSET) >> 2] = 0x88000003U;
    gccRegs[(GCC_UFS_PHY_ICE_CORE_ENABLE - GCC_UFS_PAGE_OFFSET) >> 2] = 0x08004001U;
  }

  uint32_t readGcc (uint32_t off) const
  {
    if (off == kPhyGdscPageOff + kGdscCfgOffset) {
      if (cfgDownLeft > 0) {
        --cfgDownLeft;
        return 0x04070000U & ~kGdscPwrDownDone;
      }
      if (cfgUpLeft > 0) {
        --cfgUpLeft;
        return 0x04068000U & ~kGdscPwrUpDone;
      }
    }
    return gccRegs[off >> 2];
  }

  void writeGcc (uint32_t off, uint32_t v)
  {
    if (off == kPhyGdscPageOff) {
      const bool collapse = (v & kGdscSwCollapse) != 0;
      ops.push_back ({ collapse ? OpKind::PhyGdscDown : OpKind::PhyGdscUp, off, v });
      if (collapse) {
        gccRegs[off >> 2] = phyGdscOtherVoter ? (v | kGdscPwrOn) : (0x5222f801U | (v & kGdscRetainFf));
        gccRegs[(off + kGdscCfgOffset) >> 2] = phyGdscOtherVoter ? kGdscPwrUpDone : kGdscPwrDownDone;
        cfgDownLeft = phyGdscOtherVoter ? 0 : delayCfgDownPolls;
      } else {
        gccRegs[off >> 2] = stuckPhyGdscUp ? (v & ~kGdscPwrOn) : (v | kGdscPwrOn);
        gccRegs[(off + kGdscCfgOffset) >> 2] = stuckPhyGdscUp ? kGdscPwrDownDone : kGdscPwrUpDone;
        cfgUpLeft = stuckPhyGdscUp ? 0 : delayCfgUpPolls;
      }
      return;
    }

    const bool enable = (v & kCbcrEnable) != 0;
    ops.push_back ({ enable ? OpKind::GccOn : OpKind::GccOff, off, v });
    if (!enable) {
      gccRegs[off >> 2] = (off == noClkOffOnDisableOff) ? (v & ~kCbcrClkOff) : (v | kCbcrClkOff);
    } else {
      if (off == stuckOnBranchOff && stuckOnRemaining > 0) {
        --stuckOnRemaining;
        gccRegs[off >> 2] = (v | kCbcrClkOff) & ~(kCbcrNocFsmMask << kCbcrNocFsmShift);
        return;
      }
      if (off == fsmOnOnlyOnEnableOff) {
        gccRegs[off >> 2] = (v | kCbcrClkOff) | (kFsmStatusOn << kCbcrNocFsmShift);
      } else if (v & kCbcrHwCtl) {
        gccRegs[off >> 2] = v | kCbcrClkOff;
      } else {
        gccRegs[off >> 2] = v & ~kCbcrClkOff;
      }
    }
  }

  uint32_t readMemGdsc (uint32_t off) const { return memGdscRegs[off >> 2]; }

  void writeMemGdsc (uint32_t off, uint32_t v)
  {
    assert (off == 0);
    const bool collapse = (v & kGdscSwCollapse) != 0;
    ops.push_back ({ collapse ? OpKind::MemGdscDown : OpKind::MemGdscUp, off, v });
    if (collapse) {
      memGdscRegs[0] = stuckMemGdscDown ? (v | kGdscPwrOn) : (v & ~kGdscPwrOn);
      memGdscRegs[1] = stuckMemGdscDown ? kGdscPwrUpDone : kGdscPwrDownDone;
    } else {
      memGdscRegs[0] = stuckMemGdscUp ? (v & ~kGdscPwrOn) : (v | kGdscPwrOn);
      memGdscRegs[1] = stuckMemGdscUp ? kGdscPwrDownDone : kGdscPwrUpDone;
    }
  }

  uint32_t readTcsr () const { return tcsrReg; }
  void writeTcsr (uint32_t v)
  {
    ops.push_back ({ (v & kCbcrEnable) ? OpKind::TcsrOn : OpKind::TcsrOff, TCSR_UFS_CLKREF_OFF, v });
    tcsrReg = v;
  }
  void writePhy (uint32_t off, uint32_t v)
  {
    ops.push_back ({ OpKind::PhyWrite, off, v });
  }

  Io makeIo (bool hasGcc = true, bool hasPhyGdsc = true, bool hasTcsr = true, bool hasPhy = false)
  {
    Io io;
    io.ctx = this;
    io.hasGcc = hasGcc;
    io.hasPhyGdsc = hasPhyGdsc;
    io.hasTcsr = hasTcsr;
    io.gccRead = [] (void *c, uint32_t off) { return static_cast<MockHw *> (c)->readGcc (off); };
    io.gccWrite = [] (void *c, uint32_t off, uint32_t v) { static_cast<MockHw *> (c)->writeGcc (off, v); };
    io.phyGdscRead = [] (void *c, uint32_t off) { return static_cast<MockHw *> (c)->readMemGdsc (off); };
    io.phyGdscWrite = [] (void *c, uint32_t off, uint32_t v) { static_cast<MockHw *> (c)->writeMemGdsc (off, v); };
    io.tcsrRead = [] (void *c) { return static_cast<MockHw *> (c)->readTcsr (); };
    io.tcsrWrite = [] (void *c, uint32_t v) { static_cast<MockHw *> (c)->writeTcsr (v); };
    io.delayUs = [] (void *c, uint32_t us) { static_cast<MockHw *> (c)->totalDelayUs += us; };
    io.hasPhy = hasPhy;
    io.phyWrite = hasPhy ? [] (void *c, uint32_t off, uint32_t v) { static_cast<MockHw *> (c)->writePhy (off, v); } : nullptr;
    return io;
  }
};

// 1. Stage 2A: all 9 GCC branch clocks gate in HC->bridge->PHY order and restore strictly in reverse.
void testStage2aOrderAndHwCtl ()
{
  MockHw hw;
  State st;
  const char *why = nullptr;
  const Io io = hw.makeIo ();

  assert (gate (io, st, false, &why));
  assert (st.active && gatedCount (st) == kBranchCount);
  assert (!st.tcsrGated && !st.memPhyCollapsed && !st.phyGdscCollapsed);
  assert (hw.ops.size () == kBranchCount);
  for (unsigned i = 0; i < kBranchCount; ++i) {
    assert (hw.ops[i].kind == OpKind::GccOff && hw.ops[i].off == kBranches[i].pageOff);
    assert ((hw.readGcc (kBranches[i].pageOff) & kCbcrEnable) == 0);
  }
  // 8 non-HW_CTL branches delay 10 us each on disable; HW_CTL (AHB) skips wait (clk_branch_in_hwcg_mode).
  assert (hw.totalDelayUs == 8 * kBranchDelayUs);
  assert (hw.ops[5].off == GCC_UFS_PHY_AXI_ENABLE - GCC_UFS_PAGE_OFFSET);
  assert (hw.ops[6].off == GCC_AGGRE_UFS_PHY_AXI_ENABLE - GCC_UFS_PAGE_OFFSET);
  assert (hw.ops[7].off == GCC_UFS_PHY_AHB_ENABLE - GCC_UFS_PAGE_OFFSET);
  assert (hw.ops[8].off == GCC_UFS_PHY_PHY_AUX_ENABLE - GCC_UFS_PAGE_OFFSET);
  assert ((hw.readGcc (kPhyGdscPageOff) & kGdscSwCollapse) == 0);
  assert ((hw.readMemGdsc (0) & kGdscSwCollapse) == 0);
  assert ((hw.readTcsr () & kCbcrEnable) == 1U);

  hw.ops.clear ();
  assert (ungate (io, st, &why));
  assert (!st.active && st.gatedMask == 0 && hw.ops.size () == kBranchCount);
  for (unsigned i = 0; i < kBranchCount; ++i) {
    const unsigned expected = kBranchCount - 1 - i;
    assert (hw.ops[i].kind == OpKind::GccOn && hw.ops[i].off == kBranches[expected].pageOff);
    assert ((hw.readGcc (kBranches[expected].pageOff) & kCbcrEnable) != 0);
  }
  const uint32_t ahb = hw.readGcc (GCC_UFS_PHY_AHB_ENABLE - GCC_UFS_PAGE_OFFSET);
  assert ((ahb & (kCbcrEnable | kCbcrHwCtl | kCbcrClkOff)) == (kCbcrEnable | kCbcrHwCtl | kCbcrClkOff));
}

// 2. Real SM8750 hardware regression: phy_aux (BRANCH_HALT_VOTED) reads 0x08000000 (CLK_OFF=0) after
//    ENABLE is cleared; disable must succeed with 10 us delay per clk-branch.c, and enable accepts NOC_FSM_STATUS=ON.
void testVotedDisableNoClkOffAndFsmReady ()
{
  MockHw hw;
  hw.noClkOffOnDisableOff = GCC_UFS_PHY_PHY_AUX_ENABLE - GCC_UFS_PAGE_OFFSET;
  hw.fsmOnOnlyOnEnableOff = GCC_AGGRE_UFS_PHY_AXI_ENABLE - GCC_UFS_PAGE_OFFSET;
  State st;
  const char *why = nullptr;
  const Io io = hw.makeIo ();

  assert (gate (io, st, false, &why));
  assert (st.active && gatedCount (st) == kBranchCount);
  // phy_aux read back 0x08000000 (ENABLE=0, CLK_OFF=0) without failing suspend.
  assert (hw.readGcc (GCC_UFS_PHY_PHY_AUX_ENABLE - GCC_UFS_PAGE_OFFSET) == 0x08000000U);

  assert (ungate (io, st, &why));
  assert (!st.active && st.gatedMask == 0);
  // aggre_ufs_phy_axi accepted via NOC_FSM_STATUS == FSM_STATUS_ON even with CLK_OFF set.
  const uint32_t aggre = hw.readGcc (GCC_AGGRE_UFS_PHY_AXI_ENABLE - GCC_UFS_PAGE_OFFSET);
  assert (branchEnabledReady (aggre) && (aggre & kCbcrEnable) != 0);
}

// 3. Pre-disabled optional clocks are neither written on suspend nor enabled on resume.
void testSkipAlreadyDisabledClocks ()
{
  MockHw hw;
  hw.gccRegs[(GCC_UFS_PHY_RX_SYMBOL1_ENABLE - GCC_UFS_PAGE_OFFSET) >> 2] = kCbcrClkOff;
  hw.gccRegs[(GCC_UFS_PHY_ICE_CORE_ENABLE - GCC_UFS_PAGE_OFFSET) >> 2] = kCbcrClkOff;

  State st;
  const char *why = nullptr;
  const Io io = hw.makeIo ();
  assert (gate (io, st, false, &why));
  assert (gatedCount (st) == kBranchCount - 2);
  assert ((st.gatedMask & (1U << 2)) == 0);  // rx_symbol_1
  assert ((st.gatedMask & (1U << 3)) == 0);  // ice_core

  hw.ops.clear ();
  assert (ungate (io, st, &why));
  assert (hw.ops.size () == kBranchCount - 2);
  assert ((hw.readGcc (GCC_UFS_PHY_RX_SYMBOL1_ENABLE - GCC_UFS_PAGE_OFFSET) & kCbcrEnable) == 0);
  assert ((hw.readGcc (GCC_UFS_PHY_ICE_CORE_ENABLE - GCC_UFS_PAGE_OFFSET) & kCbcrEnable) == 0);
}

// 4. Stage 2B: full clock gate + TCSR clkref off + both GDSCs collapsed (RETAIN_FF_ENABLE preserved),
//    CX (0x177004) FIRST then MX (0x19e000); wake order MX FIRST then CX -> TCSR -> phy_aux -> AHB -> aggre AXI -> ...
void testStage2bGdscAndTcsr ()
{
  MockHw hw;
  State st;
  const char *why = nullptr;
  const Io io = hw.makeIo ();

  assert (gate (io, st, true, &why));
  assert (st.active && st.tcsrGated && st.memPhyCollapsed && st.phyGdscCollapsed && !st.phyGdscVotableBusy);
  assert (hw.ops.size () == kBranchCount + 3);
  assert (hw.ops[kBranchCount + 0].kind == OpKind::TcsrOff);
  assert (hw.ops[kBranchCount + 1].kind == OpKind::PhyGdscDown);
  assert (hw.ops[kBranchCount + 2].kind == OpKind::MemGdscDown);
  assert ((hw.readMemGdsc (0) & (kGdscRetainFf | kGdscSwCollapse | kGdscPwrOn)) == (kGdscRetainFf | kGdscSwCollapse));
  assert ((hw.readGcc (kPhyGdscPageOff) & (kGdscRetainFf | kGdscSwCollapse | kGdscPwrOn)) == (kGdscRetainFf | kGdscSwCollapse));
  assert ((hw.readTcsr () & kCbcrEnable) == 0);

  hw.ops.clear ();
  assert (ungate (io, st, &why));
  assert (!st.active && !st.tcsrGated && !st.memPhyCollapsed && !st.phyGdscCollapsed && st.gatedMask == 0);
  assert (hw.ops.size () == kBranchCount + 3);
  assert (hw.ops[0].kind == OpKind::MemGdscUp);
  assert (hw.ops[1].kind == OpKind::PhyGdscUp);
  assert (hw.ops[2].kind == OpKind::TcsrOn);
  assert (hw.ops[3].kind == OpKind::GccOn && hw.ops[3].off == GCC_UFS_PHY_PHY_AUX_ENABLE - GCC_UFS_PAGE_OFFSET);
  assert (hw.ops[4].kind == OpKind::GccOn && hw.ops[4].off == GCC_UFS_PHY_AHB_ENABLE - GCC_UFS_PAGE_OFFSET);
  assert (hw.ops[5].kind == OpKind::GccOn && hw.ops[5].off == GCC_AGGRE_UFS_PHY_AXI_ENABLE - GCC_UFS_PAGE_OFFSET);
  assert ((hw.readMemGdsc (0) & (kGdscRetainFf | kGdscSwCollapse | kGdscPwrOn)) == (kGdscRetainFf | kGdscPwrOn));
  assert ((hw.readGcc (kPhyGdscPageOff) & (kGdscRetainFf | kGdscSwCollapse | kGdscPwrOn)) == (kGdscRetainFf | kGdscPwrOn));
  assert ((hw.readTcsr () & kCbcrEnable) == 1U);
}

// 5. VOTABLE gcc_ufs_phy_gdsc kept powered by another voter does not abort suspend, skips mem_phy collapse, and restores cleanly on wake.
void testVotablePhyGdscOtherVoter ()
{
  MockHw hw;
  hw.phyGdscOtherVoter = true;
  State st;
  const char *why = nullptr;
  const Io io = hw.makeIo ();

  assert (gate (io, st, true, &why));
  assert (st.active && st.phyGdscCollapsed && st.phyGdscVotableBusy && !st.memPhyCollapsed);
  assert ((hw.readMemGdsc (0) & kGdscSwCollapse) == 0U);
  for (const Op &op : hw.ops) assert (op.kind != OpKind::MemGdscDown);
  assert (ungate (io, st, &why));
  assert (!st.active && !st.phyGdscCollapsed && !st.phyGdscVotableBusy && !st.memPhyCollapsed);
  assert ((hw.readGcc (kPhyGdscPageOff) & kGdscSwCollapse) == 0);
}

// 6. Idempotency and conservative no-op when GCC is unmapped.
void testIdempotencyAndUnmappedGcc ()
{
  MockHw hw;
  State st;
  const char *why = nullptr;
  const Io io = hw.makeIo ();

  assert (ungate (io, st, &why));
  assert (hw.ops.empty ());

  assert (gate (io, st, false, &why));
  const size_t firstOps = hw.ops.size ();
  assert (gate (io, st, false, &why));
  assert (hw.ops.size () == firstOps);

  assert (ungate (io, st, &why));
  const size_t afterWakeOps = hw.ops.size ();
  assert (ungate (io, st, &why));
  assert (hw.ops.size () == afterWakeOps);

  MockHw hw2;
  State st2;
  const Io noGcc = hw2.makeIo (false, false, false);
  assert (gate (noGcc, st2, true, &why));
  assert (hw2.ops.empty () && !st2.active);
  assert (ungate (noGcc, st2, &why));
  assert (hw2.ops.empty ());
}

// 7. Rollback on mem_phy_gdsc collapse timeout: restores mem_phy_gdsc, TCSR refclk, and all 9 clocks in reverse.
void testRollbackOnMemGdscStuck ()
{
  MockHw hw;
  hw.stuckMemGdscDown = true;
  State st;
  const char *why = nullptr;
  const Io io = hw.makeIo ();

  assert (!gate (io, st, true, &why));
  assert (why != nullptr);
  assert (std::strcmp (st.failedName, "gcc_ufs_mem_phy_gdsc") == 0);
  assert (!st.active && st.gatedMask == 0 && !st.tcsrGated && !st.memPhyCollapsed && !st.phyGdscCollapsed);
  assert ((hw.readMemGdsc (0) & (kGdscSwCollapse | kGdscPwrOn)) == kGdscPwrOn);
  assert ((hw.readTcsr () & kCbcrEnable) == 1U);
  for (unsigned i = 0; i < kBranchCount; ++i) {
    assert ((hw.readGcc (kBranches[i].pageOff) & kCbcrEnable) != 0);
  }
}

// 8. Resumable wake retry: transient ungate timeout on ufs_phy_axi succeeds on retry without repeating earlier items.
void testWakeRetryResumable ()
{
  MockHw hw;
  State st;
  const char *why = nullptr;
  const Io io = hw.makeIo ();

  assert (gate (io, st, true, &why));
  hw.ops.clear ();

  hw.stuckOnBranchOff = GCC_UFS_PHY_AXI_ENABLE - GCC_UFS_PAGE_OFFSET;
  hw.stuckOnRemaining = 1;
  assert (!ungate (io, st, &why));
  assert (st.active);
  assert (!st.phyGdscCollapsed && !st.memPhyCollapsed && !st.tcsrGated);
  assert (std::strcmp (st.failedName, "ufs_phy_axi") == 0);
  // phy_aux (8), AHB (7), and aggre_ufs_phy_axi (6) already cleared; 5..0 remain.
  assert ((st.gatedMask & ((1U << 8) | (1U << 7) | (1U << 6))) == 0);
  assert ((st.gatedMask & (1U << 5)) != 0);

  hw.ops.clear ();
  assert (ungate (io, st, &why));
  assert (!st.active && st.gatedMask == 0);
  // Retry only restored branches 5..0 (6 ops), without re-touching GDSCs, TCSR, phy_aux, AHB, or aggre AXI.
  assert (hw.ops.size () == 6);
  assert (hw.ops[0].kind == OpKind::GccOn && hw.ops[0].off == GCC_UFS_PHY_AXI_ENABLE - GCC_UFS_PAGE_OFFSET);
  assert (hw.ops[5].kind == OpKind::GccOn && hw.ops[5].off == GCC_UFS_PHY_TX_SYMBOL0_ENABLE - GCC_UFS_PAGE_OFFSET);
}

// 9. POLL_CFG_GDSCR strictness: never short-circuit on GDSCR.PWR_ON when CFG_GDSCR bit15/16 is still 0.
void testPollCfgGdscrIgnoresRawPwrOn ()
{
  MockHw hw;
  hw.delayCfgDownPolls = 5;
  hw.delayCfgUpPolls = 7;
  State st;
  const char *why = nullptr;
  const Io io = hw.makeIo ();

  assert (gate (io, st, true, &why));
  assert (hw.cfgDownLeft == 0);
  // 8 non-HW_CTL branches (80 us) + TCSR (10 us) + 5 delayed CFG_GDSCR down polls (5 us).
  assert (hw.totalDelayUs == 8 * kBranchDelayUs + kBranchDelayUs + 5);

  hw.totalDelayUs = 0;
  assert (ungate (io, st, &why));
  assert (hw.cfgUpLeft == 0);
  // TCSR (10 us) + 3 BRANCH_HALT_DELAY symbol clocks (30 us) + 7 delayed CFG_GDSCR up polls (7 us).
  assert (hw.totalDelayUs == 4 * kBranchDelayUs + 7);

  // Even if GDSCR reads raw=0x5222f801 (PWR_ON=0), CFG_GDSCR bit15 never setting MUST time out (votable busy).
  MockHw hw2;
  hw2.delayCfgDownPolls = kGdscPollUs + 10;
  State st2;
  const Io io2 = hw2.makeIo ();
  assert (gate (io2, st2, true, &why));
  assert (st2.phyGdscVotableBusy);
  assert (hw2.readGcc (kPhyGdscPageOff) == 0x5222f801U);
}

// 10. SM8635 register constants (FDT-verified) and bit-0 fail-closed TCSR gate.
void testSm8635TcsrAddressAndFailClosedGate ()
{
  static_assert (TCSR_UFS_CLKREF_PAGE == 0x01ff1000ULL, "SM8635 TCSR UFS clkref page");
  static_assert (TCSR_UFS_CLKREF_OFF == 0x110U, "SM8635 TCSR UFS clkref offset");
  static_assert (TCSR_UFS_CLKREF_PAGE + TCSR_UFS_CLKREF_OFF == 0x01ff1110ULL, "SM8635 tcsr_ufs_clkref_en PA");
  static_assert (GCC_BASE + GCC_UFS_PHY_GDSCR == 0x177004ULL, "SM8635 gcc_ufs_phy_gdsc PA");
  static_assert (GCC_BASE + GCC_UFS_MEM_PHY_GDSCR == 0x19e000ULL, "SM8635 gcc_ufs_mem_phy_gdsc PA");

  // Unmapped or bit 0 == 0 must fail closed.
  assert (!tcsrClkrefBootOk (false, 1U));
  assert (!tcsrClkrefBootOk (false, 0xffffffffU));
  assert (!tcsrClkrefBootOk (true, 0x00000000U));
  assert (!tcsrClkrefBootOk (true, 0x80000000U));
  assert (!tcsrClkrefBootOk (true, 0x00000002U));
  assert (!shouldCollapseGdsc (true, tcsrClkrefBootOk (true, 0x00000000U)));
  assert (!shouldCollapseGdsc (true, tcsrClkrefBootOk (false, 0x00000001U)));
  assert (!shouldCollapseGdsc (false, tcsrClkrefBootOk (true, 0x00000001U)));

  // Only mapped + bit 0 == 1 + requested allows TCSR + dual-GDSC collapse.
  assert (tcsrClkrefBootOk (true, 0x00000001U));
  assert (tcsrClkrefBootOk (true, 0x80000001U));
  assert (shouldCollapseGdsc (true, tcsrClkrefBootOk (true, 0x00000001U)));

  // Fail-closed sleep: raw=0 at boot keeps TCSR and both GDSCs untouched while gating the 9 GCC branches.
  MockHw hw;
  hw.tcsrReg = 0U;
  State st;
  const char *why = nullptr;
  const bool allowGdsc = shouldCollapseGdsc (true, tcsrClkrefBootOk (true, hw.readTcsr ()));
  assert (!allowGdsc);
  const Io io = hw.makeIo (true, true, allowGdsc);
  assert (gate (io, st, allowGdsc, &why));
  assert (st.active && gatedCount (st) == kBranchCount);
  assert (!st.tcsrGated && !st.memPhyCollapsed && !st.phyGdscCollapsed);
  assert (hw.ops.size () == kBranchCount);
  assert ((hw.readMemGdsc (0) & kGdscSwCollapse) == 0);
  assert ((hw.readGcc (kPhyGdscPageOff) & kGdscSwCollapse) == 0);
  assert (hw.readTcsr () == 0U);
  assert (ungate (io, st, &why));
  assert (!st.active && st.gatedMask == 0);
}

// 11. Bisect bitmask (native-ufs-gdsc-mask): gate/ungate only the requested subset of TCSR, mem_phy, and phy GDSCs.
void testGdscCollapseMaskBisect ()
{
  static_assert (kGdscMaskTcsr == (1U << 0), "TCSR mask bit");
  static_assert (kGdscMaskMemPhy == (1U << 1), "mem_phy GDSC mask bit");
  static_assert (kGdscMaskPhy == (1U << 2), "phy GDSC mask bit");
  static_assert (kGdscMaskAll == (kGdscMaskTcsr | kGdscMaskMemPhy | kGdscMaskPhy), "all mask bits");
  static_assert (kGdscMaskAll == 7U, "default mask is 7");

  const struct Case {
    uint32_t mask;
    bool expectTcsr;
    bool expectMemPhy;
    bool expectPhy;
  } cases[] = {
    { 0U, false, false, false },
    { kGdscMaskTcsr, true, false, false },
    { kGdscMaskMemPhy, false, true, false },
    { kGdscMaskPhy, false, false, true },
    { kGdscMaskTcsr | kGdscMaskMemPhy, true, true, false },
    { kGdscMaskAll, true, true, true },
  };

  for (const Case &c : cases) {
    MockHw hw;
    State st;
    const char *why = nullptr;
    const Io io = hw.makeIo ();
    const unsigned extraOps = (c.expectTcsr ? 1U : 0U) + (c.expectMemPhy ? 1U : 0U) + (c.expectPhy ? 1U : 0U);

    assert (gate (io, st, c.mask, &why));
    assert (st.active && gatedCount (st) == kBranchCount);
    assert (st.tcsrGated == c.expectTcsr);
    assert (st.memPhyCollapsed == c.expectMemPhy);
    assert (st.phyGdscCollapsed == c.expectPhy);
    assert (hw.ops.size () == kBranchCount + extraOps);

    unsigned idx = kBranchCount;
    if (c.expectTcsr) {
      assert (hw.ops[idx++].kind == OpKind::TcsrOff);
      assert ((hw.readTcsr () & kCbcrEnable) == 0U);
    } else {
      assert ((hw.readTcsr () & kCbcrEnable) == 1U);
    }
    if (c.expectPhy) {
      assert (hw.ops[idx++].kind == OpKind::PhyGdscDown);
      assert ((hw.readGcc (kPhyGdscPageOff) & kGdscSwCollapse) != 0U);
    } else {
      assert ((hw.readGcc (kPhyGdscPageOff) & kGdscSwCollapse) == 0U);
    }
    if (c.expectMemPhy) {
      assert (hw.ops[idx++].kind == OpKind::MemGdscDown);
      assert ((hw.readMemGdsc (0) & kGdscSwCollapse) != 0U);
    } else {
      assert ((hw.readMemGdsc (0) & kGdscSwCollapse) == 0U);
    }
    assert (idx == hw.ops.size ());

    hw.ops.clear ();
    assert (ungate (io, st, &why));
    assert (!st.active && !st.tcsrGated && !st.memPhyCollapsed && !st.phyGdscCollapsed && st.gatedMask == 0);
    assert (hw.ops.size () == extraOps + kBranchCount);

    unsigned uidx = 0;
    if (c.expectMemPhy) assert (hw.ops[uidx++].kind == OpKind::MemGdscUp);
    if (c.expectPhy) assert (hw.ops[uidx++].kind == OpKind::PhyGdscUp);
    if (c.expectTcsr) assert (hw.ops[uidx++].kind == OpKind::TcsrOn);
    assert (uidx == extraOps);
    assert ((hw.readTcsr () & kCbcrEnable) == 1U);
    assert ((hw.readMemGdsc (0) & (kGdscSwCollapse | kGdscPwrOn)) == kGdscPwrOn);
    assert ((hw.readGcc (kPhyGdscPageOff) & (kGdscSwCollapse | kGdscPwrOn)) == kGdscPwrOn);
  }
}

// 12. QMP PHY START_CONTROL (0x0400)=0 -> POWER_DOWN_CONTROL (0x0404)=0 -> SW_RESET (0x0408)=1 + 10 us delay MUST run
//     while PHY clocks and CX GDSC are still powered (before gating branches / collapsing CX/MX).
//     On wake, PHY is restored (0x0404=1, 0x0408=0) after MX, CX, TCSR, and branches are back up,
//     leaving phyResetPending=true until caller completes cold PHY rebuild and calls clearPhyResetPending().
void testPhyPowerDownBeforeMemPhyCollapse ()
{
  MockHw hw;
  State st;
  const char *why = nullptr;
  const Io io = hw.makeIo (true, true, true, true);

  assert (gate (io, st, kGdscMaskAll, &why));
  assert (st.phyTornDown && !st.phyResetPending);
  assert (hw.ops.size () == 3 + kBranchCount + 3);
  assert (hw.ops[0].kind == OpKind::PhyWrite && hw.ops[0].off == kPhyStartControlOff && hw.ops[0].val == 0U);
  assert (hw.ops[1].kind == OpKind::PhyWrite && hw.ops[1].off == kPhyPowerDownOff && hw.ops[1].val == 0U);
  assert (hw.ops[2].kind == OpKind::PhyWrite && hw.ops[2].off == kPhySwResetOff && hw.ops[2].val == 1U);
  assert (hw.ops[3].kind == OpKind::GccOff);
  assert (hw.ops[3 + kBranchCount + 0].kind == OpKind::TcsrOff);
  assert (hw.ops[3 + kBranchCount + 1].kind == OpKind::PhyGdscDown);
  assert (hw.ops[3 + kBranchCount + 2].kind == OpKind::MemGdscDown);
  // PHY power-down settle (10 us) + 8 non-HW_CTL branches (80 us) + TCSR (10 us).
  assert (hw.totalDelayUs == kPhyPowerDownDelayUs + 8 * kBranchDelayUs + kBranchDelayUs);

  // Wake order: MX first, then CX, then TCSR, then branches, then PHY restore (0x0404=1, 0x0408=0).
  hw.ops.clear ();
  assert (ungate (io, st, &why));
  assert (!st.phyTornDown);
  assert (st.phyResetPending);
  assert (hw.ops.size () == 3 + kBranchCount + 2);
  assert (hw.ops[0].kind == OpKind::MemGdscUp);
  assert (hw.ops[1].kind == OpKind::PhyGdscUp);
  assert (hw.ops[2].kind == OpKind::TcsrOn);
  assert (hw.ops[3 + kBranchCount + 0].kind == OpKind::PhyWrite &&
          hw.ops[3 + kBranchCount + 0].off == kPhyPowerDownOff && hw.ops[3 + kBranchCount + 0].val == 1U);
  assert (hw.ops[3 + kBranchCount + 1].kind == OpKind::PhyWrite &&
          hw.ops[3 + kBranchCount + 1].off == kPhySwResetOff && hw.ops[3 + kBranchCount + 1].val == 0U);

  // Clear sticky phyResetPending after cold PHY rebuild completes.
  clearPhyResetPending (st);
  assert (!st.phyResetPending);

  // When kGdscMaskMemPhy is not requested, PHY power-down writes must NOT occur.
  MockHw hw2;
  State st2;
  const Io io2 = hw2.makeIo (true, true, true, true);
  assert (gate (io2, st2, kGdscMaskTcsr | kGdscMaskPhy, &why));
  assert (!st2.phyTornDown && !st2.phyResetPending);
  for (const Op &op : hw2.ops) assert (op.kind != OpKind::PhyWrite);
  assert (ungate (io2, st2, &why));
  assert (!st2.phyResetPending);
}

// 13. Rollback on mem_phy_gdsc collapse timeout after PHY tear-down: ungate() restores MX, CX,
//     TCSR, GCC branches, and clears PHY reset/power-down (0x0404=1, 0x0408=0), while leaving
//     st.phyResetPending=true so RootPower.h forces a cold PHY rebuild instead of assuming live state.
void testRollbackRestoresPhyOnMemGdscTimeout ()
{
  MockHw hw;
  hw.stuckMemGdscDown = true;
  State st;
  const char *why = nullptr;
  const Io io = hw.makeIo (true, true, true, true);

  assert (!gate (io, st, kGdscMaskAll, &why));
  assert (!st.active && !st.tcsrGated && !st.memPhyCollapsed && !st.phyGdscCollapsed);
  assert (!st.phyTornDown);
  assert (st.phyResetPending);
  assert (std::strcmp (st.failedName, "gcc_ufs_mem_phy_gdsc") == 0);
  // Last two ops in rollback must restore POWER_DOWN_CONTROL=1 and SW_RESET=0 after clocks are back up.
  assert (hw.ops.size () >= 2);
  const Op &last1 = hw.ops[hw.ops.size () - 2];
  const Op &last0 = hw.ops[hw.ops.size () - 1];
  assert (last1.kind == OpKind::PhyWrite && last1.off == kPhyPowerDownOff && last1.val == 1U);
  assert (last0.kind == OpKind::PhyWrite && last0.off == kPhySwResetOff && last0.val == 0U);
  clearPhyResetPending (st);
  assert (!st.phyResetPending);
}

// 14. When gcc_ufs_phy_gdsc (0x177004) reports phyGdscVotableBusy, skip collapsing gcc_ufs_mem_phy_gdsc (0x19e000),
//     still keep START_CONTROL=0 ordered before gating GCC branches, and mark phyResetPending on ungate().
void testVotablePhyGdscSkipsMemPhyCollapseWithPhy ()
{
  MockHw hw;
  hw.phyGdscOtherVoter = true;
  State st;
  const char *why = nullptr;
  const Io io = hw.makeIo (true, true, true, true);

  assert (gate (io, st, kGdscMaskAll, &why));
  assert (st.active && st.phyGdscCollapsed && st.phyGdscVotableBusy);
  assert (!st.memPhyCollapsed);
  assert ((hw.readMemGdsc (0) & kGdscSwCollapse) == 0U);
  assert (hw.ops.size () == 3 + kBranchCount + 2);
  assert (hw.ops[0].kind == OpKind::PhyWrite && hw.ops[0].off == kPhyStartControlOff && hw.ops[0].val == 0U);
  assert (hw.ops[1].kind == OpKind::PhyWrite && hw.ops[1].off == kPhyPowerDownOff && hw.ops[1].val == 0U);
  assert (hw.ops[2].kind == OpKind::PhyWrite && hw.ops[2].off == kPhySwResetOff && hw.ops[2].val == 1U);
  assert (hw.ops[3].kind == OpKind::GccOff);
  for (const Op &op : hw.ops) assert (op.kind != OpKind::MemGdscDown);

  hw.ops.clear ();
  assert (ungate (io, st, &why));
  assert (!st.active && !st.phyGdscCollapsed && !st.phyGdscVotableBusy && !st.memPhyCollapsed && !st.phyTornDown);
  assert (st.phyResetPending);
  for (const Op &op : hw.ops) assert (op.kind != OpKind::MemGdscUp);
  clearPhyResetPending (st);
  assert (!st.phyResetPending);
}

}  // namespace

int main ()
{
  testStage2aOrderAndHwCtl ();
  testVotedDisableNoClkOffAndFsmReady ();
  testSkipAlreadyDisabledClocks ();
  testStage2bGdscAndTcsr ();
  testVotablePhyGdscOtherVoter ();
  testIdempotencyAndUnmappedGcc ();
  testRollbackOnMemGdscStuck ();
  testWakeRetryResumable ();
  testPollCfgGdscrIgnoresRawPwrOn ();
  testSm8635TcsrAddressAndFailClosedGate ();
  testGdscCollapseMaskBisect ();
  testPhyPowerDownBeforeMemPhyCollapse ();
  testRollbackRestoresPhyOnMemGdscTimeout ();
  testVotablePhyGdscSkipsMemPhyCollapseWithPhy ();
  std::printf ("ufs-sleep-clocks: all 14 host tests passed\n");
  return 0;
}
