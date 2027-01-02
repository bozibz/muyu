// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for ErhaiBtGeniIrqOps and ErhaiBtWakeGate (ASan + UBSan).
#include "ErhaiBtUartIrq.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>
#include <vector>

namespace {

using sm8750bt::ErhaiBtGeniIrqOps;
using sm8750bt::ErhaiBtIrqGate;
using sm8750bt::ErhaiBtWakeGate;

static void testGeniSIrqNarrowAndFlush()
{
  struct MockSe {
    uint32_t sIrqStatus = 0, sIrqEn = 0, rxFifoStatus = 0, seIrqEn = 0;
    uint32_t seIrqReads = 0, sIrqClearWrites = 0, sIrqEnClearWrites = 0, sIrqEnSetWrites = 0;
    uint32_t injectRxOnClear = 0;
    uint32_t rd(uint32_t reg)
    {
      if (reg == ErhaiBtGeniIrqOps::kRegSIrqStatus) return sIrqStatus;
      if (reg == ErhaiBtGeniIrqOps::kRegSIrqEn) return sIrqEn;
      if (reg == ErhaiBtGeniIrqOps::kRegRxFifoStatus) return rxFifoStatus;
      if (reg == ErhaiBtGeniIrqOps::kRegSeIrqEn) {
        ++seIrqReads;
        return seIrqEn;
      }
      return 0u;
    }
    void wr(uint32_t reg, uint32_t val)
    {
      if (reg == ErhaiBtGeniIrqOps::kRegSIrqEnClear) {
        sIrqEn &= ~val;
        ++sIrqEnClearWrites;
      } else if (reg == ErhaiBtGeniIrqOps::kRegSIrqEnSet) {
        sIrqEn |= val;
        ++sIrqEnSetWrites;
      } else if (reg == ErhaiBtGeniIrqOps::kRegSIrqClear) {
        sIrqStatus &= ~val;
        ++sIrqClearWrites;
        if (injectRxOnClear) {
          rxFifoStatus = injectRxOnClear;
          injectRxOnClear = 0;
        }
      } else if (reg == ErhaiBtGeniIrqOps::kRegSeIrqEn) {
        seIrqEn = val;
      }
    }
    bool spiLineAsserted() const { return (seIrqEn & ErhaiBtGeniIrqOps::kBitSeSIrqOut) && (sIrqStatus & sIrqEn); }
  };

  // Case 1: Polled mode leaves kSCommonIrqs enabled and stale RX_FIFO_LAST latched with empty FIFO.
  // Arming must narrow S_IRQ_EN to RX bits only, clear all stale S_IRQ_STATUS, and keep SPI line quiet.
  MockSe se;
  const uint32_t kPolledSIrqEn = 0x3eu | 0x3e00u | (1u << 24) | (1u << 25) | ErhaiBtGeniIrqOps::kBitRxIrqs;
  se.sIrqEn = kPolledSIrqEn;
  se.sIrqStatus = (1u << 27) | (1u << 4) | (1u << 10);
  se.rxFifoStatus = 0;
  uint32_t savedEn = 0;
  bool hasSaved = false;
  auto rd = [&](uint32_t r) { return se.rd(r); };
  auto wr = [&](uint32_t r, uint32_t v) { se.wr(r, v); };
  assert(ErhaiBtGeniIrqOps::arm(rd, wr, savedEn, hasSaved));
  assert(hasSaved && savedEn == kPolledSIrqEn);
  assert(se.sIrqEn == ErhaiBtGeniIrqOps::kBitRxIrqs);
  assert(se.sIrqStatus == 0u);
  assert(se.seIrqEn == ErhaiBtGeniIrqOps::kBitSeSIrqOut);
  assert(!se.spiLineAsserted());
  assert(se.sIrqEnClearWrites == 1u && se.sIrqClearWrites == 1u && se.seIrqReads == 1u);

  // Incoming RX asserts SPI line; ISR masks SE_IRQ_EN and flushes via readback before EOI.
  se.sIrqStatus = 1u << 27;
  se.rxFifoStatus = 2u;
  assert(se.spiLineAsserted());
  ErhaiBtGeniIrqOps::maskInIsr(rd, wr);
  assert(se.seIrqEn == 0u && !se.spiLineAsserted() && se.seIrqReads == 2u);

  // Disarm restores the original polled S_IRQ_EN mask.
  ErhaiBtGeniIrqOps::disarm(rd, wr, savedEn, hasSaved);
  assert(!hasSaved && se.sIrqEn == kPolledSIrqEn && se.seIrqEn == 0u);

  // Case 2: Non-empty FIFO before arm refuses to arm and leaves SE_IRQ_EN untouched.
  assert(!ErhaiBtGeniIrqOps::arm(rd, wr, savedEn, hasSaved));
  assert(!hasSaved && se.seIrqEn == 0u);

  // Case 3: Race where RX arrives right as S_IRQ_CLEAR runs -> aborts arm, restores S_IRQ_EN, never enables SE_IRQ_EN.
  se.rxFifoStatus = 0u;
  se.sIrqStatus = 1u << 26;
  se.injectRxOnClear = 1u;
  assert(!ErhaiBtGeniIrqOps::arm(rd, wr, savedEn, hasSaved));
  assert(!hasSaved && se.seIrqEn == 0u && se.sIrqEn == kPolledSIrqEn);
}

static void testWakeGateRaceFree()
{
  ErhaiBtWakeGate gate;
  int wakes = 0, arms = 0, asserts = 0, unlocks = 0, blocks = 0, locks = 0, clears = 0, disarms = 0;
  bool armOk = true, rxReady = false, kickInArm = false, kickInAssert = false, rxInAssert = false;
  auto reset = [&] {
    wakes = arms = asserts = unlocks = blocks = locks = clears = disarms = 0;
    armOk = true;
    rxReady = kickInArm = kickInAssert = rxInAssert = false;
  };
  auto run = [&](bool canSleep, uint32_t obs, bool rxPending) {
    return gate.waitIfIdle(
        canSleep, obs, rxPending,
        [&] {
          ++arms;
          if (kickInArm) gate.kick([&] { ++wakes; });
          return armOk;
        },
        [&] { return rxReady; },
        [&] {
          ++asserts;
          if (kickInAssert) gate.kick([&] { ++wakes; });
          if (rxInAssert) rxReady = true;
          return true;
        },
        [&] { ++unlocks; },
        [&] {
          assert(unlocks == locks + 1);
          ++blocks;
        },
        [&] { ++locks; }, [&] { ++clears; }, [&] { ++disarms; });
  };

  // Case 1: Normal idle sleep -> arms, asserts wait under lock, unlocks, blocks, relocks, disarms.
  reset();
  assert(run(true, gate.load(), false));
  assert(arms == 1 && asserts == 1 && unlocks == 1 && blocks == 1 && locks == 1 && clears == 0 && disarms == 1);

  // Case 2: Wake arrives after obs snapshot, before waitIfIdle -> returns false immediately without arming.
  reset();
  const uint32_t obsBeforeKick = gate.load();
  gate.kick([&] { ++wakes; });
  assert(!run(true, obsBeforeKick, false));
  assert(wakes == 1 && arms == 0 && asserts == 0 && blocks == 0 && disarms == 0);

  // Case 3: arm() returns false (unattached or RX arrived during arm) -> returns false without sleeping.
  reset();
  armOk = false;
  assert(!run(true, gate.load(), false));
  assert(arms == 1 && asserts == 0 && blocks == 0 && clears == 0 && disarms == 0);

  // Case 4: Wake arrives during arm() -> skips assert_wait and block, still disarms cleanly.
  reset();
  kickInArm = true;
  assert(!run(true, gate.load(), false));
  assert(wakes == 1 && arms == 1 && asserts == 0 && blocks == 0 && clears == 0 && disarms == 1);

  // Case 5: Lost-wakeup race window — IRQ/TX kicks right after assert_wait registers thread ->
  // must call clear_wait, never unlock/block, and disarm cleanly.
  reset();
  kickInAssert = true;
  assert(!run(true, gate.load(), false));
  assert(wakes == 1 && arms == 1 && asserts == 1 && unlocks == 0 && blocks == 0 && locks == 0 && clears == 1 && disarms == 1);

  // Case 6: RX arrives between assert_wait and recheck -> clear_wait, no block, disarm.
  reset();
  rxInAssert = true;
  assert(!run(true, gate.load(), false));
  assert(arms == 1 && asserts == 1 && blocks == 0 && clears == 1 && disarms == 1);

  // Case 7: !canSleep or rxPending returns false immediately with zero side effects.
  reset();
  assert(!run(false, gate.load(), false));
  assert(!run(true, gate.load(), true));
  assert(arms == 0 && asserts == 0 && blocks == 0 && disarms == 0);
}

static void testGeniMIrqTxArmAndRestore()
{
  struct MockTxSe {
    uint32_t mIrqStatus = 0, mIrqEn = 0, sIrqStatus = 0, sIrqEn = 0;
    uint32_t txFifoStatus = 16, rxFifoStatus = 0, seIrqEn = 0;
    uint32_t injectDoneOnClear = 0;
    uint32_t rd(uint32_t reg)
    {
      if (reg == ErhaiBtGeniIrqOps::kRegMIrqStatus) return mIrqStatus;
      if (reg == ErhaiBtGeniIrqOps::kRegMIrqEn) return mIrqEn;
      if (reg == ErhaiBtGeniIrqOps::kRegSIrqStatus) return sIrqStatus;
      if (reg == ErhaiBtGeniIrqOps::kRegSIrqEn) return sIrqEn;
      if (reg == ErhaiBtGeniIrqOps::kRegTxFifoStatus) return txFifoStatus;
      if (reg == ErhaiBtGeniIrqOps::kRegRxFifoStatus) return rxFifoStatus;
      if (reg == ErhaiBtGeniIrqOps::kRegSeIrqEn) return seIrqEn;
      return 0u;
    }
    void wr(uint32_t reg, uint32_t val)
    {
      if (reg == ErhaiBtGeniIrqOps::kRegMIrqEnClear) mIrqEn &= ~val;
      else if (reg == ErhaiBtGeniIrqOps::kRegMIrqEnSet) mIrqEn |= val;
      else if (reg == ErhaiBtGeniIrqOps::kRegMIrqClear) {
        mIrqStatus &= ~val;
        if (injectDoneOnClear) {
          mIrqStatus |= injectDoneOnClear;
          injectDoneOnClear = 0;
        }
      } else if (reg == ErhaiBtGeniIrqOps::kRegSIrqEnClear) sIrqEn &= ~val;
      else if (reg == ErhaiBtGeniIrqOps::kRegSIrqEnSet) sIrqEn |= val;
      else if (reg == ErhaiBtGeniIrqOps::kRegSIrqClear) sIrqStatus &= ~val;
      else if (reg == ErhaiBtGeniIrqOps::kRegSeIrqEn) seIrqEn = val;
    }
  };

  MockTxSe se;
  const uint32_t kOrigM = 0x7eu | (1u << 28);
  const uint32_t kOrigS = 0x3eu | ErhaiBtGeniIrqOps::kBitRxIrqs;
  se.mIrqEn = kOrigM;
  se.sIrqEn = kOrigS;
  se.mIrqStatus = 1u << 29;  // stale non-DONE bit
  uint32_t savedM = 0, savedS = 0;
  bool hasSavedM = false, hasSavedS = false;
  auto rd = [&](uint32_t r) { return se.rd(r); };
  auto wr = [&](uint32_t r, uint32_t v) { se.wr(r, v); };

  // FIFO full + rxOn: arms both M_IRQ watermark and S_IRQ RX bits.
  assert(ErhaiBtGeniIrqOps::armTx(rd, wr, true, 16u, true, savedM, hasSavedM, savedS, hasSavedS));
  assert(hasSavedM && savedM == kOrigM && hasSavedS && savedS == kOrigS);
  assert(se.mIrqEn == ErhaiBtGeniIrqOps::kBitTxFifoWatermark);
  assert(se.sIrqEn == ErhaiBtGeniIrqOps::kBitRxIrqs);
  assert(se.seIrqEn == (ErhaiBtGeniIrqOps::kBitSeMIrqOut | ErhaiBtGeniIrqOps::kBitSeSIrqOut));
  assert(se.mIrqStatus == 0u);
  ErhaiBtGeniIrqOps::disarmTx(rd, wr, savedM, hasSavedM, savedS, hasSavedS);
  assert(!hasSavedM && !hasSavedS && se.mIrqEn == kOrigM && se.sIrqEn == kOrigS && se.seIrqEn == 0u);

  // Waiting for M_CMD_DONE with rxOff: arms ONLY kBitTxCmdDone and kBitSeMIrqOut.
  se.txFifoStatus = 0u;
  se.mIrqStatus = 0u;
  assert(ErhaiBtGeniIrqOps::armTx(rd, wr, false, 16u, false, savedM, hasSavedM, savedS, hasSavedS));
  assert(se.mIrqEn == ErhaiBtGeniIrqOps::kBitTxCmdDone && se.seIrqEn == ErhaiBtGeniIrqOps::kBitSeMIrqOut);
  ErhaiBtGeniIrqOps::disarmTx(rd, wr, savedM, hasSavedM, savedS, hasSavedS);

  // Already DONE -> refuses to sleep immediately without touching SE_IRQ_EN.
  se.mIrqStatus = ErhaiBtGeniIrqOps::kBitTxCmdDone;
  assert(!ErhaiBtGeniIrqOps::armTx(rd, wr, false, 16u, false, savedM, hasSavedM, savedS, hasSavedS));
  assert(!hasSavedM && se.seIrqEn == 0u);

  // Race: M_CMD_DONE arrives right as stale bits are cleared -> aborts arm and restores M_IRQ_EN.
  se.mIrqStatus = 1u << 29;
  se.injectDoneOnClear = ErhaiBtGeniIrqOps::kBitTxCmdDone;
  assert(!ErhaiBtGeniIrqOps::armTx(rd, wr, false, 16u, false, savedM, hasSavedM, savedS, hasSavedS));
  assert(!hasSavedM && se.seIrqEn == 0u && se.mIrqEn == kOrigM);
  assert((se.mIrqStatus & ErhaiBtGeniIrqOps::kBitTxCmdDone) != 0u);

  // RX backpressure regression tests (prevents 100% CPU zero-delay MMIO spin in portSend):
  // 1. rxFifoBytes decoding (full words + kBitRxLast partial bytes).
  assert(ErhaiBtGeniIrqOps::rxFifoBytes(0u) == 0u);
  assert(ErhaiBtGeniIrqOps::rxFifoBytes(3u) == 12u);
  assert(ErhaiBtGeniIrqOps::rxFifoBytes(ErhaiBtGeniIrqOps::kBitRxLast | (2u << ErhaiBtGeniIrqOps::kShiftRxLastValid) | 3u) == 10u);
  assert(ErhaiBtGeniIrqOps::rxFifoBytes(ErhaiBtGeniIrqOps::kBitRxLast | (0u << ErhaiBtGeniIrqOps::kShiftRxLastValid) | 2u) == 8u);

  // 2. Full RX backpressure (rxFreeBytes == 0) with non-empty RX FIFO & full TX FIFO:
  //    MUST arm M_IRQ ONLY (NOT S_IRQ) and return true so waitTx sleeps instead of spinning!
  se.mIrqStatus = 0u;
  se.sIrqStatus = 1u << 26;
  se.txFifoStatus = 16u;
  se.rxFifoStatus = 4u;  // 16 bytes waiting in RX FIFO
  assert(ErhaiBtGeniIrqOps::armTx(rd, wr, true, 16u, true, savedM, hasSavedM, savedS, hasSavedS, 0u));
  assert(hasSavedM && !hasSavedS);
  assert(se.seIrqEn == ErhaiBtGeniIrqOps::kBitSeMIrqOut);
  assert(se.mIrqEn == ErhaiBtGeniIrqOps::kBitTxFifoWatermark);
  ErhaiBtGeniIrqOps::disarmTx(rd, wr, savedM, hasSavedM, savedS, hasSavedS);

  // 3. Partial RX backpressure (rxFreeBytes == 10 < 16 bytes in RX FIFO):
  //    portPoll() cannot pop the 16-byte snapshot, so armTx MUST still arm M_IRQ ONLY and sleep!
  se.mIrqStatus = 0u;
  se.txFifoStatus = 16u;
  se.rxFifoStatus = 4u;  // 16 bytes
  assert(ErhaiBtGeniIrqOps::armTx(rd, wr, true, 16u, true, savedM, hasSavedM, savedS, hasSavedS, 10u));
  assert(hasSavedM && !hasSavedS);
  assert(se.seIrqEn == ErhaiBtGeniIrqOps::kBitSeMIrqOut);
  ErhaiBtGeniIrqOps::disarmTx(rd, wr, savedM, hasSavedM, savedS, hasSavedS);

  // 4. Waiting for M_CMD_DONE under partial RX backpressure (rxFreeBytes == 9 < 10 partial-word RX bytes):
  se.txFifoStatus = 0u;
  se.mIrqStatus = 0u;
  se.rxFifoStatus = ErhaiBtGeniIrqOps::kBitRxLast | (2u << ErhaiBtGeniIrqOps::kShiftRxLastValid) | 3u;  // 10 bytes
  assert(ErhaiBtGeniIrqOps::armTx(rd, wr, false, 16u, true, savedM, hasSavedM, savedS, hasSavedS, 9u));
  assert(hasSavedM && !hasSavedS);
  assert(se.seIrqEn == ErhaiBtGeniIrqOps::kBitSeMIrqOut);
  ErhaiBtGeniIrqOps::disarmTx(rd, wr, savedM, hasSavedM, savedS, hasSavedS);

  // 5. Exact fit (rxFreeBytes == 10 == 10 RX bytes): portPoll() CAN drain it -> returns false immediately!
  assert(!ErhaiBtGeniIrqOps::armTx(rd, wr, false, 16u, true, savedM, hasSavedM, savedS, hasSavedS, 10u));
  assert(!hasSavedM && !hasSavedS && se.seIrqEn == 0u);
}

static void testIrqGateDestroyOrderAndRaceFree()
{
  // 1. Exact ordering: disable SPI line -> mask hardware source -> free lock.
  {
    ErhaiBtIrqGate gate;
    gate.activate();
    std::vector<int> order;
    const bool ok = gate.teardown(
        true,
        [&] { order.push_back(1); },
        [&] { order.push_back(2); },
        [] {},
        10u,
        [&] { order.push_back(3); });
    assert(ok);
    assert(order.size() == 3u && order[0] == 1 && order[1] == 2 && order[2] == 3);
    // Late/spurious ISR after teardown must refuse entry without touching state.
    assert(!gate.enterIsr());
  }

  // 2. Unattached path skips disableLine, still masks before freeing lock.
  {
    ErhaiBtIrqGate gate;
    gate.activate();
    std::vector<int> order;
    const bool ok = gate.teardown(
        false,
        [&] { order.push_back(1); },
        [&] { order.push_back(2); },
        [] {},
        10u,
        [&] { order.push_back(3); });
    assert(ok);
    assert(order.size() == 2u && order[0] == 2 && order[1] == 3);
  }

  // 3. Timeout fail-safe: if an ISR stays in flight past maxSpins, lock is NOT freed.
  {
    ErhaiBtIrqGate gate;
    gate.activate();
    assert(gate.enterIsr());
    bool freed = false;
    unsigned pauses = 0;
    const bool ok = gate.teardown(
        true, [] {}, [] {}, [&] { ++pauses; }, 5u, [&] { freed = true; });
    assert(!ok && !freed && pauses == 5u);
    gate.leaveIsr();
  }

  // 4. Multi-threaded ASan stress: concurrent ISR hammering lock while destroy tears down and frees it.
  for (int iter = 0; iter < 50; ++iter) {
    struct MockLock {
      std::atomic<uint64_t> touches{0};
    };
    ErhaiBtIrqGate gate;
    gate.activate();
    MockLock *lock = new MockLock();
    std::atomic<bool> stop{false};
    std::thread isr([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        if (!gate.enterIsr()) continue;
        // Must NEVER fault or trigger ASan UAF on `lock`.
        lock->touches.fetch_add(1u, std::memory_order_relaxed);
        gate.leaveIsr();
      }
    });
    std::this_thread::yield();
    const bool ok = gate.teardown(
        true,
        [] {},
        [] {},
        [] { std::this_thread::yield(); },
        100000u,
        [&] {
          delete lock;
          lock = nullptr;
        });
    assert(ok && lock == nullptr);
    stop.store(true, std::memory_order_relaxed);
    isr.join();
  }
}

}  // namespace

int main()
{
  testGeniSIrqNarrowAndFlush();
  testGeniMIrqTxArmAndRestore();
  testWakeGateRaceFree();
  testIrqGateDestroyOrderAndRaceFree();
  std::puts("uart_irq: GENI S_IRQ/M_IRQ narrowing, wake gate, and ISR destroy gate PASS");
  return 0;
}
