// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan verification for multi-session scheduler, dynamic Arena/ZC SMMU slices,
// shared HFI ResponseDispatcher across 8/10-bit AVC/HEVC/AV1/VP9, TP10 scaling, and IOSurface LRU leak accounting.
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>
#include "VideoSession.h"
#include "VideoArena.h"
#include "VideoMixedArena.h"
#include "VideoGeometry.h"
#include "VideoStreamState.h"
#include "VideoSmmu.h"
#include "VideoDecodeControls.h"
#include "vt/PianoVideoVTEnc.h"
#include "vt/PianoVideoVTSurface.h"

namespace {

int gFailures = 0;
#define CHECK(x)                                                               \
  do {                                                                         \
    if (!(x)) {                                                                \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                 \
      ++gFailures;                                                             \
    }                                                                          \
  } while (0)

using namespace pianovideo;

stream::SessionBudgetReq makeReq(session::Codec c, uint32_t w, uint32_t h, unsigned bd, unsigned n,
                                 bool direct = true)
{
  const auto plan = geometry::compute({c, w, h, bd, n, direct, 0u});
  CHECK(plan.valid);
  stream::SessionBudgetReq r;
  r.width = plan.codedW;
  r.height = plan.codedH;
  r.codedW = plan.codedW;
  r.codedH = plan.codedH;
  r.wiredBytes = plan.peakWiredBytes;
  r.arenaBytes = plan.arenaSliceBytes;
  r.zcSlotStride = plan.is8K() ? vsmmu::kZcSlotStride8K
                 : (uint64_t(plan.codedW) * uint64_t(plan.codedH) > 1920ull * 1088ull ? vsmmu::kZcSlotStride4K
                    : (plan.tenBit ? vsmmu::kZcSlotStride1080p : vsmmu::kZcSlotStrideLight));
  r.tenBit = plan.tenBit;
  r.directOutput = direct;
  r.is4K = (uint64_t(plan.codedW) * uint64_t(plan.codedH) > 1920ull * 1088ull) && !plan.is8K();
  r.is8K = plan.is8K();
  return r;
}

bool rangesOverlap(uint64_t a0, uint64_t aLen, uint64_t b0, uint64_t bLen)
{
  return a0 < b0 + bLen && b0 < a0 + aLen;
}

void testSchedulerAdmissionAndEviction()
{
  // A tiled (copy-only) session can use the same slot as a previous direct
  // decoder. Preparation must follow the new session's admission decision.
  {
    stream::SessionScheduler sched;
    for (bool direct : {true, false, true}) {
      const auto req = makeReq(session::Codec::Hevc, 1280, 720, 10, 6, direct);
      uint32_t sid = 0;
      unsigned k = 0;
      CHECK(sched.admit(req, 1, &sid, &k) == stream::AdmitError::Ok && k == 0);
      CHECK(sched.slots[k].directOutput == direct && bool(sched.slots[k].zcBytes) == direct);
      CHECK(sched.closing(sid, false, &k) == 0);
      sched.closed(k, false);
    }
  }
  // 1. 1x4K + 2x1080p admitted with non-overlapping Arena slices and ZC windows; 3rd 1080p rejected (-12910).
  {
    stream::SessionScheduler sched;
    const auto req4k = makeReq(session::Codec::Hevc, 3840u, 2160u, 10u, 8u);
    const auto req1080 = makeReq(session::Codec::Av1, 1920u, 1080u, 10u, 8u);
    uint32_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
    unsigned k0 = 0, k1 = 0, k2 = 0;
    CHECK(sched.admit(req4k, 1000000ull, &s0, &k0) == stream::AdmitError::Ok && sched.start(s0));
    CHECK(sched.admit(req1080, 1000000ull, &s1, &k1) == stream::AdmitError::Ok && sched.start(s1));
    CHECK(sched.admit(req1080, 1000000ull, &s2, &k2) == stream::AdmitError::Ok && sched.start(s2));
    CHECK(sched.activeDecoderCount() == 3u && sched.active4KCount() == 1u);
    CHECK(sched.activePixels() <= geometry::kMultiSessionPixelBudget);
    CHECK(sched.activeWiredBytes() <= geometry::kMultiSessionWiredBudgetBytes);

    // Verify all 3 Arena slices and low ZC windows lie in bounds and never overlap.
    const unsigned idx[3] = {k0, k1, k2};
    for (unsigned a = 0; a < 3; ++a) {
      const auto &sa = sched.slots[idx[a]];
      CHECK(sa.arenaBase >= session::kArenaBase);
      CHECK(uint64_t(sa.arenaBase) + sa.arenaBytes <= uint64_t(session::kArenaBase) + session::kMaxArenaBytes);
      CHECK(sa.zcBase >= vsmmu::kZcMultiLowBase);
      CHECK(uint64_t(sa.zcBase) + sa.zcBytes <= vsmmu::kZcMultiLowEnd);
      for (unsigned b = a + 1; b < 3; ++b) {
        const auto &sb = sched.slots[idx[b]];
        CHECK(!rangesOverlap(sa.arenaBase, sa.arenaBytes, sb.arenaBase, sb.arenaBytes));
        CHECK(!rangesOverlap(sa.zcBase, sa.zcBytes, sb.zcBase, sb.zcBytes));
      }
    }

    // 4th 1080p pushes pixel count (8.29M + 3*2.07M = 14.51M > 13.5M) over budget -> -12910 immediately.
    const auto err = sched.admit(req1080, 1000000ull, &s3);
    CHECK(err == stream::AdmitError::OverBudget && int(err) == -12910);
  }

  // 2. Dynamic Soft=5 / Hard=6 slot quota for lightweight 8-bit sessions (<=12 Mpx, e.g. 4-way AirPlay tiles),
  //    dropping back to Soft=2 / Hard=3 when any session is 10-bit or total pixels exceed 12 Mpx.
  {
    unsigned softCap = 0u, hardCap = 0u;
    stream::sessionLimits(8294400ull, false, softCap, hardCap);
    CHECK(softCap == 5u && hardCap == 6u);
    stream::sessionLimits(12000000ull, false, softCap, hardCap);
    CHECK(softCap == 5u && hardCap == 6u);
    stream::sessionLimits(12000001ull, false, softCap, hardCap);
    CHECK(softCap == 2u && hardCap == 3u);
    stream::sessionLimits(2073600ull, true, softCap, hardCap);
    CHECK(softCap == 2u && hardCap == 3u);

    // 4-way AirPlay 1080p 8-bit (4x = 8.35 Mpx <= 12 Mpx) + 5th 1080p 8-bit (10.44 Mpx <= 12 Mpx) admitted;
    // 6th 1080p 8-bit pushes pixels to 12.53 Mpx (>12 Mpx -> heavy Hard=3) -> rejected (-12910).
    stream::SessionScheduler sched;
    const auto req1080 = makeReq(session::Codec::Avc, 1920u, 1080u, 8u, 8u);
    uint32_t s[6] = {};
    for (unsigned i = 0; i < 5u; ++i) {
      CHECK(sched.admit(req1080, 1000000ull + i * 1000ull, &s[i]) == stream::AdmitError::Ok && sched.start(s[i]));
    }
    CHECK(sched.activeDecoderCount() == 5u);
    CHECK(sched.admit(req1080, 2000000ull, &s[5]) == stream::AdmitError::OverBudget);

    // LRU eviction: busy / non-idle-drained slots must NOT be evicted.
    uint32_t vSid = 0;
    unsigned vSlot = 0;
    CHECK(!sched.findEvictVictim(req1080, 5000000ull, &vSid, &vSlot));

    // Repeated idle probes preserve the idle start. Activity resets it, then
    // repeated probes leave that new interval intact until the 500 ms threshold.
    sched.touch(s[1], 1001000ull, true);
    sched.touch(s[1], 1200000ull, true);
    sched.touch(s[1], 1310000ull, false);
    sched.touch(s[1], 1320000ull, true);
    sched.touch(s[2], 1002000ull, true);
    sched.touch(s[2], 1400000ull, true);
    CHECK(!sched.findEvictVictim(req1080, 1501999ull, &vSid, &vSlot));
    CHECK(sched.findEvictVictim(req1080, 1502000ull, &vSid, &vSlot));
    CHECK(vSid == s[2]);

    // Once the older session is closed, recent activity delays the next eviction.
    CHECK(sched.closing(vSid, false, &vSlot) == 0);
    sched.closed(vSlot, false);
    CHECK(!sched.findEvictVictim(req1080, 1819999ull, &vSid, &vSlot));
    CHECK(sched.findEvictVictim(req1080, 1820000ull, &vSid, &vSlot));
    CHECK(vSid == s[1]);

    // Re-admit 6th 1080p into the slot released above.
    CHECK(sched.admit(req1080, 2000000ull, &s[5]) == stream::AdmitError::Ok && sched.start(s[5]));
    CHECK(sched.activeDecoderCount() == 5u);

    // 6x 720p 8-bit lightweight tiles (~5.53 Mpx <= 12 Mpx): Soft=5 triggers soft eviction when idle,
    // Hard=6 admits all 6 concurrent busy tiles without overlapping ZC windows, 7th rejected!
    stream::SessionScheduler lightSched;
    const auto req720 = makeReq(session::Codec::Avc, 1280u, 720u, 8u, 8u);
    uint32_t t[7] = {};
    for (unsigned i = 0; i < 5u; ++i) {
      CHECK(!lightSched.needsSoftEviction(req720));
      CHECK(lightSched.admit(req720, 1000000ull + i * 1000ull, &t[i]) == stream::AdmitError::Ok && lightSched.start(t[i]));
    }
    CHECK(lightSched.needsSoftEviction(req720));
    // Soft eviction picks an idle-drained session >= 500 ms old once at Soft=5.
    lightSched.touch(t[0], 1000000ull, true);
    CHECK(lightSched.findSoftEvictVictim(req720, 1500000ull, &vSid, &vSlot) && vSid == t[0]);
    // If all 5 are busy (not idle), Hard=6 still admits the 6th tile directly; 7th is rejected.
    lightSched.touch(t[0], 1500000ull, false);
    CHECK(!lightSched.findSoftEvictVictim(req720, 2500000ull, &vSid, &vSlot));
    CHECK(lightSched.admit(req720, 2500000ull, &t[5]) == stream::AdmitError::Ok && lightSched.start(t[5]));
    CHECK(lightSched.activeDecoderCount() == 6u);
    CHECK(lightSched.admit(req720, 2500000ull, &t[6]) == stream::AdmitError::OverBudget);

    // Introducing a 10-bit session drops quota back to Soft=2 / Hard=3 (4th rejected).
    stream::SessionScheduler tenBitSched;
    const auto req720_10 = makeReq(session::Codec::Hevc, 1280u, 720u, 10u, 8u);
    uint32_t tb[4] = {};
    CHECK(tenBitSched.admit(req720_10, 1000000ull, &tb[0]) == stream::AdmitError::Ok && tenBitSched.start(tb[0]));
    CHECK(tenBitSched.admit(req720, 1000000ull, &tb[1]) == stream::AdmitError::Ok && tenBitSched.start(tb[1]));
    CHECK(tenBitSched.needsSoftEviction(req720)); // Soft=2 reached because slot 0 is 10-bit
    CHECK(tenBitSched.admit(req720, 1000000ull, &tb[2]) == stream::AdmitError::Ok && tenBitSched.start(tb[2]));
    CHECK(tenBitSched.admit(req720, 1000000ull, &tb[3]) == stream::AdmitError::OverBudget); // Hard=3 cap enforced

    // Soft-evict at Hard=6 where oldest idle-drained victim has held loans/zcSlots (busy):
    // must fall back to findEvictPlan(..., skipMask) to evict an alternate idle-drained victim
    // instead of falsely declining with -12910. Also verify multi-victim fallback skips busy slots.
    {
      stream::SessionScheduler fbSched;
      uint32_t sids[6] = {};
      unsigned slts[6] = {};
      for (unsigned i = 0; i < 6u; ++i) {
        CHECK(fbSched.admit(req720, 1000000ull + i * 1000ull, &sids[i], &slts[i]) == stream::AdmitError::Ok &&
              fbSched.start(sids[i]));
      }
      // Mark slots 0 (oldest), 1 (2nd oldest), 2 (3rd oldest) idle-drained >= 500ms;
      // simulate slot 0 & slot 1 holding external loans/zcSlots so only slot 2 is truly evictable.
      fbSched.touch(sids[0], 1000000ull, true);
      fbSched.touch(sids[1], 1001000ull, true);
      fbSched.touch(sids[2], 1002000ull, true);
      const uint64_t now = 2000000ull;
      const uint32_t extBusyMask = (1u << slts[0]) | (1u << slts[1]);

      uint32_t softSid = 0, admittedSid = 0;
      unsigned softSlot = 0, admittedSlot = 0;
      CHECK(fbSched.findSoftEvictVictim(req720, now, &softSid, &softSlot));
      CHECK(softSid == sids[0] && softSlot == slts[0]);

      // Mirror PianoVideo.cpp soft-evict -> direct admit -> findEvictPlan(skipMask) fallback loop.
      uint32_t skipMask = 0u;
      stream::AdmitError err = stream::AdmitError::OverBudget;
      auto runPlan = [&](const uint32_t *vSids, const unsigned *vSlots, unsigned count) {
        bool evicted = false;
        for (unsigned vi = 0; vi < count && err != stream::AdmitError::Ok; ++vi) {
          if (extBusyMask & (1u << vSlots[vi])) {
            skipMask |= (1u << vSlots[vi]);
            continue;
          }
          unsigned closedSlot = 0;
          CHECK(fbSched.closing(vSids[vi], false, &closedSlot) == 0);
          fbSched.closed(closedSlot, false);
          evicted = true;
          err = fbSched.admit(req720, now, &admittedSid, &admittedSlot);
        }
        return evicted;
      };
      runPlan(&softSid, &softSlot, 1u);
      CHECK(err == stream::AdmitError::OverBudget && skipMask == (1u << slts[0]));
      // Direct retry at Hard=6 still OverBudget; fallback findEvictPlan(..., skipMask) finds slot 1 (busy) then slot 2 (evicted)!
      err = fbSched.admit(req720, now, &admittedSid, &admittedSlot);
      CHECK(err == stream::AdmitError::OverBudget);
      for (unsigned round = 0; round < stream::kMaxDecoderSlots && err == stream::AdmitError::OverBudget; ++round) {
        uint32_t vSids[stream::kMaxDecoderSlots] = {};
        unsigned vSlots[stream::kMaxDecoderSlots] = {};
        unsigned fbCount = 0;
        if (!fbSched.findEvictPlan(req720, now, vSids, vSlots, &fbCount, skipMask) || fbCount == 0u) break;
        const uint32_t prevSkip = skipMask;
        const bool evicted = runPlan(vSids, vSlots, fbCount);
        if (err == stream::AdmitError::Ok || (skipMask == prevSkip && !evicted)) break;
      }
      CHECK(err == stream::AdmitError::Ok && fbSched.start(admittedSid));
      CHECK(admittedSlot == slts[2] && fbSched.activeDecoderCount() == 6u);
      CHECK(fbSched.owns(sids[0]) && fbSched.owns(sids[1]) && !fbSched.owns(sids[2]));

      // Multi-victim fallback with skipMask: 4 idle-drained 720p slots where oldest (slot 0) is busy;
      // admitting a 10-bit session (Hard=3) must skip slot 0 and evict 3 truly idle slots.
      fbSched.touch(sids[3], 1003000ull, true);
      fbSched.touch(sids[4], 1004000ull, true);
      fbSched.touch(sids[5], 1005000ull, true);
      fbSched.touch(admittedSid, 1006000ull, true);
      uint32_t mvSids[stream::kMaxDecoderSlots] = {};
      unsigned mvSlots[stream::kMaxDecoderSlots] = {};
      unsigned mvCount = 0;
      CHECK(fbSched.findEvictPlan(req720_10, 3000000ull, mvSids, mvSlots, &mvCount, extBusyMask));
      CHECK(mvCount == 4u); // 6 active -> must free 4 to leave 2 + 1 new = Hard=3
      for (unsigned i = 0; i < mvCount; ++i) {
        CHECK((extBusyMask & (1u << mvSlots[i])) == 0u);
        unsigned cs = 0;
        CHECK(fbSched.closing(mvSids[i], false, &cs) == 0);
        fbSched.closed(cs, false);
      }
      uint32_t tenBitSid = 0;
      CHECK(fbSched.admit(req720_10, 3000000ull, &tenBitSid) == stream::AdmitError::Ok);
      CHECK(fbSched.activeDecoderCount() == 3u);
    }
  }

  // 3. Dual 4K explicitly rejected with -12910 (pad8pro 874365c1 rule).
  {
    stream::SessionScheduler sched;
    const auto req4k = makeReq(session::Codec::Av1, 3840u, 2160u, 10u, 11u);
    uint32_t s0 = 0, s1 = 0;
    CHECK(sched.admit(req4k, 1000000ull, &s0) == stream::AdmitError::Ok && sched.start(s0));
    const auto errDual4k = sched.admit(req4k, 1000000ull, &s1);
    CHECK(errDual4k == stream::AdmitError::OverBudget && int(errDual4k) == -12910);
  }

  // 4. Multi-victim eviction for 8K30: evict ALL idle-drained sessions oldest-first until admit() succeeds.
  {
    stream::SessionScheduler sched;
    const auto req1080 = makeReq(session::Codec::Avc, 1920u, 1080u, 8u, 8u);
    const auto req8k = makeReq(session::Codec::Hevc, 7680u, 4320u, 8u, 8u);
    uint32_t s[3] = {}, s8k = 0;
    for (unsigned i = 0; i < 3; ++i)
      CHECK(sched.admit(req1080, 1000000ull, &s[i]) == stream::AdmitError::Ok && sched.start(s[i]));
    CHECK(sched.admit(req8k, 2000000ull, &s8k) == stream::AdmitError::OverBudget);

    uint32_t vSids[stream::kMaxDecoderSlots] = {};
    unsigned vSlots[stream::kMaxDecoderSlots] = {};
    unsigned vCount = 0;
    // Only 2 of 3 idle-drained -> cannot evict to fit 8K30; plan must return false.
    sched.touch(s[0], 1000000ull, true);
    sched.touch(s[1], 1002000ull, true);
    CHECK(!sched.findEvictPlan(req8k, 2000000ull, vSids, vSlots, &vCount));
    CHECK(vCount == 0u);

    // All 3 idle-drained >= 500ms -> plan returns all 3 ordered oldest-first (s[2] oldest, then s[0], s[1]).
    sched.touch(s[2], 999000ull, true);
    CHECK(sched.findEvictPlan(req8k, 2000000ull, vSids, vSlots, &vCount));
    CHECK(vCount == 3u && vSids[0] == s[2] && vSids[1] == s[0] && vSids[2] == s[1]);
    for (unsigned i = 0; i < vCount; ++i) {
      unsigned closedSlot = 0;
      CHECK(sched.closing(vSids[i], false, &closedSlot) == 0);
      sched.closed(closedSlot, false);
    }
    CHECK(sched.admit(req8k, 2000000ull, &s8k) == stream::AdmitError::Ok && sched.start(s8k));
    CHECK(sched.activeDecoderCount() == 1u && sched.has8K());
  }

  // 4. 8K exclusive & encoder mutual exclusion & quarantine.
  {
    stream::SessionScheduler sched;
    const auto req8k = makeReq(session::Codec::Hevc, 7680u, 4320u, 8u, 8u);
    const auto req1080 = makeReq(session::Codec::Avc, 1920u, 1080u, 8u, 8u);
    uint32_t s8k = 0, sOther = 0, encSid = 0;
    unsigned s8kSlot = 0;
    CHECK(sched.admit(req8k, 1000000ull, &s8k, &s8kSlot) == stream::AdmitError::Ok && sched.start(s8k));
    CHECK(sched.admit(req1080, 1000000ull, &sOther) == stream::AdmitError::OverBudget);
    CHECK(sched.acquireEncoder(&encSid) == int(stream::AdmitError::OverBudget));
    CHECK(sched.closing(s8k, false, &s8kSlot) == 0);
    sched.closed(s8kSlot, false);

    CHECK(sched.acquireEncoder(&encSid) == 0 && sched.startEncoder(encSid));
    CHECK(sched.admit(req1080, 1000000ull, &sOther) == stream::AdmitError::OverBudget);
    CHECK(sched.closingEncoder(encSid, false) == 0);
    sched.closedEncoder(false);

    sched.quarantine();
    CHECK(sched.isQuarantined());
    CHECK(sched.admit(req1080, 1000000ull, &sOther) == stream::AdmitError::Quarantined);
    sched = stream::SessionScheduler{};
    CHECK(sched.admit(req1080, 1000000ull, &sOther) == stream::AdmitError::Ok);
  }
}

void testIdleWorkerRetirement()
{
  using Lease = stream::DecoderLease;
  const auto heavy = makeReq(session::Codec::Hevc, 3840u, 2160u, 10u, 12u);
  const uint64_t ack = 1000000u;
  const uint64_t reclaim = ack + 517000u;
  // The observed second Main10 session was reclaimed 517 ms after its
  // picture reply. Its worker woke after slot 0 had a different decoder.
  for (int status : {0, -22, -17}) {
    stream::SessionScheduler sched;
    sched.sessionSerial = 1;
    uint32_t sid = 0, next = 0, victim = 0;
    unsigned slot = 0, target = 0;
    CHECK(sched.admit(heavy, ack, &sid, &slot) == stream::AdmitError::Ok);
    CHECK(sid == 0x56360002 && sched.start(sid));
    Lease owner{sid};
    sched.updateWired(sid, 341u << 20);
    CHECK(sched.workerActivity(sid, owner, ack, true));
    CHECK(!sched.findEvictVictim(heavy, ack + 285000u, &victim, &target));
    CHECK(!sched.claimEviction(slot, sid, ack + 499999u, false));
    CHECK(sched.findEvictVictim(heavy, reclaim, &victim, &target));
    CHECK(victim == sid && target == slot);
    CHECK(!sched.claimEviction(slot, sid, reclaim, true)); // still loaned
    CHECK(!sched.claimEviction(slot, sid + 1, reclaim, false));
    CHECK(sched.claimEviction(slot, sid, reclaim, false) == &owner);
    CHECK(!owner.retired(sid) && owner.consume(sid) == -22);
    CHECK(!sched.workerActivity(sid, owner, reclaim, false)); // work arrived too late
    CHECK(!sched.claimEviction(slot, sid, reclaim, false));
    CHECK(sched.closing(sid, false) == 0);
    sched.closed(slot, false);
    sched.finishEviction(owner, status);
    CHECK(sched.admit(heavy, reclaim + 82000u, &next, &target) == stream::AdmitError::Ok);
    CHECK(target == slot && next == sid + 1 && sched.start(next));
    CHECK(owner.retired(sid) && !owner.retired(next) && owner.consume(next) == -22);
    CHECK(sched.findSlot(sid) == -1 && sched.owns(next));
    CHECK(owner.consume(sid) == status && owner.phase == Lease::Consumed);
    CHECK(owner.consume(sid) == -22 && sched.owns(next));
  }

  // The opposite lock ordering cancels the plan before the new frame
  // becomes visible. A busy native close must not report a retirement.
  stream::SessionScheduler sched;
  uint32_t sid = 0, other = 0;
  unsigned slot = 0;
  const auto light = makeReq(session::Codec::Avc, 1280u, 720u, 8u, 8u);
  CHECK(sched.admit(light, ack, &sid, &slot) == stream::AdmitError::Ok && sched.start(sid));
  Lease worker{sid}, foreign{sid};
  CHECK(sched.workerActivity(sid, worker, ack, true));
  CHECK(!sched.workerActivity(sid, foreign, reclaim, false));
  CHECK(sched.workerActivity(sid, worker, reclaim, false));
  CHECK(!sched.claimEviction(slot, sid, reclaim, false));
  CHECK(sched.workerActivity(sid, worker, reclaim, true));
  CHECK(sched.claimEviction(slot, sid, reclaim + 500000, false) == &worker);
  CHECK(sched.closing(sid, true) == -16);
  sched.finishEviction(worker, -16);
  CHECK(worker.owns(sid) && !worker.retired(sid) && !sched.slots[slot].idleOwner);
  sched.sessionSerial = 0xffffu;
  CHECK(sched.admit(light, reclaim, &other) == stream::AdmitError::Ok && other != sid);
  CHECK(sched.workerActivity(sid, worker, reclaim, true));
  CHECK(sched.claimEviction(slot, sid, reclaim + 500000, false) == &worker);
  CHECK(sched.closing(sid, false) == 0);
  sched.closed(slot, false);
  // Force an immediate serial wrap before delivery to the old owner.
  sched.sessionSerial = 0xffffu;
  uint32_t replacement = 0;
  CHECK(sched.admit(light, reclaim, &replacement) == stream::AdmitError::Ok && replacement == sid);
  sched.finishEviction(worker, 0);
  CHECK(!sched.workerActivity(sid, worker, reclaim, false));
  CHECK(worker.consume(sid) == 0 && sched.start(replacement));
  CHECK(sched.owns(replacement) && sched.owns(other));
}

void testSmmuSlicesAndMuyuHoles()
{
  const unsigned tablePages = vsmmu::kMaxSessionTablePages;
  std::vector<uint64_t> words(tablePages * 512u, 0);
  std::vector<uint64_t> uc(vsmmu::kUcPages);
  std::vector<uint64_t> tablePas(tablePages);
  for (unsigned i = 0; i < vsmmu::kUcPages; ++i)
    uc[i] = 0x8d0000000ull + uint64_t(i) * 4096ull;
  for (unsigned i = 0; i < tablePages; ++i)
    tablePas[i] = 0x8e0000000ull + uint64_t(i) * 4096ull;

  vsmmu::Tables t{words.data(), tablePas[0], tablePages, tablePas.data()};
  const uint64_t scratchPa = 0x8e8000000ull;
  CHECK(vsmmu::build(t, uc.data(), unsigned(uc.size()), scratchPa));

  // Build two non-overlapping 64 MiB Arena slices on the shared page table + distinct low ZC windows.
  session::Layout l0, l1;
  CHECK(l0.init() && l0.setBase(session::kArenaBase, session::kArenaBytes));
  CHECK(l1.init() && l1.setBase(session::kArenaBase + session::kArenaBytes, session::kArenaBytes));
  std::vector<uint64_t> p0(session::kArenaPages), p1(session::kArenaPages);
  for (unsigned i = 0; i < session::kArenaPages; ++i) {
    p0[i] = 0x900000000ull + uint64_t(i) * 4096ull;
    p1[i] = 0x920000000ull + uint64_t(i) * 4096ull;
  }
  unsigned nextPage = vsmmu::kTablePages;
  CHECK(session::mapArenaSlice(t, nextPage, l0, p0.data()));
  CHECK(session::mapArenaSlice(t, nextPage, l1, p1.data()));
  CHECK(vsmmu::walk(t, l0.buf[0].iova()) == p0[l0.buf[0].off / 4096u]);
  CHECK(vsmmu::walk(t, l1.buf[0].iova()) == p1[l1.buf[0].off / 4096u]);

  // Distinct low ZC windows (16 pages each) must not interfere when rewritten/restored.
  uint64_t zcP0[4], zcP1[4];
  for (unsigned i = 0; i < 4; ++i) {
    zcP0[i] = 0x940000000ull + i * 4096ull;
    zcP1[i] = 0x950000000ull + i * 4096ull;
  }
  const uint32_t zcBase0 = vsmmu::zcWindowSlotIova(vsmmu::kZcMultiLowBase, vsmmu::kZcSlotStride1080p, 0);
  const uint32_t zcBase1 = vsmmu::zcWindowSlotIova(vsmmu::kZcMultiLowBase + 16u * vsmmu::kZcSlotStride1080p,
                                                  vsmmu::kZcSlotStride1080p, 0);
  CHECK(vsmmu::rewriteL3Leaves(t, nextPage, zcBase0, zcP0, 4u));
  CHECK(vsmmu::rewriteL3Leaves(t, nextPage, zcBase1, zcP1, 4u));
  CHECK(vsmmu::walk(t, zcBase0) == zcP0[0]);
  CHECK(vsmmu::walk(t, zcBase1) == zcP1[0]);
  CHECK(vsmmu::restoreL3Leaves(t, zcBase0, 4u, nullptr));
  CHECK(vsmmu::walk(t, zcBase0) == 0ull);
  CHECK(vsmmu::walk(t, zcBase1) == zcP1[0]);
  CHECK(vsmmu::restoreL3Leaves(t, zcBase1, 4u, nullptr));

  // Unmapping slice 0 must leave slice 1 L3 entries intact.
  CHECK(session::unmapArenaSlice(t, l0));
  CHECK(vsmmu::walk(t, l0.buf[0].iova()) == 0ull);
  CHECK(vsmmu::walk(t, l1.buf[0].iova()) == p1[l1.buf[0].off / 4096u]);

  // Verify muyu's 3 high-RAM non-granted holes are strictly rejected by mapArenaSlice.
  const uint64_t holes[3] = {0x800000000ull, 0x87b700000ull, 0x8be400000ull};
  for (uint64_t hole : holes) {
    CHECK(!isXnuDramPage(hole));
    const uint64_t saved = p1[0];
    p1[0] = hole;
    CHECK(!session::mapArenaSlice(t, nextPage, l1, p1.data()));
    p1[0] = saved;
  }
}

struct SharedMultiPeer {
  struct Hw {
    uint64_t clock = 1000000ull;
    void barrier() {}
    void stage(int, const char *) {}
    void sleepMs(unsigned ms) { clock += uint64_t(ms) * 1000ull; }
    uint64_t nowUs() { return clock; }
    void note(const char *, ...) {}
    void hashActive(const volatile uint8_t *, char h[65]) { std::memset(h, '0', 64); h[64] = 0; }
    void hashActive(const volatile uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, char h[65]) {
      std::memset(h, '0', 64); h[64] = 0;
    }
  } hw;
  struct Ops {
    uint32_t rd(uint64_t) { return 0u; }
  } ops;
  vsmmu::Plan plan;
  hfi::Mem mem;
  hfi::Ids ids;
  uint32_t tx[hfi::kBufferWords] = {}, rx[hfi::kBufferWords] = {};
  struct { volatile uint8_t *arena = nullptr; } dma;
  struct { uint32_t fsr = 0; } rep;
  unsigned watchdogSamples = 0, watchdogSeen = 0, rxEvents = 0;

