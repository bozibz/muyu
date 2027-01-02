// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for DpuColdIo.h (SM8635 ldob8 + shared DRV-2 mmcx.lvl + DISP_RSC DRV-0 runtime adapter).

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <map>
#include <vector>

#include "../DpuCold.h"
#include "../DpuColdIo.h"

namespace {

int gFailures = 0;

void expect(bool cond, const char *msg, int line)
{
  if (!cond) {
    fprintf(stderr, "FAIL line %d: %s\n", line, msg);
    ++gFailures;
  }
}
#define CHECK(c) expect((c), #c, __LINE__)

using namespace pianodpu;
using namespace pianodpu::cold;
using namespace pianodpu::coldio;

constexpr uint32_t kAddrLdob8 = 0x00040100u;   // VRM slave 4
constexpr uint32_t kAddrMmcx = 0x000300c0u;    // ARC slave 3
constexpr uint32_t kMmcxHlvlNomL1 = 5u;        // 0x140
constexpr uint32_t kMmcxHlvlTurbo = 6u;        // 0x180
constexpr uint32_t kSm8635HdrCfg = 0x80000002u;  // winZ17: num_tcs=2, ncpt=16 (SLEEP=1, WAKE=1, AMC=0)
constexpr uint32_t kAmcHdrCfg = 0x80000004u;     // mock AMC-capable: num_tcs=4, ncpt=16 (AMC=2, SLEEP=1, WAKE=1)

void put16(std::vector<uint8_t> &buf, size_t off, uint16_t v)
{
  buf[off] = uint8_t(v & 0xffu);
  buf[off + 1] = uint8_t((v >> 8) & 0xffu);
}

void put32(std::vector<uint8_t> &buf, size_t off, uint32_t v)
{
  put16(buf, off, uint16_t(v & 0xffffu));
  put16(buf, off + 2, uint16_t((v >> 16) & 0xffffu));
}

void putEntry(std::vector<uint8_t> &buf, size_t off, const char *name, uint32_t addr, uint16_t auxLen, uint16_t auxOff)
{
  for (size_t i = 0; i < 8 && name[i]; ++i) buf[off + i] = uint8_t(name[i]);
  put32(buf, off + 16, addr);
  put16(buf, off + 20, auxLen);
  put16(buf, off + 22, auxOff);
}

std::vector<uint8_t> makeCmdDb(bool withLdob8, bool withMmcx)
{
  std::vector<uint8_t> db(0x400u, 0u);
  put32(db, 4, 0x0c0330dbu);
  put16(db, 8 + 0, kCmdDbSlaveArc);
  put16(db, 8 + 2, 0u);
  put16(db, 8 + 4, 0x100u);
  put16(db, 8 + 6, withMmcx ? 1u : 0u);
  put16(db, 8 + 16 + 0, kCmdDbSlaveVrm);
  put16(db, 8 + 16 + 2, 0x40u);
  put16(db, 8 + 16 + 4, 0x180u);
  put16(db, 8 + 16 + 6, withLdob8 ? 1u : 0u);
  if (withMmcx) {
    putEntry(db, 144u + 0u, "mmcx.lvl", kAddrMmcx, 16u, 0u);
    const uint16_t levels[8] = {0x00u, 0x30u, 0x40u, 0x80u, 0xc0u, 0x140u, 0x180u, 0x00u};
    for (unsigned i = 0; i < 8u; ++i) put16(db, 144u + 0x100u + 2u * i, levels[i]);
  }
  if (withLdob8) {
    putEntry(db, 144u + 0x40u, "ldob8", kAddrLdob8, 0u, 0u);
  }
  return db;
}

struct RpmhCall {
  uint32_t state;
  std::vector<RpmhCmd> cmds;
};

struct RscWrite {
  uint32_t off;
  uint32_t val;
};

struct MockBackend {
  std::map<uint32_t, uint32_t> rsc;
  std::vector<RscWrite> rscWrites;
  std::vector<RpmhCall> rpmhCalls;
  std::vector<std::pair<uint32_t, uint32_t>> amcVotes;
  volatile uint32_t mmVotesWords[SM8750_MM_WORDS] = {};
  volatile uint32_t mmVotesOwner = 0;
  uint64_t us = 0;
  int forceRpmhFailState = -1;
  int forceRpmhRc = 6;
  bool forceRpmhFailOnce = false;
  bool forceRscTimeout = false;
  bool forceRscReadbackBad = false;
  uint32_t rscBadOff = 0;
  uint32_t rscTriggerCount = 0;
  bool failRscRestore = false;
  bool sawIrqEnabledBeforeTrigger = false;
  bool sawWaitRegWritten = false;
  bool staleCmdStatusOnly = false;   // when true, CMD_STATUS reads 0x00010100 while IRQ_STATUS stays 0

