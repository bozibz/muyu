// SPDX-License-Identifier: BSD-2-Clause-Patent
// The two 64-bit register accesses a DWC3 xHCI needs, as the only behaviour PianoXhciHost adds to Apple's generic xHCI driver
// (, path A2). Templated on a register file so that the same code runs in the kext and in the host
// test (tests/reg64_host.cpp): REGS is anything with
//
//   uint32_t load(uint64_t offset);  void store(uint64_t offset, uint32_t value);  void barrier();
//
// Why: every DWC3 host carries Linux's `write-64-hi-lo-quirk` (xhci-plat.c / host.c; Project-SunUEFI saw the same order in
// Xiaomi's stock kernel): a 64-bit xHCI register is two 32-bit accesses and the **high half must be stored first**, so that the
// controller latches the whole address when the low half arrives. The base class of this collection reaches an 8-byte read helper
// for the 64-bit read, but only a 4-byte write helper for the 64-bit write, so
// the write override is what makes rings above 4 GiB work at all, and the read override makes the pair symmetric (the base read
// would be one 8-byte access, which this controller does not promise to answer as one).
//
// The read order is low half then high half, as Linux's xhci_read_64 does for the quirk, and as our own level-5 probe
// (package/PianoUsbHost/XhciHost.h rd64) does.
#pragma once
#include <stdint.h>

namespace pianoxhci {

// A 64-bit register read as two 32-bit loads, low half first.
template <class Regs> uint64_t read64(Regs &r, uint64_t offset)
{
  const uint32_t low = r.load(offset);
  const uint32_t high = r.load(offset + 4);
  return uint64_t(low) | uint64_t(high) << 32;
}

// A 64-bit register write as two 32-bit stores, the high half first, each followed by a barrier so the controller cannot see them
// in the other order (Linux's write-64-hi-lo-quirk).
template <class Regs> void write64(Regs &r, uint64_t offset, uint64_t value)
{
  r.store(offset + 4, uint32_t(value >> 32));
  r.barrier();
  r.store(offset, uint32_t(value));
  r.barrier();
}

// Root hub PORTSC offsets (CAPLENGTH 0x20 + 0x400 + port * 0x10) modulo a 4 KiB page.
// Works identically on both 4k and mixed16k page profiles because the DWC3 xHCI window is 64 KiB aligned.
constexpr uint32_t kPortSc1Rel = 0x420u;
constexpr uint32_t kPortSc2Rel = 0x430u;
constexpr uint32_t kPortScActiveMask = 0x3u;       // CCS (bit 0) | PED (bit 1)
constexpr uint32_t kPortScPlsShift = 5u;
constexpr uint32_t kPortScPlsMask = 0xfu;
constexpr uint32_t kPortScPlsU3 = 3u;
constexpr uint32_t kPortScPp = 1u << 9;            // Port Power
constexpr uint32_t kPortScLws = 1u << 16;          // Port Link State Write Strobe

constexpr bool isRootPortScOffset(uint64_t baseAddr, uint32_t offset)
{
  const uint32_t rel = static_cast<uint32_t>((baseAddr + offset) & 0xfffu);
  return rel == kPortSc1Rel || rel == kPortSc2Rel;
}

// Guard against AppleUSBXHCIPort putting an active root port (CCS=1 && PED=1) into U3 suspend,
// which becomes a dead-end on Qualcomm DWC3 without Apple Type-C PM wake plumbing. Clearing only
// LWS preserves PP and any W1C change bits in the same write.
constexpr bool isActiveU3SuspendRequest(uint32_t oldVal, uint32_t newVal)
{
  return (oldVal & kPortScActiveMask) == kPortScActiveMask && (newVal & kPortScPp) != 0u &&
         (newVal & kPortScLws) != 0u && (((newVal >> kPortScPlsShift) & kPortScPlsMask) == kPortScPlsU3);
}

template <class Regs>
uint32_t write32(Regs &r, uint64_t baseAddr, uint32_t offset, uint32_t value, bool *blockedOut = nullptr)
{
  uint32_t finalVal = value;
  bool blocked = false;
  if (isRootPortScOffset(baseAddr, offset)) {
    const uint32_t oldVal = r.load(offset);
    if (isActiveU3SuspendRequest(oldVal, value)) {
      finalVal = value & ~kPortScLws;
      blocked = true;
    }
  }
  r.store(offset, finalVal);
  r.barrier();
  if (blockedOut) *blockedOut = blocked;
  return finalVal;
}

// Primary interrupt helper when all TRBs are routed to interrupter 0: run the base primary handler
// first, then atomically set bit 0 of the isochronous drain word and invoke isochronousInterrupt().
template <class BasePrimary, class MarkWork, class IsoDrain>
void primaryInterruptDrain(BasePrimary &&basePrimary, MarkWork &&markWork, IsoDrain &&isoDrain)
{
  basePrimary();
  markWork();
  isoDrain();
}

// Slot 260 helper: when the power domain comes back on while the controller is still in its sleep
// state (1), return off (0) once so AppleUSBXHCI discards stale slots, calls reset(), and re-enumerates
// instead of restoring a corrupted event-ring write pointer upper half.
// SM8635 note: 睡眠后 event ring 写指针高 32 位行为及 reset() 重枚举时序待对照 muyu 实时 FDT/厂商模块核实。
constexpr bool forceOffAfterSleep(uint64_t domainFlags, uint64_t powerOnFlag, unsigned long powerState)
{
  return (domainFlags & powerOnFlag) != 0 && powerState == 1;
}

}   // namespace pianoxhci
