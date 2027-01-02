// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test suite for PianoVideo 4K60 upgrade: IRQ state machine, 4K geometry & 12 GB budget,
// mixed arena tier release, Zero-Copy Direct Output L3 leaf rewrite & fallback, and 6-step OPP governor.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

#include "VideoArena.h"
#include "VideoIrq.h"
#include "VideoGeometry.h"
#include "VideoMixedArena.h"
#include "VideoDirect.h"
#include "VideoOpp.h"

namespace {

int gFailures = 0;
#define CHECK(cond)                                                                         \
  do {                                                                                      \
    if (!(cond)) {                                                                          \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                           \
      ++gFailures;                                                                          \
    }                                                                                       \
  } while (false)

struct MockOps {
  std::map<uint64_t, uint32_t> regs;
  uint32_t rd(uint64_t pa) const {
    auto it = regs.find(pa);
    return it == regs.end() ? 0u : it->second;
  }
  void wr(uint64_t pa, uint32_t v, const char * = nullptr) { regs[pa] = v; }
};

void testIrqStateMachine()
{
  MockOps ops;
  ops.regs[pianovideo::kIris + pianovideo::kWrapperIntrMask] = 0x7fu;
  ops.regs[pianovideo::kIris + pianovideo::kWrapperIntrStatus] = 0u;

  pianovideo::virq::Controller ctrl;
  ctrl.attached = true;
  ctrl.resetForSession(true);
  ctrl.arm(ops);
  CHECK(ctrl.isArmed());
  CHECK(ops.rd(pianovideo::kIris + pianovideo::kWrapperIntrMask) == (0x7fu & ~pianovideo::kIntrMaskAllIrqs));

  auto rdFn = [&ops](uint64_t pa) { return ops.rd(pa); };
  auto wrFn = [&ops](uint64_t pa, uint32_t v) { ops.wr(pa, v); };

  // A2H interrupt clears kCpuCsA2hSoftIntClr=1 and bumps generation.
  const uint64_t g0 = ctrl.gen();
  ops.regs[pianovideo::kIris + pianovideo::kWrapperIntrStatus] = pianovideo::kIntrA2hBit;
  CHECK(ctrl.handlePrimaryIrq(rdFn, wrFn, 1000ull));
  CHECK(ops.rd(pianovideo::kIris + pianovideo::kCpuCsA2hSoftIntClr) == pianovideo::kA2hSoftIntClrVal);
  CHECK(ctrl.gen() == g0 + 1u);
  CHECK(ctrl.a2hCount == 1u);

  // Watchdog interrupt masks bit 3 to prevent level-high storm and latches watchdogSeen.
  ops.regs[pianovideo::kIris + pianovideo::kWrapperIntrStatus] = pianovideo::kIntrWdBit;
  CHECK(ctrl.handlePrimaryIrq(rdFn, wrFn, 2000ull));
  CHECK((ops.rd(pianovideo::kIris + pianovideo::kWrapperIntrMask) & pianovideo::kIntrWdBit) != 0);
  CHECK((ctrl.latchedWatchdog() & pianovideo::kIntrWdBit) != 0);
  CHECK(ctrl.wdCount == 1u);

  // Storm guard trips after kStormLimit strays within 100 ms and disables IRQs.
  ops.regs[pianovideo::kIris + pianovideo::kWrapperIntrStatus] = 0u;
  for (unsigned i = 0; i < pianovideo::virq::kStormLimit - 1u; ++i) {
    CHECK(!ctrl.handlePrimaryIrq(rdFn, wrFn, 10000ull + i));
    CHECK(!ctrl.stormTripped);
  }
  CHECK(!ctrl.handlePrimaryIrq(rdFn, wrFn, 15000ull));
  CHECK(ctrl.stormTripped && ctrl.pollingFallback && !ctrl.isArmed());
  CHECK((ops.rd(pianovideo::kIris + pianovideo::kWrapperIntrMask) & pianovideo::kIntrMaskAllIrqs) == pianovideo::kIntrMaskAllIrqs);
  CHECK(ctrl.stormTrips == 1u);

  // Deadline watchdog tracks progress/stall cleanly.
  pianovideo::virq::DeadlineWatchdog wdog;
  wdog.begin(1000ull, 1000u, 5u);
  CHECK(wdog.sliceMs(1000ull, true) == pianovideo::virq::kDefaultSliceMs);
  CHECK(wdog.sliceMs(1000ull, false) == pianovideo::virq::kPollSliceMs);
  CHECK(!wdog.expired(999999ull) && wdog.expired(1001000ull));
  CHECK(wdog.stalled(50000ull, 5u, 40000ull));
  CHECK(!wdog.stalled(50000ull, 6u, 40000ull));
}

void testMuyuHolesAnd4KGeometry()
{
  using namespace pianovideo;
  // SM8635 cliffs verified constants invariant check.
  CHECK(kIris == 0x0aa00000ull && kIrisSpi == 174u && kVideoCc == 0x0aaf0000ull);
  CHECK(kVppPipes == 2u && kCarveout == 0x9899c000ull && kCarveoutBytes == 0x800000u);
  CHECK(kOppMHz[0] == 192u && kOppMHz[5] == 533u);

  // 3 non-granted ABL/Gunyah holes in high RAM must be rejected.
  CHECK(!isXnuDramPage(0x08af900000ull));
  CHECK(!isXnuDramPage(0x08affff000ull));
  CHECK(isXnuDramPage(0x08b0000000ull));
  CHECK(!isXnuDramPage(0x08b7f00000ull));
  CHECK(!isXnuDramPage(0x08b80ff000ull));
  CHECK(isXnuDramPage(0x08b8100000ull));
  CHECK(!isXnuDramPage(0x08b9f00000ull));
  CHECK(!isXnuDramPage(0x08bffff000ull));
  CHECK(isXnuDramPage(0x08c0000000ull));
  CHECK(!isXnuDramPage(0x08c0000100ull)); // unaligned

  // 4K 8-bit HEVC Direct Output fits well within 288 MiB budget and drops Scratch0 cleanly.
  geometry::Spec s4k8{session::Codec::Hevc, 3840u, 2160u, 8u, 12u, true, 0u};
  auto p4k8 = geometry::compute(s4k8);
  CHECK(p4k8.valid);
  CHECK(p4k8.codedW == 3840u && p4k8.codedH == 2160u);
  CHECK(p4k8.arenaRawCount == 0u && p4k8.directRawSlots == 16u);
  CHECK(p4k8.peakWiredBytes <= geometry::kMuyuDirectSessionCapBytes);
  CHECK(p4k8.steadyWiredBytes < p4k8.peakWiredBytes);
  CHECK(p4k8.rawCap == session::nv12Bytes(3840u, 2160u));

  // 4K 10-bit HEVC Direct Output admits full N=12 within 448 MiB and leaves >=2x RAW headroom in 512 MiB.
  // 4K 10-bit HEVC uses 3x 8 MiB Bitstream inputs (B-pyramid safety), so N=12 trims cleanly to 11 within 448 MiB.
  geometry::Spec s4k10{session::Codec::Hevc, 3840u, 2160u, 10u, 12u, true, 0u};
  auto p4k10 = geometry::compute(s4k10);
  CHECK(p4k10.valid && p4k10.tenBit && p4k10.trimmedN && p4k10.dpbCount == 11u);
  CHECK(p4k10.peakWiredBytes <= geometry::kMuyuDirectSessionCapBytes);
  CHECK(uint64_t(p4k10.peakWiredBytes) + 2ull * geometry::alignedBytes16K(p4k10.rawCap) <= geometry::kMuyuSessionHardCapBytes);

  // Explicit tighter budget trims N cleanly instead of failing.
  auto p4kTrim = geometry::compute({session::Codec::Hevc, 3840u, 2160u, 10u, 12u, true, 280u << 20});
  CHECK(p4kTrim.valid && p4kTrim.trimmedN && p4kTrim.dpbCount >= geometry::kMinDpbCount4K && p4kTrim.dpbCount < 12u);

  // 4K 8-bit AVC CPU-copy fallback fits within 512 MiB hard cap at full N=12.
  geometry::Spec s4kFb{session::Codec::Avc, 3840u, 2160u, 8u, 12u, false, 0u};
  auto p4kFb = geometry::compute(s4kFb);
  CHECK(p4kFb.valid && !p4kFb.trimmedN && p4kFb.dpbCount == 12u);
  CHECK(p4kFb.arenaRawCount == p4kFb.dpbCount);
  CHECK(p4kFb.peakWiredBytes <= geometry::kMuyuSessionHardCapBytes);

  // Portrait 4K (2160x3840), DCI 4K (4096x2160), and 4096x4096 AVC/HEVC admitted; >4K pixel area rejected on AV1/VP9.
  CHECK(geometry::compute({session::Codec::Hevc, 2160u, 3840u, 8u, 8u, true, 0u}).valid);
  CHECK(geometry::compute({session::Codec::Avc, 4096u, 2160u, 8u, 8u, true, 0u}).valid);
  CHECK(geometry::compute({session::Codec::Hevc, 4096u, 4096u, 8u, 8u, true, 0u}).valid);
  CHECK(!geometry::compute({session::Codec::Av1, 4096u, 4096u, 8u, 8u, true, 0u}).valid);
  CHECK(!geometry::compute({session::Codec::Vp9, 4096u, 4096u, 8u, 8u, true, 0u}).valid);

  // UBWC NV12 DPB UV plane requires 32-row alignment (fixes 852x480 / 480x852 / 1280x720 SMMU 0x402 fault).
  CHECK(session::dpbUbwcBytes(864u, 480u) == 667648u);
  CHECK(session::dpbUbwcBytes(480u, 864u) == 684032u);
  CHECK(session::dpbUbwcBytes(1280u, 720u) > session::nv12Bytes(1280u, 720u));

  // 8K30 AVC & HEVC (Main / Main10) admitted on muyu within 1088 MiB Direct / 1280 MiB Hard cap; AV1/VP9 & >7680 rejected.
  auto p8kAvc = geometry::compute({session::Codec::Avc, 7680u, 4320u, 8u, 8u, true, 0u});
  CHECK(p8kAvc.valid && p8kAvc.is8K() && p8kAvc.dpbCount == 8u && p8kAvc.fallbackRawCount == 2u);
  CHECK(p8kAvc.peakWiredBytes <= geometry::kMuyu8KDirectSessionCapBytes);
  auto p8kHevc8 = geometry::compute({session::Codec::Hevc, 7680u, 4320u, 8u, 8u, true, 0u});
  CHECK(p8kHevc8.valid && p8kHevc8.is8K() && p8kHevc8.dpbCount == 8u);
  CHECK(p8kHevc8.peakWiredBytes <= geometry::kMuyu8KDirectSessionCapBytes);
  auto p8kHevc10 = geometry::compute({session::Codec::Hevc, 7680u, 4320u, 10u, 8u, true, 0u});
  CHECK(p8kHevc10.valid && p8kHevc10.is8K() && p8kHevc10.trimmedN && p8kHevc10.dpbCount == 7u);
  CHECK(p8kHevc10.peakWiredBytes <= geometry::kMuyu8KDirectSessionCapBytes);
  CHECK(uint64_t(p8kHevc10.peakWiredBytes) + 2ull * geometry::alignedBytes16K(p8kHevc10.rawCap) <=
        geometry::kMuyu8KSessionHardCapBytes);
  CHECK(geometry::compute({session::Codec::Hevc, 4320u, 7680u, 10u, 6u, true, 0u}).valid);
  CHECK(geometry::compute({session::Codec::Hevc, 7680u, 4320u, 10u, 4u, false, 0u}).valid);

  // Out-of-bounds / impossible budget / >4K on AV1 & VP9 rejected cleanly.
  auto pTooBig = geometry::compute({session::Codec::Hevc, 4096u, 2160u, 8u, 8u, true, 32u << 20});
  CHECK(!pTooBig.valid && pTooBig.rejectReason != nullptr);
  CHECK(!geometry::compute({session::Codec::Av1, 7680u, 4320u, 8u, 8u, true, 0u}).valid);
  CHECK(!geometry::compute({session::Codec::Vp9, 7680u, 4320u, 8u, 8u, true, 0u}).valid);
  CHECK(!geometry::compute({session::Codec::Hevc, 8192u, 4320u, 8u, 8u, true, 0u}).valid);
  CHECK(!geometry::compute({session::Codec::Hevc, 7680u, 7680u, 8u, 8u, true, 0u}).valid);
}

void testMixedArenaAndTierRelease()
{
  using namespace pianovideo;
  auto plan = geometry::compute({session::Codec::Hevc, 3840u, 2160u, 8u, 8u, true, 0u});
  CHECK(plan.valid);

  arena::MixedArenaState ma;
  CHECK(ma.init(plan));
  CHECK(ma.reserveTier(arena::Tier::Fixed, plan.fixedBytes));
  CHECK(ma.reserveTier(arena::Tier::Scratch1, plan.scratch1Bytes));
  CHECK(ma.reserveTier(arena::Tier::Dpb, plan.dpbBytes));
  CHECK(ma.reserveTier(arena::Tier::Scratch0, plan.scratch0Bytes));
  const uint64_t peak = ma.wiredBytes;
  CHECK(peak <= geometry::kMuyuDirectSessionCapBytes);
  CHECK(ma.releaseTier(arena::Tier::Scratch0));
  CHECK(ma.wiredBytes == peak - plan.scratch0Bytes && ma.releaseCount == 1u);
  CHECK(!ma.releaseTier(arena::Tier::Scratch0)); // idempotent

  // Verify mixedOrder layout builds valid SMMU L3 mappings and unmapTierPages faults Scratch0 cleanly.
  session::Layout layout;
  CHECK(layout.init(session::Codec::Hevc, 1920u, 1080u, 8u, 0u, 0u, false, true, true));
  CHECK(layout.rawOmitted && layout.mixedOrder && layout.s0End > layout.s0Start);

  std::vector<uint64_t> arenaPas(layout.arenaPages, 0ull);
  uint64_t nextPa = 0x08c0000000ull;
  for (unsigned p = 0; p < layout.arenaPages; ++p) {
    if (layout.mapped(p)) {
      arenaPas[p] = nextPa;
      nextPa += 4096ull;
    }
  }
  const unsigned totalTables = layout.tablePages + vsmmu::kZcTablePages;
  std::vector<uint64_t> tablesMem(totalTables * 512u, 0ull);
  std::vector<uint64_t> ucPas(vsmmu::kUcPages);
  for (unsigned i = 0; i < vsmmu::kUcPages; ++i) ucPas[i] = 0x08d0000000ull + uint64_t(i) * 4096ull;
  vsmmu::Tables t{tablesMem.data(), 0x08e0000000ull, totalTables, nullptr};
  CHECK(vsmmu::build(t, ucPas.data(), vsmmu::kUcPages, 0x08e1000000ull));
  // Build arena L3 mappings.
  const unsigned l3Count = layout.arenaBytes / (2u * 1024u * 1024u);
  uint64_t *l2 = t.cpu + 512u;
  for (unsigned i = 0; i < l3Count; ++i) l2[((session::kArenaBase >> 21) & 511u) + i] = vsmmu::tableDesc(t.pagePa(4u + i));
  for (unsigned i = 0; i < layout.arenaPages; ++i)
    if (layout.mapped(i)) t.cpu[4u * 512u + i] = vsmmu::pageDesc(arenaPas[i]);

  const auto *s0Bin = layout.find(session::Bin, 0);
  CHECK(s0Bin && vsmmu::walk(t, s0Bin->iova()) != 0);
  CHECK(arena::unmapTierPages(t, session::kArenaBase + layout.s0Start, (layout.s0End - layout.s0Start) / 4096u));
  CHECK(vsmmu::walk(t, s0Bin->iova()) == 0);
  const auto *s1Bin = layout.find(session::Bin, 1);
  CHECK(s1Bin && vsmmu::walk(t, s1Bin->iova()) != 0); // neighbor tier untouched!
}

void testRawBacking()
{
  using namespace pianovideo;
  using namespace pianovideo::session;
  // In copy mode RAW must survive reclaiming scratch0, for both 8 and 10 bits.
  for (bool ten : {false, true}) {
    Layout l;
    auto copyPlan = geometry::compute({Codec::Hevc, 1280, 720, ten ? 10u : 8u, 6, false, 0});
    arena::MixedArenaState copyArena;
    CHECK(copyPlan.valid && copyArena.init(copyPlan));
    CHECK(l.init(Codec::Hevc, 1280, 720, 6, 0, 0, ten, false, true));
    CHECK(l.mainBytes == l.s0Start && l.s0End == l.bytes && !l.fallbackStart);
    const auto *first = l.find(Raw, 0);
    const auto *last = l.find(Raw, l.rawCount - 1);
    CHECK(first && last && first->off < l.mainBytes && last->off + last->capacity <= l.mainBytes);
    CHECK(l.find(Bin, 0)->off == l.s0Start);
    CHECK(copyArena.tiers[unsigned(arena::Tier::Scratch0)].iovaBase == l.baseIova + l.s0Start);
    CHECK(copyArena.tiers[unsigned(arena::Tier::Raw)].iovaBase == first->iova());
    CHECK(!l.appendFallbackRaw(2));
  }

  Layout l;
  CHECK(l.init(Codec::Hevc, 3840, 2160, 11, 0, 0, true, true, true));
  CHECK(l.setBase(kArenaBase + (64u << 20), 512u << 20));
  const unsigned count = 3;
  const uint32_t start = l.baseIova + l.bytes;
  const auto plan = geometry::compute({Codec::Hevc, 3840, 2160, 10, 12, true, 0});
  arena::MixedArenaState state;
  CHECK(state.init(plan, l.baseIova));
  CHECK(state.tiers[unsigned(arena::Tier::Raw)].iovaBase == start);
  for (auto tier : {arena::Tier::Fixed, arena::Tier::Scratch0, arena::Tier::Scratch1, arena::Tier::Dpb})
    CHECK(state.reserveTier(tier, 0));
  CHECK(state.wiredBytes == plan.peakWiredBytes);
  CHECK(!state.fallbackCount(l, plan.fallbackRawCount));
  state.hardCapBytes = geometry::kMuyuSessionHardCapBytes;
  CHECK(state.fallbackCount(l, plan.fallbackRawCount) == count);
  CHECK(state.releaseTier(arena::Tier::Scratch0));
  CHECK(state.fallbackCount(l, plan.fallbackRawCount) == count);
  const unsigned np = l.fallbackRawBytes(count) / kVideoIommuGranule;
  CHECK(np > 0 && np % count == 0);
  const unsigned stride = np / count;
  std::vector<uint64_t> pages(np);
  for (unsigned i = 0; i < np; ++i) pages[i] = 0x0900000000ull + i * 4096ull;
  constexpr unsigned tableCount = 64;
  std::vector<uint64_t> mem(tableCount * 512u, 0ull);
  vsmmu::Tables tables{mem.data(), 0x08e0000000ull, tableCount, nullptr};
  unsigned next = 1, syncs = 0;
  bool syncOk = true;
  auto sync = [&](uint32_t base, unsigned n) {
    CHECK(base == start && n == np);
    CHECK(l.rawOmitted && !l.rawCount && !l.find(Raw, 0));
    ++syncs;
    return syncOk;
  };
  // An existing session page just outside the allocation must never be touched.
  CHECK(vsmmu::rewriteL3Leaves(tables, next, start - 4096u, pages.data(), 1));
  CHECK(mapFallbackRaw(tables, next, l, count, pages.data(), np-1, sync) == kErrArgument && syncs == 0);
  const auto originalSlots = l.used;
  auto rolledBack = [&] {
    CHECK(l.rawOmitted && !l.fallbackStart && l.used == originalSlots && l.baseIova + l.bytes == start);
    CHECK(vsmmu::walk(tables, start - 4096u) == pages.front());
    for (unsigned p = 0; p < np; ++p) CHECK(!vsmmu::walk(tables, start + p * 4096u));
  };
  // Exhaust table space after a partial map, then simulate a failed bank sync.
  tables.pageCount = next + 13;
  CHECK(mapFallbackRaw(tables, next, l, count, pages.data(), np, sync) == kErrNoMemory && syncs == 1);
  rolledBack();
  tables.pageCount = tableCount;
  syncOk = false;
  CHECK(mapFallbackRaw(tables, next, l, count, pages.data(), np, sync) == kErrSmmu && syncs == 3);
  rolledBack();
  syncOk = true;
  CHECK(mapFallbackRaw(tables, next, l, count, pages.data(), np, sync) == 0 && syncs == 4);
  CHECK(!l.rawOmitted && l.rawCount == count && l.fallbackStart == l.s0End);
  for (unsigned p = 0; p < np; ++p) {
    const bool payload = (p % stride) * 4096u < l.rawCap;
    CHECK(vsmmu::walk(tables, start + p * 4096u) == (payload ? pages[p] : 0));
  }
  CHECK(unmapArenaSlice(tables, l));
  for (unsigned p = 0; p < np; ++p) CHECK(!vsmmu::walk(tables, start + p * 4096u));
}

void testDirectOutputAndL3Rewrite()
{
  using namespace pianovideo;
  // 4K 8-bit attributes + eligibility checks.
  const auto a8 = direct::attributesFor(3840u, 2160u, 3840u, 2160u, 8u);
  CHECK(a8.pixelFormat == 0x34323076u && a8.bytesPerRowAlignment == 128u && a8.planeAlignment == 4096u);
  CHECK(a8.expectedStride == 3840u && a8.extendedPixelsBottom == 16u);
  const auto a10 = direct::attributesFor(1920u, 1080u, 1920u, 1088u, 10u);
  CHECK(a10.pixelFormat == 0x78343230u && a10.bytesPerRowAlignment == 256u && a10.extendedPixelsBottom == 8u);

  const auto req = direct::requirementsFor(3840u, 2160u, 3840u, 2160u, 0u, 0u, 8u);
  direct::SurfaceDesc s{};
  s.id = 77u;
  s.format = req.format;
  s.planes = 2u;
  s.plane[0] = {3840u, 2160u, 4096u, req.stride, 0u};
  s.plane[1] = {1920u, 1080u, 4096u + req.uvOffset, req.stride, 0u};
  s.allocSize = 4096u + req.rawBytes;
  s.memLen = s.allocSize;

  direct::RejectReason why = direct::RejectReason::None;
  CHECK(direct::checkEligible(req, s, why) && why == direct::RejectReason::None);

  auto bad = s;
  bad.plane[0].offset = 4096u + 64u;
  CHECK(!direct::checkEligible(req, bad, why) && why == direct::RejectReason::OffsetNotAligned4K);
  bad = s; bad.plane[0].addrFmt = 1u;
  CHECK(!direct::checkEligible(req, bad, why) && why == direct::RejectReason::BadAddrFormat);
  bad = s; bad.plane[0].stride = req.stride + 128u;
  CHECK(!direct::checkEligible(req, bad, why) && why == direct::RejectReason::StrideMismatch);
  bad = s; bad.plane[1].offset += 4096u;
  CHECK(!direct::checkEligible(req, bad, why) && why == direct::RejectReason::UvOffsetMismatch);
  bad = s; bad.allocSize -= 4096u;
  CHECK(!direct::checkEligible(req, bad, why) && why == direct::RejectReason::SizeTooSmall);

  // Exact macOS 852x480 and 480x852 IOSurfaces where getAllocSize() < page-rounded memLen by 256 B..3648 B.
  {
    const auto req852 = direct::requirementsFor(852u, 480u, 864u, 480u, 0u, 0u, 8u);
    direct::SurfaceDesc s852{};
    s852.id = 157u;
    s852.format = req852.format;
    s852.planes = 2u;
    s852.allocSize = 651008ull;
    s852.memLen = 651264ull;
    s852.plane[0] = {852u, 480u, 4096u, 896u, 0u};
    s852.plane[1] = {426u, 240u, 434176u, 896u, 0u};
    CHECK(direct::checkEligible(req852, s852, why) && why == direct::RejectReason::None);

    const auto req480 = direct::requirementsFor(480u, 852u, 480u, 864u, 0u, 0u, 8u);
    direct::SurfaceDesc s480{};
    s480.id = 189u;
    s480.format = req480.format;
    s480.planes = 2u;
    s480.allocSize = 668096ull;
    s480.memLen = 671744ull;
    s480.plane[0] = {480u, 852u, 4096u, 512u, 0u};
    s480.plane[1] = {240u, 426u, 446464u, 512u, 0u};
    CHECK(direct::checkEligible(req480, s480, why) && why == direct::RejectReason::None);
  }

  // ModeController transitions cleanly on Direct -> FallbackCopy.
  // Coherence guards skip redundant DC CIVAC and kIOMapCopybackCache override on dma-coherent paths.
  CHECK(!direct::needsCopybackOverride(true));
  CHECK(direct::needsCopybackOverride(false));
  CHECK(!direct::needsCacheMaint(true, true));
  CHECK(!direct::needsCacheMaint(true, false));
  CHECK(direct::needsCacheMaint(false, true));
  CHECK(!direct::needsCacheMaint(false, false));

  direct::ModeController mc;
  mc.init(direct::Policy::Auto);
  CHECK(mc.allowsDirect());
  mc.onDirectQueued();
  mc.onDirectDelivered();
  CHECK(mc.mode == direct::Mode::Direct && mc.directFrames == 1u);
  mc.onReject(direct::RejectReason::BadAddrFormat);
  CHECK(mc.allowsDirect() && mc.rejectCount == 1u);
  mc.onReject(direct::RejectReason::SlotBusy);
  mc.onDirectQueued();
  CHECK(mc.allowsDirect() && !mc.consecutiveRejects);
  for (unsigned i = 0; i < 3; ++i) mc.onReject(direct::RejectReason::BadAddrFormat);
  CHECK(mc.mode == direct::Mode::FallbackCopy && !mc.allowsDirect() && mc.rejectCount == 5u);

  // Dynamic L3 leaf rewrite + guard isolation + hole rejection + restore.
  const unsigned totalTables = vsmmu::kTablePages + vsmmu::kZcTablePages;
  std::vector<uint64_t> tablesMem(totalTables * 512u, 0ull);
  std::vector<uint64_t> ucPas(vsmmu::kUcPages);
  for (unsigned i = 0; i < vsmmu::kUcPages; ++i) ucPas[i] = 0x08d0000000ull + uint64_t(i) * 4096ull;
  vsmmu::Tables t{tablesMem.data(), 0x08e0000000ull, totalTables, nullptr};
  const uint64_t scratchPa = 0x08e1000000ull;
  CHECK(vsmmu::build(t, ucPas.data(), vsmmu::kUcPages, scratchPa));
  unsigned nextPage = vsmmu::kTablePages;

  const unsigned pages4K = req.rawBytes / 4096u; // 3060 pages for 4K NV12 (spans two 2 MiB blocks!)
  std::vector<uint64_t> surfPas(pages4K);
  for (unsigned i = 0; i < pages4K; ++i) surfPas[i] = 0x08c2000000ull + uint64_t(i) * 4096ull;
  const uint32_t slotIova = vsmmu::zcSlotIova(2);
  CHECK(vsmmu::rewriteL3Leaves(t, nextPage, slotIova, surfPas.data(), pages4K));
  CHECK(vsmmu::walk(t, slotIova) == surfPas[0]);
  CHECK(vsmmu::walk(t, slotIova + 512u * 4096u + 0x88u) == surfPas[512] + 0x88u);
  CHECK(vsmmu::walk(t, slotIova + (pages4K - 1u) * 4096u) == surfPas[pages4K - 1u]);
  CHECK(vsmmu::walk(t, slotIova + pages4K * 4096u) == 0ull); // guard page remains invalid!

  unsigned cleans = 0;
  direct::cleanL3Range(t, slotIova, pages4K, [&](const void *, uint64_t) { ++cleans; });
  CHECK(cleans >= 3u);

  // Reject mapping a surface page in a non-granted muyu hole!
  auto badPas = surfPas;
  badPas[10] = 0x08b7f00000ull;
  CHECK(!vsmmu::rewriteL3Leaves(t, nextPage, vsmmu::zcSlotIova(3), badPas.data(), pages4K));

  // Restore to fault/scratch cleanly.
  CHECK(vsmmu::restoreL3Leaves(t, slotIova, pages4K, nullptr, 0ull));
  CHECK(vsmmu::walk(t, slotIova) == 0ull);
  CHECK(vsmmu::walk(t, slotIova + (pages4K - 1u) * 4096u) == 0ull);
}

void testOppGovernor()
{
  using namespace pianovideo::opp;
  // 6 cliffs levels coverage:
  CHECK(selectBase(1280u, 720u, 30u, 8u, false) == 0u);  // 192 MHz
  CHECK(selectBase(1920u, 1080u, 30u, 8u, false) == 1u); // 240 MHz
  CHECK(selectBase(1920u, 1080u, 60u, 8u, false) == 2u); // 338 MHz
  CHECK(selectBase(2560u, 1440u, 60u, 8u, false) == 3u); // 366 MHz
  CHECK(selectBase(3840u, 2160u, 30u, 8u, false) == 4u); // 444 MHz
  CHECK(selectBase(3840u, 2160u, 60u, 8u, false) == 5u); // 533 MHz
  CHECK(selectBase(3840u, 2160u, 30u, 10u, false) == 5u); // 10-bit 4K -> 533 MHz
  // Encode paths: 4K HEVC & 4K H.264 always select OPP 5 (533 MHz); sub-4K floor is OPP 2 (338 MHz).
  CHECK(selectBase(1280u, 720u, 30u, 8u, true) == 2u);
  CHECK(selectBase(1920u, 1080u, 30u, 8u, true) == 2u);
  CHECK(selectBase(3840u, 2160u, 24u, 8u, true) == 5u);
  CHECK(selectBase(3840u, 2160u, 30u, 8u, true) == 5u);
  CHECK(selectBase(3840u, 2160u, 60u, 8u, true) == 5u);
  CHECK(selectBase(4096u, 2160u, 30u, 8u, true) == 5u);
  CHECK(selectBase(2160u, 3840u, 30u, 8u, true) == 5u);
  CHECK(selectBase(3840u, 2160u, 30u, 10u, true) == 5u);

  Governor g;
  g.init(2u, 0u, 5u, 1000ull);
  CHECK(g.current == 2u && g.base == 2u);
  // Cooldown prevents instant jump within 50 ms, then pressure upscales step-by-step.
  CHECK(g.evaluate(10000ull, 5u, 16000ull, false) == 2u);
  CHECK(g.evaluate(60000ull, 5u, 16000ull, false) == 3u && g.upscales == 1u);
  CHECK(g.evaluate(120000ull, 2u, 16000ull, false) == 4u && g.upscales == 2u);
  // Light load downscales smoothly after 500 ms cooldown toward base (not below base while active).
  CHECK(g.evaluate(700000ull, 1u, 4000ull, false) == 3u && g.downscales == 1u);
  CHECK(g.evaluate(1300000ull, 1u, 4000ull, false) == 2u && g.downscales == 2u);
  CHECK(g.evaluate(2000000ull, 1u, 4000ull, false) == 2u);
  // Idle for >= 1s drops to minIdx (0 = 192 MHz).
  CHECK(g.evaluate(3100000ull, 0u, 0ull, true) == 0u && g.idleDrops == 1u);
}

void test8KSmmuLayoutAndCross2MWindow()
{
  using namespace pianovideo;
  // 8K HEVC 10-bit N=7 layout exceeds 1020 MiB arena boundary and crosses L1[2] -> L1[3] (0xc0000000).
  session::Layout l8k;
  CHECK(l8k.init(session::Codec::Hevc, 7680u, 4320u, 7u, 0u, 0u, true, true, true));
  CHECK(l8k.arenaBytes > 1020u * 1024u * 1024u && l8k.arenaBytes <= session::kMaxArenaBytes);
  CHECK(l8k.tablePages > 514u);

  const unsigned totalTables = vsmmu::kMaxSessionTablePages;
  std::vector<uint64_t> tablesMem(totalTables * 512u, 0ull);
  std::vector<uint64_t> ucPas(vsmmu::kUcPages);
  for (unsigned i = 0; i < vsmmu::kUcPages; ++i) ucPas[i] = 0x08d0000000ull + uint64_t(i) * 4096ull;
  std::vector<uint64_t> arenaPas(l8k.arenaPages, 0ull);
  uint64_t nextPa = 0x08c0000000ull;
  for (unsigned p = 0; p < l8k.arenaPages; ++p) {
    if (l8k.mapped(p)) {
      arenaPas[p] = nextPa;
      nextPa += 4096ull;
      if (!isXnuDramPage(nextPa)) nextPa = 0x08c8000000ull;
    }
  }
  vsmmu::Tables t{tablesMem.data(), 0x08e0000000ull, totalTables, nullptr};
  const uint64_t scratchPa = 0x08e1000000ull;
  CHECK(vsmmu::build(t, ucPas.data(), vsmmu::kUcPages, scratchPa));
  CHECK(session::buildArena(t, l8k, arenaPas.data()));

  // Verify L1[3] page walk across 0xc0000000 boundary (mixedOrder places Scratch0 tail past 0xc0000000).
  const auto *lastDpb = l8k.find(session::Dpb, 6u);
  CHECK(lastDpb && vsmmu::walk(t, lastDpb->iova()) == arenaPas[(lastDpb->iova() - session::kArenaBase) / 4096u]);
  const auto &lastBuf = l8k.buf[l8k.used - 1u];
  const uint32_t lastPageIova = lastBuf.iova() + session::alignUp(lastBuf.capacity, 4096u) - 4096u;
  CHECK(lastPageIova >= 0xc0000000u);
  CHECK(vsmmu::walk(t, lastPageIova) == arenaPas[(lastPageIova - session::kArenaBase) / 4096u]);
  CHECK(vsmmu::walk(t, lastPageIova + 4096u) == 0ull);

  // Full 8K P010 Direct Output ZC slots in Window A (0x28000000..0x7f800000) and Window B (0xd2000000..0xde800000).
  unsigned nextPage = l8k.tablePages;
  const uint32_t raw8kP010 = session::p010Bytes(7680u, 4320u); // 99,532,800 B < 100 MiB slot stride
  const unsigned pages8k = raw8kP010 / 4096u;
  CHECK(raw8kP010 <= vsmmu::kZcSlotStride8K);
  std::vector<uint64_t> zcPas(pages8k);
  for (unsigned i = 0; i < pages8k; ++i) zcPas[i] = 0x08e2000000ull + uint64_t(i) * 4096ull;

  for (unsigned slot : {0u, 13u, 14u, 15u}) {
    const uint32_t iova = vsmmu::zcSlotIova8K(slot);
    CHECK(vsmmu::rewriteL3Leaves(t, nextPage, iova, zcPas.data(), pages8k));
    CHECK(vsmmu::walk(t, iova) == zcPas[0]);
    CHECK(vsmmu::walk(t, iova + (pages8k / 2u) * 4096u) == zcPas[pages8k / 2u]);
    CHECK(vsmmu::walk(t, iova + (pages8k - 1u) * 4096u) == zcPas[pages8k - 1u]);
    CHECK(vsmmu::walk(t, iova + pages8k * 4096u) == 0ull);
    CHECK(vsmmu::restoreL3Leaves(t, iova, pages8k, nullptr, 0ull));
    CHECK(vsmmu::walk(t, iova) == 0ull);
  }
  CHECK(nextPage <= totalTables);

  // Reject CP window (< 0x26000000) and UC overlap (0x7fffe000..0x80002000, 0x80000000).
  CHECK(!vsmmu::rewriteL3Leaves(t, nextPage, 0x24000000u, zcPas.data(), 4u));
  CHECK(!vsmmu::rewriteL3Leaves(t, nextPage, 0x25fff000u, zcPas.data(), 4u));
  CHECK(!vsmmu::rewriteL3Leaves(t, nextPage, 0x7fffe000u, zcPas.data(), 4u));
  CHECK(!vsmmu::rewriteL3Leaves(t, nextPage, kIovaBase, zcPas.data(), 4u));
  CHECK(vsmmu::walk(t, kIovaBase) == ucPas[0]);
}

}  // namespace

int main()
{
  testIrqStateMachine();
  testMuyuHolesAnd4KGeometry();
  testMixedArenaAndTierRelease();
  testRawBacking();
  testDirectOutputAndL3Rewrite();
  testOppGovernor();
  test8KSmmuLayoutAndCross2MWindow();
  if (gFailures) {
    std::printf("PianoVideo 4K upgrade host tests: %d failed\n", gFailures);
    return 1;
  }
  std::printf("PianoVideo 4K upgrade host tests: all passed\n");
  return 0;
}
