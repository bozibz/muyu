// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable helpers for Sm8750Bluetooth's QUP1 SE2 GIC SPI 584 (INTID 616) RX interrupt wakeup
// (muyu live-fdt.dts qupv3_se10_4uart@888000, include/linux/soc/qcom/geni-se.h, drivers/tty/serial/qcom_geni_serial.c).
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include "BtHw.h"
#include "GeniUart.h"
extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
extern "C" IOReturn armcpu_spi_set_enabled(uint32_t, bool);
#endif

namespace sm8750bt {

// Race-free wait generation gate (same assert_wait + generation recheck pattern as KeyboardUart.cpp).
struct ErhaiBtWakeGate {
  volatile uint32_t gen = 0;

  uint32_t load() const { return __atomic_load_n(&gen, __ATOMIC_SEQ_CST); }

  template <class WakeFn>
  void kick(WakeFn wake)
  {
    __atomic_add_fetch(&gen, 1u, __ATOMIC_SEQ_CST);
    wake();
  }

  template <class ArmFn, class ReadyFn, class AssertFn, class UnlockFn, class BlockFn, class LockFn, class ClearFn, class DisarmFn>
  bool waitIfIdle(bool canSleep, uint32_t obs, bool rxPending, ArmFn arm, ReadyFn ready, AssertFn assertWait,
                  UnlockFn unlock, BlockFn block, LockFn lock, ClearFn clearWait, DisarmFn disarm)
  {
    if (!canSleep || rxPending || load() != obs) return false;
    if (!arm()) return false;
    bool slept = false;
    if (load() == obs && !ready() && assertWait()) {
      if (load() == obs && !ready()) {
        unlock();
        block();
        lock();
        slept = true;
      } else {
        clearWait();
      }
    }
    disarm();
    return slept;
  }
};

// Lock-free ISR-vs-destroy synchronization gate (Dekker SEQ_CST barrier).
// Guarantees no ISR touches IOSimpleLock or wakeEvent after destroy() frees them,
// including on ArmCpu where armcpu_spi_attach has no detach API.
struct ErhaiBtIrqGate {
  volatile uint32_t active = 0;
  volatile uint32_t inIsr = 0;

  void activate()
  {
    __atomic_store_n(&inIsr, 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&active, 1u, __ATOMIC_SEQ_CST);
  }

  bool enterIsr()
  {
    __atomic_fetch_add(&inIsr, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&active, __ATOMIC_SEQ_CST) != 0u) return true;
    __atomic_fetch_sub(&inIsr, 1u, __ATOMIC_SEQ_CST);
    return false;
  }

  void leaveIsr()
  {
    __atomic_fetch_sub(&inIsr, 1u, __ATOMIC_SEQ_CST);
  }

  // Ordering: disable SPI line -> mask hardware source -> close gate -> drain in-flight ISRs -> free lock.
  // Returns false only if an ISR stays in flight past maxSpins (caller must avoid freeing lock to prevent UAF).
  template <class DisableFn, class MaskFn, class PauseFn, class FreeFn>
  bool teardown(bool attached, DisableFn disableLine, MaskFn maskSource, PauseFn pause, uint32_t maxSpins,
                FreeFn freeLock)
  {
    if (attached) disableLine();
    maskSource();
    __atomic_store_n(&active, 0u, __ATOMIC_SEQ_CST);
    for (uint32_t i = 0; i < maxSpins; ++i) {
      if (__atomic_load_n(&inIsr, __ATOMIC_SEQ_CST) == 0u) {
        freeLock();
        return true;
      }
      pause();
    }
    if (__atomic_load_n(&inIsr, __ATOMIC_SEQ_CST) == 0u) {
      freeLock();
      return true;
    }
    return false;
  }
};

