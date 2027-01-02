// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit test for opt-in SM8635 PCIe0 L2 suspend (piano-wifi-l2-sleep=1, default 0) and
// ordered teardown (mechanism: erhai-full commit 46a19dd; clean-room implementation).
// Covers:
//   - default-0 contract (Options::l2Sleep == 0, kPmeTurnOffVerifiedSm8635 == true, Hw::bus_release == nullptr, legacy safeOff order)
//   - explicit allowPmeWrite=false guard (ELBI+0x04 PME_Turn_Off write skipped fail-safe, read-only ELBI/PM_STTS/LTSSM/link capture)
//   - full PME_Turn_Off -> L2 state machine (L2.Idle, Detect.Wait, 10 ms timeout clears stuck bit 4, self-clearing bit 4,
//     stale bit 4 cleared before re-entry while preserving other bits, link-down, controller-down)
//   - ordered teardown sequence (PERST# 1 ms -> WLAN_EN -> endpointOff -> PARF -> pipe mux -> GCC votes -> SN4 outside lock -> GDSC -> TCSR)
//   - failure paths (busy GCC lock, uncleared vote bits, stuck GDSC) and strict preservation of unrelated GCC vote bits
//   - chipSwReset() quiesce sequence and park/wake/re-park cycle
//
// Compile and run (with ASan/UBSan):
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -I.. -I<board-inc> -I../../../../common/include pcie_sleep_host.cpp -o /tmp/pcie_sleep_host && /tmp/pcie_sleep_host
#include "WifiBringup.h"
#include "WifiPbl.h"
#include <cstdint>
#include <cstdio>
#include <map>
#include <vector>

using namespace pianowifi;

static int gFailures = 0;
#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                \
      ++gFailures;                                                               \
    }                                                                            \
  } while (0)

namespace {

constexpr uint32_t kGccVote2 = 0x52010u;
constexpr uint32_t kVote8Baseline = 0x80000100u;   // unrelated shared bits outside kVote8Bits
constexpr uint32_t kVote0Baseline = 0x40000015u;   // unrelated shared bits outside kVote0Bits
constexpr uint32_t kVote2Baseline = 0x00000003u;   // PCIE_RSCC / unrelated vote_2 bits
constexpr uint32_t kCollapseBaseline = 0x00000010u;
constexpr uint32_t kTcsrClkrefOff = uint32_t(kTcsrPcie0ClkRef & 0xfffu);
constexpr uint32_t kPerstIoOff = kPins[kPinPerst].gpio * kTlmmStride + 4u;
constexpr uint32_t kWlanEnIoOff = kPins[kPinWlanEn].gpio * kTlmmStride + 4u;

struct WriteRec {
  unsigned win;
  uint32_t off;
  uint32_t val;
};

struct PcieSleepModel {
  std::map<uint64_t, uint32_t> regs;
  std::vector<WriteRec> writes;

  bool lockHeld = false;
  bool lockBusy = false;
  bool voteStuck = false;
  bool gdscStuckOn = false;
  bool linkUp = true;
  bool pmeSent = false;
  bool elbiSelfClears = false;
  unsigned l2AfterPolls = 2;          // 0 = never reach L2
  uint32_t targetLtssm = kLtssmL2Idle;
  unsigned ltssmReadsAfterPme = 0;

  unsigned lockAcquires = 0;
  unsigned lockReleases = 0;
  unsigned badParfOrDbi = 0;
  unsigned vote2Writes = 0;
  unsigned unlockedGccWrites = 0;
  unsigned busReleases = 0;
  size_t busAt = SIZE_MAX;
  size_t endpointAt = SIZE_MAX;
  bool busUnderLock = false;
  uint64_t us = 0;

  static uint64_t key(unsigned win, uint32_t off) { return (uint64_t(win) << 32) | off; }

  PcieSleepModel() { resetPoweredOn(); }

