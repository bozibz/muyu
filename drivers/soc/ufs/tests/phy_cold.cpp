// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for clean-room SM8635 QMP v4 UFS PHY cold path (UfsPhyCold.h)
// and integration with UfsReset.h resumeLink / resetAndRestoreWithPhy.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "UfsPhyCold.h"
#include "UfsReset.h"

namespace {

using namespace ufs_phy_cold;

enum class AccessKind : uint8_t { PhyRead, PhyWrite, HcRead, HcWrite, Delay };

struct AccessEvent {
  AccessKind kind;
  uint32_t off;
  uint32_t val;
};

struct MockPhyHw {
  uint32_t phy[kPhyWindowBytes / 4U] = {};
  uint32_t hc[0x100U / 4U] = {};
  uint32_t readyOff = 0x10fcU;
  uint32_t readyMask = 1U;
  uint32_t readyExpect = 1U;
  uint32_t pollsUntilReady = 0;   // 0 = immediately ready on first read
  bool stuckNotReady = false;
  uint32_t stuckReadyVal = 0xdead0000U;
  uint32_t pollsSeen = 0;
  uint32_t totalDelayUs = 0;
  bool phyWriteEnabled = true;
  std::vector<AccessEvent> log;
  std::vector<AccessEvent> writes;

  uint32_t readPhy (uint32_t off)
  {
    assert ((off & 3U) == 0U && off < kPhyWindowBytes);
    uint32_t v = phy[off >> 2];
    if (off == readyOff) {
      if (stuckNotReady) {
        v = stuckReadyVal;
      } else if (pollsUntilReady > 0 && pollsSeen < pollsUntilReady) {
        v = phy[off >> 2] & ~readyMask;
      }
      ++pollsSeen;
    }
    log.push_back ({ AccessKind::PhyRead, off, v });
    return v;
  }

  void writePhy (uint32_t off, uint32_t v)
  {
    assert (phyWriteEnabled);
    assert ((off & 3U) == 0U && off < kPhyWindowBytes);
    phy[off >> 2] = v;
    log.push_back ({ AccessKind::PhyWrite, off, v });
    writes.push_back ({ AccessKind::PhyWrite, off, v });
  }

  uint32_t readHc (uint32_t off)
  {
    assert ((off & 3U) == 0U && off < sizeof (hc));
    const uint32_t v = hc[off >> 2];
    log.push_back ({ AccessKind::HcRead, off, v });
    return v;
  }

  void writeHc (uint32_t off, uint32_t v)
  {
    assert ((off & 3U) == 0U && off < sizeof (hc));
    hc[off >> 2] = v;
    log.push_back ({ AccessKind::HcWrite, off, v });
    writes.push_back ({ AccessKind::HcWrite, off, v });
  }

  void delay (uint32_t us)
  {
    totalDelayUs += us;
    log.push_back ({ AccessKind::Delay, 0U, us });
  }