// Qualcomm GENI UART S_IRQ_EN narrowing and W1C clearing (Linux include/linux/soc/qcom/geni-se.h, qcom_geni_serial.c).
struct ErhaiBtGeniIrqOps {
  static constexpr uint32_t kRegMIrqStatus = 0x610u, kRegMIrqEn = 0x614u, kRegMIrqClear = 0x618u,
                            kRegMIrqEnSet = 0x61cu, kRegMIrqEnClear = 0x620u,
                            kRegSIrqStatus = 0x640u, kRegSIrqEn = 0x644u, kRegSIrqClear = 0x648u,
                            kRegSIrqEnSet = 0x64cu, kRegSIrqEnClear = 0x650u,
                            kRegTxFifoStatus = 0x800u, kRegRxFifoStatus = 0x804u,
                            kRegTxWatermark = 0x80cu, kRegSeIrqEn = 0xe1cu;
  static constexpr uint32_t kBitTxCmdDone = 1u << 0, kBitTxFifoWatermark = 1u << 30;
  static constexpr uint32_t kBitTxIrqs = kBitTxCmdDone | kBitTxFifoWatermark;
  static constexpr uint32_t kBitRxIrqs = (1u << 26) | (1u << 27);
  static constexpr uint32_t kBitTxWords = (1u << 28) - 1u;
  static constexpr uint32_t kBitRxWords = (1u << 25) - 1u;
  static constexpr uint32_t kBitRxLast = 1u << 31;
  static constexpr uint32_t kShiftRxLastValid = 28u;
  static constexpr uint32_t kBitSeMIrqOut = 1u << 2, kBitSeSIrqOut = 1u << 3;

  static size_t rxFifoBytes(uint32_t rxStatus)
  {
    const uint32_t words = rxStatus & kBitRxWords;
    if (!words) return 0u;
    const bool last = (rxStatus & kBitRxLast) != 0u;
    const uint32_t valid = (rxStatus >> kShiftRxLastValid) & 7u;
    const uint32_t lastBytes = valid ? valid : 4u;
    return last ? (size_t(words - 1u) * 4u + lastBytes) : (size_t(words) * 4u);
  }

  template <class Rd, class Wr>
  static void maskInIsr(Rd rd, Wr wr)
  {
    wr(kRegSeIrqEn, 0u);
    (void)rd(kRegSeIrqEn);
  }

  template <class Rd, class Wr>
  static void disarm(Rd rd, Wr wr, uint32_t &savedEn, bool &hasSaved)
  {
    maskInIsr(rd, wr);
    if (!hasSaved) return;
    const uint32_t cur = rd(kRegSIrqEn);
    if (const uint32_t d = cur & ~savedEn) wr(kRegSIrqEnClear, d);
    if (const uint32_t a = savedEn & ~cur) wr(kRegSIrqEnSet, a);
    hasSaved = false;
  }

  template <class Rd, class Wr>
  static bool arm(Rd rd, Wr wr, uint32_t &savedEn, bool &hasSaved)
  {
    if ((rd(kRegRxFifoStatus) & kBitRxWords) != 0u) return false;
    const uint32_t curEn = rd(kRegSIrqEn);
    if (!hasSaved) {
      savedEn = curEn;
      hasSaved = true;
    }
    if (const uint32_t d = curEn & ~kBitRxIrqs) wr(kRegSIrqEnClear, d);
    if (const uint32_t a = kBitRxIrqs & ~curEn) wr(kRegSIrqEnSet, a);
    if (const uint32_t st = rd(kRegSIrqStatus)) wr(kRegSIrqClear, st);
    if ((rd(kRegRxFifoStatus) & kBitRxWords) != 0u) {
      disarm(rd, wr, savedEn, hasSaved);
      return false;
    }
    wr(kRegSeIrqEn, kBitSeSIrqOut);
    (void)rd(kRegSeIrqEn);
    return true;
  }

  template <class Rd, class Wr>
  static void disarmTx(Rd rd, Wr wr, uint32_t &savedMEn, bool &hasSavedM, uint32_t &savedSEn, bool &hasSavedS)
  {
    maskInIsr(rd, wr);
    if (hasSavedM) {
      const uint32_t cur = rd(kRegMIrqEn);
      if (const uint32_t d = cur & ~savedMEn) wr(kRegMIrqEnClear, d);
      if (const uint32_t a = savedMEn & ~cur) wr(kRegMIrqEnSet, a);
      hasSavedM = false;
    }
    if (hasSavedS) {
      const uint32_t cur = rd(kRegSIrqEn);
      if (const uint32_t d = cur & ~savedSEn) wr(kRegSIrqEnClear, d);
      if (const uint32_t a = savedSEn & ~cur) wr(kRegSIrqEnSet, a);
      hasSavedS = false;
    }
  }