  void resetPoweredOn()
  {
    regs.clear();
    writes.clear();
    lockHeld = false;
    pmeSent = false;
    ltssmReadsAfterPme = 0;
    busReleases = 0;
    busAt = SIZE_MAX;
    endpointAt = SIZE_MAX;
    busUnderLock = false;
    us = 0;

    regs[key(kWinGcc, kGccVote8)] = kVote8Baseline | kVote8Bits;
    regs[key(kWinGcc, kGccVote0)] = kVote0Baseline | kVote0Bits;
    regs[key(kWinGcc, kGccVote2)] = kVote2Baseline;
    regs[key(kWinGcc, kGccCollapse)] = kCollapseBaseline;
    regs[key(kWinGcc, kGccPcie0PipeMux)] = 0x10u | kPipeMuxPhy;
    regs[key(kWinTcsr, kTcsrClkrefOff)] = 0x04u | kTcsrClkRefEnable;
    regs[key(kWinParf, kParfLinkCtrl)] = kParfLinkCtrlEn;
    regs[key(kWinParf, kParfPhyCtrl)] = 0u;
    regs[key(kWinParf, kParfPmStts)] = 0xc0000400u;   // winZ16 live readback
    regs[key(kWinDbi, kElbiSysCtrlOffCandidate)] = 0u;   // winZ16 live readback
    regs[key(kWinTlmm, kPerstIoOff)] = 2u;
    regs[key(kWinTlmm, kWlanEnIoOff)] = 2u;
  }

  uint32_t stored(unsigned win, uint32_t off) const
  {
    const auto it = regs.find(key(win, off));
    return it == regs.end() ? 0u : it->second;
  }

  bool pcie0Collapsed() const { return (stored(kWinGcc, kGccCollapse) & kCollapsePcie0) != 0u; }
  bool phyCollapsed() const { return (stored(kWinGcc, kGccCollapse) & kCollapsePcie0Phy) != 0u; }
  bool pcie0Powered() const { return gdscStuckOn || !pcie0Collapsed(); }
  bool phyPowered() const { return gdscStuckOn || !phyCollapsed(); }

  uint32_t read(unsigned win, uint32_t off)
  {
    if ((win == kWinParf || win == kWinDbi) &&
        (!pcie0Powered() || !(stored(kWinGcc, kGccVote8) & (1u << kBranches[kCfgAhb].bit))))
      ++badParfOrDbi;

    if (win == kWinDbi && off == kPortDebug1) return linkUp ? kPortDebug1LinkUp : 0u;
    if (win == kWinParf && off == kParfLtssm) {
      if (!pmeSent) return kParfLtssmEnable | kLtssmL0;
      ++ltssmReadsAfterPme;
      if (l2AfterPolls && ltssmReadsAfterPme >= l2AfterPolls) return kParfLtssmEnable | targetLtssm;
      return kParfLtssmEnable | kLtssmL0;
    }
    if (win == kWinGcc) {
      if (off == kGccPcie0Gdsc) return pcie0Powered() ? 0xfa22f801u : 0x7222f801u;
      if (off == kGccPcie0Gdsc + kGdscCfgOff)
        return pcie0Powered() ? kGdscPowerUpComplete : kGdscPowerDownComplete;
      if (off == kGccPcie0PhyGdsc) return phyPowered() ? 0xfa22f801u : 0x7222f801u;
      if (off == kGccPcie0PhyGdsc + kGdscCfgOff)
        return phyPowered() ? kGdscPowerUpComplete : kGdscPowerDownComplete;
    }
    return stored(win, off);
  }

  void write(unsigned win, uint32_t off, uint32_t val)
  {
    if ((win == kWinParf || win == kWinDbi) &&
        (!pcie0Powered() || !(stored(kWinGcc, kGccVote8) & (1u << kBranches[kCfgAhb].bit))))
      ++badParfOrDbi;
    if (win == kWinDbi && off == kElbiSysCtrlOffCandidate && (val & kElbiPmeTurnOffBitCandidate)) {
      pmeSent = true;
      if (elbiSelfClears) val &= ~kElbiPmeTurnOffBitCandidate;
    }
    if (win == kWinGcc && off == kGccVote2) ++vote2Writes;
    if (win == kWinGcc && (off == kGccVote8 || off == kGccVote0 || off == kGccCollapse) && !lockHeld)
      ++unlockedGccWrites;
    if (win == kWinGcc && off == kGccVote8 && voteStuck) val |= (1u << kBranches[kCfgAhb].bit);

    regs[key(win, off)] = val;
    writes.push_back({win, off, val});
  }

