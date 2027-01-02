// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for ufs_cpu_boost (UfsBusVote.h):
//   - Zero IPC on steady-state idle and active fast paths
//   - Periodic lease refresh during sustained active I/O
//   - Opt-out (native-ufs-cpu-boost=0 / enabled=false) emits zero engage calls
//   - Retry cooldown on send errors + forceRelease bypass for quiesce/s2idle/stop
//   - UfsCpuQos linger/idle/quiesce/resume lifecycle integration
//   - Multi-threaded concurrent stress (zero lost releases, final state 0)
#include "../UfsBusVote.h"
#include "../UfsCpuQos.h"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

namespace {

struct FakeBoostPort {
  std::atomic<uint64_t> nowTick { 1000 };
  uint64_t cooldown = 1000;
  uint64_t refresh = 250;
  std::atomic<bool> failNext { false };
  std::atomic<bool> alwaysFail { false };

  std::atomic<unsigned> calls { 0 };
  std::atomic<bool> lastActive { false };
  std::atomic<bool> serverActive { false };

  uint64_t now () { return nowTick.load (std::memory_order_acquire); }
  uint64_t retryCooldownTicks () { return cooldown; }
  uint64_t refreshIntervalTicks () { return refresh; }
  bool sendBoost (bool active)
  {
    calls.fetch_add (1, std::memory_order_acq_rel);
    lastActive.store (active, std::memory_order_release);
    if (alwaysFail.load (std::memory_order_acquire)) return false;
    if (failNext.exchange (false, std::memory_order_acq_rel)) return false;
    serverActive.store (active, std::memory_order_release);
    return true;
  }
};

struct FakeQosPort {
  uint64_t nowUs = 1000;
  int nextHandle = 1;
  int activeHandle = -1;
  bool armPending = false;
  bool want = true;
  uint64_t now () { return nowUs; }
  uint64_t ticks (uint32_t us) { return us; }
  int hold (uint32_t)
  {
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

static void testFastPathAndRefresh ()
{
  FakeBoostPort port;
  ufs_cpu_boost::BoostState st;

  // Repeated idle calls emit zero platform calls.
  ufs_cpu_boost::sync (port, st, false);
  ufs_cpu_boost::sync (port, st, false);
  assert (port.calls.load () == 0u);
  assert (!port.serverActive.load ());

  // Engage emits one up call.
  ufs_cpu_boost::sync (port, st, true);
  assert (port.calls.load () == 1u);
  assert (port.serverActive.load ());
  assert (st.boostsUp == 1ull && st.boostsDown == 0ull && st.refreshes == 0ull);

  // Repeated active calls before refresh interval hit fast path (zero extra calls).
  port.nowTick.store (1100);
  ufs_cpu_boost::sync (port, st, true);
  port.nowTick.store (1249);
  ufs_cpu_boost::sync (port, st, true);
  assert (port.calls.load () == 1u);

  // Crossing refreshIntervalTicks refreshes the lease once.
  port.nowTick.store (1250);
  ufs_cpu_boost::sync (port, st, true);
  assert (port.calls.load () == 2u);
  assert (port.serverActive.load ());
  assert (st.boostsUp == 1ull && st.refreshes == 1ull);

  // Clean release to 0 on idle.
  ufs_cpu_boost::sync (port, st, false);
  assert (port.calls.load () == 3u);
  assert (!port.serverActive.load ());
  assert (st.boostsDown == 1ull);

  // Subsequent idle calls stay silent.
  ufs_cpu_boost::sync (port, st, false);
  assert (port.calls.load () == 3u);
}

static void testOptOutAndCooldownForceRelease ()
{
  FakeBoostPort port;
  ufs_cpu_boost::BoostState st;

  // Opt-out (native-ufs-cpu-boost=0) emits zero engage calls.
  st.enabled = false;
  ufs_cpu_boost::sync (port, st, true);
  assert (port.calls.load () == 0u);
  assert (!port.serverActive.load ());

  // Re-enable, fail first send, verify cooldown suppresses immediate retry.
  st.enabled = true;
  port.failNext.store (true);
  ufs_cpu_boost::sync (port, st, true);
  assert (port.calls.load () == 1u);
  assert (st.sendErrors == 1ull);
  assert (!port.serverActive.load ());

  port.nowTick.store (1500);  // inside 1000-tick cooldown
  ufs_cpu_boost::sync (port, st, true);
  assert (port.calls.load () == 1u);

  // Force release (quiesce / s2idle / stop) bypasses cooldown and sends 0.
  ufs_cpu_boost::sync (port, st, false, true);
  assert (port.calls.load () == 2u);
  assert (!port.lastActive.load ());
  assert (!port.serverActive.load ());
  assert (st.boostsDown == 1ull);

  // Engage succeeds cleanly once cooldown clears.
  port.nowTick.store (3000);
  ufs_cpu_boost::sync (port, st, true);
  assert (port.calls.load () == 3u);
  assert (port.serverActive.load ());

  // Disabling while engaged forces a clean release to 0.
  st.enabled = false;
  ufs_cpu_boost::sync (port, st, true);
  assert (port.calls.load () == 4u);
  assert (!port.serverActive.load ());
}

static void testQosLifecycleIntegration ()
{
  FakeQosPort qosPort;
  UfsCpuQos qos;
  FakeBoostPort boostPort;
  ufs_cpu_boost::BoostState st;

  auto isActive = [&] () {
    return !qos.quiesced && (qos.handle >= 0 || qos.inflight > 0);
  };

  // First command engages boost.
  ufsCpuQosBegin (qosPort, qos);
  ufs_cpu_boost::sync (boostPort, st, isActive ());
  assert (boostPort.serverActive.load ());
  assert (boostPort.calls.load () == 1u);

  // End command: still held during 10 ms linger.
  ufsCpuQosEnd (qosPort, qos);
  if (!isActive ()) ufs_cpu_boost::sync (boostPort, st, false);
  assert (boostPort.serverActive.load ());

  // Linger timer expires -> releases boost cleanly.
  qosPort.nowUs += kUfsCpuQosLingerUs;
  ufsCpuQosTimer (qosPort, qos);
  ufs_cpu_boost::sync (boostPort, st, isActive ());
  assert (!boostPort.serverActive.load ());
  assert (boostPort.calls.load () == 2u);

  // Resume with active command re-engages, quiesce releases immediately (forced).
  ufsCpuQosBegin (qosPort, qos);
  ufs_cpu_boost::sync (boostPort, st, isActive ());
  assert (boostPort.serverActive.load ());

  ufsCpuQosQuiesce (qosPort, qos);
  ufs_cpu_boost::sync (boostPort, st, false, true);
  assert (!boostPort.serverActive.load ());
  assert (boostPort.calls.load () == 4u);
}

static void testConcurrentStress ()
{
  FakeBoostPort port;
  port.refresh = 0;  // isolate transition serialization
  ufs_cpu_boost::BoostState st;

  std::vector<std::thread> threads;
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back ([&port, &st, t] () {
      for (int i = 0; i < 2000; ++i) {
        port.nowTick.fetch_add (1, std::memory_order_relaxed);
        const bool want = ((i + t) & 3) != 0;
        ufs_cpu_boost::sync (port, st, want);
      }
    });
  }
  for (auto &th : threads) th.join ();

  // Forced final release must leave server strictly disengaged.
  ufs_cpu_boost::sync (port, st, false, true);
  assert (!port.serverActive.load ());
  assert (__atomic_load_n (&st.sent, __ATOMIC_ACQUIRE) == 0u);
  assert (__atomic_load_n (&st.desired, __ATOMIC_ACQUIRE) == 0u);
}

}  // namespace

int main ()
{
  testFastPathAndRefresh ();
  testOptOutAndCooldownForceRelease ();
  testQosLifecycleIntegration ();
  testConcurrentStress ();
  std::puts ("storage_boost: ok");
  return 0;
}