  struct CapturedProps {
    uint32_t colorFmt = 0;
    uint32_t strideScan[2] = {};
    uint32_t ubwcQuad[4] = {};
    bool hasUbwcQuad = false;
    uint32_t stage = 0;
    uint32_t pipe = 0;
    uint32_t av1ComvCount = 0;
    bool sawSignalColorInfo = false;
    uint32_t persistCap = 0;
    std::vector<uint32_t> scratchTypes;
    bool opened = false;
  };
  CapturedProps cap[stream::kMaxDecoderSlots];
  std::vector<uint32_t> uc;

  SharedMultiPeer() : uc(kUcBytes / 4u) {
    mem.uc = uc.data();
    hfi::initQueues(mem);
    plan.bank = 3;
    plan.pages = vsmmu::kMaxSessionTablePages;
  }

  static int findSlot(uint32_t sid) {
    return (sid >= 0x56360001u && sid <= 0x56360000u + stream::kMaxDecoderSlots) ? int(sid - 0x56360001u) : -1;
  }
  void packetTrace(const char *, unsigned, const uint32_t *, unsigned) {}
  void drainDebug() {}
  int send(unsigned bytes, const char *) {
    CHECK(hfi::write(mem, hfi::kCmdq, tx, bytes, [] {}) == 0);
    uint32_t data[hfi::kBufferWords] = {}, sz = 0;
    CHECK(hfi::read(mem, hfi::kCmdq, data, sizeof data, &sz, [] {}) == 0);
    const uint32_t *p = data + 8;
    const uint32_t type = p[1];
    int idx = (type == 0x01000003u) ? findSlot(p[8]) : findSlot(data[1]);
    CHECK(idx >= 0 && idx < int(stream::kMaxDecoderSlots));
    auto &c = cap[idx];
    if (type == 0x01000003u) c.opened = true;
    else if (type == 0x03000101u) c.colorFmt = p[8];
    else if (type == 0x03000104u && p[0] >= 40) { c.strideScan[0] = p[8]; c.strideScan[1] = p[9]; }
    else if (type == 0x03000190u && p[0] >= 48) {
      c.hasUbwcQuad = true;
      for (int k = 0; k < 4; ++k) c.ubwcQuad[k] = p[8 + k];
    }
    else if (type == 0x0300010au) c.stage = p[8];
    else if (type == 0x0300010bu) c.pipe = p[8];
    else if (type == 0x03000193u) c.av1ComvCount = p[8];
    else if (type == 0x03000155u) c.sawSignalColorInfo = true;
    else if (type == 0x01000009u && (p[2] & 1u) == 0u) {
      if (p[8] == session::Persist) c.persistCap = p[13];
      if (p[8] == session::Bin || p[8] == session::Comv || p[8] == session::NonComv ||
          p[8] == session::Line || p[8] == session::Partial)
        c.scratchTypes.push_back(p[8]);
    }
    return 0;
  }
};

std::vector<uint32_t> makePkt(uint32_t type, uint32_t flags, uint32_t port, const std::vector<uint32_t> &payload = {})
{
  std::vector<uint32_t> p = {uint32_t(32 + 4 * payload.size()), type, flags, uint32_t(payload.size() ? 1 : 0), port, 0xaaaa, 0, 0};
  p.insert(p.end(), payload.begin(), payload.end());
  return p;
}

void pushMsg(hfi::Mem &mem, uint32_t sid, const std::vector<std::vector<uint32_t>> &pkts)
{
  std::vector<uint32_t> b = {32, sid, 0xbbbb, 0, 0, 0, 0, uint32_t(pkts.size())};
  for (const auto &p : pkts) b.insert(b.end(), p.begin(), p.end());
  b[0] = uint32_t(4 * b.size());
  CHECK(hfi::write(mem, hfi::kMsgq, b.data(), b[0], [] {}) == 0);
}

void testCancelledOutputsAndJoinedOwner()
{
  auto peer = std::make_unique<SharedMultiPeer>();
  session::Layout layout{};
  auto tx = std::make_unique<session::SelfTest<SharedMultiPeer>>(*peer, layout);
  tx->streaming = true;
  tx->outputHead = stream::Credits - 2;
  const auto picture = [&](unsigned slot, uint64_t token) {
    CHECK(tx->ledger.accept(token) && tx->ledger.submit(token, 0) && tx->ledger.ebd(0));
    CHECK(tx->ledger.pictureZc(token, slot));
    tx->zcSlots[slot].mapped = tx->zcSlots[slot].held = true;
    tx->outputs[(tx->outputHead + tx->outputCount++) % stream::Credits] = {token, slot, 0, true};
  };
  picture(1, 111);
  picture(2, 222);
  picture(3, 333);
  picture(4, 444);
  picture(5, 555);
  session::SelfTest<SharedMultiPeer>::OutputFrame loan;
  CHECK(tx->popOutput(loan) && loan.index == 1);
  tx->outputs[0].token = 999; // stale slot 3 token
  tx->zcSlots[4].queued = true; // owned by hardware
  tx->outputs[3] = {600, ~0u, 0, false}; // no-output marker
  tx->outputs[4] = {700, stream::ZcSlots, 0, true};
  tx->outputCount += 2;
  CHECK(!stream::cancelQueuedZc(*tx) && tx->outputCount == 6);
  tx->cleanup = true;
  CHECK(stream::cancelQueuedZc(*tx) == 2 && tx->outputCount == 4);
  CHECK(!stream::cancelQueuedZc(*tx) && tx->ledger.retired == 2);
  CHECK(tx->zcSlots[1].held && tx->ledger.zcHeld[1] && tx->ledger.zcToken[1] == 111);
  CHECK(!tx->zcSlots[2].held && !tx->zcSlots[5].held && !tx->ledger.zcHeld[5]);
  CHECK(tx->zcSlots[3].held && tx->zcSlots[4].held && tx->ledger.pending == 3);
  CHECK(tx->releaseOutput(loan.index, loan.token, true) == 0);
  for (uint64_t t : {999u, 444u, 600u, 700u}) CHECK(tx->popOutput(loan) && loan.token == t);

  stream::SessionScheduler sched;
  stream::DetachedDecoders ready;
  unsigned disposed = 0;
  const auto req = makeReq(session::Codec::Hevc, 320, 240, 8, 8);
  uint32_t sid = 0;
  unsigned slot = 0;
  CHECK(sched.admit(req, 1, &sid, &slot) == stream::AdmitError::Ok && sched.start(sid));
  stream::DecoderLease owner{sid};
  CHECK(sched.closing(sid, true) == -16 && !sched.quarantineJoined(slot, owner));
  owner.pinned = true;
  CHECK(sched.quarantineJoined(slot, owner) && !sched.quarantineJoined(slot, owner));
  CHECK(sched.quarantined && !sched.liveDecoderCount() && sched.poisonedDecoderCount() == 1);
  CHECK(!sched.recoverFromQuarantine(false) && !ready.take());
  CHECK(sched.recoverFromQuarantine(true));
  ready.afterDetach(&owner);
  CHECK(!ready.take()); // native detach before the worker joined
  stream::DecoderLease second{};
  for (auto *ticket : {&owner, &second}) {
    ticket->joined = &disposed;
    ticket->dispose = [](void *ctx) { ++*static_cast<unsigned *>(ctx); };
    ready.afterDetach(ticket);
  }
  auto *list = ready.take();
  CHECK(!disposed && !ready.take());
  stream::DetachedDecoders::release(list);
  CHECK(disposed == 2);
}

void testSharedDispatcherAndHfiProperties()
{
  auto peer = std::make_unique<SharedMultiPeer>();
  session::ResponseDispatcher<SharedMultiPeer> disp;
  unsigned wakeCount = 0;
  disp.wakeFn = [](void *ctx) { ++(*static_cast<unsigned *>(ctx)); };
  disp.wakeCtx = &wakeCount;

  // Allocate small 16 MiB layouts (enough metadata for open + initial props, while using real 10-bit/VP9/AV1 PSC paths).
  std::vector<uint8_t> arena0(32u << 20, 0), arena1(32u << 20, 0), arena2(32u << 20, 0);
  session::Layout l0, l1, l2;
  CHECK(l0.init(session::Codec::Hevc, 1920u, 1080u, 8u, 0, 0, true, true));
  CHECK(l1.init(session::Codec::Av1, 1920u, 1080u, 11u, 0, 0, true, true));
  CHECK(l2.init(session::Codec::Vp9, 1920u, 1080u, 8u, 0, 0, true, true));
  const uint32_t ap0 = session::alignUp(l0.arenaBytes, 2u << 20);
  const uint32_t ap1 = session::alignUp(l1.arenaBytes, 2u << 20);
  const uint32_t ap2 = session::alignUp(l2.arenaBytes, 2u << 20);
  CHECK(l0.setBase(session::kArenaBase, ap0));
  CHECK(l1.setBase(session::kArenaBase + ap0, ap1));
  CHECK(l2.setBase(session::kArenaBase + ap0 + ap1, ap2));

  auto s0 = std::make_unique<session::SelfTest<SharedMultiPeer>>(*peer, l0);
  auto s1 = std::make_unique<session::SelfTest<SharedMultiPeer>>(*peer, l1);
  auto s2 = std::make_unique<session::SelfTest<SharedMultiPeer>>(*peer, l2);
  s0->sessionId = 0x56360001u; s0->dmaArena = arena0.data();
  s1->sessionId = 0x56360002u; s1->dmaArena = arena1.data();
  s2->sessionId = 0x56360003u; s2->dmaArena = arena2.data();
  s0->codec = session::Codec::Hevc; s0->expectedBitDepth = 10u; s0->expectedCodedW = 1920u; s0->expectedCodedH = 1080u;
  s1->codec = session::Codec::Av1;  s1->expectedBitDepth = 10u; s1->expectedCodedW = 1920u; s1->expectedCodedH = 1080u;
  s2->codec = session::Codec::Vp9;  s2->expectedBitDepth = 10u; s2->expectedCodedW = 1920u; s2->expectedCodedH = 1080u;

  bool s0Reclaimed = false;
  s0->scratch0ReclaimCtx = &s0Reclaimed;
  s0->scratch0ReclaimFn = [](void *ctx) { *static_cast<bool *>(ctx) = true; return true; };

  CHECK(disp.attach(0, *s0) && disp.attach(1, *s1) && disp.attach(2, *s2));

  // Verify initial OPEN + properties for each session (VP9 must omit 0x03000155 and use 2 scratch buffers + 9268992 Persist).
  CHECK(s0->psc.n == 4u && s1->psc.n == 4u);
  s0->psc.n = 8u; s1->psc.n = 11u; s2->psc.n = 8u;
  CHECK(s0->tx(session::Open, 3, 0, 1, &s0->sessionId, 1, true) == 0);
  CHECK(s0->property(0x0300010a, session::decoderStage(1920u, 1080u), 0) == 0);
  CHECK(s0->property(0x0300010b, kVppPipes, 0) == 0);
  CHECK(peer->cap[0].opened && peer->cap[0].stage == 2u && peer->cap[0].pipe == 2u);
  CHECK(session::decoderStage(640u, 360u) == 1u && session::decoderStage(1920u, 1080u) == 2u);

  CHECK(s1->tx(session::Open, 3, 0, 1, &s1->sessionId, 1, true) == 0);
  CHECK(s1->property(0x03000101, 3u, 2, 9) == 0); // P010 = 3
  CHECK(s1->pair(0x03000104, ((session::p010Stride(1920u) / 2u) << 16) | 1088u,
                             ((session::p010Stride(1920u) / 2u) << 16) | 544u, 2) == 0);
  CHECK(s1->property(0x03000193, 11u, 1) == 0);
  CHECK(peer->cap[1].colorFmt == 3u);
  CHECK((peer->cap[1].strideScan[0] >> 16) == 1920u); // pixel stride, NOT 3840 byte stride
  CHECK(!peer->cap[1].hasUbwcQuad && peer->cap[1].av1ComvCount == 11u);

  // Verify VP9 persist size + only 2 scratch buffers (Bin + Line) in Layout and omission of 0x03000155.
  CHECK(session::persistBytes(session::Codec::Vp9, 1920u, 1080u) == 9268992u);
  CHECK(session::persistBytes(session::Codec::Av1, 1920u, 1080u) == 1865728u);
  unsigned vp9ScratchSet0 = 0;
  for (unsigned i = 0; i < l2.used; ++i)
    if (l2.buf[i].port == 1 && l2.buf[i].index == 0 && l2.buf[i].type != session::Bitstream) ++vp9ScratchSet0;
  CHECK(vp9ScratchSet0 == 2u);
  CHECK(!peer->cap[2].sawSignalColorInfo);

  // Session-local error routed via slot 0 pump must fault ONLY slot 1 and wake Peer while returning 0 from slot 0 pump!
  pushMsg(peer->mem, s1->sessionId, {makePkt(0x04000001u, 4u, 1u)});
  CHECK(s0->pump() == 0);
  CHECK(s0->r.error == 0 && s2->r.error == 0 && s1->r.error == kErrHfi && wakeCount == 1u);

  // Stale packet for closed/detached slot 2 must drop silently (rc == 0) unless core-global system error.
  s2->r.closed = true;
  disp.detach(*s2);
  pushMsg(peer->mem, s2->sessionId, {makePkt(0x01000005u, 1u, 1u)});
  CHECK(s0->pump() == 0);

  // Core-global system error on stale/unmatched session must propagate kErrSysError.
  pushMsg(peer->mem, s2->sessionId, {makePkt(0x05000001u, 8u, 0u)});
  CHECK(s0->pump() == kErrSysError);

  disp.detach(*s0);
  disp.detach(*s1);
  // Exercise scratch0ReclaimFn callback contract directly.
  CHECK(s0->scratch0ReclaimFn(s0->scratch0ReclaimCtx) && s0Reclaimed);
}

void testIrisTp10AndAv1Capacity()
{
  // Exact arithmetic ALIGN_UP(w, 192) (replaces buggy non-power-of-2 bitmask (w + 191u) & ~191u).
  CHECK(session::irisTp10Width(1280u) == 1344u && (1344u % 192u) == 0u);
  CHECK(session::irisTp10Width(1920u) == 1920u && (1920u % 192u) == 0u);
  CHECK(session::irisTp10Width(1984u) == 2112u && (2112u % 192u) == 0u);
  CHECK(session::irisTp10Width(2048u) == 2112u && (2112u % 192u) == 0u);
  CHECK(session::irisTp10Width(3840u) == 3840u && (3840u % 192u) == 0u);
  CHECK(session::irisTp10Width(4096u) == 4224u && (4224u % 192u) == 0u);
  CHECK(session::irisTp10Width(7680u) == 7680u && (7680u % 192u) == 0u);
  CHECK(session::irisTp10WidestWidth(2048u) >= session::irisTp10Width(1984u));
  CHECK(session::irisTp10WidestWidth(4096u) == session::irisTp10Width(4096u));
  CHECK(session::partialBytesFor(session::Codec::Av1, 2048u, 1080u, true) >=
        session::partialBytesFor(session::Codec::Av1, 1984u, 1080u, false));
  CHECK(session::partialBytesFor(session::Codec::Vp9, 3840u, 2160u, true) == 0u);
  // VideoGeometry.h and VideoBuffers.h agree on 10-bit dpbCap for every codec.
  for (session::Codec c : {session::Codec::Avc, session::Codec::Hevc, session::Codec::Av1}) {
    const uint32_t dims[4][2] = {{1280u, 720u}, {1920u, 1080u}, {3840u, 2160u}, {4096u, 2160u}};
    for (const auto &d : dims) {
      const unsigned n = (c == session::Codec::Av1) ? 11u : 8u;
      const auto g = geometry::compute({c, d[0], d[1], 10u, n, true, 0u});
      CHECK(g.valid);
      auto lay = std::make_unique<session::Layout>();
      CHECK(lay->init(c, g.codedW, g.codedH, g.dpbCount, 0u, 0u, true, true, true));
      CHECK(g.dpbCap == lay->dpbCap);
    }
  }
  // 4K AV1 Main10 N=11 fits within 448 MiB Direct Output cap thanks to Persist=1865728 + exact COMV.
  const auto pAv1_4k = geometry::compute({session::Codec::Av1, 3840u, 2160u, 10u, 11u, true, 0u});
  CHECK(pAv1_4k.valid && pAv1_4k.dpbCount == 11u && pAv1_4k.peakWiredBytes <= geometry::kMuyuDirectSessionCapBytes);
}

void testVtSurfaceLruLifecycle()
{
  vtsurface::LruCache<16u> cache;
  cache.ensureRootOpen();

  // Simulate 1000 frames churning across 64 surface IDs, pinning busy ZC slots + testing stale ID reuse.
  int busySlot = -1;
  auto unmapFn = [](unsigned) { return true; };
  auto isBusyFn = [&](unsigned idx) { return int(idx) == busySlot; };

  for (uint32_t frame = 0; frame < 1000u; ++frame) {
    const uint32_t sid = 1000u + ((frame < 500u) ? (frame % 24u) : (frame % 12u));
    const uint64_t handleKey = 0x100000ull + sid;
    const uint64_t memKey = (frame < 500u || (frame % 36u < 12u)) ? (0x2000000ull + sid) : (0x9000000ull + frame);
    const int hit = cache.findHit(sid, handleKey, memKey, 16u << 20);
    if (hit >= 0) {
      busySlot = hit;
      continue;
    }
    const int idx = cache.insert(sid, handleKey, memKey, 16u << 20, busySlot, unmapFn, isBusyFn);
    CHECK(idx >= 0 && idx != busySlot);
    cache.markZcMapped(unsigned(idx));
    busySlot = idx;
    // Confirm busy slot is never evicted while marked busy.
    CHECK(cache.slots[busySlot].occupied);
  }

  CHECK(cache.acct.busySkips > 0u);
  CHECK(cache.acct.staleEvicts > 0u);
  cache.closeAll(true, unmapFn);
  cache.closeRoot();
  CHECK(cache.acct.balanced());
  CHECK(cache.acct.rootOpens == cache.acct.rootCloses);
  CHECK(cache.acct.surfRetains == cache.acct.surfReleases);
  CHECK(cache.acct.memPrepares == cache.acct.memCompletes);
  CHECK(cache.acct.mapsCreated == cache.acct.mapsReleased);
  CHECK(cache.acct.zcMaps == cache.acct.zcUnmaps);
}

void testNoshowRecyclingVp9AndAv1()
{
  // Clean-room test of HFI_GEN2_PICTURE_NOSHOW (0x40) mechanism from QcomIris PR #3 / d037ff9:
  // hidden reference frames (empty, non-empty, NOSHOW|I, NOSHOW+RO, NOSHOW+LAST) recycle without error,
  // while real corruption (DATA_CORRUPT) still flags an error.
  struct FakeHw {
    void note(const char *, ...) {}
    void barrier() {}
    uint64_t nowUs() const { return 1000000ull; }
    void hashActive(const volatile uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, char out[65]) {
      memset(out, '0', 64); out[64] = 0;
    }
  };
  struct FakeCore {
    FakeHw hw;
    struct { uint8_t *arena = nullptr; } dma;
    struct { void wr(uint64_t, uint32_t) {} } ops;
    struct { uint32_t ld(uint32_t) const { return 0; } } mem;
    struct { uint32_t irq = 0; } hwState;
    struct {
      uint32_t q[4] = {};
      void write(uint32_t, uint32_t) {}
    } ring;
    uint32_t tx[256] = {};
    hfi::Ids ids;
    int send(uint32_t, const char *) { return 0; }
    void drainDebug() {}
  };

  for (session::Codec codec : {session::Codec::Vp9, session::Codec::Av1}) {
    FakeCore core;
    session::Layout layout;
    CHECK(layout.init(codec, 320u, 240u, 4u, 0u, 0u, false, false, false));
    std::vector<uint8_t> arena(layout.arenaBytes, 0);
    core.dma.arena = arena.data();

    session::SelfTest<FakeCore> tx(core, layout);
    tx.streaming = true;
    tx.codec = codec;
    tx.sessionId = 0x56360001u;
    tx.rawStarted = true;
    tx.psc.resolution = (320u << 16) | 240u;
    tx.psc.depth = 0x00080008u;
    const uint32_t rawNeed = session::nv12Bytes(320u, 240u);

    auto makeBufMsg = [&](uint32_t idx, uint32_t dataSize, uint32_t flags, uint32_t pic, bool corrupt) {
      auto *rb = layout.find(session::Raw, idx);
      CHECK(rb != nullptr);
      rb->queued = true;
      rb->size = rb->capacity;
      std::vector<uint32_t> pkt(8, 0);
      pkt[1] = tx.sessionId;
      pkt[2] = 1;
      auto pushPkt = [&](uint32_t type, uint32_t port, uint32_t pInfo, const uint32_t *payload, unsigned words) {
        const uint32_t sz = (8u + words) * 4u;
        pkt.push_back(sz); pkt.push_back(type); pkt.push_back(0); pkt.push_back(pInfo);
        pkt.push_back(port); pkt.push_back(0); pkt.push_back(0); pkt.push_back(0);
        for (unsigned i = 0; i < words; ++i) pkt.push_back(payload[i]);
        ++pkt[7];
      };
      if (corrupt) pushPkt(0x05000001u, 2u, 0u, nullptr, 0u);
      pushPkt(0x03000162u, 2u, 1u, &pic, 1u);
      const uint32_t buf[16] = {session::Raw, idx, rb->iova(), 0, 0, rb->size, 0, dataSize, 42, 0, flags, 0, 0, 0, 0, 0};
      pushPkt(session::Buffers, 2u, 5u, buf, 16u);
      pkt[0] = uint32_t(pkt.size() * 4u);
      return pkt;
    };

    // 1. Non-empty NOSHOW | I -> recycled, no error, no output emitted.
    auto m1 = makeBufMsg(0, rawNeed, 0u, session::kPictureNoshow | 1u, false);
    CHECK(tx.receive(m1.data(), m1[0]) == 0 && !tx.r.error && tx.outputCount == 0u && tx.hiddenRawRequeues == 1u);
    CHECK(layout.find(session::Raw, 0)->queued); // immediately requeued

    // 2. Empty NOSHOW -> recycled, no error, no output emitted.
    auto m2 = makeBufMsg(1, 0u, 0u, session::kPictureNoshow, false);
    CHECK(tx.receive(m2.data(), m2[0]) == 0 && !tx.r.error && tx.outputCount == 0u && tx.hiddenRawRequeues == 2u);
    CHECK(layout.find(session::Raw, 1)->queued);

    // 3. NOSHOW with READONLY flag -> no error, NOT requeued while firmware holds reference.
    auto m3 = makeBufMsg(2, rawNeed, 0x10u, session::kPictureNoshow, false);
    CHECK(tx.receive(m3.data(), m3[0]) == 0 && !tx.r.error && tx.outputCount == 0u && tx.hiddenRawRequeues == 3u);
    CHECK(!layout.find(session::Raw, 2)->queued);

    // 4. NOSHOW with LAST flag during drain -> no error, sets LAST, NOT requeued.
    tx.drainSent = true;
    auto m4 = makeBufMsg(3, rawNeed, 0x10000000u, session::kPictureNoshow, false);
    CHECK(tx.receive(m4.data(), m4[0]) == 0 && !tx.r.error && tx.r.last && tx.outputCount == 0u);
    CHECK(!layout.find(session::Raw, 3)->queued);

    // 5. Real corruption (DATA_CORRUPT) on NOSHOW frame -> MUST still flag error!
    auto m5 = makeBufMsg(0, rawNeed, 0u, session::kPictureNoshow, true);
    CHECK(tx.receive(m5.data(), m5[0]) != 0 && tx.r.error != 0);
  }

  // Same NOSHOW recycling check on Zero-Copy slots (Av1/Vp9).
  {
    FakeCore core;
    session::Layout layout;
    CHECK(layout.init(session::Codec::Vp9, 320u, 240u, 4u, 0u, 0u, false, true, false));
    std::vector<uint8_t> arena(layout.arenaBytes, 0);
    core.dma.arena = arena.data();
    session::SelfTest<FakeCore> tx(core, layout);
    tx.streaming = true;
    tx.codec = session::Codec::Vp9;
    tx.sessionId = 0x56360002u;
    tx.rawStarted = true;
    tx.psc.resolution = (320u << 16) | 240u;
    tx.psc.depth = 0x00080008u;
    const uint32_t rawNeed = session::nv12Bytes(320u, 240u);
    tx.zcSlots[0] = {0x28000000u, rawNeed + 4096u, rawNeed, true, true, false};

    std::vector<uint32_t> pkt(8, 0);
    pkt[1] = tx.sessionId;
    pkt[2] = 1;
    auto pushPkt = [&](uint32_t type, uint32_t port, uint32_t pInfo, const uint32_t *payload, unsigned words) {
      const uint32_t sz = (8u + words) * 4u;
      pkt.push_back(sz); pkt.push_back(type); pkt.push_back(0); pkt.push_back(pInfo);
      pkt.push_back(port); pkt.push_back(0); pkt.push_back(0); pkt.push_back(0);
      for (unsigned i = 0; i < words; ++i) pkt.push_back(payload[i]);
      ++pkt[7];
    };
    const uint32_t pic = session::kPictureNoshow | 1u;
    pushPkt(0x03000162u, 2u, 1u, &pic, 1u);
    const uint32_t buf[16] = {session::Raw, session::SelfTest<FakeCore>::kZcIndexBase, 0x28000000u, 0, 0, rawNeed, 0, rawNeed, 99, 0, 0x10u, 0, 0, 0, 0, 0};
    pushPkt(session::Buffers, 2u, 5u, buf, 16u);
    pkt[0] = uint32_t(pkt.size() * 4u);
    // NOSHOW+RO on ZC slot must NOT flag error and must NOT requeue while readonly.
    CHECK(tx.receive(pkt.data(), pkt[0]) == 0 && !tx.r.error && tx.outputCount == 0u && tx.hiddenRawRequeues == 1u);
    CHECK(!tx.zcSlots[0].queued);
  }
}

void testQuarantineRecovery()
{
  stream::SessionScheduler sched;
  const auto req = makeReq(session::Codec::Avc, 1920u, 1080u, 8u, 8u);
  uint32_t s0 = 0, s1 = 0, s2 = 0;
  unsigned k0 = 0, k1 = 0;
  CHECK(sched.admit(req, 1000000ull, &s0, &k0) == stream::AdmitError::Ok && sched.start(s0));
  CHECK(sched.admit(req, 1000000ull, &s1, &k1) == stream::AdmitError::Ok && sched.start(s1));

  // Slot 0 closes abnormally (held=true) while slot 1 is still running -> quarantined.
  CHECK(sched.closing(s0, false, &k0) == 0);
  sched.closed(k0, true);
  CHECK(sched.isQuarantined() && sched.poisonedDecoderCount() == 1u && sched.liveDecoderCount() == 1u);
  CHECK(sched.admit(req, 2000000ull, &s2) == stream::AdmitError::Quarantined);
  // Cannot recover while slot 1 is still live, even if caller claims quiesced.
  CHECK(!sched.canRecoverQuarantine());
  CHECK(!sched.recoverFromQuarantine(true));

  // Slot 1 closes cleanly -> liveDecoderCount == 0.
  CHECK(sched.closing(s1, false, &k1) == 0);
  sched.closed(k1, false);
  CHECK(sched.liveDecoderCount() == 0u && sched.canRecoverQuarantine());
  // Cannot recover if hardware quiesce/SMMU detach/power-off failed!
  CHECK(!sched.recoverFromQuarantine(false));
  CHECK(sched.isQuarantined());
  // Once hardware teardown succeeds, recovery clears poisoned slot and un-wedges scheduler.
  CHECK(sched.recoverFromQuarantine(true));
  CHECK(!sched.isQuarantined() && sched.poisonedDecoderCount() == 0u && sched.activeDecoderCount() == 0u);
  CHECK(sched.admit(req, 3000000ull, &s2) == stream::AdmitError::Ok && sched.start(s2));
  unsigned k2 = 0;
  CHECK(sched.closing(s2, false, &k2) == 0);
  sched.closed(k2, false);

  // Encoder abnormal close recovery works identically.
  uint32_t e0 = 0;
  CHECK(sched.acquireEncoder(&e0) == 0 && sched.startEncoder(e0));
  CHECK(sched.closingEncoder(e0, false) == 0);
  sched.closedEncoder(true);
  CHECK(sched.isQuarantined() && sched.canRecoverQuarantine());
  CHECK(!sched.recoverFromQuarantine(false));
  CHECK(sched.recoverFromQuarantine(true));
  CHECK(!sched.isQuarantined() && sched.encoder.phase == stream::Owner::Idle);
  CHECK(sched.acquireEncoder(&e0) == 0);
}

void testArenaOverflowBoundaries()
{
  // 1. pad8pro 874365c 1 GiB IOVA arena concurrent-4K overflow boundary:
  //    two 550 MiB 4K Main10 slices (1100 MiB > 1024 MiB) must fail closed even
  //    when is4K/pixel/wired gates are relaxed to isolate the arena pool allocator.
  {
    stream::SessionScheduler sched;
    sched.arenaPoolBytes = 1024u * 1024u * 1024u;
    sched.maxPixels = 64000000ull;
    sched.maxWiredBytes = 2048u * 1024u * 1024u;
    stream::SessionBudgetReq r;
    r.width = 3840u;
    r.height = 2160u;
    r.codedW = 3840u;
    r.codedH = 2160u;
    r.wiredBytes = 550u * 1024u * 1024u;
    r.arenaBytes = 550u * 1024u * 1024u;
    r.directOutput = false;
    r.is4K = false;
    uint32_t s0 = 0, s1 = 0;
    CHECK(sched.admit(r, 1000000ull, &s0) == stream::AdmitError::Ok && sched.start(s0));
    CHECK(sched.admit(r, 1000000ull, &s1) == stream::AdmitError::OverBudget);

    // Exact 512 + 512 MiB fits the 1 GiB pool; 512 + 514 MiB overflows and fails closed.
    sched = stream::SessionScheduler{};
    sched.arenaPoolBytes = 1024u * 1024u * 1024u;
    sched.maxPixels = 64000000ull;
    sched.maxWiredBytes = 2048u * 1024u * 1024u;
    r.arenaBytes = 512u * 1024u * 1024u;
    r.wiredBytes = 512u * 1024u * 1024u;
    CHECK(sched.admit(r, 1000000ull, &s0) == stream::AdmitError::Ok && sched.start(s0));
    r.arenaBytes = 514u * 1024u * 1024u;
    CHECK(sched.admit(r, 1000000ull, &s1) == stream::AdmitError::OverBudget);
    r.arenaBytes = 512u * 1024u * 1024u;
    CHECK(sched.admit(r, 1000000ull, &s1) == stream::AdmitError::Ok && sched.start(s1));
    CHECK(sched.slots[0].arenaBase + sched.slots[0].arenaBytes == sched.slots[1].arenaBase);
    uint32_t s2 = 0;
    r.arenaBytes = 2u * 1024u * 1024u;
    CHECK(sched.admit(r, 1000000ull, &s2) == stream::AdmitError::OverBudget);
  }

  // 2. Default muyu scheduler rejects dual 4K even if caller clears is4K (pixel + wired caps hold).
  {
    stream::SessionScheduler sched;
    auto req4k = makeReq(session::Codec::Hevc, 3840u, 2160u, 10u, 12u);
    req4k.is4K = false;
    uint32_t s0 = 0, s1 = 0;
    CHECK(sched.admit(req4k, 1000000ull, &s0) == stream::AdmitError::Ok && sched.start(s0));
    CHECK(sched.admit(req4k, 1000000ull, &s1) == stream::AdmitError::OverBudget);
  }

  // 3. zcSlotStride uint32_t multiplication wrap and inverted ZC window fail closed.
  {
    stream::SessionScheduler sched;
    auto req = makeReq(session::Codec::Avc, 1920u, 1080u, 8u, 8u);
    req.zcSlotStride = 0x10000001u; // 16 * 0x10000001u wraps uint32_t to 16 bytes
    uint32_t s0 = 0;
    CHECK(sched.admit(req, 1000000ull, &s0) == stream::AdmitError::OverBudget);

    req.zcSlotStride = vsmmu::kZcSlotStride1080p;
    sched.zcLowBase = 0x7f800000u;
    sched.zcLowEnd = 0x28000000u;
    CHECK(sched.admit(req, 1000000ull, &s0) == stream::AdmitError::OverBudget);
  }

  // 4. MixedArenaState::init rejects UINT32_MAX-wrapping tier sizes.
  {
    geometry::Plan badPlan;
    badPlan.valid = true;
    badPlan.budgetBytes = geometry::kMuyuSessionHardCapBytes;
    badPlan.fixedBytes = 0xfffff800u;
    arena::MixedArenaState ma;
    CHECK(!ma.init(badPlan, session::kArenaBase));
  }

  // 5. buildArena rejects oversized (> kMaxArenaBytes), unaligned, and non-kArenaBase layouts.
  {
    std::vector<uint64_t> words(8u * 512u, 0);
    vsmmu::Tables t{words.data(), 0x8e0000000ull, 8u, nullptr};
    session::Layout bad;
    CHECK(bad.init());
    const uint32_t savedBase = bad.baseIova;
    bad.baseIova = session::kArenaBase + 0x200000u;
    CHECK(!session::buildArena(t, bad, nullptr));
    bad.baseIova = savedBase;
    bad.arenaBytes = session::kMaxArenaBytes + 2u * 1024u * 1024u;
    bad.arenaPages = bad.arenaBytes / kVideoIommuGranule;
    CHECK(!session::buildArena(t, bad, nullptr));
    bad.arenaBytes = session::kArenaBytes + 4096u;
    bad.arenaPages = bad.arenaBytes / kVideoIommuGranule;
    CHECK(!session::buildArena(t, bad, nullptr));
  }

  // 6. mapArenaSlice is atomic: mid-slice DRAM hole or exhausted table pages leaves zero partial mappings.
  {
    const unsigned tablePages = 64u;
    std::vector<uint64_t> words(tablePages * 512u, 0);
    std::vector<uint64_t> uc(vsmmu::kUcPages);
    std::vector<uint64_t> tablePas(tablePages);
    for (unsigned i = 0; i < vsmmu::kUcPages; ++i) uc[i] = 0x8d0000000ull + uint64_t(i) * 4096ull;
    for (unsigned i = 0; i < tablePages; ++i) tablePas[i] = 0x8e0000000ull + uint64_t(i) * 4096ull;
    vsmmu::Tables t{words.data(), tablePas[0], tablePages, tablePas.data()};
    CHECK(vsmmu::build(t, uc.data(), unsigned(uc.size()), 0x8e8000000ull));

    session::Layout l;
    CHECK(l.init() && l.setBase(session::kArenaBase, session::kArenaBytes));
    std::vector<uint64_t> pages(session::kArenaPages);
    for (unsigned i = 0; i < session::kArenaPages; ++i) pages[i] = 0x900000000ull + uint64_t(i) * 4096ull;

    // Put a non-granted hole at the last mapped page; mapArenaSlice must fail without mapping page 0.
    unsigned lastMapped = 0;
    for (unsigned i = 0; i < l.arenaPages; ++i)
      if (l.mapped(i)) lastMapped = i;
    CHECK(lastMapped > 0);
    const uint64_t savedPa = pages[lastMapped];
    pages[lastMapped] = kMuyuHole2Start;
    unsigned nextPage = vsmmu::kTablePages;
    CHECK(!session::mapArenaSlice(t, nextPage, l, pages.data()));
    CHECK(nextPage == vsmmu::kTablePages);
    CHECK(vsmmu::walk(t, l.buf[0].iova()) == 0ull);
    pages[lastMapped] = savedPa;

    // Exhausted table budget (only 2 pages left for a 64 MiB layout needing 32 L3 pages): fails atomically.
    unsigned tightNext = tablePages - 2u;
    CHECK(!session::mapArenaSlice(t, tightNext, l, pages.data()));
    CHECK(tightNext == tablePages - 2u);
    CHECK(vsmmu::walk(t, l.buf[0].iova()) == 0ull);

    // Caller passing nextPage > t.pageCount fails cleanly without underflow.
    unsigned badNext = tablePages + 5u;
    CHECK(!session::mapArenaSlice(t, badNext, l, pages.data()));
    CHECK(badNext == tablePages + 5u);
  }
}

void testAv1LinearNoUbwcStrideScanline()
{
  // End-to-end SelfTest::transaction() reconfigure check for AV1 linear NV12 (8-bit) and linear P010 (10-bit):
  // MUST emit HFI_PROP_LINEAR_STRIDE_SCANLINE (0x03000104) and MUST NOT emit HFI_PROP_UBWC_STRIDE_SCANLINE (0x03000190).
  for (unsigned bd : {8u, 10u}) {
    struct Av1Peer {
      struct Hw {
        uint64_t clock = 1000000ull;
        void barrier() {}
        void stage(int, const char *) {}
        void sleepMs(unsigned ms) { clock += uint64_t(ms) * 1000ull; }
        uint64_t nowUs() { return clock; }
        void note(const char *, ...) {}
        void hashActive(const volatile uint8_t *, char h[65]) { std::memset(h, '0', 64); h[64] = 0; }
        void hashActive(const volatile uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, char h[65]) {
          std::memset(h, '0', 64); h[64] = 0;
        }
      } hw;
      struct Ops { uint32_t rd(uint64_t) { return 0u; } } ops;
      vsmmu::Plan plan;
      hfi::Mem mem;
      hfi::Ids ids;
      uint32_t tx[hfi::kBufferWords] = {}, rx[hfi::kBufferWords] = {};
      struct { volatile uint8_t *arena = nullptr; } dma;
      struct { uint32_t fsr = 0; } rep;
      unsigned watchdogSamples = 0, watchdogSeen = 0, rxEvents = 0;
      std::vector<uint32_t> uc;
      unsigned bitDepth = 8u;
      bool sawLinearStride = false;
      bool sawUbwcStride = false;
      uint32_t reconfigColor = 0u;
      bool pscSent = false;

      explicit Av1Peer(unsigned depth) : uc(kUcBytes / 4u), bitDepth(depth) {
        mem.uc = uc.data();
        hfi::initQueues(mem);
        plan.bank = 3;
        plan.pages = vsmmu::kMaxSessionTablePages;
      }
      void packetTrace(const char *, unsigned, const uint32_t *, unsigned) {}
      void drainDebug() {}
      int send(unsigned bytes, const char *) {
        CHECK(hfi::write(mem, hfi::kCmdq, tx, bytes, [] {}) == 0);
        uint32_t data[hfi::kBufferWords] = {}, sz = 0;
        CHECK(hfi::read(mem, hfi::kCmdq, data, sizeof data, &sz, [] {}) == 0);
        const uint32_t sid = data[1];
        for (unsigned at = 32u; at < sz; at += data[at / 4u]) {
          const uint32_t *p = data + at / 4u;
          const uint32_t type = p[1], port = p[4];
          if (type == 0x03000101u && port == 2u) reconfigColor = p[8];
          if (type == 0x03000104u && port == 2u) sawLinearStride = true;
          if (type == 0x03000190u) sawUbwcStride = true;
          // On first Bitstream buffer queued, emit downstream PSC on port 1.
          if (type == 0x01000009u && port == 1u && p[8] == session::Bitstream && !pscSent) {
            pscSent = true;
            const uint32_t depthWord = (bitDepth == 10u) ? 0x000a000au : 0x00080008u;
            const uint32_t colorWord = (bitDepth == 10u) ? 0x01091009u : 0x01010101u;
            pushMsg(mem, sid, {
                makePkt(0x03000103u, 0u, 1u, {(320u << 16) | 256u}),
                makePkt(0x03000105u, 0u, 1u, {0u, 16u}), // cropRight=0, cropBottom=16 -> disp 320x240
                makePkt(0x0300010fu, 0u, 1u, {depthWord}),
                makePkt(0x03000124u, 0u, 1u, {4u}),
                makePkt(0x03000107u, 0u, 1u, {0u}),
                makePkt(0x03000108u, 0u, 1u, {4u}),
                makePkt(0x03000155u, 0u, 1u, {colorWord}),
                makePkt(0x03000109u, 0u, 1u, {0u}),
                makePkt(0x03000180u, 0u, 1u, {0u}),
                makePkt(0x03000181u, 0u, 1u, {0u}),
                makePkt(session::Settings, 0u, 1u),
            });
          }
          // Complete output port 2 Start -> immediately deliver 1 Raw frame with matching token=1.
          if (type == 0x01000009u && port == 2u && p[8] == session::Raw && p[9] == 0u) {
            std::vector<uint32_t> buf(16, 0);
            for (unsigned k = 0; k < 16; ++k) buf[k] = p[8 + k];
            buf[7] = (bitDepth == 10u) ? session::p010Bytes(320u, 256u) : session::nv12Bytes(320u, 256u);
            buf[8] = 1u; buf[9] = 0u; // token = 1ull
            pushMsg(mem, sid, {makePkt(0x01000009u, 0u, 2u, buf)});
          }
          if (type == 0x01000006u) pushMsg(mem, sid, {makePkt(0x01000006u, 1u, port)});
          if (type == 0x01000004u) pushMsg(mem, sid, {makePkt(0x01000004u, 1u, 0u)});
        }
        return 0;
      }
    };

    Av1Peer peer(bd);
    session::Layout layout;
    CHECK(layout.init(session::Codec::Av1, 320u, 256u, 4u, 0, 0, bd == 10u, false));
    std::vector<uint8_t> arena(layout.arenaBytes, 0);
    peer.dma.arena = arena.data();
    auto s = std::make_unique<session::SelfTest<Av1Peer>>(peer, layout);
    s->sessionId = 0x56360001u;
    s->codec = session::Codec::Av1;
    s->expectedBitDepth = bd;
    s->expectedCodedW = 320u;
    s->expectedCodedH = 256u;
    s->streaming = true;
    const uint8_t au[4] = {0x12u, 0x00u, 0x32u, 0x00u};
    s->accessUnit = au;
    s->accessUnitBytes = sizeof au;
    s->token = 1ull;
    s->checkGolden = false;
    s->expectedWidth = 320u;
    s->expectedHeight = 240u;
    CHECK(s->transaction() == 0);
    CHECK(peer.reconfigColor == (bd == 10u ? 3u : 1u));
    CHECK(peer.sawLinearStride);
    CHECK(!peer.sawUbwcStride); // CRITICAL: NEVER send 0x03000190 for linear NV12/P010 AV1 output!
    CHECK(s->psc.color == (bd == 10u ? 0x01091009u : 0x01010101u));
  }
}

void testMultiSessionHandoffAndEncoderBoundaries()
{
  // 1. Multi-session decoder + encoder handoff: active 4K10 decoder + 1080p decoder +
  //    concurrent encoder session; closing one decoder releases its Arena/ZC slice for
  //    immediate re-admission without disrupting the live sibling or encoder slot.
  {
    stream::SessionScheduler sched;
    const auto req4k10 = makeReq(session::Codec::Hevc, 3840u, 2160u, 10u, 8u);
    const auto req1080 = makeReq(session::Codec::Avc, 1920u, 1080u, 8u, 8u);
    uint32_t decA = 0, decB = 0, decC = 0;
    unsigned slotA = 0, slotB = 0, slotC = 0;
    CHECK(sched.admit(req4k10, 1000000ull, &decA, &slotA) == stream::AdmitError::Ok && sched.start(decA));
    CHECK(sched.admit(req1080, 1001000ull, &decB, &slotB) == stream::AdmitError::Ok && sched.start(decB));

    // Encoder sleep/destroy boundary: active bitstream loans block destroy; clean handoff permits destroy.
    CHECK(!stream::canDestroyEncoderForSleep(true, true, false, 1u, 1u));
    CHECK(stream::canDestroyEncoderForSleep(false, true, false, 1u, 1u));
    CHECK(!stream::canDestroyEncoderForSleep(false, false, false, 1u, 1u));

    // Handoff: close decB -> immediate re-admission of decC reclaims non-overlapping slice cleanly.
    unsigned closingSlot = 0;
    CHECK(sched.closing(decB, false, &closingSlot) == 0 && closingSlot == slotB);
    sched.closed(closingSlot, false);
    CHECK(sched.activeDecoderCount() == 1u);
    CHECK(sched.admit(req1080, 1002000ull, &decC, &slotC) == stream::AdmitError::Ok && sched.start(decC));
    CHECK(sched.activeDecoderCount() == 2u);
    CHECK(!rangesOverlap(sched.slots[slotA].arenaBase, sched.slots[slotA].arenaBytes,
                         sched.slots[slotC].arenaBase, sched.slots[slotC].arenaBytes));
    CHECK(!rangesOverlap(sched.slots[slotA].zcBase, sched.slots[slotA].zcBytes,
                         sched.slots[slotC].zcBase, sched.slots[slotC].zcBytes));
  }

  // 2. Encoder Main10 <-> 8-bit handoff boundary: profile switch is rejected mid-session
  //    (nativeStarted=true -> kVtBadState), and succeeds cleanly after close/reopen handoff.
  {
    bool tenBit = false;
    CHECK(vtenc::applyEncProfileLevel(3u, true, false, tenBit, "HEVC_Main10_AutoLevel") == 0 && tenBit);
    CHECK(vtenc::applyEncProfileLevel(3u, true, true, tenBit, "HEVC_Main_AutoLevel") == vtenc::kVtBadState && tenBit);
    CHECK(vtenc::applyEncProfileLevel(3u, true, true, tenBit, "HEVC_Main10_5_1") == 0 && tenBit);
    // Handoff to fresh session (nativeStarted=false): 8-bit Main succeeds cleanly.
    CHECK(vtenc::applyEncProfileLevel(3u, true, false, tenBit, "HEVC_Main_AutoLevel") == 0 && !tenBit);
    CHECK(vtenc::applyEncProfileLevel(3u, true, true, tenBit, "HEVC_Main10_AutoLevel") == vtenc::kVtBadState && !tenBit);
    // Main10 disabled fails closed with kVtUnsupported even before start.
    CHECK(vtenc::applyEncProfileLevel(3u, false, false, tenBit, "HEVC_Main10_AutoLevel") == vtenc::kVtUnsupported);
  }

  // 3. Join-finish timeout + deferred admission timeout + transient surface-lock recovery boundary:
  //    a timed-out session hands off cleanly so a replacement session starts with a fresh lock policy.
  {
    CHECK(!stream::joinFinishExpired(true, 3000u, 2999u));
    CHECK(stream::joinFinishExpired(true, 3000u, 3000u));
    CHECK(!stream::deferredAdmissionExpired(1u, 3000u, 2999u));
    CHECK(stream::deferredAdmissionExpired(1u, 3000u, 3000u));

    vtsurface::TransientLockPolicy pol;
    for (unsigned i = 0; i < pol.maxConsecutiveSkips; ++i) CHECK(pol.onLockFailure());
    CHECK(!pol.onLockFailure()); // persistent lock failure triggers session handoff/teardown
    vtsurface::TransientLockPolicy fresh;
    CHECK(fresh.totalSkips == 0u && fresh.consecutiveSkips == 0u && fresh.onLockFailure());
    fresh.onSuccess();
    CHECK(fresh.consecutiveSkips == 0u && fresh.totalSkips == 1u);
  }
}

}  // namespace

int main()
{
  testSchedulerAdmissionAndEviction();
  testIdleWorkerRetirement();
  testCancelledOutputsAndJoinedOwner();
  testSmmuSlicesAndMuyuHoles();
  testSharedDispatcherAndHfiProperties();
  testIrisTp10AndAv1Capacity();
  testVtSurfaceLruLifecycle();
  testNoshowRecyclingVp9AndAv1();
  testQuarantineRecovery();
  testArenaOverflowBoundaries();
  testAv1LinearNoUbwcStrideScanline();
  testMultiSessionHandoffAndEncoderBoundaries();
  if (gFailures) {
    std::printf("PianoVideo multi-session host tests: %d failed\n", gFailures);
    return 1;
  }
  std::printf("PianoVideo multi-session host tests: all passed\n");
  return 0;
}