  Hw hw(bool withBusRelease = true)
  {
    Hw h;
    h.ctx = this;
    h.read = [](void *c, unsigned w, uint32_t o) { return static_cast<PcieSleepModel *>(c)->read(w, o); };
    h.write = [](void *c, unsigned w, uint32_t o, uint32_t v, const char *) {
      static_cast<PcieSleepModel *>(c)->write(w, o, v);
    };
    h.udelay = [](void *c, unsigned d) { static_cast<PcieSleepModel *>(c)->us += d; };
    h.msleep = [](void *c, unsigned d) { static_cast<PcieSleepModel *>(c)->us += uint64_t(d) * 1000u; };
    h.now_ms = [](void *c) { return static_cast<PcieSleepModel *>(c)->us / 1000u; };
    h.vote_lock = [](void *c, int take) -> int {
      auto *m = static_cast<PcieSleepModel *>(c);
      if (take) {
        if (m->lockBusy) return -16;
        m->lockHeld = true;
        ++m->lockAcquires;
        return 0;
      }
      m->lockHeld = false;
      ++m->lockReleases;
      return 0;
    };
    if (withBusRelease) {
      h.bus_release = [](void *c) {
        auto *m = static_cast<PcieSleepModel *>(c);
        ++m->busReleases;
        m->busAt = m->writes.size();
        m->busUnderLock = m->lockHeld;
      };
    }
    return h;
  }