  // Arms GENI M_IRQ (TX watermark or M_CMD_DONE) and optionally S_IRQ (RX watermark/last)
  // before sleeping inside portSend(). Returns false if the condition is already satisfied
  // so the caller returns immediately without sleeping or busy-waiting.
  // Under RX backpressure (rxFreeBytes == 0 or smaller than the RX FIFO snapshot that
  // portPoll() would have to pop atomically), RX FIFO non-empty MUST NOT trigger an early
  // return or arm S_IRQ, otherwise portSend() skips udelay(5)/sleep and spins 100% CPU.
  template <class Rd, class Wr>
  static bool armTx(Rd rd, Wr wr, bool waitingForFifo, uint32_t txDepth, bool rxOn,
                    uint32_t &savedMEn, bool &hasSavedM, uint32_t &savedSEn, bool &hasSavedS,
                    size_t rxFreeBytes = ~size_t(0))
  {
    const uint32_t wantM = waitingForFifo ? kBitTxFifoWatermark : kBitTxCmdDone;
    auto rxDrainableNow = [&]() -> bool {
      if (!rxOn || rxFreeBytes == 0u) return false;
      const size_t bytes = rxFifoBytes(rd(kRegRxFifoStatus));
      return bytes > 0u && bytes <= rxFreeBytes;
    };
    auto readyNow = [&]() -> bool {
      if (waitingForFifo) {
        if ((rd(kRegTxFifoStatus) & kBitTxWords) < txDepth) return true;
      } else {
        if ((rd(kRegMIrqStatus) & kBitTxCmdDone) != 0u) return true;
      }
      return rxDrainableNow();
    };
    if (readyNow()) return false;
    const uint32_t curM = rd(kRegMIrqEn);
    if (!hasSavedM) {
      savedMEn = curM;
      hasSavedM = true;
    }
    if (const uint32_t d = curM & ~wantM) wr(kRegMIrqEnClear, d);
    if (const uint32_t a = wantM & ~curM) wr(kRegMIrqEnSet, a);
    // Clear only stale non-DONE bits when waiting for M_CMD_DONE so we never discard a DONE edge.
    const uint32_t mClear = waitingForFifo ? (rd(kRegMIrqStatus) & ~kBitTxCmdDone) : (rd(kRegMIrqStatus) & ~kBitTxCmdDone);
    if (mClear) wr(kRegMIrqClear, mClear);
    uint32_t seEn = kBitSeMIrqOut;
    // Arm S_IRQ only when RX is enabled, caller has buffer room, and no backpressured RX data
    // is currently held in the FIFO (level-triggered S_IRQ would otherwise re-fire immediately).
    const bool armRxIrq = rxOn && rxFreeBytes > 0u && (rd(kRegRxFifoStatus) & kBitRxWords) == 0u;
    if (armRxIrq) {
      const uint32_t curS = rd(kRegSIrqEn);
      if (!hasSavedS) {
        savedSEn = curS;
        hasSavedS = true;
      }
      if (const uint32_t d = curS & ~kBitRxIrqs) wr(kRegSIrqEnClear, d);
      if (const uint32_t a = kBitRxIrqs & ~curS) wr(kRegSIrqEnSet, a);
      if (const uint32_t st = rd(kRegSIrqStatus)) wr(kRegSIrqClear, st);
      seEn |= kBitSeSIrqOut;
    }
    if (readyNow()) {
      disarmTx(rd, wr, savedMEn, hasSavedM, savedSEn, hasSavedS);
      return false;
    }
    wr(kRegSeIrqEn, seEn);
    (void)rd(kRegSeIrqEn);
    return true;
  }
};