  void seedDispRsc(uint32_t hdrConfig = kSm8635HdrCfg)
  {
    rsc.clear();
    rscWrites.clear();
    amcVotes.clear();
    rscTriggerCount = 0;
    sawIrqEnabledBeforeTrigger = false;
    sawWaitRegWritten = false;
    rsc[kDispRscId] = 0x00030200u;     // winZ17 RSC v3.0.2
    rsc[kDispRscConfig] = hdrConfig;
    rsc[kDispRscIrqEnable] = 0x00000000u;
    rsc[kDispRscIrqStatus] = 0x00000000u;
    const unsigned n = dispRscNumTcs(hdrConfig);
    for (unsigned slot = 0; slot < n && slot < 4u; ++slot) {
      const uint32_t base = dispRscTcsBase(slot);
      rsc[base + kDispRscTcsWait] = 0u;
      rsc[base + kDispRscTcsCtrl] = 0u;
      rsc[base + kDispRscTcsStatus] = 1u;
      rsc[base + kDispRscTcsCmdEn] = 0u;
    }
  }

  uint32_t rscRd(uint32_t off)
  {
    if (forceRscReadbackBad && off == rscBadOff) return rsc[off] ^ 0x1u;
    const auto it = rsc.find(off);
    return it != rsc.end() ? it->second : 0u;
  }

  bool rscWr(uint32_t off, uint32_t v)
  {
    rscWrites.push_back({off, v});
    for (unsigned slot = 0; slot < kDispRscMaxTotalTcs; ++slot) {
      if (off == dispRscTcsBase(slot) + kDispRscTcsWait) sawWaitRegWritten = true;
    }
    if (off == kDispRscIrqClear) {
      rsc[kDispRscIrqStatus] &= ~v;
      return true;
    }
    rsc[off] = v;
    for (unsigned slot = 0; slot < kDispRscMaxTotalTcs; ++slot) {
      const uint32_t base = dispRscTcsBase(slot);
      if (off == base + kDispRscTcsCtrl && (v & kDispRscAmcTrigger)) {
        ++rscTriggerCount;
        if ((rsc[kDispRscIrqEnable] & (1u << slot)) != 0u) sawIrqEnabledBeforeTrigger = true;
        const uint32_t addr = rsc[base + kDispRscTcsAddr];
        const uint32_t data = rsc[base + kDispRscTcsData];
        if (forceRscTimeout || staleCmdStatusOnly || (failRscRestore && data != 0u)) {
          rsc[base + kDispRscTcsStatus] = staleCmdStatusOnly ? 1u : 0u;
          rsc[base + 0x40u] = staleCmdStatusOnly ? 0x00010100u : 0u;   // stale CMD_STATUS must NOT satisfy poll
        } else {
          amcVotes.push_back({addr, data});
          rsc[base + kDispRscTcsStatus] = 1u;
          rsc[kDispRscIrqStatus] |= (1u << slot);
        }
      }
    }
    return true;
  }

  int rpmhWriteBatch(uint32_t state, const RpmhCmd *cmds, unsigned count)
  {
    if (forceRpmhFailState >= 0 && int(state) == forceRpmhFailState) {
      if (forceRpmhFailOnce) forceRpmhFailState = -1;
      return forceRpmhRc;
    }
    RpmhCall call;
    call.state = state;
    for (unsigned i = 0; i < count; ++i) call.cmds.push_back(cmds[i]);
    rpmhCalls.push_back(call);
    return 0;
  }

  volatile uint32_t *mmWords() { return mmVotesWords; }
  volatile uint32_t *mmLock() { return &mmVotesOwner; }
  void delayUs(uint32_t d) { us += d; }
  void sleepMs(uint32_t ms) { us += uint64_t(ms) * 1000u; }
};

struct AdapterIo {
  MockBackend &b;
  Runtime &rt;
  std::map<uint64_t, uint32_t> regs;
  std::vector<uint64_t> refused;
  ColdConfig cfg{};
  uint64_t us = 0;
  bool forceDpuMismatch = false;