  Io makeIo (bool hasPhy = true, bool hasHc = true)
  {
    Io io;
    io.ctx = this;
    io.hasPhy = hasPhy;
    io.hasHc = hasHc;
    io.phyRead = [] (void *c, uint32_t off) { return static_cast<MockPhyHw *> (c)->readPhy (off); };
    io.phyWrite = [] (void *c, uint32_t off, uint32_t v) { static_cast<MockPhyHw *> (c)->writePhy (off, v); };
    io.hcRead = [] (void *c, uint32_t off) { return static_cast<MockPhyHw *> (c)->readHc (off); };
    io.hcWrite = [] (void *c, uint32_t off, uint32_t v) { static_cast<MockPhyHw *> (c)->writeHc (off, v); };
    io.delayUs = [] (void *c, uint32_t us) { static_cast<MockPhyHw *> (c)->delay (us); };
    return io;
  }
};

// Synthetic host-test-only layout (NOT hardware SM8635 offsets!).
// Exercises all 6 blocks, automatic PCS handshake exclusion, and explicit RO/trigger exclusions.
constexpr uint32_t kTestExcluded[] = { 0x0018U, 0x0208U, 0x0604U, 0x10f8U };
constexpr uint32_t kTestWhitelist[] = {
  0x0000U, 0x0004U, 0x0018U,  // 0x0018 is excluded too -> must be skipped
  0x0200U, 0x0204U,
  0x0400U, 0x0408U,
  0x0600U,
  0x0800U,
  0x1008U, 0x1000U,           // 0x1000 is pcsSwResetOff -> must be skipped
};

PhyLayout makeTestLayout (bool withHcReset = false)
{
  PhyLayout l;
  l.allowUnverified = true;
  l.layoutVerified = false;
  l.windowSize = kPhyWindowBytes;
  l.lanes = 2U;
  l.pcsSwResetOff = 0x1000U;
  l.pcsPowerDownOff = 0x1004U;
  l.pcsStartOff = 0x1020U;
  l.pcsReadyStatusOff = 0x10fcU;
  l.swResetAssertVal = 1U;
  l.swResetDeassertVal = 0U;
  l.powerDownUpVal = 1U;
  l.startVal = 3U;
  l.readyMask = 0x1U;
  l.readyExpect = 0x1U;
  l.readyTimeoutUs = 100U;
  l.readyPollStepUs = 20U;
  l.postResetDelayUs = 10U;
  l.postPowerUpDelayUs = 15U;
  l.useHcPhySoftReset = withHcReset;
  l.hcCfg1Off = UFS_HC_REG_CFG1;
  l.hcPhySoftResetMask = UFS_HC_CFG1_PHY_SOFT_RESET;
  l.blocks[0] = { BlockId::SerDes, "serdes", 0x0000U, 0x0020U };
  l.blocks[1] = { BlockId::Tx0,    "tx0",    0x0200U, 0x0010U };
  l.blocks[2] = { BlockId::Rx0,    "rx0",    0x0400U, 0x0010U };
  l.blocks[3] = { BlockId::Tx1,    "tx1",    0x0600U, 0x0010U };
  l.blocks[4] = { BlockId::Rx1,    "rx1",    0x0800U, 0x0010U };
  l.blocks[5] = { BlockId::Pcs,    "pcs",    0x1000U, 0x0100U };
  l.excludeOffs = kTestExcluded;
  l.excludeCount = sizeof (kTestExcluded) / sizeof (kTestExcluded[0]);
  l.minNonZero = 6U;
  return l;
}

void seedTestPhy (MockPhyHw &hw)
{
  // SerDes
  hw.phy[0x0000U >> 2] = 0x11110001U;
  hw.phy[0x0004U >> 2] = 0x11110002U;
  hw.phy[0x0018U >> 2] = 0xdead0018U;  // excluded RO/status
  // TX0
  hw.phy[0x0200U >> 2] = 0x22220001U;
  hw.phy[0x0204U >> 2] = 0x22220002U;
  hw.phy[0x0208U >> 2] = 0xdead0208U;  // excluded self-clearing
  // RX0
  hw.phy[0x0400U >> 2] = 0x33330001U;
  hw.phy[0x0408U >> 2] = 0x33330003U;
  // TX1
  hw.phy[0x0600U >> 2] = 0x44440001U;
  hw.phy[0x0604U >> 2] = 0xdead0604U;  // excluded trigger
  // RX1
  hw.phy[0x0800U >> 2] = 0x55550001U;
  // PCS
  hw.phy[0x1000U >> 2] = 0x00000000U;  // SW_RESET (live)
  hw.phy[0x1004U >> 2] = 0x00000001U;  // POWER_DOWN_CONTROL (live)
  hw.phy[0x1008U >> 2] = 0x66660001U;  // calibration
  hw.phy[0x1020U >> 2] = 0x00000003U;  // START_CONTROL (live)
  hw.phy[0x10f8U >> 2] = 0xdead10f8U;  // excluded status
  hw.phy[0x10fcU >> 2] = 0x00000001U;  // PCS_READY_STATUS (live)
  hw.hc[UFS_HC_REG_CFG1 >> 2] = 0x00a50001U;
}

void testUnverifiedLayoutFailsClosedAndProbeIsReadOnly ()
{
  PhyLayout unverified {};
  unverified.allowUnverified = false;
  unverified.layoutVerified = false;

  const char *why = "";
  assert (!validateLayout (unverified, &why));
  assert (why && why[0]);

  MockPhyHw hw;
  seedTestPhy (hw);
  hw.phyWriteEnabled = false;
  const Io io = hw.makeIo ();

  ProbeReport rep;
  assert (probeReadOnly (io, unverified, rep));
  assert (rep.totalWords == kPhyWindowBytes / 4U);
  assert (rep.nonZeroWords > 0U);
  assert (rep.firstNonZeroOff == 0x0000U);
  assert (rep.lastNonZeroOff == 0x10fcU);
  assert (rep.hasHcCfg1 && rep.hcCfg1 == 0x00a50001U);
  assert (!rep.hasPcs);
  assert (rep.buckets[0].nonZero == 3U && rep.buckets[0].firstNonZero == 0x0000U && rep.buckets[0].lastNonZero == 0x0018U);
  assert (rep.buckets[0x10].nonZero == 5U && rep.buckets[0x10].firstNonZero == 0x1004U && rep.buckets[0x10].lastNonZero == 0x10fcU);
  assert (hw.writes.empty ());

  Snapshot snap;
  assert (!capture (io, unverified, snap, &why));
  assert (!snap.valid && hw.writes.empty ());

  Diag diag;
  assert (!reinit (io, unverified, snap, true, diag, &why));
  assert (!diag.ok && hw.writes.empty ());

  assert (!canCollapseGdsc (true, true, true, unverified, snap, &why));
}

void testCliffsLayoutVerifiedCaptureAndReplay ()
{
  assert (layoutReadyForLive ());
  const PhyLayout cliffs = cliffsLayout ();
  const char *why = "";
  assert (validateLayout (cliffs, &why));
  assert (cliffs.layoutVerified && !cliffs.allowUnverified);
  assert (cliffs.useHcPhySoftReset && cliffs.skipZeroOnCapture);
  assert (cliffs.pcsStartOff == 0x0400U);
  assert (cliffs.pcsPowerDownOff == 0x0404U);
  assert (cliffs.pcsSwResetOff == 0x0408U);
  assert (cliffs.pcsReadyStatusOff == 0x05a8U);
  assert (cliffs.readyMask == 1U && cliffs.readyExpect == 1U);

  MockPhyHw hw;
  hw.readyOff = cliffs.pcsReadyStatusOff;
  hw.hc[UFS_HC_REG_CFG1 >> 2] = 0x00a50001U;

  // Populate representative static non-zero words matching live SM8635 geometry.
  struct Seed { uint32_t off; uint32_t val; BlockId blk; };
  const Seed staticSeeds[] = {
    { 0x000cU, 0x1000000cU, BlockId::SerDes },
    { 0x01c8U, 0x100001c8U, BlockId::SerDes },
    { 0x1008U, 0x20001008U, BlockId::Tx0 },
    { 0x13d4U, 0x200013d4U, BlockId::Tx0 },
    { 0x1408U, 0x30001408U, BlockId::Rx0 },
    { 0x1524U, 0x30001524U, BlockId::Rx0 },
    { 0x1808U, 0x40001808U, BlockId::Tx1 },
    { 0x1bd4U, 0x40001bd4U, BlockId::Tx1 },
    { 0x1c08U, 0x50001c08U, BlockId::Rx1 },
    { 0x1d24U, 0x50001d24U, BlockId::Rx1 },
    { 0x0410U, 0x60000410U, BlockId::Pcs },
    { 0x0600U, 0x60000600U, BlockId::Pcs },
    { 0x07fcU, 0x600007fcU, BlockId::Pcs },
    { 0x0800U, 0x60000800U, BlockId::Pcs },
    { 0x09f0U, 0x600009f0U, BlockId::Pcs },
  };
  for (const auto &s : staticSeeds) hw.phy[s.off >> 2] = s.val;

  // Handshake regs (auto-excluded).
  hw.phy[0x0400U >> 2] = 0x00000001U;
  hw.phy[0x0404U >> 2] = 0x00000001U;
  hw.phy[0x0408U >> 2] = 0x00000000U;
  hw.phy[0x05a8U >> 2] = 0x00000043U;

  // Explicitly excluded PCS status/debug regs.
  const uint32_t excludedPcs[] = {
    0x0580U,
    0x05ccU, 0x05d8U,
    0x05e0U, 0x05e4U, 0x05e8U, 0x05ecU,
    0x05f0U, 0x05f4U, 0x05f8U, 0x05fcU,
  };
  for (uint32_t off : excludedPcs) hw.phy[off >> 2] = 0xbeef0000U | off;

  // Volatile regs outside static ranges (must NOT be captured/replayed).
  hw.phy[0x01e4U >> 2] = 0x0000007eU;
  for (uint32_t off = 0x1534U; off < 0x1600U; off += 4U) hw.phy[off >> 2] = 0xaaaa0000U | off;
  for (uint32_t off = 0x1d34U; off < 0x1e00U; off += 4U) hw.phy[off >> 2] = 0xbbbb0000U | off;

  // Zero holes (0x0200..0x03fc, 0x0a00..0x0ffc, 0x1600..0x17fc, 0x1e00..0x1ffc) remain 0.
  const Io io = hw.makeIo (true, true);

  Snapshot snap;
  assert (capture (io, cliffs, snap, &why));
  assert (snap.valid);
  assert (snap.pcsReadyBoot == 0x00000043U);
  assert (snap.swResetBoot == 0x00000000U);
  assert (snap.powerDownBoot == 0x00000001U);
  assert (snap.startBoot == 0x00000001U);
  assert (snap.hcCfg1Boot == 0x00a50001U);
  // 4 handshake + 11 explicit PCS excludes = 15 skipped.
  assert (snap.skippedExcluded == 15U);
  const uint32_t expectedCount = sizeof (staticSeeds) / sizeof (staticSeeds[0]);
  assert (snap.count == expectedCount);
  assert (snap.nonZeroCount == expectedCount);

  for (uint32_t i = 0; i < snap.count; ++i) {
    const RegEntry &e = snap.entries[i];
    assert (e.off == staticSeeds[i].off);
    assert (e.block == static_cast<uint8_t> (staticSeeds[i].blk));
    assert (e.val == staticSeeds[i].val && e.val != 0U);
    assert (e.off != 0x01e4U);
    assert (!(e.off >= 0x1530U && e.off < 0x1600U));
    assert (!(e.off >= 0x1d30U && e.off < 0x1e00U));
    assert (!isExcludedOffset (cliffs, e.off));
  }

  // canCollapseGdsc fails closed on any missing prerequisite.
  Snapshot emptySnap;
  assert (!canCollapseGdsc (true, true, false, cliffs, snap, &why));
  assert (!canCollapseGdsc (true, false, true, cliffs, snap, &why));
  assert (!canCollapseGdsc (true, true, true, cliffs, emptySnap, &why));
  assert (!canCollapseGdsc (false, true, true, cliffs, snap, &why));
  assert (canCollapseGdsc (true, true, true, cliffs, snap, &why));

  // Simulate cold collapse + replay.
  std::memset (hw.phy, 0, sizeof (hw.phy));
  hw.phy[0x05a8U >> 2] = 0x00000043U;
  hw.hc[UFS_HC_REG_CFG1 >> 2] = 0x00a50001U;
  hw.log.clear ();
  hw.writes.clear ();

  Diag diag;
  assert (reinit (io, cliffs, snap, true, diag, &why));
  assert (diag.ok && std::string (diag.step) == "ready");
  assert (diag.replayed == expectedCount);
  assert (diag.writes == expectedCount + 6U);
  assert (hw.writes.size () == expectedCount + 6U);
  assert (hw.writes[0].kind == AccessKind::HcWrite && hw.writes[0].off == UFS_HC_REG_CFG1 &&
          hw.writes[0].val == (0x00a50001U | UFS_HC_CFG1_PHY_SOFT_RESET));
  assert (hw.writes[1].kind == AccessKind::HcWrite && hw.writes[1].off == UFS_HC_REG_CFG1 &&
          hw.writes[1].val == 0x00a50001U);
  assert (hw.writes[2].kind == AccessKind::PhyWrite && hw.writes[2].off == 0x0408U && hw.writes[2].val == 1U);
  assert (hw.writes[3].kind == AccessKind::PhyWrite && hw.writes[3].off == 0x0404U && hw.writes[3].val == 1U);
  for (uint32_t i = 0; i < expectedCount; ++i) {
    assert (hw.writes[4U + i].kind == AccessKind::PhyWrite);
    assert (hw.writes[4U + i].off == staticSeeds[i].off && hw.writes[4U + i].val == staticSeeds[i].val);
  }
  assert (hw.writes[4U + expectedCount].kind == AccessKind::PhyWrite &&
          hw.writes[4U + expectedCount].off == 0x0408U && hw.writes[4U + expectedCount].val == 0U);
  assert (hw.writes[5U + expectedCount].kind == AccessKind::PhyWrite &&
          hw.writes[5U + expectedCount].off == 0x0400U && hw.writes[5U + expectedCount].val == 1U);

  // Volatile regs and excluded regs were never written during replay.
  assert (hw.phy[0x01e4U >> 2] == 0U);
  assert (hw.phy[0x0580U >> 2] == 0U);
  assert (hw.phy[0x05ccU >> 2] == 0U);
  assert (hw.phy[0x1534U >> 2] == 0U);
  assert (hw.phy[0x1d34U >> 2] == 0U);

  // Confirm probeReadOnly reports live PCS fields with cliffsLayout().
  ProbeReport rep;
  assert (probeReadOnly (io, cliffs, rep));
  assert (rep.hasPcs && rep.readyStatus == 0x00000043U);
}

void testCaptureOrderingAndExclusions ()
{
  MockPhyHw hw;
  seedTestPhy (hw);
  const Io io = hw.makeIo ();
  const PhyLayout l = makeTestLayout ();

  Snapshot snap;
  const char *why = "";
  assert (capture (io, l, snap, &why));
  assert (snap.valid);
  assert (snap.pcsReadyBoot == 1U);
  assert (snap.swResetBoot == 0U);
  assert (snap.powerDownBoot == 1U);
  assert (snap.startBoot == 3U);
  assert (snap.hcCfg1Boot == 0x00a50001U);
  // 4 explicit excluded + 4 PCS handshake = 8 skipped
  assert (snap.skippedExcluded == 8U);
  // 2 SerDes + 2 TX0 + 2 RX0 + 1 TX1 + 1 RX1 + 1 PCS = 9 non-zero calibration regs
  assert (snap.nonZeroCount == 9U);

  // Verify deterministic block ordering and that ZERO excluded/handshake offsets entered the snapshot.
  int lastBlock = -1;
  for (uint32_t i = 0; i < snap.count; ++i) {
    const RegEntry &e = snap.entries[i];
    assert (static_cast<int> (e.block) >= lastBlock);
    lastBlock = static_cast<int> (e.block);
    assert (!isExcludedOffset (l, e.off));
  }

  // Not-ready boot PHY must refuse capture.
  hw.phy[0x10fcU >> 2] = 0U;
  Snapshot badReady;
  assert (!capture (io, l, badReady, &why));
  assert (!badReady.valid);

  // Insufficient non-zero regs must refuse capture.
  hw.phy[0x10fcU >> 2] = 1U;
  PhyLayout highMin = l;
  highMin.minNonZero = 50U;
  Snapshot incomplete;
  assert (!capture (io, highMin, incomplete, &why));
  assert (!incomplete.valid);

  // Whitelist mode captures ONLY whitelisted non-excluded offsets.
  PhyLayout wl = l;
  wl.whitelistOffs = kTestWhitelist;
  wl.whitelistCount = sizeof (kTestWhitelist) / sizeof (kTestWhitelist[0]);
  wl.minNonZero = 5U;
  Snapshot wlSnap;
  assert (capture (io, wl, wlSnap, &why));
  assert (wlSnap.valid && wlSnap.count == 9U && wlSnap.skippedExcluded == 2U);
  for (uint32_t i = 0; i < wlSnap.count; ++i) {
    assert (!isExcludedOffset (wl, wlSnap.entries[i].off));
    assert (isWhitelistedOffset (wl, wlSnap.entries[i].off));
  }
}

void testInvalidAndCorruptedSnapshotsFailClosed ()
{
  MockPhyHw hw;
  seedTestPhy (hw);
  const Io io = hw.makeIo ();
  const PhyLayout l = makeTestLayout ();
  const char *why = "";
  Diag diag;

  // Missing snapshot.
  Snapshot empty;
  assert (!reinit (io, l, empty, true, diag, &why));
  assert (!diag.ok && hw.writes.empty ());
  assert (!canCollapseGdsc (true, true, true, l, empty, &why));

  // Valid snapshot.
  Snapshot snap;
  assert (capture (io, l, snap, &why));
  assert (canCollapseGdsc (true, true, true, l, snap, &why));
  assert (!canCollapseGdsc (false, true, true, l, snap, &why));
  assert (!canCollapseGdsc (true, false, true, l, snap, &why));
  assert (!canCollapseGdsc (true, true, false, l, snap, &why));

  // Disabled boot flag (native-ufs-phy-cold=0).
  assert (!reinit (io, l, snap, false, diag, &why));
  assert (!diag.ok && std::string (diag.step) == "gate" && hw.writes.empty ());

  // Checksum corruption.
  Snapshot badCsum = snap;
  badCsum.entries[0].val ^= 0x10U;
  assert (!reinit (io, l, badCsum, true, diag, &why));
  assert (!diag.ok && std::string (diag.step) == "snapshot" && hw.writes.empty ());

  // Layout mismatch.
  PhyLayout other = l;
  other.readyMask = 0x3U;
  assert (!reinit (io, other, snap, true, diag, &why));
  assert (!diag.ok && std::string (diag.step) == "snapshot" && hw.writes.empty ());

  // Tampered excluded/handshake offset EVEN with recomputed checksum.
  Snapshot badOff = snap;
  badOff.entries[0].off = static_cast<uint16_t> (l.pcsSwResetOff);
  badOff.checksum = computeSnapshotChecksum (badOff);
  assert (!reinit (io, l, badOff, true, diag, &why));
  assert (!diag.ok && std::string (diag.step) == "replay validation" && hw.writes.empty ());

  // Tampered replay order (Tx1 before Rx0) EVEN with recomputed checksum.
  Snapshot badOrder = snap;
  badOrder.entries[0].block = static_cast<uint8_t> (BlockId::Tx1);
  badOrder.entries[1].block = static_cast<uint8_t> (BlockId::Rx0);
  badOrder.checksum = computeSnapshotChecksum (badOrder);
  assert (!reinit (io, l, badOrder, true, diag, &why));
  assert (!diag.ok && std::string (diag.step) == "replay validation" && hw.writes.empty ());

  // Invalid layouts: overlapping, misaligned, out-of-bounds, missing PCS.
  PhyLayout overlap = l;
  overlap.blocks[1].offset = 0x0010U;
  assert (!validateLayout (overlap, &why));

  PhyLayout misaligned = l;
  misaligned.pcsStartOff = 0x1022U;
  assert (!validateLayout (misaligned, &why));

  PhyLayout oob = l;
  oob.blocks[5].offset = 0x1f80U;
  oob.blocks[5].size = 0x0100U;
  assert (!validateLayout (oob, &why));

  PhyLayout noPcs = l;
  noPcs.blocks[5].size = 0U;
  assert (!validateLayout (noPcs, &why));

  // Handshake values and minNonZero participate in layout hash (mismatch fails closed).
  PhyLayout diffStart = l;
  diffStart.startVal = l.startVal ^ 1U;
  assert (!reinit (io, diffStart, snap, true, diag, &why));
  assert (!diag.ok && std::string (diag.step) == "snapshot" && hw.writes.empty ());

  PhyLayout diffMin = l;
  diffMin.minNonZero = l.minNonZero + 1U;
  assert (!reinit (io, diffMin, snap, true, diag, &why));
  assert (!diag.ok && std::string (diag.step) == "snapshot" && hw.writes.empty ());

  // Duplicate whitelist entries are rejected by validateLayout.
  static constexpr uint32_t kDupWhitelist[] = { 0x0000U, 0x0004U, 0x0000U };
  PhyLayout dupWl = l;
  dupWl.whitelistOffs = kDupWhitelist;
  dupWl.whitelistCount = 3U;
  assert (!validateLayout (dupWl, &why));

  // Out-of-bounds / misaligned hcCfg1Off rejected in validateLayout and skipped in probeReadOnly.
  PhyLayout badHcAlign = l;
  badHcAlign.useHcPhySoftReset = true;
  badHcAlign.hcCfg1Off = 0xdeU;
  assert (!validateLayout (badHcAlign, &why));

  PhyLayout badHcOob = l;
  badHcOob.useHcPhySoftReset = true;
  badHcOob.hcCfg1Off = static_cast<uint32_t> (UFS_HC_SIZE);
  assert (!validateLayout (badHcOob, &why));

  ProbeReport hcSkipRep;
  assert (probeReadOnly (io, badHcOob, hcSkipRep));
  assert (!hcSkipRep.hasHcCfg1);
}

void testExactColdWakeOrdering ()
{
  // Case A: without UFSHC REG_UFS_CFG1 soft reset.
  {
    MockPhyHw hw;
    seedTestPhy (hw);
    const Io io = hw.makeIo ();
    const PhyLayout l = makeTestLayout (false);
    Snapshot snap;
    const char *why = "";
    assert (capture (io, l, snap, &why));

    // Simulate power loss zeroing PHY calibration and PCS status.
    std::memset (hw.phy, 0, sizeof (hw.phy));
    hw.phy[0x10fcU >> 2] = 1U;  // becomes ready after START_CONTROL
    hw.log.clear ();
    hw.writes.clear ();

    Diag diag;
    assert (reinit (io, l, snap, true, diag, &why));
    assert (diag.ok && std::string (diag.step) == "ready");
    assert (diag.replayed == snap.count);
    assert (diag.writes == snap.count + 4U);  // SW_RESET=1, PWR_DN=1, replay..., SW_RESET=0, START

    assert (hw.writes.size () == snap.count + 4U);
    assert (hw.writes[0].kind == AccessKind::PhyWrite && hw.writes[0].off == l.pcsSwResetOff && hw.writes[0].val == 1U);
    assert (hw.writes[1].kind == AccessKind::PhyWrite && hw.writes[1].off == l.pcsPowerDownOff && hw.writes[1].val == 1U);
    for (uint32_t i = 0; i < snap.count; ++i) {
      const AccessEvent &w = hw.writes[2U + i];
      assert (w.kind == AccessKind::PhyWrite);
      assert (w.off == snap.entries[i].off && w.val == snap.entries[i].val);
    }
    const size_t swDeIdx = 2U + snap.count;
    assert (hw.writes[swDeIdx].kind == AccessKind::PhyWrite && hw.writes[swDeIdx].off == l.pcsSwResetOff && hw.writes[swDeIdx].val == 0U);
    assert (hw.writes[swDeIdx + 1U].kind == AccessKind::PhyWrite && hw.writes[swDeIdx + 1U].off == l.pcsStartOff && hw.writes[swDeIdx + 1U].val == 3U);

    // Ensure PCS_READY_STATUS was polled strictly after START_CONTROL.
    int startLogIdx = -1, readyPollIdx = -1;
    for (size_t i = 0; i < hw.log.size (); ++i) {
      if (hw.log[i].kind == AccessKind::PhyWrite && hw.log[i].off == l.pcsStartOff) startLogIdx = static_cast<int> (i);
      if (hw.log[i].kind == AccessKind::PhyRead && hw.log[i].off == l.pcsReadyStatusOff) { readyPollIdx = static_cast<int> (i); break; }
    }
    assert (startLogIdx >= 0 && readyPollIdx > startLogIdx);
  }

  // Case B: with UFSHC REG_UFS_CFG1 UFS_PHY_SOFT_RESET enabled (resets = <&ufshc_mem 0>).
  {
    MockPhyHw hw;
    seedTestPhy (hw);
    const Io io = hw.makeIo (true, true);
    const PhyLayout l = makeTestLayout (true);
    Snapshot snap;
    const char *why = "";
    assert (capture (io, l, snap, &why));

    std::memset (hw.phy, 0, sizeof (hw.phy));
    hw.phy[0x10fcU >> 2] = 1U;
    hw.hc[UFS_HC_REG_CFG1 >> 2] = 0x00a50001U;  // unrelated bits must be preserved
    hw.writes.clear ();

    Diag diag;
    assert (reinit (io, l, snap, true, diag, &why));
    assert (diag.ok && diag.writes == snap.count + 6U);
    assert (hw.writes[0].kind == AccessKind::HcWrite && hw.writes[0].off == UFS_HC_REG_CFG1 &&
            hw.writes[0].val == (0x00a50001U | UFS_HC_CFG1_PHY_SOFT_RESET));
    assert (hw.writes[1].kind == AccessKind::HcWrite && hw.writes[1].off == UFS_HC_REG_CFG1 &&
            hw.writes[1].val == 0x00a50001U);
    assert (hw.writes[2].kind == AccessKind::PhyWrite && hw.writes[2].off == l.pcsSwResetOff && hw.writes[2].val == 1U);
    assert (hw.writes[3].kind == AccessKind::PhyWrite && hw.writes[3].off == l.pcsPowerDownOff && hw.writes[3].val == 1U);

    // Missing HC MMIO when useHcPhySoftReset=true must fail closed with zero writes.
    hw.writes.clear ();
    const Io noHc = hw.makeIo (true, false);
    assert (!reinit (noHc, l, snap, true, diag, &why));
    assert (!diag.ok && std::string (diag.step) == "hc-reset-io" && hw.writes.empty ());
  }
}

void testReadyStatusTimeoutAndDelayedReady ()
{
  // Timeout fails closed with exact diagnostic.
  {
    MockPhyHw hw;
    seedTestPhy (hw);
    const Io io = hw.makeIo ();
    const PhyLayout l = makeTestLayout ();
    Snapshot snap;
    const char *why = "";
    assert (capture (io, l, snap, &why));

    hw.stuckNotReady = true;
    hw.stuckReadyVal = 0x000000a8U;
    hw.pollsSeen = 0;
    hw.totalDelayUs = 0;

    Diag diag;
    assert (!reinit (io, l, snap, true, diag, &why));
    assert (!diag.ok);
    assert (std::string (diag.step) == "PCS_READY_STATUS poll");
    assert (diag.lastOff == l.pcsReadyStatusOff);
    assert (diag.lastVal == 0x000000a8U);
    assert (diag.elapsedUs == l.readyTimeoutUs);
    assert (std::string (why) == "PCS_READY_STATUS timed out");
  }

  // Delayed ready succeeds on poll #4 (elapsedUs = 3 * readyPollStepUs).
  {
    MockPhyHw hw;
    seedTestPhy (hw);
    const Io io = hw.makeIo ();
    const PhyLayout l = makeTestLayout ();
    Snapshot snap;
    const char *why = "";
    assert (capture (io, l, snap, &why));

    hw.pollsUntilReady = 3U;
    hw.pollsSeen = 0;

    Diag diag;
    assert (reinit (io, l, snap, true, diag, &why));
    assert (diag.ok && diag.elapsedUs == 3U * l.readyPollStepUs);
  }
}

struct FullUfsIntegrationPort {
  MockPhyHw &phyHw;
  const PhyLayout &layout;
  const Snapshot &snap;
  std::map<unsigned, uint32_t> hcRegs {};
  std::map<uint16_t, uint32_t> localAttrs {};
  std::map<uint16_t, uint32_t> peerAttrs {};
  bool phyReinitOk = false;
  bool linkUpWillSucceed = false;
  unsigned phyReinitCalls = 0;
  unsigned linkUpCalls = 0;
  unsigned coldCalls = 0;
  bool sawHceAndVendorDuringPhy = false;
  bool sawGear5Restore = false;
  Diag lastPhyDiag {};
  const char *lastStep = "";
  const char *lastWhy = "";