#ifdef KERNEL
static_assert(ErhaiBtGeniIrqOps::kRegMIrqStatus == kMIrqStatus &&
              ErhaiBtGeniIrqOps::kRegMIrqEn == kMIrqEn &&
              ErhaiBtGeniIrqOps::kRegMIrqClear == kMIrqClear &&
              ErhaiBtGeniIrqOps::kRegMIrqEnSet == kMIrqEnSet &&
              ErhaiBtGeniIrqOps::kRegMIrqEnClear == kMIrqEnClear &&
              ErhaiBtGeniIrqOps::kRegSIrqStatus == kSIrqStatus &&
              ErhaiBtGeniIrqOps::kRegSIrqEn == kSIrqEn &&
              ErhaiBtGeniIrqOps::kRegSIrqClear == kSIrqClear &&
              ErhaiBtGeniIrqOps::kRegSIrqEnSet == kSIrqEnSet &&
              ErhaiBtGeniIrqOps::kRegSIrqEnClear == kSIrqEnClear &&
              ErhaiBtGeniIrqOps::kRegTxFifoStatus == kTxFifoStatus &&
              ErhaiBtGeniIrqOps::kRegRxFifoStatus == kRxFifoStatus &&
              ErhaiBtGeniIrqOps::kRegTxWatermark == kTxWatermark &&
              ErhaiBtGeniIrqOps::kRegSeIrqEn == kSeIrqEn &&
              ErhaiBtGeniIrqOps::kBitTxIrqs == (kMCmdDone | kMTxFifoWatermark) &&
              ErhaiBtGeniIrqOps::kBitRxIrqs == (kSRxFifoWatermark | kSRxFifoLast) &&
              ErhaiBtGeniIrqOps::kBitRxLast == kRxLast &&
              ErhaiBtGeniIrqOps::kShiftRxLastValid == kRxLastValidShift,
              "GENI IRQ register mismatch");

struct ErhaiBtUartIrq {
  IOSimpleLock *lock = nullptr;
  IOLock *wakeLock = nullptr;
  void *wakeEvent = nullptr;
  volatile uint32_t txWakeEvent = 0;
  uintptr_t seVa = 0;
  bool attached = false, hasSavedSIrqEn = false, hasSavedMIrqEn = false;
  uint32_t savedSIrqEn = 0, savedMIrqEn = 0;
  uint64_t irqCount = 0;
  uint64_t txIrqWaits = 0;
  ErhaiBtWakeGate wake;
  ErhaiBtIrqGate gate;

  static uint32_t mmioRd(uintptr_t a)
  {
    uint32_t v;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
    return v;
  }
  static void mmioWr(uintptr_t a, uint32_t v)
  {
    __asm__ volatile("str %w0, [%1]\n dsb sy" : : "r"(v), "r"(a) : "memory");
  }

  bool init(IOLock *wl, void *we)
  {
    wakeLock = wl;
    wakeEvent = we;
    lock = IOSimpleLockAlloc();
    if (!lock) return false;
    gate.activate();
    return true;
  }

  void destroy()
  {
    const bool wasAttached = attached;
    const bool drained = gate.teardown(
        wasAttached,
        [&] { (void)armcpu_spi_set_enabled(kSpiUart14 + 32u, false); },
        [&] { mask(true); },
        [&] { IODelay(10); },
        5000u,
        [&] {
          attached = false;
          if (lock) {
            IOSimpleLockFree(lock);
            lock = nullptr;
          }
          wakeEvent = nullptr;
          wakeLock = nullptr;
        });
    if (!drained) attached = false;
  }

  void kick()
  {
    wake.kick([&] {
      if (wakeEvent) thread_wakeup_prim(static_cast<event_t>(wakeEvent), FALSE, THREAD_AWAKENED);
      thread_wakeup_prim(reinterpret_cast<event_t>(const_cast<uint32_t *>(&txWakeEvent)), FALSE, THREAD_AWAKENED);
    });
  }

  static void onIrq(void *ctx)
  {
    auto *s = static_cast<ErhaiBtUartIrq *>(ctx);
    if (!s->gate.enterIsr()) return;
    IOSimpleLockLock(s->lock);
    if (s->seVa) {
      ErhaiBtGeniIrqOps::maskInIsr([&](uint32_t r) { return mmioRd(s->seVa + r); },
                                   [&](uint32_t r, uint32_t v) { mmioWr(s->seVa + r, v); });
    }
    IOSimpleLockUnlock(s->lock);
    __atomic_add_fetch(&s->irqCount, 1u, __ATOMIC_RELAXED);
    s->kick();
    s->gate.leaveIsr();
  }

  void mask(bool clearVa)
  {
    if (!lock) return;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(lock);
    if (seVa) {
      ErhaiBtGeniIrqOps::disarmTx([&](uint32_t r) { return mmioRd(seVa + r); },
                                  [&](uint32_t r, uint32_t v) { mmioWr(seVa + r, v); },
                                  savedMIrqEn, hasSavedMIrqEn, savedSIrqEn, hasSavedSIrqEn);
    }
    if (clearVa) {
      seVa = 0;
      hasSavedSIrqEn = false;
      hasSavedMIrqEn = false;
    }
    IOSimpleLockUnlockEnableInterrupt(lock, s);
  }

