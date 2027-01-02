// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// c++ -std=c++20 -Wall -Wextra -Werror -I.. user_control_host.cpp -o /tmp/user_control_host && /tmp/user_control_host
#include "WifiUserControl.h"
#include "WifiApple80211.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
using namespace pianowifi;
using namespace pianowifi::a80211;
static unsigned failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static void radioCycles()
{
  WifiUserControl owner;
  uint32_t previousOff = owner.read();
  for (unsigned cycle = 1; cycle <= 4; ++cycle) {
    const uint32_t off = owner.setPower(false);
    CHECK(owner.serial(off) == owner.serial(previousOff) + 1);
    CHECK(owner.setPower(false) == off && owner.radioStop() && !owner.join());
    CHECK(!owner.radioOffConfirmed(off));
    if (cycle > 1) {
      owner.radioOff(previousOff);
      CHECK(!owner.radioOffConfirmed(previousOff) && !owner.radioOffConfirmed(off));
      CHECK(owner.pending(off) && owner.radioStop());
    }

    // The worker captures OFF before checking the physical pins. ON can
    // arrive before the readback completes without changing this serial.
    const bool quickOn = cycle % 2 != 0;
    if (quickOn) {
      const uint32_t on = owner.setPower(true);
      CHECK(owner.serial(on) == owner.serial(off) && owner.setPower(true) == on);
      CHECK(owner.radioStop() && !owner.allowed(on) && !owner.radioOffConfirmed(off));
    }
    owner.radioOff(off);
    CHECK(owner.radioOffConfirmed(off) && !owner.pending(owner.read()));
    CHECK(owner.power(owner.read()) == quickOn && owner.radioStop() == !quickOn);
    if (cycle > 1) {
      owner.radioOff(previousOff);
      CHECK(owner.radioOffConfirmed(off) && !owner.radioOffConfirmed(previousOff));
    }
    CHECK(owner.serial(owner.setPower(true)) == owner.serial(off));
    CHECK(owner.allowed(owner.read()) && !owner.radioStop());
    previousOff = off;
  }
}

static void joinReceipt()
{
  WifiJoinRequest request;
  request.cancel();
  CHECK(!request.currentReceipt(1, 0, 0, false, false));
  request.accept(1, 2, 0);
  CHECK(request.currentReceipt(2, 0, 0, false, false) == 1); // airportd pending at boot
  request.consume(3);
  CHECK(request.currentReceipt(3, 0, 1, true, false) == 1);
  CHECK(!request.currentReceipt(3, 0, 1, false, false)); // loss before authorization
  CHECK(!request.currentReceipt(3 + WifiJoinRequest::kTimeoutMs, 0, 1, true, false));
  CHECK(request.finish(1, 1, 4, 0));
  CHECK(request.currentReceipt(4, 0, 1, true, true) == 1); // live duplicate, including PS-only change
  CHECK(!request.currentReceipt(5, 0, 0, true, true)); // another station's generation
  CHECK(!request.currentReceipt(5, 0, 1, false, false)); // link loss without a new radio pass
  request.cancel(); // SET19 OFF
  CHECK(request.generation == 1 && !request.currentReceipt(6, 0, 1, true, true));
  CHECK(!request.currentReceipt(7, 1, 0, false, false)); // radio ready after ON
  request.accept(2, 8, 1);
  request.consume(8);
  CHECK(request.finish(2, 1, 9, 1));
  CHECK(request.currentReceipt(10, 1, 2, true, true) == 2); // radio retained on sleep/wake
  CHECK(!request.currentReceipt(11, 2, 2, true, true)); // old receipt across parked sleep/wake
  request.accept(3, 12, 2);
  CHECK(!request.currentReceipt(13, 3, 0, false, false)); // pending receipt across a restart
  request.consume(13);
  CHECK(request.finish(3, 1, 14, 3)); // queued request establishes a live association on the new pass
  CHECK(request.currentReceipt(14, 3, 3, true, true) == 3);
  request.accept(4, 15, 3);
  request.consume(15);
  CHECK(request.finish(4, 2, 16, 3));
  CHECK(!request.currentReceipt(16, 3, 4, true, false));
  // A request the driver runs again on a later pass (a wake's restart, a rejoin) is current on that pass.
  request.accept(5, 17, 3);
  request.consume(18);
  CHECK(request.finish(5, 1, 19, 3) && request.currentReceipt(20, 3, 5, true, true) == 5);
  request.rearm(21, 4);
  CHECK(request.currentReceipt(21, 4, 5, false, false) == 5 && !request.currentReceipt(21, 3, 5, true, true));
  request.consume(22);
  CHECK(request.finish(5, 1, 23, 4) && request.currentReceipt(24, 4, 5, true, true) == 5);
}

