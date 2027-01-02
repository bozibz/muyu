// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for UfsBusVote.h:
//   - SM8635 (muyu) live FDT qcom,ufs-bus-bw,vectors-KBps gear/lane/rate tier mapping
//   - Override clamping (0=auto, bounded to kMaxKbps)
//   - End-to-end MuyuBusArbiter integration (MUYU_BUS_CLIENT_UFS=4, DDR bump & idle release to 0)
//   - Lock-free drain loop fast path, retry cooldown, forced quiesce release, disabled mode
//   - UfsCpuQos + ufs_bus::sync linger/idle/suspend lifecycle + concurrent stress
#include "../UfsBusVote.h"
#include "../UfsCpuQos.h"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

namespace {

struct FakeBusPort {
  std::atomic<uint64_t> nowTick { 1000 };
  uint64_t cooldown = 500;
  std::atomic<bool> failNext { false };
  std::atomic<bool> alwaysFail { false };
  struct muyu_bus_arbiter *arb = nullptr;

  std::atomic<unsigned> calls { 0 };
  std::atomic<uint32_t> lastClient { 99 };
  std::atomic<uint64_t> lastAvg { 99 };
  std::atomic<uint64_t> lastPeak { 99 };
  std::atomic<bool> lastLlcc { true };
  std::atomic<bool> lastActive { false };