  IOReturn bindAndAttach(uintptr_t va, uint32_t &rb)
  {
    if (!lock) return kIOReturnNotReady;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(lock);
    seVa = va;
    hasSavedSIrqEn = false;
    hasSavedMIrqEn = false;
    IOSimpleLockUnlockEnableInterrupt(lock, s);
    if (attached) return kIOReturnSuccess;
    uint64_t router = 0;
    const IOReturn rc = armcpu_spi_attach(kSpiUart14 + 32u, false, onIrq, this, &rb, &router);
    attached = rc == kIOReturnSuccess;
    return rc;
  }

  // IRQ-driven wait inside portSend() when TX FIFO is full or waiting for M_CMD_DONE.
  // Returns true if handled via IRQ (caller re-checks status without IODelay(5)), or
  // false if IRQ is unattached (caller falls back to polled udelay(5)).
  bool waitTx(bool waitingForFifo, uint32_t txDepth, bool rxOn, uint64_t nowUs, uint64_t deadlineUs,
              size_t rxFreeBytes = ~size_t(0))
  {
    if (!lock || !attached || !seVa) return false;
    if (nowUs >= deadlineUs) return true;
    const uint64_t remUs = deadlineUs - nowUs;
    const uint64_t sleepUs = remUs < 2000u ? remUs : 2000u;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(lock);
    const uint32_t obs = wake.load();
    const bool armed = seVa != 0 &&
                       ErhaiBtGeniIrqOps::armTx([&](uint32_t r) { return mmioRd(seVa + r); },
                                                [&](uint32_t r, uint32_t v) { mmioWr(seVa + r, v); },
                                                waitingForFifo, txDepth, rxOn,
                                                savedMIrqEn, hasSavedMIrqEn, savedSIrqEn, hasSavedSIrqEn,
                                                rxFreeBytes);
    IOSimpleLockUnlockEnableInterrupt(lock, s);
    if (!armed) return true;
    uint64_t deadlineTicks = 0;
    clock_interval_to_deadline(uint32_t(sleepUs), kMicrosecondScale, &deadlineTicks);
    const wait_result_t wr = assert_wait_deadline(
        reinterpret_cast<event_t>(const_cast<uint32_t *>(&txWakeEvent)), THREAD_UNINT, deadlineTicks);
    if (wr == THREAD_WAITING) {
      if (wake.load() != obs) {
        clear_wait(current_thread(), THREAD_AWAKENED);
      } else {
        thread_block(THREAD_CONTINUE_NULL);
      }
    }
    mask(false);
    __atomic_add_fetch(&txIrqWaits, 1u, __ATOMIC_RELAXED);
    return true;
  }

  bool sleepIfIdle(bool canSleep, uint32_t obs, bool rxPending)
  {
    return wake.waitIfIdle(
        canSleep, obs, rxPending,
        [&]() -> bool {
          if (!lock || !attached) return false;
          const IOInterruptState s = IOSimpleLockLockDisableInterrupt(lock);
          const bool ok = seVa != 0 &&
                          ErhaiBtGeniIrqOps::arm([&](uint32_t r) { return mmioRd(seVa + r); },
                                                 [&](uint32_t r, uint32_t v) { mmioWr(seVa + r, v); },
                                                 savedSIrqEn, hasSavedSIrqEn);
          IOSimpleLockUnlockEnableInterrupt(lock, s);
          return ok;
        },
        [&] { return seVa && (mmioRd(seVa + kRxFifoStatus) & kRxWordsMask); },
        [&] { return assert_wait(static_cast<event_t>(wakeEvent), THREAD_UNINT) == THREAD_WAITING; },
        [&] { IOLockUnlock(wakeLock); },
        [&] { thread_block(THREAD_CONTINUE_NULL); },
        [&] { IOLockLock(wakeLock); },
        [&] { clear_wait(current_thread(), THREAD_AWAKENED); },
        [&] { mask(false); });
  }

  void publish(IOService *svc) const
  {
    svc->setProperty("sm8750-bt-irq-active", attached);
    svc->setProperty("sm8750-bt-irq-count", __atomic_load_n(&irqCount, __ATOMIC_RELAXED), 64);
    svc->setProperty("sm8750-bt-tx-irq-waits", __atomic_load_n(&txIrqWaits, __ATOMIC_RELAXED), 64);
  }
};
#endif

}  // namespace sm8750bt