  FullUfsIntegrationPort (MockPhyHw &hw, const PhyLayout &l, const Snapshot &s)
    : phyHw (hw), layout (l), snap (s) {}

  void seedHc (uint32_t gear = 5U)
  {
    hcRegs[0x30] = 0x0fU;
    hcRegs[0x34] = 1U;
    for (unsigned i = 0; i < ufs_reset::kVendors; ++i) hcRegs[ufs_reset::kVendor[i]] = 0x100U + i;
    hcRegs[UFS_HC_REG_CFG1] = 0x00a50001U;
    phyHw.hc[UFS_HC_REG_CFG1 >> 2] = hcRegs[UFS_HC_REG_CFG1];
    for (unsigned i = 0; i < ufs_reset::kLocals; ++i) localAttrs[ufs_reset::kLocal[i].id] = 0x20U + i;
    localAttrs[ufs_reset::kAttrTxGear] = gear;
    localAttrs[ufs_reset::kAttrRxGear] = gear;
    localAttrs[ufs_reset::kAttrPwrMode] = 0x11U;
    for (unsigned i = 0; i < ufs_reset::kPeers; ++i) peerAttrs[ufs_reset::kPeer[i]] = 0x40U + i;
  }

  uint32_t read32 (unsigned off) { return hcRegs[off]; }
  void write32 (unsigned off, uint32_t v)
  {
    hcRegs[off] = v;
    if (off == 0x34 && v == 0U) {
      for (unsigned i = 0; i < ufs_reset::kVendors; ++i) hcRegs[ufs_reset::kVendor[i]] = 0U;
    }
    if (off == UFS_HC_REG_CFG1) phyHw.hc[UFS_HC_REG_CFG1 >> 2] = v;
  }
  void delayUs (unsigned) {}
  void sleepMs (unsigned) {}
  bool waitRegister (unsigned off, uint32_t mask, uint32_t val, unsigned) { return (hcRegs[off] & mask) == val; }
  bool uic (uint32_t cmd, uint32_t arg1, uint32_t arg3, uint32_t *val, uint32_t, const char **why)
  {
    const uint16_t attr = static_cast<uint16_t> (arg1 >> 16);
    if (cmd == 0x01) { if (val) *val = localAttrs[attr]; return true; }
    if (cmd == 0x03) { if (val) *val = peerAttrs[attr]; return true; }
    if (cmd == 0x02) {
      if (attr == ufs_reset::kAttrPwrMode && localAttrs[ufs_reset::kAttrTxGear] == 5U) sawGear5Restore = true;
      localAttrs[attr] = arg3;
      return true;
    }
    if (cmd == 0x04) { peerAttrs[attr] = arg3; return true; }
    if (cmd == 0x16) {
      if (!phyReinitOk) { *why = "PHY cold reinit did not run"; return false; }
      hcRegs[0x30] |= 1U;
      return true;
    }
    *why = "unexpected uic";
    return false;
  }
  bool startQueue (const char **) { return true; }
  bool nop (uint32_t) { return true; }
  bool query (uint8_t opcode, uint8_t idn, uint32_t *val)
  {
    if (opcode == 0x06 && idn == 0x01) return true;
    if (opcode == 0x05 && idn == 0x01) { *val = 0U; return true; }
    if (opcode == 0x03 && idn == 0x02) { *val = 0x11U; return true; }
    return false;
  }
  int scsi (uint8_t, const uint8_t *, unsigned, uint32_t *status) { *status = 0U; return 0; }
  void failed (unsigned, const char *step, const char *why) { lastStep = step; lastWhy = why; }