  uint64_t now () { return nowTick.load (std::memory_order_acquire); }
  uint64_t retryCooldownTicks () { return cooldown; }
  bool sendVote (uint32_t client, uint64_t avgKbps, uint64_t peakKbps, bool llccNeeded, bool active)
  {
    calls.fetch_add (1, std::memory_order_acq_rel);
    lastClient.store (client, std::memory_order_release);
    lastAvg.store (avgKbps, std::memory_order_release);
    lastPeak.store (peakKbps, std::memory_order_release);
    lastLlcc.store (llccNeeded, std::memory_order_release);
    lastActive.store (active, std::memory_order_release);
    if (alwaysFail.load (std::memory_order_acquire)) return false;
    if (failNext.exchange (false, std::memory_order_acq_rel)) return false;
    if (arb) {
      const struct muyu_bus_vote v = { avgKbps, peakKbps, llccNeeded, active };
      struct muyu_bus_decision dec = MUYU_BUS_DECISION_INIT;
      assert (muyu_bus_vote (arb, static_cast<enum muyu_bus_client> (client), &v, &dec) == MUYU_BUS_OK);
    }
    return true;
  }
};

struct FakeQosPort {
  uint64_t nowUs = 1000;
  int nextHandle = 1;
  int activeHandle = -1;
  bool armPending = false;
  bool want = true;
  bool failHold = false;
  uint64_t now () { return nowUs; }
  uint64_t ticks (uint32_t us) { return us; }
  int hold (uint32_t)
  {
    if (failHold) return -1;
    activeHandle = nextHandle++;
    return activeHandle;
  }
  void release (int h)
  {
    assert (h == activeHandle);
    activeHandle = -1;
  }
  bool wanted () { return want; }
  void arm (uint64_t) { armPending = true; }
  void cancel () { armPending = false; }
  void lock () {}
  void unlock () {}
};

static ufs_link::UfsLinkState makeLink (uint32_t gear, uint32_t lanes, uint32_t hsSeries)
{
  ufs_link::UfsLinkState s;
  s.validMask = ufs_link::kValidTxGear | ufs_link::kValidRxGear |
                ufs_link::kValidTxActive | ufs_link::kValidRxActive |
                ufs_link::kValidHsSeries;
  s.txGear = s.rxGear = gear;
  s.txActiveLanes = s.rxActiveLanes = lanes;
  s.hsSeries = hsSeries;
  return s;
}

static void testLinkTierTableAndClamping ()
{
  // Unprobed -> conservative HS-G4 default.
  ufs_link::UfsLinkState empty;
  assert (ufs_bus::ddrKbpsForLink (empty) == 2915200ull);

  // Exact matches against archived muyu-live.dts qcom,ufs-bus-bw,vectors-KBps.
  assert (ufs_bus::ddrKbpsForLink (makeLink (1, 1, 1)) == 127796ull);
  assert (ufs_bus::ddrKbpsForLink (makeLink (1, 1, 2)) == 149422ull);
  assert (ufs_bus::ddrKbpsForLink (makeLink (1, 2, 1)) == 255591ull);
  assert (ufs_bus::ddrKbpsForLink (makeLink (1, 2, 2)) == 298189ull);
  assert (ufs_bus::ddrKbpsForLink (makeLink (2, 1, 1)) == 255591ull);
  assert (ufs_bus::ddrKbpsForLink (makeLink (2, 1, 2)) == 298189ull);
  assert (ufs_bus::ddrKbpsForLink (makeLink (2, 2, 1)) == 511181ull);
  assert (ufs_bus::ddrKbpsForLink (makeLink (2, 2, 2)) == 596378ull);
  assert (ufs_bus::ddrKbpsForLink (makeLink (3, 1, 2)) == 1492582ull);
  assert (ufs_bus::ddrKbpsForLink (makeLink (3, 2, 2)) == 1492582ull);
  assert (ufs_bus::ddrKbpsForLink (makeLink (4, 1, 2)) == 2915200ull);
  assert (ufs_bus::ddrKbpsForLink (makeLink (4, 2, 2)) == 2915200ull);
  assert (ufs_bus::ddrKbpsForLink (makeLink (5, 2, 2)) == 5836800ull);
  assert (ufs_bus::ddrKbpsForLink (makeLink (5, 2, 1)) == 5836800ull);
  // G5 L1 absent in FDT -> conservative cap to G4.
  assert (ufs_bus::ddrKbpsForLink (makeLink (5, 1, 2)) == 2915200ull);

  // Override clamping.
  const auto g4 = makeLink (4, 2, 2);
  assert (ufs_bus::clampOverrideKbps (0u, g4) == 2915200ull);
  assert (ufs_bus::clampOverrideKbps (4000000u, g4) == 4000000ull);
  assert (ufs_bus::clampOverrideKbps (99999999u, g4) == ufs_bus::kMaxKbps);
}

static void testArbiterIntegrationAndIdleRelease ()
{
  struct muyu_bus_arbiter arb = MUYU_BUS_ARBITER_INIT;
  assert (muyu_bus_init (&arb) == MUYU_BUS_OK);

  // Display 120 Hz 3200x2136x4 uncompressed (1.0x) baseline: 3,280,896 avg / 4,921,344 peak KB/s -> 547 MHz.
  const uint64_t dispAvg = muyu_bus_calc_display_bw_kbps (3200u, 2136u, 4u, 120u, 100u);
  const struct muyu_bus_vote dispVote = { dispAvg, (dispAvg * 3ull + 1ull) / 2ull, true, true };
  struct muyu_bus_decision dec = MUYU_BUS_DECISION_INIT;
  assert (muyu_bus_vote (&arb, MUYU_BUS_CLIENT_DISPLAY, &dispVote, &dec) == MUYU_BUS_OK);
  assert (dec.ddr_mhz == 547u);

  FakeBusPort bus;
  bus.arb = &arb;
  ufs_bus::VoteState st;
  st.activeKbps = ufs_bus::ddrKbpsForLink (makeLink (5, 2, 2)); // 5,836,800 KB/s

  // Activate -> bumps DDR 547 -> 768 MHz (3.28M + 5.84M = 9.12M KB/s > 8.75M KB/s).
  ufs_bus::sync (bus, st, true);
  assert (bus.calls == 1 && bus.lastClient == MUYU_BUS_CLIENT_UFS && bus.lastActive && !bus.lastLlcc);
  assert (bus.lastAvg == 5836800ull && bus.lastPeak == 5836800ull);
  assert (muyu_bus_evaluate (&arb, &dec) == MUYU_BUS_OK);
  assert (dec.ddr_mhz == 768u);
  assert ((dec.active_mask & (1u << MUYU_BUS_CLIENT_UFS)) != 0u);

  // Duplicate active call takes lockless fast path (zero extra votes).
  ufs_bus::sync (bus, st, true);
  assert (bus.calls == 1);

  // Idle release -> clears MUYU_BUS_CLIENT_UFS completely to 0 and drops DDR back to 547 MHz.
  ufs_bus::sync (bus, st, false);
  assert (bus.calls == 2 && !bus.lastActive && bus.lastAvg == 0ull && bus.lastPeak == 0ull);
  assert (muyu_bus_evaluate (&arb, &dec) == MUYU_BUS_OK);
  assert (dec.ddr_mhz == 547u);
  assert ((dec.active_mask & (1u << MUYU_BUS_CLIENT_UFS)) == 0u);

  // Release display too -> strict zero-client floor 547 MHz / 300.0 MHz.
  assert (muyu_bus_release (&arb, MUYU_BUS_CLIENT_DISPLAY, &dec) == MUYU_BUS_OK);
  assert (dec.active_mask == 0u && dec.total_kbps == 0ull);
  assert (dec.ddr_mhz == 547u && dec.llcc_mhz_x10 == 3000u);
}

static void testQosLingerQuiesceAndFallback ()
{
  FakeQosPort qp;
  UfsCpuQos q;
  FakeBusPort bus;
  ufs_bus::VoteState st;
  st.activeKbps = ufs_bus::kHsG4Kbps;

  auto busActive = [&] () {
    return !q.quiesced && (q.handle >= 0 || q.inflight > 0);
  };

  // Normal path: 0 ms ramp-up, stays warm through 10 ms linger, releases to 0 when linger expires.
  ufsCpuQosBegin (qp, q);
  ufs_bus::sync (bus, st, busActive ());
  assert (bus.calls == 1 && bus.lastActive && st.votesUp == 1);

  qp.nowUs += 50;
  ufsCpuQosEnd (qp, q);
  assert (busActive ()); // linger still active
  ufs_bus::sync (bus, st, busActive ());
  assert (bus.calls == 1); // no premature drop during burst

  qp.nowUs += kUfsCpuQosLingerUs - 1;
  ufsCpuQosTimer (qp, q);
  ufs_bus::sync (bus, st, busActive ());
  assert (bus.calls == 1); // still within 10 ms

  qp.nowUs += 1;
  ufsCpuQosTimer (qp, q);
  ufs_bus::sync (bus, st, busActive ());
  assert (bus.calls == 2 && !bus.lastActive && st.votesDown == 1);

  // Fallback when piano_cpuidle_latency_hold fails: still votes while inflight > 0, releases immediately at 0.
  qp.failHold = true;
  ufsCpuQosBegin (qp, q);
  ufs_bus::sync (bus, st, busActive ());
  assert (q.handle < 0 && bus.calls == 3 && bus.lastActive);
  ufsCpuQosEnd (qp, q);
  ufs_bus::sync (bus, st, busActive ());
  assert (bus.calls == 4 && !bus.lastActive);
  qp.failHold = false;

  // Quiesce forces an immediate 0 release bypassing retry cooldown (critical for s2idle).
  ufsCpuQosBegin (qp, q);
  ufs_bus::sync (bus, st, busActive ());
  assert (bus.calls == 5 && bus.lastActive);
  bus.failNext = true;
  ufs_bus::sync (bus, st, false); // transient failure arms cooldown
  assert (bus.calls == 6 && st.sendErrors == 1 && st.sent == 1);
  // Within cooldown, non-forced sync does not spam sendVote.
  bus.nowTick += 100;
  ufs_bus::sync (bus, st, false);
  assert (bus.calls == 6);
  // Forced quiesce release bypasses cooldown and releases vote to 0 immediately.
  ufsCpuQosQuiesce (qp, q);
  ufs_bus::sync (bus, st, false, true);
  assert (bus.calls == 7 && !bus.lastActive && st.sent == 0);

  // Disabled mode (native-ufs-bus-vote=0) emits zero up-votes.
  ufs_bus::VoteState dis;
  dis.enabled = false;
  ufs_bus::sync (bus, dis, true);
  assert (bus.calls == 7 && dis.votesUp == 0);

  // Zero activeKbps guard (must never spin/loop).
  ufs_bus::VoteState zero;
  zero.activeKbps = 0;
  ufs_bus::sync (bus, zero, true);
  assert (bus.calls == 7 && zero.sent == 0);
}

static void testConcurrentIdleReleaseNeverLost ()
{
  FakeBusPort bus;
  ufs_bus::VoteState st;
  st.activeKbps = ufs_bus::kHsG5L2Kbps;
  std::vector<std::thread> threads;
  for (unsigned t = 0; t < 4; ++t) {
    threads.emplace_back ([&] () {
      for (unsigned i = 0; i < 1000; ++i) {
        ufs_bus::sync (bus, st, (i & 1u) == 0u);
      }
    });
  }
  for (auto &th : threads) th.join ();
  ufs_bus::sync (bus, st, false, true);
  assert (st.desired == 0u && st.sent == 0u && !bus.lastActive.load ());
}

}  // namespace

int main ()
{
  testLinkTierTableAndClamping ();
  testArbiterIntegrationAndIdleRelease ();
  testQosLingerQuiesceAndFallback ();
  testConcurrentIdleReleaseNeverLost ();
  std::printf ("ufs-bus-vote: all tests passed\n");
  return 0;
}
