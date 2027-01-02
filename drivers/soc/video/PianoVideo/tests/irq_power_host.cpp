// SPDX-License-Identifier: BSD-2-Clause-Patent
// Race the actual wrapper gate against a stalled primary IRQ. No device needed.
#include "VideoIrq.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>

namespace {
using namespace pianovideo;
struct Registers {
  std::atomic<unsigned> reads{0}, writes{0};
  std::atomic<bool> powered{false};
  uint32_t rd(uint64_t pa) {
    assert(powered);
    ++reads;
    return pa == kIris + kWrapperIntrStatus ? kIntrA2hBit : 0;
  }
  void wr(uint64_t, uint32_t, const char * = nullptr) {
    assert(powered);
    ++writes;
  }
};
} // namespace

int main() {
  Registers hw;
  virq::Controller irq;
  irq.attached = true;
  auto read = [&](uint64_t pa) { return hw.rd(pa); };
  auto write = [&](uint64_t pa, uint32_t v) { hw.wr(pa, v); };
  for (unsigned i = 0; i < 64; ++i) {
    assert(!irq.handlePrimaryIrq(read, write, 1));
    irq.disarm(hw);
    hw.powered = true;
    irq.resetForSession(true);
    irq.arm(hw);
    std::atomic<bool> inside{false}, resume{false}, stopped{false};
    std::thread handler([&]() {
      const bool handled = irq.handlePrimaryIrq([&](uint64_t pa) {
        inside = true;
        while (!resume) std::this_thread::yield();
        return hw.rd(pa);
      }, write, 2);
      assert(handled);
    });
    while (!inside) std::this_thread::yield();
    std::thread off([&]() {
      irq.disarm(hw);
      hw.powered = false;
      stopped = true;
    });
    while (irq.isArmed()) std::this_thread::yield();
    assert(!stopped);
    assert(!irq.handlePrimaryIrq(read, write, 3));
    resume = true;
    handler.join();
    off.join();
    assert(stopped && !irq.isArmed());
    assert(!irq.handlePrimaryIrq(read, write, 4));
    const auto s = irq.snapshot();
    assert(s.drainedCount == i + 1 && s.generation == i + 1);
    assert(s.lateCount == 3 * (i + 1));
    assert(hw.writes == 3 * (i + 1) && hw.reads == 3 * (i + 1));
  }
  irq.resetForSession(false);
  irq.arm(hw);
  irq.disarm(hw, false);
  assert(!irq.handlePrimaryIrq(read, write, 5));
  assert(!irq.isArmed() && irq.snapshot().pollingFallback);
  std::puts("irq_power_host: 64 in-flight drains, 193 late entries, no powered-off register access");
}