  uint32_t rd(uint64_t pa)
  {
    for (unsigned l = 0; l < 2u; ++l) {
      if (pa == kDsi[l] + kDsiIntrCtrl) return regs[pa] | panel::kIntDmaDone;
      if (pa == kDsiPll[l] + kPllStatusOne) return regs[pa] | 1u;
      if (pa == kDsiPhy[l] + kPhyStatus) return regs[pa] | 1u;
    }
    if (pa == kVbif + kVbifAxiHalt1) return regs[kVbif + kVbifAxiHalt0] & 1u;
    if (pa == kDispCc + cfg.gdscCfgOff) return (regs[kDispCc + kCcMdssGdsc] & kGdscCollapse) ? kGdscCfgDown : kGdscCfgUp;
    for (unsigned p = 0; p < 2u; ++p) {
      if (pa == kDispCc + cfg.pllBase[p] + kPllMode) {
        return (regs[kDispCc + cfg.pllBase[p] + kPllOpmode] & kPllRun) ? (regs[pa] | kPllLockDet) : regs[pa];
      }
    }
    for (unsigned r = 0; r < kRcgCount; ++r) {
      if (cfg.rcg[r] && pa == kDispCc + cfg.rcg[r]) return regs[pa] & ~(kRcgUpdate | kRcgRootOff);
    }
    const auto it = regs.find(pa);
    return it != regs.end() ? it->second : 0u;
  }

  bool wr(uint64_t pa, uint32_t v)
  {
    if (!cold::storeAllowed(pa, cfg)) {
      refused.push_back(pa);
      return false;
    }
    if (forceDpuMismatch && pa == kMdp + kCtlBase + kCtlIntfMaster) {
      regs[pa] = 0xbad00000u;
      return true;
    }
    regs[pa] = v;
    for (unsigned r = 0; r < kRcgCount; ++r) {
      if (cfg.rcg[r] && pa == kDispCc + cfg.rcg[r]) regs[pa] = v & ~kRcgUpdate;
    }
    return true;
  }