  size_t findWrite(unsigned win, uint32_t off, size_t from = 0) const
  {
    for (size_t i = from; i < writes.size(); ++i)
      if (writes[i].win == win && writes[i].off == off) return i;
    return writes.size();
  }
};

void testDefaultZeroContract()
{
  Options opt;
  Hw hw;
  CHECK(opt.l2Sleep == 0u);
  CHECK(kPmeTurnOffVerifiedSm8635);
  CHECK(hw.bus_release == nullptr);

  // Legacy safeOff() must preserve exact pre-L2 order: WLAN_EN low before PERST# low, 0 ms delay.
  PcieSleepModel m;
  PowerState p;
  safeOff(m.hw(false), p, opt);
  const size_t wlanAt = m.findWrite(kWinTlmm, kWlanEnIoOff);
  const size_t perstAt = m.findWrite(kWinTlmm, kPerstIoOff);
  CHECK(wlanAt < perstAt && perstAt < m.writes.size());
  CHECK(m.us == 0u);
}

void testExplicitAllowPmeWriteFalseGuard()
{
  PcieSleepModel m;
  PowerState p;
  Options opt;
  opt.l2Sleep = 1u;
  unsigned endpointCalls = 0;

  // Explicit allowPmeWrite == false: NO write to ELBI+0x04 may happen.
  const PcieSuspend s = pcieSuspend(m.hw(true), p, opt, [&] {
    ++endpointCalls;
    m.endpointAt = m.writes.size();
  }, false);

  CHECK(s.l2.accessible && s.l2.linkUp && s.l2.skippedUnverified && !s.l2.sent && !s.l2.reached &&
        !s.l2.clearedStale && !s.l2.clearedOnTimeout && s.l2.polls == 0u);
  CHECK(s.l2.elbiBefore == 0u && s.l2.elbiAfter == 0u);
  CHECK(s.l2.pmSttsBefore == 0xc0000400u && s.l2.pmSttsAfter == 0xc0000400u);
  CHECK((s.l2.ltssmBefore & kLtssmMask) == kLtssmL0 && (s.l2.ltssmAfter & kLtssmMask) == kLtssmL0);
  CHECK(m.findWrite(kWinDbi, kElbiSysCtrlOffCandidate) == m.writes.size());
  CHECK(endpointCalls == 1u && m.busReleases == 1u && !m.busUnderLock);
  CHECK(s.down.ok() && s.down.parfPoweredDown && s.down.busReleased);
  CHECK(m.badParfOrDbi == 0u && m.vote2Writes == 0u && m.unlockedGccWrites == 0u);
  CHECK(m.lockAcquires == m.lockReleases && m.lockAcquires > 0u);

  const size_t perstAt = m.findWrite(kWinTlmm, kPerstIoOff);
  const size_t wlanAt = m.findWrite(kWinTlmm, kWlanEnIoOff);
  const size_t parfLink = m.findWrite(kWinParf, kParfLinkCtrl);
  const size_t parfPhy = m.findWrite(kWinParf, kParfPhyCtrl);
  const size_t mux = m.findWrite(kWinGcc, kGccPcie0PipeMux);
  const size_t v8 = m.findWrite(kWinGcc, kGccVote8);
  const size_t v0 = m.findWrite(kWinGcc, kGccVote0);
  const size_t collapse = m.findWrite(kWinGcc, kGccCollapse);
  const size_t clkref = m.findWrite(kWinTcsr, kTcsrClkrefOff);
  CHECK(perstAt < wlanAt && wlanAt < m.endpointAt && m.endpointAt <= parfLink && parfLink < parfPhy &&
        parfPhy < mux && mux < v8 && v8 < v0 && v0 < m.busAt && m.busAt <= collapse && collapse < clkref);

  // Unrelated GCC bits strictly preserved.
  CHECK(m.stored(kWinGcc, kGccVote8) == kVote8Baseline);
  CHECK(m.stored(kWinGcc, kGccVote0) == kVote0Baseline);
  CHECK(m.stored(kWinGcc, kGccVote2) == kVote2Baseline);
  CHECK(m.stored(kWinGcc, kGccCollapse) == (kCollapseBaseline | kCollapsePcie0 | kCollapsePcie0Phy));
  CHECK((m.stored(kWinGcc, kGccPcie0PipeMux) & 3u) == kPipeMuxTcxo);
  CHECK((m.stored(kWinTcsr, kTcsrClkrefOff) & kTcsrClkRefEnable) == 0u);
  CHECK(m.us == kPerstAssertDelayMs * 1000u + 10u);
}

void testL2StateMachineAndTimeoutBounds()
{
  {   // Nominal PME_Turn_Off -> L2.Idle on poll #2 (using verified SM8635 default allowPmeWrite=true).
    PcieSleepModel m;
    PowerState p;
    Options opt;
    opt.l2Sleep = 1u;
    unsigned endpointCalls = 0;
    const PcieSuspend s = pcieSuspend(m.hw(true), p, opt, [&] {
      ++endpointCalls;
      m.endpointAt = m.writes.size();
    });
    CHECK(s.l2.accessible && s.l2.linkUp && !s.l2.skippedUnverified && s.l2.sent && s.l2.reached &&
          !s.l2.clearedStale && !s.l2.clearedOnTimeout && s.l2.polls == 2u);
    CHECK(s.l2.elbiBefore == 0u && s.l2.elbiAfter == kElbiPmeTurnOffBitCandidate);
    CHECK(s.l2.pmSttsBefore == 0xc0000400u && s.l2.pmSttsAfter == 0xc0000400u);
    CHECK(s.l2.ltssmBefore == (kParfLtssmEnable | kLtssmL0) && s.l2.ltssmAfter == (kParfLtssmEnable | kLtssmL2Idle));
    CHECK((s.l2.ltssmAfter & kLtssmMask) == kLtssmL2Idle);
    const size_t pme = m.findWrite(kWinDbi, kElbiSysCtrlOffCandidate);
    const size_t perstAt = m.findWrite(kWinTlmm, kPerstIoOff);
    CHECK(pme == 0u && m.writes[pme].val == kElbiPmeTurnOffBitCandidate);
    CHECK(pme < perstAt && endpointCalls == 1u && s.down.ok() && m.badParfOrDbi == 0u);
    // 1 delay between poll #1 and #2 (1 ms) + 1 us post-L2 settle + 1 ms PERST# hold + 10 us branch settle.
    CHECK(m.us == kPmeToL2PollUs + kL2PostSettleUs + kPerstAssertDelayMs * 1000u + 10u);
  }

  {   // Detect.Wait also satisfies L2 exit condition (link dropped).
    PcieSleepModel m;
    m.l2AfterPolls = 1u;
    m.targetLtssm = kLtssmDetectWait;
    PowerState p;
    Options opt;
    const PcieSuspend s = pcieSuspend(m.hw(true), p, opt, [] {});
    CHECK(s.l2.sent && s.l2.reached && !s.l2.clearedOnTimeout && s.l2.polls == 1u &&
          (s.l2.ltssmAfter & kLtssmMask) == kLtssmDetectWait);
    CHECK(s.down.ok() && m.badParfOrDbi == 0u);
  }

  {   // Endpoint never responds: bounded at kPmeToL2Polls + 1 reads (10 ms), clears stuck bit 4, preserves other bits, non-fatal.
    PcieSleepModel m;
    m.l2AfterPolls = 0u;
    m.regs[PcieSleepModel::key(kWinDbi, kElbiSysCtrlOffCandidate)] = 0x00000005u;
    PowerState p;
    Options opt;
    const PcieSuspend s = pcieSuspend(m.hw(true), p, opt, [] {});
    CHECK(s.l2.sent && !s.l2.reached && !s.l2.clearedStale && s.l2.clearedOnTimeout && s.l2.polls == kPmeToL2Polls + 1u);
    CHECK(s.l2.elbiBefore == 0x00000005u && s.l2.elbiAfter == 0x00000005u);
    CHECK(m.stored(kWinDbi, kElbiSysCtrlOffCandidate) == 0x00000005u);
    const size_t setAt = m.findWrite(kWinDbi, kElbiSysCtrlOffCandidate);
    const size_t clrAt = m.findWrite(kWinDbi, kElbiSysCtrlOffCandidate, setAt + 1u);
    CHECK(setAt == 0u && m.writes[setAt].val == (0x00000005u | kElbiPmeTurnOffBitCandidate));
    CHECK(clrAt == 1u && m.writes[clrAt].val == 0x00000005u);
    CHECK(s.down.ok() && s.down.busReleased && m.badParfOrDbi == 0u);
    CHECK(m.us == kPmeToL2Polls * kPmeToL2PollUs + kL2PostSettleUs + kPerstAssertDelayMs * 1000u + 10u);
  }

  {   // Timeout when hardware self-clears ELBI+0x04 bit 4: no redundant clear write.
    PcieSleepModel m;
    m.l2AfterPolls = 0u;
    m.elbiSelfClears = true;
    PowerState p;
    Options opt;
    const PcieSuspend s = pcieSuspend(m.hw(true), p, opt, [] {});
    CHECK(s.l2.sent && !s.l2.reached && !s.l2.clearedOnTimeout && s.l2.elbiAfter == 0u);
    const size_t setAt = m.findWrite(kWinDbi, kElbiSysCtrlOffCandidate);
    CHECK(setAt == 0u && m.findWrite(kWinDbi, kElbiSysCtrlOffCandidate, setAt + 1u) == m.writes.size());
    CHECK(s.down.ok() && m.badParfOrDbi == 0u);
  }

  {   // Stale PME_Turn_Off bit already asserted on re-entry: clear bit 4 first (preserving other bits), wait 1 us, then re-pulse.
    PcieSleepModel m;
    m.regs[PcieSleepModel::key(kWinDbi, kElbiSysCtrlOffCandidate)] = 0x00000002u | kElbiPmeTurnOffBitCandidate;
    PowerState p;
    Options opt;
    const PcieSuspend s = pcieSuspend(m.hw(true), p, opt, [] {});
    CHECK(s.l2.sent && s.l2.reached && s.l2.clearedStale && !s.l2.clearedOnTimeout);
    CHECK(s.l2.elbiBefore == (0x00000002u | kElbiPmeTurnOffBitCandidate));
    CHECK(s.l2.elbiAfter == (0x00000002u | kElbiPmeTurnOffBitCandidate));
    CHECK(m.writes.size() >= 2u);
    CHECK(m.writes[0].win == kWinDbi && m.writes[0].off == kElbiSysCtrlOffCandidate && m.writes[0].val == 0x00000002u);
    CHECK(m.writes[1].win == kWinDbi && m.writes[1].off == kElbiSysCtrlOffCandidate &&
          m.writes[1].val == (0x00000002u | kElbiPmeTurnOffBitCandidate));
    CHECK(m.us == 1u + kPmeToL2PollUs + kL2PostSettleUs + kPerstAssertDelayMs * 1000u + 10u);
    CHECK(s.down.ok() && m.badParfOrDbi == 0u);
  }

  {   // Link not up: no ELBI write, no polling.
    PcieSleepModel m;
    m.linkUp = false;
    PowerState p;
    Options opt;
    const PcieSuspend s = pcieSuspend(m.hw(true), p, opt, [] {});
    CHECK(s.l2.accessible && !s.l2.linkUp && !s.l2.sent && s.l2.polls == 0u);
    CHECK(m.findWrite(kWinDbi, kElbiSysCtrlOffCandidate) == m.writes.size());
    CHECK(s.down.ok() && s.down.busReleased);
  }

  {   // Controller already collapsed: zero PARF/DBI accesses, pins and bus_release still run.
    PcieSleepModel m;
    m.regs[PcieSleepModel::key(kWinGcc, kGccCollapse)] = kCollapseBaseline | kCollapsePcie0 | kCollapsePcie0Phy;
    m.regs[PcieSleepModel::key(kWinGcc, kGccVote8)] = kVote8Baseline;
    m.regs[PcieSleepModel::key(kWinGcc, kGccVote0)] = kVote0Baseline;
    PowerState p;
    Options opt;
    const PcieSuspend s = pcieSuspend(m.hw(true), p, opt, [] {});
    CHECK(!s.l2.accessible && !s.l2.sent && m.badParfOrDbi == 0u);
    CHECK(s.down.busReleased && m.busReleases == 1u);
    CHECK(m.findWrite(kWinTlmm, kPerstIoOff) < m.writes.size());
  }
}

void testFailurePathsAndRePark()
{
  {   // Busy GCC lock: zero PARF/GCC/TCSR writes, but SN4 bus_release still runs.
    PcieSleepModel m;
    m.lockBusy = true;
    const PcieSleepState s = pciePowerDown(m.hw(true));
    CHECK(!s.ok() && s.voteLock != 0 && s.busReleased && m.busReleases == 1u && !m.busUnderLock);
    CHECK(m.writes.empty());
  }

  {   // Uncleared GCC vote bit: aborts before collapse, but SN4 bus_release still runs.
    PcieSleepModel m;
    m.voteStuck = true;
    const PcieSleepState s = pciePowerDown(m.hw(true));
    CHECK(!s.ok() && !s.votesCleared && s.busReleased && m.busReleases == 1u);
    CHECK(m.findWrite(kWinGcc, kGccCollapse) == m.writes.size());
  }

  {   // Stuck GDSC: clkref untouched, failure surfaced.
    PcieSleepModel m;
    m.gdscStuckOn = true;
    const PcieSleepState s = pciePowerDown(m.hw(true));
    CHECK(!s.ok() && s.votesCleared && s.clocksOff && !s.gdscCollapsed && !s.clkRefCleared);
    CHECK(m.findWrite(kWinTcsr, kTcsrClkrefOff) == m.writes.size());
  }

  {   // Park -> wake -> second park cycle behaves cleanly.
    PcieSleepModel m;
    const PcieSleepState first = pciePowerDown(m.hw(true));
    CHECK(first.ok() && first.busReleased);
    m.resetPoweredOn();
    const PcieSleepState second = pciePowerDown(m.hw(true));
    CHECK(second.ok() && second.busReleased && m.badParfOrDbi == 0u && m.vote2Writes == 0u);
  }
}

void testChipSwResetQuiesce()
{
  struct ChipModel {
    std::map<uint32_t, uint32_t> regs;
    unsigned msSlept = 0;
  } cm;
  cm.regs[kChipQ6Cookie] = 0x12345678u;
  cm.regs[kChipWlaonWarmSwEntry] = 0x99u;
  cm.regs[kChipWlaonResetCause] = 0x07u;
  cm.regs[kChipSocGlobalReset] = 0x02u;
  cm.regs[kMhiStatus] = 0x01u;

  ChipIo io{
      &cm,
      [](void *c, uint32_t a) -> uint32_t {
        auto *m = static_cast<ChipModel *>(c);
        const uint32_t v = m->regs[a];
        if (a == kChipWlaonResetCause) m->regs[a] = 0u;   // clear-on-read
        return v;
      },
      [](void *c, uint32_t a, uint32_t v) { static_cast<ChipModel *>(c)->regs[a] = v; },
  };
  ChipReset r;
  chipSwReset(io, [&](unsigned ms) { cm.msSlept += ms; }, r);
  CHECK(r.cookie == 0x12345678u && r.warm == 0x99u && r.warmAfter == 0u && r.cause == 0x07u);
  CHECK(cm.regs[kChipWlaonResetCause] == 0u);
  CHECK(r.globalBefore == 0x02u && r.globalAfter == 0x02u && !r.linkLost);
  CHECK(cm.regs[kMhiCtrl] == kMhiCtrlReset);
  CHECK(cm.msSlept == 5u * kChipSocResetMs);
}

}  // namespace

int main()
{
  testDefaultZeroContract();
  testExplicitAllowPmeWriteFalseGuard();
  testL2StateMachineAndTimeoutBounds();
  testFailurePathsAndRePark();
  testChipSwResetQuiesce();
  if (gFailures) {
    std::printf("pcie_sleep_host: %d failure(s)\n", gFailures);
    return 1;
  }
  std::printf("pcie_sleep_host: PASS\n");
  return 0;
}
