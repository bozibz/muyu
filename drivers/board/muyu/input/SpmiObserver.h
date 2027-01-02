// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only access to PMICs through the SM8635 SPMI PMIC arbiter v7 (spmi@c400000, qcom,ee = 0):
//   core  +0x0000: version, +0x0004: peripheral count (bits 10:0), +0x2000: APID map (PPID in 19:8)
//   cnfg  +0x0000: owner table, 4 bytes per APID, owner EE in bits 2:0
//   obsv  +0x0020 * APID: EE 0 observer (read) channel (+0x00 CMD, +0x08 STATUS, +0x18 RDATA0)
// Nothing here ever writes a PMIC register: the only MMIO stores are observer EXT_READL commands,
// serialized across all native kexts via Sm8750Spmi.h (sm8750_spmi_words in ARMPlatformStandIn).
#ifndef MUYU_INPUT_SPMI_OBSERVER_H
#define MUYU_INPUT_SPMI_OBSERVER_H
#include <stdint.h>
#include <Sm8750Spmi.h>
#ifdef MUYU_INPUT_BOARD
#include <MuyuInputBoard.h>
#endif

namespace pianoinput {

#ifdef MUYU_INPUT_BOARD
constexpr uint64_t kSpmiCore = MUYU_INPUT_SPMI_CORE;
constexpr uint64_t kSpmiCnfg = MUYU_INPUT_SPMI_CNFG;
constexpr uint64_t kSpmiObsv = MUYU_INPUT_SPMI_OBSV;
#else
constexpr uint64_t kSpmiCore = 0x0c400000ULL;
constexpr uint64_t kSpmiCnfg = 0x0c42d000ULL;
constexpr uint64_t kSpmiObsv = 0x0c440000ULL;
#endif
constexpr uint32_t kSpmiCoreBytes = 0x3000u, kSpmiCnfgBytes = 0x1000u, kSpmiObsvBytes = 0x8000u, kSpmiMaxApids = 1024u;
constexpr uint32_t kSpmiApidMap = 0x2000u, kObsvStride = 0x20u, kObsvCmd = 0x00u, kObsvStatus = 0x08u, kObsvData = 0x18u;
constexpr uint32_t kOpExtReadL = 1u, kStatusDone = 1u << 0, kStatusErrors = 0xeu;

// SPMI PMIC arbiter v7 PIC interrupt aggregator ("intr" + "chnls") and GIC INTIDs:
//   - SM8635 muyu-stock-abl.dtb: spmi0_bus@c42d000 <pdc 1> -> qcom,pdc-ranges <0 480 94> -> INTID 513
//   - SM8750 legacy reference:   spmi@c400000      <pdc 1> -> qcom,pdc-ranges <0 745 51> -> INTID 778
constexpr uint64_t kSpmiIntrPa = 0x0c4c0000ULL;
constexpr uint64_t kSpmiChnlsPa = 0x0c500000ULL;
constexpr uint32_t kSpmiIntrBytes = 0x1000u;
constexpr uint32_t kSpmiChnlStride = 0x1000u;
constexpr uint32_t kSpmiPicAccEnable = 0x100u;
constexpr uint32_t kSpmiPicAccEnableBit = (1u << 0);
constexpr uint32_t kSpmiPicIrqStatus = 0x104u;
constexpr uint32_t kSpmiPicIrqClear = 0x108u;
constexpr uint32_t kSpmiMaxOwnerWords = 32u;
constexpr uint32_t kSpmiPeriphIntidSm8635 = 513u;
constexpr uint32_t kSpmiPeriphIntidSm8750 = 778u;

// Verify that BOTH SPMI PIC ACC_ENABLE and PMIC QPNPINT EN_SET actually arm all active button bits
// before allowing PianoInput to stretch polling into long IRQ-watchdog intervals.
inline bool spmiIrqSourcesArmed(uint32_t ponAccEnable, uint8_t ponIntEnable, uint8_t ponMaskBits,
                                bool needsGpio, uint32_t gpioAccEnable, uint8_t gpioIntEnable,
                                uint8_t gpioMaskBits)
{
  if ((ponAccEnable & kSpmiPicAccEnableBit) == 0u) return false;
  if (ponMaskBits != 0u && (ponIntEnable & ponMaskBits) != ponMaskBits) return false;
  if (needsGpio) {
    if ((gpioAccEnable & kSpmiPicAccEnableBit) == 0u) return false;
    if (gpioMaskBits != 0u && (gpioIntEnable & gpioMaskBits) != gpioMaskBits) return false;
  }
  return true;
}

struct SpmiIrqMatch {
  bool pon = false;
  bool gpio = false;
  bool foreign = false;
};

// Classify EE0 OWNER_ACC_STATUS words against owned button APIDs.
// Any foreign APID bit set on the shared level-high line must disable the line and fall back to polling.
inline SpmiIrqMatch spmiClassifyOwnerStatus(const uint32_t *words, uint32_t wordCount, int ponApid, int gpioApid)
{
  SpmiIrqMatch m{};
  if (!words) return m;
  const uint32_t n = wordCount > kSpmiMaxOwnerWords ? kSpmiMaxOwnerWords : wordCount;
  for (uint32_t w = 0u; w < n; ++w) {
    uint32_t bits = words[w];
    if (!bits) continue;
    if (ponApid >= 0 && uint32_t(ponApid) / 32u == w) {
      const uint32_t bit = 1u << (uint32_t(ponApid) & 31u);
      if (bits & bit) {
        m.pon = true;
        bits &= ~bit;
      }
    }
    if (gpioApid >= 0 && uint32_t(gpioApid) / 32u == w) {
      const uint32_t bit = 1u << (uint32_t(gpioApid) & 31u);
      if (bits & bit) {
        m.gpio = true;
        bits &= ~bit;
      }
    }
    if (bits != 0u) m.foreign = true;
  }
  return m;
}

enum class Window : uint8_t { core, cnfg, obsv };

struct Io {
  void *ctx;
  uint32_t (*rd)(void *ctx, Window w, uint32_t offset);
  void (*wr)(void *ctx, Window w, uint32_t offset, uint32_t value);
  void (*delayUs)(void *ctx, unsigned us);
};

struct Arbiter {
  uint32_t version = 0, count = 0;
  bool v7 = false;
};

inline Arbiter spmiArbiter(const Io &io)
{
  Arbiter a;
  a.version = io.rd(io.ctx, Window::core, 0u);
  a.count = io.rd(io.ctx, Window::core, 4u) & 0x7ffu;
  a.v7 = a.version >= 0x70000000u && a.version < 0x80000000u && a.count != 0u && a.count <= kSpmiMaxApids;
  return a;
}

struct Apid {
  int apid = -1;       // -1: the PPID is not in the map
  uint32_t owner = 0;  // owner EE of the chosen entry
};

// Look up the APID for `ppid` (SID << 8 | peripheral base >> 8); an entry owned by EE 0 wins over any other.
inline Apid spmiFindApid(const Io &io, const Arbiter &a, uint16_t ppid)
{
  Apid found;
  for (uint32_t i = 0; i < a.count; ++i) {
    const uint32_t map = io.rd(io.ctx, Window::core, kSpmiApidMap + 4u * i);
    if (!map || ((map >> 8) & 0xfffu) != ppid) continue;
    const uint32_t owner = io.rd(io.ctx, Window::cnfg, 4u * i) & 7u;
    if (found.apid < 0 || (owner == 0u && found.owner != 0u)) {
      found.apid = int(i);
      found.owner = owner;
    }
  }
  return found;
}

enum class ReadResult : uint8_t { ok, error, timeout };  // matches sm8750spmi::Result

// Read 1 byte at register `reg` of peripheral `apid` via the shared SPMI bus lock.
inline ReadResult spmiRead8(const Io &io, int apid, uint8_t reg, uint8_t *value, uint32_t *status = nullptr)
{
  if (apid < 0 || uint32_t(apid) >= kSpmiMaxApids) return ReadResult::error;
  const uint32_t ch = kObsvStride * uint32_t(apid);
  return ReadResult(uint8_t(sm8750spmi::readOnce(
      [&](uint32_t off) { return io.rd(io.ctx, Window::obsv, ch + off); },
      [&](uint32_t off, uint32_t v) { io.wr(io.ctx, Window::obsv, ch + off, v); },
      [&](unsigned us) { io.delayUs(io.ctx, us); }, reg, value, 1u, status)));
}

}  // namespace pianoinput
#endif