int main()
{
  radioCycles();
  joinReceipt();
  WifiUserControl u;
  CHECK(u.allowed(u.read()));
  // Sleep preparation can disconnect without changing logical radio power.
  // Wake can reapply ON. It cannot bypass teardown or grant a native join.
  const uint32_t sleepLeave = u.disconnect();
  CHECK(WifiUserControl::power(u.read()) && !u.allowed(u.read()));
  u.setPower(true);
  CHECK(u.pending(sleepLeave) && !u.allowed(u.read()));
  u.stopped(sleepLeave);
  CHECK(u.allowed(u.read()));
  const uint32_t completedLeave = u.disconnect();
  u.stopped(completedLeave);
  CHECK(!u.allowed(u.read())); // ordinary leave stays idle until a command
  const uint32_t wakeOn = u.setPower(true);
  CHECK(WifiUserControl::serial(wakeOn) == WifiUserControl::serial(completedLeave));
  CHECK(u.allowed(wakeOn) && !u.radioStop());
  CHECK(u.setPower(true) == wakeOn); // repeated ON has no further effect
  for (unsigned cycle = 0; cycle < 3; ++cycle) {
    const uint32_t leave = u.disconnect();
    CHECK(!u.allowed(u.read()) && u.pending(leave) && WifiUserControl::power(leave));
    CHECK(u.disconnect() == leave); // repeat leave is idempotent
    CHECK(u.join());               // quick new join cannot skip the old teardown
    CHECK(!u.allowed(u.read()));
    u.stopped(leave);
    CHECK(u.allowed(u.read()));
    const uint32_t off = u.setPower(false);
    CHECK(!u.join() && !u.allowed(u.read()) && u.radioStop());
    CHECK(!u.radioOffConfirmed(off));
    CHECK(u.setPower(false) == off);
    u.setPower(true);              // quick off/on still physically cycles
    CHECK(u.radioStop() && !u.allowed(u.read()));
    u.stopped(off);                // station down alone is insufficient
    CHECK(u.radioStop() && !u.allowed(u.read()) && !u.radioOffConfirmed(off));
    u.radioOff(u.read());          // DMA quiesced and WLAN_EN low
    CHECK(!u.radioStop() && u.allowed(u.read()) && u.radioOffConfirmed(off));
  }
  // No-profile/failure park: there is no station left, so the idle worker
  // acknowledges the leave before using the queued SET20 as a restart cue.
  const uint32_t idleLeave = u.disconnect();
  CHECK(u.join() && !u.allowed(u.read()));
  u.stopped(idleLeave);
  CHECK(u.allowed(u.read()));
  // SET20 is one attempt per generation. Neither ON, retained profiles, nor
  // a canceled authorization can start or resurrect that attempt.
  WifiJoinRequest request;
  CHECK(request.canStart(100)); // RAM-only profile mode
  request.cancel();
  CHECK(request.nativeOwner && !request.canStart(100) && request.result(100) == 2);
  request.accept(10, 100, 0);
  CHECK(request.canStart(100) && request.result(100) == 0);
  request.consume(100);
  CHECK(!request.canStart(101) && request.result(9599) == 0);
  CHECK(request.result(9600) == 9 && request.finish(10, 1, 9600, 0));
  CHECK(request.result(9601) == 1 && !request.canStart(9601));
  request.accept(11, 9700, 0);
  CHECK(!request.finish(10, 1, 9700, 0) && request.result(9700) == 0);
  request.consume(9700);
  CHECK(request.finish(11, 1, 9701, 0) && request.result(9701) == 1);
  CHECK(!request.canStart(20000)); // wake/link loss cannot replay it
  request.cancel();             // SET22, or physical OFF
  CHECK(request.result(20001) == 2 && !request.canStart(20001));
  CHECK(!request.finish(11, 1, 20002, 0) && request.result(20002) == 2);
  request.accept(12, 20003, 0);
  CHECK(request.canStart(20003) && request.result(20003) == 0);
  request.consume(20003);
  CHECK(request.finish(12, 2, 20004, 0) && request.result(20004) == 2);
  const uint32_t first = u.disconnect();
  CHECK(u.join());
  const uint32_t later = u.disconnect();
  u.stopped(first);                // a late completion cannot consume a newer stop
  CHECK(u.pending(later));
  u.stopped(later);
  CHECK(!u.pending(later) && !u.allowed(u.read()));
  CHECK(u.join() && u.allowed(u.read()));
  const uint32_t off = u.setPower(false);
  u.setPower(true);
  u.setPower(false);               // new off between physical off and acknowledgement
  u.radioOff(off);
  CHECK(u.radioStop() && u.pending(u.read()));
  u.radioOff(u.read());
  CHECK(!WifiUserControl::power(u.read()) && !u.pending(u.read()));
  u.setPower(true);
  CHECK(u.allowed(u.read()));
  // Polling GET13/19/21 before the timer does not consume events. Exactly one
  // notification survives repeated polls, with coherent current reads.
  Association canceled = {}, newJoin = {}, failed = {};
  canceled.result = 2;
  CHECK(!associationLinkDownEvent(canceled, newJoin)); // canceled2 -> fresh pending0 must not abort auto-join
  failed.result = 2;
  CHECK(associationLinkDownEvent(newJoin, failed));
  Association oldLink = {}; oldLink.associated = oldLink.authorized = true; oldLink.result = 1;
  CHECK(associationLinkDownEvent(oldLink, newJoin));
  State st;
  Association connected = {};
  connected.associated = connected.authorized = true;
  observeAssociation(st, connected, true, true);
  for (unsigned i = 0; i < 4; ++i) {
    const Association old = observeAssociation(st, Association{}, false, false);
    CHECK(associationTransition(old, st.association).disconnected);
    CHECK(!st.power && st.eventPower);
  }
  Association old = observeAssociation(st, Association{}, false, true);
  CHECK(associationTransition(old, st.association).disconnected && !st.eventPower);
  old = observeAssociation(st, Association{}, false, true);
  CHECK(!associationTransition(old, st.association).disconnected);

  // planParkWait(): zero periodic timers when Wi-Fi is disabled or parked.
  {
    ParkWaitPlan p = planParkWait(true, true, true, true, true, 10, 100);
    CHECK(p.mode == ParkWaitMode::Stop && p.waitMs == 0);
    p = planParkWait(false, true, false, false, true, 10, 100);
    CHECK(p.mode == ParkWaitMode::IdleForever && p.waitMs == 0);
    p = planParkWait(false, true, true, false, true, 10, 100);
    CHECK(p.mode == ParkWaitMode::OffPinRetry && p.waitMs == kOffPinRetryMs);
    p = planParkWait(false, false, false, true, false, 10, 100);
    CHECK(p.mode == ParkWaitMode::IdleForever && p.waitMs == 0);
    p = planParkWait(false, false, false, false, true, 10, 100);
    CHECK(p.mode == ParkWaitMode::IdleForever && p.waitMs == 0);
    p = planParkWait(false, false, false, false, false, 10, 110);
    CHECK(p.mode == ParkWaitMode::BackoffTimed && p.waitMs == 100);
    p = planParkWait(false, false, false, false, false, 110, 110);
    CHECK(p.mode == ParkWaitMode::ContinueNow && p.waitMs == 0);
  }

  // WifiParkGate: zero idle polling while parked, immediate wake on signal,
  // zero lost wakeups when signal races ahead of wait(), and timed backoff wake.
  {
    struct HostParkOps {
      std::mutex mu;
      std::condition_variable_any cv;
      std::atomic<unsigned> sleeps{0};
      std::atomic<unsigned> timedSleeps{0};
      void lock() { mu.lock(); }
      void unlock() { mu.unlock(); }
      void wakeAll() { cv.notify_all(); }
      void sleepForever() {
        ++sleeps;
        cv.wait(mu);
      }
      void sleepMs(uint64_t ms) {
        ++timedSleeps;
        cv.wait_for(mu, std::chrono::milliseconds(ms));
      }
    };

    HostParkOps ops;
    WifiParkGate gate;
    WifiUserControl ctrl;
    const uint32_t off = ctrl.setPower(false);
    ctrl.radioOff(off);

    // 1. Lost-wakeup immunity: signal() arrives after epoch() sample, before wait().
    const uint32_t preEpoch = gate.epoch();
    ctrl.setPower(true);
    gate.signal(ops);
    CHECK(!gate.wait(ops, preEpoch, false, 0));
    CHECK(ops.sleeps.load() == 0);

    // 2. Indefinite park while Wi-Fi is OFF and kCycle cleared: blocks cleanly with 1 sleep
    //    (0 periodic polls) and wakes immediately when power ON signals the gate.
    const uint32_t off2 = ctrl.setPower(false);
    ctrl.radioOff(off2);
    std::atomic<unsigned> loops{0};
    std::atomic<bool> exited{false};
    std::thread worker([&] {
      for (;;) {
        const uint32_t ep = gate.epoch();
        ++loops;
        const uint32_t w = ctrl.read();
        if (WifiUserControl::power(w) && !(w & WifiUserControl::kCycle)) break;
        const ParkWaitPlan plan = planParkWait(false, true, (w & WifiUserControl::kCycle) != 0, false, true, 0, 0);
        gate.wait(ops, ep, plan.mode != ParkWaitMode::IdleForever, plan.waitMs);
      }
      exited.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    CHECK(!exited.load());
    CHECK(loops.load() == 1 && ops.sleeps.load() == 1);
    const auto t0 = std::chrono::steady_clock::now();
    ctrl.setPower(true);
    gate.signal(ops);
    worker.join();
    const auto wakeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
    CHECK(exited.load() && loops.load() == 2 && wakeMs < 500);

    // 3. Timed failure backoff expires once without busy polling, and wakes early on signal.
    const uint32_t epTimed = gate.epoch();
    const auto t1 = std::chrono::steady_clock::now();
    CHECK(gate.wait(ops, epTimed, true, 30));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t1)
                             .count();
    CHECK(ops.timedSleeps.load() == 1 && elapsed >= 20);

    std::atomic<bool> earlyDone{false};
    std::thread earlyWorker([&] {
      const uint32_t ep = gate.epoch();
      gate.wait(ops, ep, true, 5000);
      earlyDone.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto t2 = std::chrono::steady_clock::now();
    gate.signal(ops);
    earlyWorker.join();
    const auto earlyMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t2)
                             .count();
    CHECK(earlyDone.load() && earlyMs < 500);

    // 4. planParkAckWait() + opt-in gParkAckGate (piano-wifi-park-event=1, default 0):
    //    exact decision table, immediate wake on signal, deadline respect, zero double-sleep/lost-wakeup.
    ParkAckPlan ap = planParkAckWait(true, 10, 100);
    CHECK(ap.mode == ParkAckMode::Done && ap.waitMs == 0);
    ap = planParkAckWait(true, 100, 100);
    CHECK(ap.mode == ParkAckMode::Done && ap.waitMs == 0);
    ap = planParkAckWait(false, 10, 100);
    CHECK(ap.mode == ParkAckMode::WaitTimed && ap.waitMs == 90);
    ap = planParkAckWait(false, 100, 100);
    CHECK(ap.mode == ParkAckMode::TimedOut && ap.waitMs == 0);
    ap = planParkAckWait(false, 150, 100);
    CHECK(ap.mode == ParkAckMode::TimedOut && ap.waitMs == 0);

    HostParkOps ackOps;
    WifiParkGate ackGate;
    std::atomic<uint32_t> parkedFor{0};
    constexpr uint32_t kSleepSeq = 7;

    // 4a. Lost-wakeup immunity when ack arrives between epoch() and wait().
    const uint32_t preAckEp = ackGate.epoch();
    parkedFor.store(kSleepSeq, std::memory_order_release);
    ackGate.signal(ackOps);
    CHECK(!ackGate.wait(ackOps, preAckEp, true, 5000));
    CHECK(ackOps.timedSleeps.load() == 0);

    // 4b. Immediate wake when park confirmation signals before deadline.
    parkedFor.store(0, std::memory_order_release);
    std::atomic<bool> ackDone{false};
    std::atomic<unsigned> ackIters{0};
    std::thread ackWaiter([&] {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
      for (;;) {
        const uint32_t ep = ackGate.epoch();
        ++ackIters;
        const bool cond = parkedFor.load(std::memory_order_acquire) >= kSleepSeq;
        const auto now = std::chrono::steady_clock::now();
        const uint64_t rem = now < deadline
            ? static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count() + 1)
            : 0;
        const ParkAckPlan p = planParkAckWait(cond, 0, rem);
        if (p.mode != ParkAckMode::WaitTimed) break;
        ackGate.wait(ackOps, ep, true, p.waitMs);
      }
      ackDone.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto tAck = std::chrono::steady_clock::now();
    parkedFor.store(kSleepSeq, std::memory_order_release);
    ackGate.signal(ackOps);
    ackWaiter.join();
    const auto ackWakeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - tAck)
                               .count();
    CHECK(ackDone.load() && ackWakeMs < 500 && ackOps.timedSleeps.load() == 1 && ackIters.load() == 2);

    // 4c. Deadline expiry with no signal wakes once and respects timeout.
    const unsigned beforeTimed = ackOps.timedSleeps.load();
    const uint32_t epExp = ackGate.epoch();
    const auto tExp = std::chrono::steady_clock::now();
    CHECK(ackGate.wait(ackOps, epExp, true, 30));
    const auto expMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - tExp)
                           .count();
    CHECK(ackOps.timedSleeps.load() == beforeTimed + 1 && expMs >= 20 && expMs < 500);

    // 4d. Concurrent signal/wait stress (ASan/UBSan race & double-sleep check).
    std::atomic<uint32_t> seq{0};
    constexpr uint32_t kRounds = 50;
    std::thread producer([&] {
      for (uint32_t i = 1; i <= kRounds; ++i) {
        seq.store(i, std::memory_order_release);
        ackGate.signal(ackOps);
        std::this_thread::yield();
      }
    });
    uint32_t seen = 0;
    while (seen < kRounds) {
      const uint32_t ep = ackGate.epoch();
      const uint32_t cur = seq.load(std::memory_order_acquire);
      if (cur > seen) {
        seen = cur;
        continue;
      }
      ackGate.wait(ackOps, ep, true, 200);
    }
    producer.join();
    CHECK(seen == kRounds);

    // 5. c0db1a5 residual fix: planParkAckRace() guards gRadioStopped, !gLadderActive,
    //    unified wokeEarly (independent of parkEvent), and single non-duplicate parkAckSignal().
    {
      ParkAckOutcome r = planParkAckRace(true, false, false, true, 10, 100);
      CHECK(r.mode == ParkAckMode::Done && r.stop == ParkAckStop::Confirmed && r.waitMs == 0);
      r = planParkAckRace(false, true, false, true, 10, 100);
      CHECK(r.mode == ParkAckMode::Done && r.stop == ParkAckStop::WokeEarly && r.waitMs == 0);
      r = planParkAckRace(false, false, true, true, 10, 100);
      CHECK(r.mode == ParkAckMode::Done && r.stop == ParkAckStop::RadioStopped && r.waitMs == 0);
      r = planParkAckRace(false, false, false, false, 10, 100);
      CHECK(r.mode == ParkAckMode::Done && r.stop == ParkAckStop::LadderInactive && r.waitMs == 0);
      r = planParkAckRace(false, false, false, true, 100, 100);
      CHECK(r.mode == ParkAckMode::TimedOut && r.stop == ParkAckStop::TimedOut && r.waitMs == 0);
      r = planParkAckRace(false, false, false, true, 25, 100);
      CHECK(r.mode == ParkAckMode::WaitTimed && r.stop == ParkAckStop::None && r.waitMs == 75);
      // Priority: Confirmed beats WokeEarly/RadioStopped/LadderInactive.
      r = planParkAckRace(true, true, true, false, 200, 100);
      CHECK(r.mode == ParkAckMode::Done && r.stop == ParkAckStop::Confirmed);
      // Priority: WokeEarly beats RadioStopped/LadderInactive.
      r = planParkAckRace(false, true, true, false, 200, 100);
      CHECK(r.mode == ParkAckMode::Done && r.stop == ParkAckStop::WokeEarly);
    }

    // 5a. Live WifiParkGate wake on gRadioStopped while waiting for park/off ack.
    {
      HostParkOps ops;
      WifiParkGate gate;
      std::atomic<bool> radioStopped{false}, ladderActive{true};
      std::atomic<ParkAckStop> exitStop{ParkAckStop::None};
      std::thread waiter([&] {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
        for (;;) {
          const uint32_t ep = gate.epoch();
          const auto now = std::chrono::steady_clock::now();
          const uint64_t rem = now < dl
              ? static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(dl - now).count() + 1)
              : 0;
          const ParkAckOutcome o = planParkAckRace(false, false, radioStopped.load(std::memory_order_acquire),
                                                   ladderActive.load(std::memory_order_acquire), 0, rem);
          if (o.mode != ParkAckMode::WaitTimed) {
            exitStop.store(o.stop, std::memory_order_release);
            break;
          }
          gate.wait(ops, ep, true, o.waitMs);
        }
      });
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      const auto t0 = std::chrono::steady_clock::now();
      radioStopped.store(true, std::memory_order_release);
      gate.signal(ops);
      waiter.join();
      const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
      CHECK(exitStop.load() == ParkAckStop::RadioStopped && ms < 500 && ops.timedSleeps.load() == 1);
    }

    // 5b. Live WifiParkGate wake on !gLadderActive while waiting for park/off ack.
    {
      HostParkOps ops;
      WifiParkGate gate;
      std::atomic<bool> ladderActive{true};
      std::atomic<ParkAckStop> exitStop{ParkAckStop::None};
      std::thread waiter([&] {
        const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
        for (;;) {
          const uint32_t ep = gate.epoch();
          const auto now = std::chrono::steady_clock::now();
          const uint64_t rem = now < dl
              ? static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(dl - now).count() + 1)
              : 0;
          const ParkAckOutcome o = planParkAckRace(false, false, false,
                                                   ladderActive.load(std::memory_order_acquire), 0, rem);
          if (o.mode != ParkAckMode::WaitTimed) {
            exitStop.store(o.stop, std::memory_order_release);
            break;
          }
          gate.wait(ops, ep, true, o.waitMs);
        }
      });
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      const auto t0 = std::chrono::steady_clock::now();
      ladderActive.store(false, std::memory_order_release);
      gate.signal(ops);
      waiter.join();
      const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
      CHECK(exitStop.load() == ParkAckStop::LadderInactive && ms < 500 && ops.timedSleeps.load() == 1);
    }

    // 5c. Unified single-signal transition model for restartWait() parkedFor < sleepNow (no duplicate signal).
    {
      HostParkOps ops;
      WifiParkGate gate;
      uint32_t parkedFor = 0;
      auto publishPark = [&](uint32_t sleepNow) {
        if (parkedFor < sleepNow) {
          parkedFor = sleepNow;
          gate.signal(ops);
        }
      };
      const uint32_t ep0 = gate.epoch();
      publishPark(1);
      publishPark(1);   // repeated turn for same sleep must NOT emit a duplicate signal
      CHECK(gate.epoch() == ep0 + 1 && parkedFor == 1);
      publishPark(2);   // new sleep emits exactly one signal
      CHECK(gate.epoch() == ep0 + 2 && parkedFor == 2);
    }

    // 6. Wave z84: sleep-prep SET 22 (leave/disconnect) vs kCycle serial race, reportedPower(), canReportJoinReceipt().
    {
      WifiUserControl ctl;
      CHECK(WifiUserControl::reportedPower(ctl.read()));
      CHECK(WifiUserControl::canReportJoinReceipt(ctl.read(), true, false));
      CHECK(!WifiUserControl::canReportJoinReceipt(ctl.read(), false, false));
      CHECK(!WifiUserControl::canReportJoinReceipt(ctl.read(), true, true));

      // Physical OFF sets kCycle and advances serial; reportedPower stays ON until worker confirms radioOff().
      const uint32_t offReq = ctl.setPower(false);
      CHECK((offReq & WifiUserControl::kCycle) != 0 && !WifiUserControl::power(offReq));
      CHECK(WifiUserControl::reportedPower(offReq));
      CHECK(!WifiUserControl::canReportJoinReceipt(offReq, true, false));
      CHECK(!ctl.radioOffConfirmed(offReq));

      // Quick ON re-sets kPower|kJoin while kCycle is still pending; sleep-prep SET 22 (leave) clears kJoin
      // WITHOUT advancing kSerial so the worker's radioOff(offReq) still confirms the pending physical cycle!
      const uint32_t onWhileCycling = ctl.setPower(true);
      CHECK(WifiUserControl::serial(onWhileCycling) == WifiUserControl::serial(offReq));
      CHECK((onWhileCycling & (WifiUserControl::kPower | WifiUserControl::kJoin | WifiUserControl::kCycle)) ==
            (WifiUserControl::kPower | WifiUserControl::kJoin | WifiUserControl::kCycle));
      const uint32_t afterLeave = ctl.leave();
      CHECK(WifiUserControl::serial(afterLeave) == WifiUserControl::serial(offReq));
      CHECK((afterLeave & WifiUserControl::kCycle) != 0 && (afterLeave & WifiUserControl::kJoin) == 0);
      ctl.radioOff(offReq);
      CHECK(ctl.radioOffConfirmed(offReq));

      // Once kCycle clears and power is OFF, reportedPower() transitions to false.
      const uint32_t off2 = ctl.setPower(false);
      CHECK(WifiUserControl::reportedPower(off2));
      ctl.radioOff(off2);
      CHECK(ctl.radioOffConfirmed(off2));
      CHECK(!WifiUserControl::reportedPower(ctl.read()));
    }
  }

  std::printf("user_control_host: %s\n", failures ? "FAILED" : "all passed");
  return failures ? 1 : 0;
}