  void delayUs(uint32_t d) { us += d; }
  void sleepMs(uint32_t ms) { us += uint64_t(ms) * 1000u; }
  uint64_t nowUs() const { return us; }
  uintptr_t irqOff() { return 0; }
  void irqRestore(uintptr_t) {}
  bool vddio(bool on) { return vddioVote(rt, b, on); }
  bool dispRscMmcxVote(bool on) { return mmcxVote(rt, b, on); }
};

void seedDisplay(AdapterIo &io)
{
  const ColdConfig &cfg = io.cfg;
  for (unsigned g : cold::kO81Pins) {
    io.regs[cold::pinCfg(g)] = cold::kPinOe;
    io.regs[cold::pinIo(g)] = cold::kPinOut;
  }
  io.regs[kDispCc + kCcAhb] = kCbcrEnable;
  io.regs[kDispCc + kCcMdp] = kCbcrEnable;
  io.regs[kDispCc + kCcVsync] = kCbcrEnable;
  io.regs[kDispCc + kCcEsc0] = kCbcrEnable;
  io.regs[kDispCc + cfg.esc1] = kCbcrEnable;
  io.regs[kDispCc + kCcByte0] = kCbcrEnable;
  io.regs[kDispCc + kCcByte1] = kCbcrEnable;
  io.regs[kDispCc + kCcPclk0] = kCbcrEnable;
  io.regs[kDispCc + kCcPclk1] = kCbcrEnable;
  io.regs[kDispCc + kCcMdssGdsc] = 0xf822f800u;
  io.regs[kGcc + kGccDispHfAxi] = kCbcrEnable;
  io.regs[kDispCc + cfg.rcg[cold::kRcgMdp] + 4u] = 0x00000105u;
  io.regs[kDispCc + cfg.rcg[cold::kRcgAhb] + 4u] = 0x00000001u;
  io.regs[kDispCc + cfg.pllBase[0] + cold::kPllMode] = 0xe0000005u;
  io.regs[kDispCc + cfg.pllBase[0] + cold::kPllOpmode] = cold::kPllRun;
  io.regs[kDispCc + cfg.pllBase[0] + cold::kPllWords[0]] = 0x0044005du;
  io.regs[kDispCc + cfg.pllBase[0] + cold::kPllUserCtl] = 1u;
  for (unsigned l = 0; l < 2u; ++l) {
    io.regs[kDsi[l] + kDsiCtrl] = 0x1f3u;
    io.regs[kDsi[l] + slices::kDsiTrigCtrl] = panel::kTrigDmaSw;
    io.regs[kDsi[l] + kDsiClkCtrl] = cold::kDsiEnableClocks;
    io.regs[kDsi[l] + kDsiIntrCtrl] = cold::kDsiIntrMasks;
    io.regs[kDsi[l] + kDsiLaneStatus] = cold::kDsiLaneStopAll;
    io.regs[kDsiPhy[l] + cold::kPhyClkCfg0] = 0x31u;
    io.regs[kDsiPhy[l] + cold::kPhyClkCfg1] = 0x22u;
    io.regs[kDsiPhy[l] + cold::kPhyRbuf] = 1u;
    io.regs[kDsiPhy[l] + kPhyCtrl0] = 0x7fu;
    io.regs[kDsiPhy[l] + cold::kPhyCtrl3] = 0x1fu;
    io.regs[kDsiPll[l] + cold::kPllOutdivRate] = 0x02u;
    io.regs[kDsiPll[l] + cold::kPllPerfOptimize] = 0x03u;
    io.regs[kDsiPll[l] + cold::kPllStatusOne] = l == 0u ? 1u : 0u;
  }
  io.regs[kMdp + kCtlBase + kCtlIntfActive] = slices::kIntfFlushDsi;
  io.regs[kMdp + kCtlBase + kCtlIntfMaster] = slices::kDsiIntfMaster;
  io.regs[kMdp + kCtlBase + kCtlLayerBase] = 0x0100002du;
}

void testSm8635ZeroAmcRoundTrip()
{
  const auto db = makeCmdDb(true, true);
  MockBackend b;
  b.seedDispRsc(kSm8635HdrCfg);   // live winZ17: HDR_00c=0x80000002 -> num_tcs=2, ncpt=16, amcCount=0
  Runtime rt;
  CHECK(kMmLockBoundMs == Sm8750MmDefaultBoundMs);
  CHECK(init(rt, b, db.data(), uint32_t(db.size())));
  CHECK(rt.ready && rt.rscSnap.numTcs == 2u && rt.rscSnap.ncpt == 16u);
  CHECK(rt.rscSnap.amcCount == 0u && rt.rscSnap.sleepSlot == 0u && rt.rscSnap.wakeSlot == 1u);
  CHECK(b.mmVotesWords[sm8750_mm_floor_index(SM8750_MM_MMCX)] == 0u);
  CHECK(b.mmVotesWords[sm8750_mm_need_index(SM8750_MM_MMCX, SM8750_MM_DISPLAY)] == kMmcxDisplayVlvl);

  AdapterIo io{b, rt};
  seedDisplay(io);
  cold::Snapshot snap;
  const char *why = nullptr;
  CHECK(cold::capture(io, io.cfg, cold::kMdssDepth, snap, &why));

  b.rpmhCalls.clear();
  b.rscWrites.clear();
  const cold::Report off = cold::powerOffWithRollback(io, io.cfg, snap);
  CHECK(off.ok && off.rscVoteDropped && !off.rollbackAttempted && io.refused.empty());
  CHECK(!rt.vddioOn && rt.mmcxDropped && rt.drv2SleepDropped && !rt.dispRscDropped);
  // Zero writes to DISP_RSC DRV-0 when amcCount == 0 (never trigger AMC on SLEEP/WAKE slots!).
  CHECK(b.rscWrites.empty() && b.rscTriggerCount == 0u && b.amcVotes.empty());
  // Only DRV-2 calls: ldob8 disable + SLEEP mmcx=0.
  CHECK(b.rpmhCalls.size() == 2u);
  CHECK(b.rpmhCalls[0].state == kRpmhStateActive && b.rpmhCalls[0].cmds[0].addr == kAddrLdob8 + kVrmEnableOff &&
        b.rpmhCalls[0].cmds[0].data == 0u);
  CHECK(b.rpmhCalls[1].state == kRpmhStateSleep && b.rpmhCalls[1].cmds[0].addr == kAddrMmcx &&
        b.rpmhCalls[1].cmds[0].data == 0u);

  // Attempting direct AMC on 0-AMC SM8635 must fail closed.
  CHECK(!dispRscSendAmc(b, rt, kAddrMmcx, 0u));
  CHECK(strcmp(rt.lastError, "DISP_RSC has no AMC TCS") == 0);
  CHECK(b.rscWrites.empty());

  b.rpmhCalls.clear();
  const cold::Report on = cold::powerOn(io, io.cfg, snap, cold::kMdssDepth);
  CHECK(on.ok && !on.snapshotMismatch && !on.fallbackToLight && io.refused.empty());
  CHECK(rt.vddioOn && !rt.mmcxDropped && !rt.drv2SleepDropped && b.rscWrites.empty());
  CHECK(b.rpmhCalls.size() == 3u);
  CHECK(b.rpmhCalls[0].state == kRpmhStateActive && b.rpmhCalls[0].cmds[0].data == kMmcxHlvlNomL1);
  CHECK(b.rpmhCalls[1].state == kRpmhStateSleep && b.rpmhCalls[1].cmds[0].data == kMmcxHlvlNomL1);
  CHECK(b.rpmhCalls[2].state == kRpmhStateActive && b.rpmhCalls[2].cmds.size() == 3u &&
        b.rpmhCalls[2].cmds[0].data == 1900u && b.rpmhCalls[2].cmds[1].data == 7u && b.rpmhCalls[2].cmds[2].data == 1u);
}

void testAmcSequenceAndFreshIrqPoll()
{
  const auto db = makeCmdDb(true, true);
  MockBackend b;
  b.seedDispRsc(kAmcHdrCfg);   // num_tcs=4 -> AMC slots 0..1, SLEEP=2, WAKE=3
  Runtime rt;
  CHECK(init(rt, b, db.data(), uint32_t(db.size())));
  CHECK(rt.rscSnap.amcCount == 2u && rt.rscSnap.sleepSlot == 2u && rt.rscSnap.wakeSlot == 3u);

  // Normal drop/restore uses IRQ_ENABLE |= bit, no WAIT write, fresh IRQ_STATUS poll, proper cleanup order.
  b.rscWrites.clear();
  b.rpmhCalls.clear();
  CHECK(mmcxVote(rt, b, false));
  CHECK(b.sawIrqEnabledBeforeTrigger);
  CHECK(!b.sawWaitRegWritten);
  CHECK(b.amcVotes.size() == 1u && b.amcVotes[0].first == kAddrMmcx && b.amcVotes[0].second == 0u);
  CHECK(b.rsc[kDispRscIrqEnable] == 0u);   // origIrqEn restored
  // Verify exact cleanup sequence at tail: AMC_TRIGGER off -> AMC_ENABLE off -> CMD_ENABLE off -> IRQ_CLEAR -> IRQ_ENABLE restore.
  const size_t n = b.rscWrites.size();
  const uint32_t base0 = dispRscTcsBase(0);
  CHECK(n >= 5u);
  CHECK(b.rscWrites[n - 5].off == base0 + kDispRscTcsCtrl && b.rscWrites[n - 5].val == kDispRscAmcEnable);
  CHECK(b.rscWrites[n - 4].off == base0 + kDispRscTcsCtrl && b.rscWrites[n - 4].val == 0u);
  CHECK(b.rscWrites[n - 3].off == base0 + kDispRscTcsCmdEn && b.rscWrites[n - 3].val == 0u);
  CHECK(b.rscWrites[n - 2].off == kDispRscIrqClear && b.rscWrites[n - 2].val == 1u);
  CHECK(b.rscWrites[n - 1].off == kDispRscIrqEnable && b.rscWrites[n - 1].val == 0u);

  CHECK(mmcxVote(rt, b, true));
  CHECK(!rt.mmcxDropped && !rt.dispRscDropped && !rt.drv2SleepDropped);

  // Stale CMD_STATUS=0x00010100 with IRQ_STATUS=0 MUST time out (never treat stale CMD_STATUS as done).
  b.staleCmdStatusOnly = true;
  b.rpmhCalls.clear();
  CHECK(!mmcxVote(rt, b, false));
  CHECK(rt.dispRscStuck[0] && !rt.dispRscStuck[1]);
  CHECK(strcmp(rt.lastError, "DISP_RSC AMC completion timeout") == 0);
  CHECK(b.rpmhCalls.size() == 2u && b.rpmhCalls[1].state == kRpmhStateSleep &&
        b.rpmhCalls[1].cmds[0].data == kMmcxHlvlNomL1);

  // Retry succeeds on AMC slot 1 without touching stuck slot 0.
  b.staleCmdStatusOnly = false;
  CHECK(mmcxVote(rt, b, false));
  CHECK(rt.mmcxDropped && rt.dispRscDropped && rt.drv2SleepDropped);
  CHECK(b.rsc[dispRscTcsBase(0) + kDispRscTcsCtrl] != 0u);
  CHECK(mmcxVote(rt, b, true));
  CHECK(!rt.mmcxDropped && !rt.dispRscDropped);

  // Readback mismatch aborts before trigger and rolls back DRV-2.
  b.forceRscReadbackBad = true;
  b.rscBadOff = dispRscTcsBase(1) + kDispRscTcsData;
  const uint32_t prevTriggers = b.rscTriggerCount;
  b.rpmhCalls.clear();
  CHECK(!mmcxVote(rt, b, false));
  CHECK(b.rscTriggerCount == prevTriggers);
  CHECK(strcmp(rt.lastError, "DISP_RSC AMC readback mismatch") == 0);
  CHECK(b.rpmhCalls.size() == 2u && b.rpmhCalls[1].cmds[0].data == kMmcxHlvlNomL1);
}

void testActiveScanoutIndependentOfDepth()
{
  // Exercise the same client table and ARC conversion as video, including
  // a failed DISP_RSC probe and the windows before/after cold setup.
  for (unsigned mode = 0; mode < 6; ++mode) {
    const auto db = makeCmdDb(mode != 3u, true);
    MockBackend b;
    if (mode == 2u) b.seedDispRsc();
    Runtime rt;
    const bool cold = mode >= 2;
    const bool ok = init(rt, b, db.data(), uint32_t(db.size()), cold, mode == 5 ?
                         +[]() -> bool { return false; } : nullptr);
    CHECK(ok == (mode <= 2u));
    CHECK(rt.mmcxRegistered && rt.ready == (mode == 2u));
    CHECK(b.rscWrites.empty() && (mode == 2 || mode == 4 || b.rsc.empty()));
    CHECK(b.rpmhCalls.size() == 1 && b.rpmhCalls[0].state == kRpmhStateActive);
    CHECK(b.mmVotesWords[sm8750_mm_floor_index(SM8750_MM_MMCX)] == 0);
    using Ctx = MmVoteCtx<MockBackend>;
    Ctx ctx{&b, &rt};
    const Sm8750MmVotesOps ops = {&ctx, Ctx::address, Ctx::arcLevel, Ctx::send, Ctx::sleepMs, nullptr};
    Sm8750MmVotes video = rt.mmVotes;
    video.ops = &ops;
    video.tag = Sm8750MmTagVideo;
    video.client = SM8750_MM_VIDEO;
    for (unsigned need : {0x140u, 0u, 0x180u, 0u}) {
      const uint32_t votes[SM8750_MM_RESOURCES] = {0u, need, 0u};
      CHECK(!sm8750_mm_votes_update(&video, 1u << SM8750_MM_MMCX, votes));
      CHECK(video.level[SM8750_MM_MMCX] == (need == 0x180u ? 6u : kMmcxHlvlNomL1));
      CHECK(!*b.mmLock());
    }
    for (const auto &call : b.rpmhCalls)
      CHECK(call.cmds.size() == 1 && call.cmds[0].data >= kMmcxHlvlNomL1);
    CHECK(sm8750_mm_need(&video, SM8750_MM_MMCX, SM8750_MM_DISPLAY) == kMmcxDisplayVlvl);
    CHECK(!sm8750_mm_need(&video, SM8750_MM_MMCX, SM8750_MM_VIDEO));
  }

  // A failure must leave the inherited need intact, with no fake sent vote.
  const auto db = makeCmdDb(true, true);
  MockBackend b;
  auto &boot = b.mmVotesWords[sm8750_mm_need_index(SM8750_MM_MMCX, SM8750_MM_DISPLAY)];
  boot = MUYU_O81_MMCX_VLVL;
  b.forceRpmhFailState = int(kRpmhStateActive);
  Runtime rt;
  CHECK(!init(rt, b, db.data(), uint32_t(db.size())));
  CHECK(!rt.ready && !rt.mmcxRegistered && boot == kMmcxDisplayVlvl);
  CHECK(b.mmVotesWords[SM8750_MM_SENT_VALID] == 0 && !*b.mmLock());
}

void testMissingAndInvalidFailClosed()
{
  const auto noLdob8 = makeCmdDb(false, true);
  {
    MockBackend b;
    b.seedDispRsc();
    Runtime rt;
    CHECK(!init(rt, b, noLdob8.data(), uint32_t(noLdob8.size())));
    CHECK(strcmp(rt.lastError, "cmd-db missing ldob8") == 0);
  }
  const auto noMmcx = makeCmdDb(true, false);
  {
    MockBackend b;
    b.seedDispRsc();
    Runtime rt;
    CHECK(!init(rt, b, noMmcx.data(), uint32_t(noMmcx.size())));
    CHECK(strcmp(rt.lastError, "cmd-db missing mmcx.lvl") == 0);
  }
  const auto db = makeCmdDb(true, true);
  // Invalid HDR_00c (num_tcs=1 / ncpt=0) fails closed.
  {
    MockBackend b;
    b.seedDispRsc(0x80000001u);
    Runtime rt;
    CHECK(!init(rt, b, db.data(), uint32_t(db.size())));
    CHECK(strcmp(rt.lastError, "DISP_RSC DRV-0 invalid num_tcs/ncpt") == 0);
  }
  {
    MockBackend b;
    b.seedDispRsc(0x00000002u);
    Runtime rt;
    CHECK(!init(rt, b, db.data(), uint32_t(db.size())));
    CHECK(strcmp(rt.lastError, "DISP_RSC DRV-0 invalid num_tcs/ncpt") == 0);
  }
  // Pinned mmcx.lvl vote in SM8635 SLEEP TCS (slot 0) at cmd index 5 fails closed.
  {
    MockBackend b;
    b.seedDispRsc(kSm8635HdrCfg);
    const uint32_t slot0 = dispRscTcsBase(0);
    b.rsc[slot0 + kDispRscTcsCmdEn] = (1u << 5);
    const uint32_t cmd5 = slot0 + 5u * kDispRscTcsCmdStride;
    b.rsc[cmd5 + kDispRscTcsAddr] = kAddrMmcx;
    b.rsc[cmd5 + kDispRscTcsData] = kMmcxHlvlNomL1;
    Runtime rt;
    CHECK(!init(rt, b, db.data(), uint32_t(db.size())));
    CHECK(strcmp(rt.lastError, "DISP_RSC SLEEP/WAKE TCS holds mmcx vote") == 0);
  }
}

void testWakeNeverDowngradesConcurrentVote()
{
  const auto db = makeCmdDb(true, true);
  MockBackend b;
  b.seedDispRsc(kSm8635HdrCfg);
  Runtime rt;
  CHECK(init(rt, b, db.data(), uint32_t(db.size())));
  CHECK(rt.savedMmcxHlvl == kMmcxHlvlNomL1);
  CHECK(mmcxVote(rt, b, false));
  CHECK(rt.mmcxDropped);

  // Simulate PianoVideo raising its MMCX need to 0x180 (hlvl 6) while display is cold-asleep.
  b.mmVotesWords[sm8750_mm_need_index(SM8750_MM_MMCX, SM8750_MM_VIDEO)] = 0x180u;
  b.rpmhCalls.clear();
  CHECK(mmcxVote(rt, b, true));
  CHECK(b.rpmhCalls.size() == 2u);
  CHECK(b.rpmhCalls[0].state == kRpmhStateActive && b.rpmhCalls[0].cmds[0].data == kMmcxHlvlTurbo);
  CHECK(b.rpmhCalls[1].state == kRpmhStateSleep && b.rpmhCalls[1].cmds[0].data == kMmcxHlvlTurbo);
}

void testGatedDrv()
{
  const auto db = makeCmdDb(true, true);
  MockBackend b;
  b.seedDispRsc(kSm8635HdrCfg);
  Runtime rt;
  CHECK(init(rt, b, db.data(), uint32_t(db.size())));
  DispRscSnapshot saved;
  CHECK(snapshotDispRsc(b, rt, &saved, nullptr));
  b.rsc.clear();
  CHECK(!mmcxVote(rt, b, false));
  saved.tcs[1].cmdEn = 1;
  CHECK(!mmcxVote(rt, b, false, &saved));
  saved.tcs[1].cmdEn = 0;
  CHECK(mmcxVote(rt, b, false, &saved));
  CHECK(mmcxVote(rt, b, true));
  CHECK(b.rscWrites.empty() && !rt.mmcxDropped);
}

void testPreSleepContentionAndRollback()
{
  const auto db = makeCmdDb(true, true);
  MockBackend b;
  b.seedDispRsc(kSm8635HdrCfg);
  Runtime rt;
  CHECK(init(rt, b, db.data(), uint32_t(db.size())));

  // Pre-sleep check passes when no other client holds MMCX.
  bool busy = false;
  CHECK(mmcxContentionReason(rt, &busy) == nullptr && !busy);

  // Another client holds MMCX -> non-blocking pre-check catches it BEFORE blanking.
  b.mmVotesWords[sm8750_mm_need_index(SM8750_MM_MMCX, SM8750_MM_VIDEO)] = 0x080u;
  b.rpmhCalls.clear();
  const char *why = mmcxContentionReason(rt, &busy);
  CHECK(why != nullptr && busy && strcmp(why, "mmcx held by another client") == 0);
  CHECK(b.rpmhCalls.empty());

  // Lock held by another tag -> non-blocking pre-check returns busy immediately.
  b.mmVotesWords[sm8750_mm_need_index(SM8750_MM_MMCX, SM8750_MM_VIDEO)] = 0u;
  b.mmVotesOwner = Sm8750MmTagVideo;
  why = mmcxContentionReason(rt, &busy);
  CHECK(why != nullptr && busy && strcmp(why, "shared MM vote lock busy") == 0);
  b.mmVotesOwner = 0u;

  // Race: client enters right after pre-check -> powerOffWithRollback preserves lastMmcxBusy!
  b.mmVotesWords[sm8750_mm_need_index(SM8750_MM_MMCX, SM8750_MM_VIDEO)] = 0x080u;
  AdapterIo io{b, rt};
  seedDisplay(io);
  cold::Snapshot snap;
  const char *capWhy = nullptr;
  CHECK(cold::capture(io, io.cfg, cold::kMdssDepth, snap, &capWhy));
  const cold::Report off = cold::powerOffWithRollback(io, io.cfg, snap);
  CHECK(!off.ok && off.rollbackAttempted && off.rollbackOk && rt.lastMmcxBusy);
  CHECK(!rt.mmcxDropped && rt.vddioOn);
  CHECK(strcmp(rt.lastError, "mmcx held by another client") == 0);
}

void testWakeFailureDiagnostics()
{
  const auto db = makeCmdDb(true, true);
  // AMC restore timeout leaves mmcxDropped=true and dispRscDropped=true.
  {
    MockBackend b;
    b.seedDispRsc(kAmcHdrCfg);
    Runtime rt;
    CHECK(init(rt, b, db.data(), uint32_t(db.size())));
    AdapterIo io{b, rt};
    seedDisplay(io);
    cold::Snapshot snap;
    const char *why = nullptr;
    CHECK(cold::capture(io, io.cfg, cold::kMdssDepth, snap, &why));
    CHECK(cold::powerOffWithRollback(io, io.cfg, snap).ok);
    b.failRscRestore = true;
    const cold::Report on = cold::powerOn(io, io.cfg, snap, cold::kMdssDepth);
    CHECK(!on.ok && on.fallbackToLight && rt.mmcxDropped && rt.dispRscDropped);
    CHECK(strcmp(rt.lastError, "DISP_RSC AMC completion timeout") == 0);
  }
  // Post-wake DPU snapshot mismatch surfaces honest failure & fallbackToLight.
  {
    MockBackend b;
    b.seedDispRsc(kSm8635HdrCfg);
    Runtime rt;
    CHECK(init(rt, b, db.data(), uint32_t(db.size())));
    AdapterIo io{b, rt};
    seedDisplay(io);
    cold::Snapshot snap;
    const char *why = nullptr;
    CHECK(cold::capture(io, io.cfg, cold::kMdssDepth, snap, &why));
    CHECK(cold::powerOffWithRollback(io, io.cfg, snap).ok);
    io.forceDpuMismatch = true;
    const cold::Report on = cold::powerOn(io, io.cfg, snap, cold::kMdssDepth);
    CHECK(!on.ok && on.snapshotMismatch && on.fallbackToLight && on.dpuDiffer == 1u);
    CHECK(!rt.mmcxDropped && rt.vddioOn);
  }
  // Lock-busy wake retry: first attempt hits Sm8750MmBusy (lastMmcxBusy=true, step="DISP_RSC/MMCX vote on");
  // clearing lastMmcxBusy/lastError before the retry ensures a clean wake (or non-busy error) is never
  // misclassified from stale lastMmcxBusy.
  {
    MockBackend b;
    b.seedDispRsc(kSm8635HdrCfg);
    Runtime rt;
    CHECK(init(rt, b, db.data(), uint32_t(db.size())));
    AdapterIo io{b, rt};
    seedDisplay(io);
    cold::Snapshot snap;
    const char *why = nullptr;
    CHECK(cold::capture(io, io.cfg, cold::kMdssDepth, snap, &why));
    CHECK(cold::powerOffWithRollback(io, io.cfg, snap).ok);
    b.mmVotesOwner = 99u;   // simulate another client holding shared MM vote lock
    rt.lastMmcxBusy = false;
    rt.lastError = "";
    const cold::Report busyWake = cold::powerOn(io, io.cfg, snap, cold::kMdssDepth);
    CHECK(!busyWake.ok && strcmp(busyWake.step, "DISP_RSC/MMCX vote on") == 0);
    CHECK(rt.lastMmcxBusy && !rt.vddioOn && rt.mmcxDropped);
    // Lock released: clear stale flag before retry (matches DpuSlices.cpp::panelWake()).
    b.mmVotesOwner = 0u;
    rt.lastMmcxBusy = false;
    rt.lastError = "";
    const cold::Report retryWake = cold::powerOn(io, io.cfg, snap, cold::kMdssDepth);
    CHECK(retryWake.ok && !rt.lastMmcxBusy && rt.vddioOn && !rt.mmcxDropped);
  }
}

}  // namespace

int main()
{
  testSm8635ZeroAmcRoundTrip();
  testActiveScanoutIndependentOfDepth();
  testAmcSequenceAndFreshIrqPoll();
  testMissingAndInvalidFailClosed();
  testWakeNeverDowngradesConcurrentVote();
  testGatedDrv();
  testPreSleepContentionAndRollback();
  testWakeFailureDiagnostics();
  if (gFailures) {
    fprintf(stderr, "FAILED: %d check(s)\n", gFailures);
    return 1;
  }
  printf("DpuColdIo SM8635 host unit tests: ALL PASSED\n");
  return 0;
}