  bool linkUp () { ++linkUpCalls; return linkUpWillSucceed; }
  bool coldRebuild (bool coldPhy, unsigned *attempts)
  {
    ++coldCalls;
    const ufs_reset::Snapshot hcSnap = savedHcSnap;
    auto phyHook = [this] (const char **phyWhy) {
      ++phyReinitCalls;
      sawHceAndVendorDuringPhy = (hcRegs[0x34] == 1U) && (hcRegs[ufs_reset::kVendor[0]] == 0x100U);
      const bool ok = reinit (phyHw.makeIo (true, true), layout, snap, true, lastPhyDiag, phyWhy);
      phyReinitOk = ok;
      return ok;
    };
    bool stopped = false;
    return ufs_reset::resetAndRestoreWithPhy (*this, hcSnap, coldPhy, phyHook, &lastStep, &lastWhy, &stopped, attempts);
  }
  ufs_reset::Snapshot savedHcSnap {};
};

void testFullResumeLinkAndColdRebuildIntegration ()
{
  // 1. HC lost + dual GDSC collapse -> skips Hibern8 exit -> HCE=1 -> vendor restore -> PHY cold reinit -> HS-G5 restored.
  {
    MockPhyHw phyHw;
    seedTestPhy (phyHw);
    const PhyLayout l = makeTestLayout (true);
    Snapshot phySnap;
    const char *why = "";
    assert (capture (phyHw.makeIo (), l, phySnap, &why));

    FullUfsIntegrationPort port { phyHw, l, phySnap };
    port.seedHc (5U);
    port.savedHcSnap = ufs_reset::take (port);

    // Simulate CX / dual-GDSC collapse wiping both HC and PHY.
    port.hcRegs[0x34] = 0U;
    for (unsigned i = 0; i < ufs_reset::kVendors; ++i) port.hcRegs[ufs_reset::kVendor[i]] = 0U;
    std::memset (phyHw.phy, 0, sizeof (phyHw.phy));
    phyHw.phy[0x10fcU >> 2] = 1U;

    ufs_reset::ResumeOutcome out;
    assert (ufs_reset::resumeLink (port, false, true, &out));
    assert (out.path == ufs_reset::ResumePath::ColdAfterHcLoss && out.recovered && out.coldAttempts == 1U);
    assert (port.linkUpCalls == 0U && port.coldCalls == 1U && port.phyReinitCalls == 1U);
    assert (port.sawHceAndVendorDuringPhy && port.sawGear5Restore && port.lastPhyDiag.ok);
    assert (phyHw.phy[0x0000U >> 2] == 0x11110001U && phyHw.phy[0x1008U >> 2] == 0x66660001U);
  }

  // 2. HC retained + GDSC collapsed + Hibern8 exit failed -> escalates once to cold rebuild with PHY cold reinit.
  {
    MockPhyHw phyHw;
    seedTestPhy (phyHw);
    const PhyLayout l = makeTestLayout (false);
    Snapshot phySnap;
    const char *why = "";
    assert (capture (phyHw.makeIo (), l, phySnap, &why));

    FullUfsIntegrationPort port { phyHw, l, phySnap };
    port.seedHc (5U);
    port.savedHcSnap = ufs_reset::take (port);
    port.linkUpWillSucceed = false;
    std::memset (phyHw.phy, 0, sizeof (phyHw.phy));
    phyHw.phy[0x10fcU >> 2] = 1U;

    ufs_reset::ResumeOutcome out;
    assert (ufs_reset::resumeLink (port, true, true, &out));
    assert (out.path == ufs_reset::ResumePath::ColdAfterExitFail && out.recovered && out.coldAttempts == 1U);
    assert (port.linkUpCalls == 1U && port.coldCalls == 1U && port.phyReinitCalls == 1U);
  }

  // 3. PHY PCS_READY_STATUS timeout during cold rebuild -> fails closed cleanly after kHostResets.
  {
    MockPhyHw phyHw;
    seedTestPhy (phyHw);
    const PhyLayout l = makeTestLayout (false);
    Snapshot phySnap;
    const char *why = "";
    assert (capture (phyHw.makeIo (), l, phySnap, &why));
    phyHw.stuckNotReady = true;
    phyHw.stuckReadyVal = 0x54U;  // bit 0 clear -> not ready

    FullUfsIntegrationPort port { phyHw, l, phySnap };
    port.seedHc (5U);
    port.savedHcSnap = ufs_reset::take (port);

    ufs_reset::ResumeOutcome out;
    assert (!ufs_reset::resumeLink (port, false, true, &out));
    assert (out.path == ufs_reset::ResumePath::Failed && !out.recovered);
    assert (out.coldAttempts == ufs_reset::kHostResets);
    assert (port.phyReinitCalls == ufs_reset::kHostResets);
    assert (std::string (port.lastStep) == "PHY cold reinit");
    assert (std::string (port.lastPhyDiag.step) == "PCS_READY_STATUS poll");
    assert (port.lastPhyDiag.lastVal == 0x54U);
  }
}

void testInPlaceResetRestoresNonZeroDefaults ()
{
  // ProbeReport: poison with 0xa5 and verify early-fail probeReadOnly() restores every default.
  {
    ProbeReport rep;
    std::memset (&rep, 0xa5, sizeof (rep));
    Io noPhy;
    assert (!probeReadOnly (noPhy, cliffsLayout (), rep));
    assert (rep.totalWords == 0U && rep.nonZeroWords == 0U);
    assert (rep.firstNonZeroOff == kUnsetOff && rep.lastNonZeroOff == kUnsetOff);
    assert (rep.fullHash == kFnvOffset);
    assert (!rep.hasHcCfg1 && rep.hcCfg1 == 0U);
    assert (!rep.hasPcs && rep.swReset == 0U && rep.powerDown == 0U && rep.start == 0U && rep.readyStatus == 0U);
    for (uint32_t b = 0; b < kBucketCount; ++b) {
      assert (rep.buckets[b].baseOff == 0U);
      assert (rep.buckets[b].nonZero == 0U);
      assert (rep.buckets[b].firstNonZero == 0U);
      assert (rep.buckets[b].lastNonZero == 0U);
      assert (rep.buckets[b].hash == kFnvOffset);
    }

    // Valid scan after poison produces identical report to a clean ProbeReport.
    MockPhyHw hw;
    seedTestPhy (hw);
    std::memset (&rep, 0x5a, sizeof (rep));
    ProbeReport cleanRep;
    assert (probeReadOnly (hw.makeIo (), makeTestLayout (), rep));
    assert (probeReadOnly (hw.makeIo (), makeTestLayout (), cleanRep));
    assert (std::memcmp (&rep, &cleanRep, sizeof (rep)) == 0);
  }

  // Snapshot: poison with 0xa5 and verify early-fail capture() zeroes every byte.
  {
    Snapshot snap;
    std::memset (&snap, 0xa5, sizeof (snap));
    Io noPhy;
    const char *why = "";
    assert (!capture (noPhy, cliffsLayout (), snap, &why));
    const unsigned char *bytes = reinterpret_cast<const unsigned char *> (&snap);
    for (size_t i = 0; i < sizeof (snap); ++i) {
      assert (bytes[i] == 0U);
    }
    assert (!snap.valid && snap.count == 0U && snap.nonZeroCount == 0U);
  }

  // Diag: poison with 0xa5 and verify reset() and early-fail reinit() restore every default.
  {
    Diag diag;
    std::memset (&diag, 0xa5, sizeof (diag));
    reset (diag);
    assert (!diag.ok);
    assert (diag.step && diag.step[0] == '\0');
    assert (diag.why && diag.why[0] == '\0');
    assert (diag.lastOff == kUnsetOff);
    assert (diag.lastVal == 0U && diag.writes == 0U && diag.replayed == 0U && diag.elapsedUs == 0U);

    std::memset (&diag, 0x5a, sizeof (diag));
    Io noPhy;
    Snapshot empty;
    const char *why = "";
    assert (!reinit (noPhy, cliffsLayout (), empty, false, diag, &why));
    assert (!diag.ok && std::string (diag.step) == "gate");
    assert (diag.lastOff == kUnsetOff && diag.lastVal == 0U);
    assert (diag.writes == 0U && diag.replayed == 0U && diag.elapsedUs == 0U);
  }
}

}  // namespace

int main ()
{
  testUnverifiedLayoutFailsClosedAndProbeIsReadOnly ();
  testCliffsLayoutVerifiedCaptureAndReplay ();
  testCaptureOrderingAndExclusions ();
  testInvalidAndCorruptedSnapshotsFailClosed ();
  testExactColdWakeOrdering ();
  testReadyStatusTimeoutAndDelayedReady ();
  testFullResumeLinkAndColdRebuildIntegration ();
  testInPlaceResetRestoresNonZeroDefaults ();
  std::puts ("ufs-phy-cold: PASS (8 test groups)");
  return 0;
}
