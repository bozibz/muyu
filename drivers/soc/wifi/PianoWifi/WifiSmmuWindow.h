// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi level 5, the 32-bit question: a translating context bank for the endpoint's
// stream (0x1401) whose window is a 32-bit address space mapping level 4's DMA window in 2 MiB blocks, so that every address the
// chip is given fits 32 bits. Levels 3 and 4 give the stream a *bypass* bank, where a bus address is a physical address — and
// piano's XNU memory is all above 4 GiB, so a bypassing stream can never produce a 32-bit address. The chip's own driver gives it
// 36-bit addresses for the firmware's regions but 32-bit ones for the rings of the data path, which is why this exists before
// level 6 needs it, and why level 5 can measure it early (piano-wifi-iova=1).
//
// Reused by copying, with attribution (UPSTREAM has the sha256 of each; neither package is modified):
//   package/PianoDpu/DpuSmmu.h — the context bank register offsets and their fields, the VMSAv8-64 descriptor helpers (block,
//     table, leaf attributes for stage 1 and stage 2), the "non-cacheable walks, attribute 0 Normal non-cacheable" choice (our
//     window is reached write-combined, as level 4's is, so nothing keeps caches and the device coherent), the TLBIALL/TLBSYNC/
//     TLBSTATUS sequence with non-zero written values (Qualcomm's trapped SMMU MMIO) and bounded waits.
//   package/PianoUsbHost/SmmuIdentity.h — the plan/apply split for a stream that has no translating bank of its own: a free
//     stream-match group (or the stream's own exact entry, redirected in place), a free context bank found from one below the top,
//     the whole bank programmed before the one store that switches the stream to it.
// Ours: the 32-bit input space (T0SZ 32, the walk starts at level 1, 4 entries of 1 GiB), the two-page table, the window's 2 MiB
// blocks over one contiguous physical range, and the read-write leaf attributes the firmware's regions need.
//
// Portable: Read(offset from the SMMU base), Write(offset, value), Expired() bounds every wait; the owner cleans the table out of
// the caches before the SMMU may walk it. Host tests: tests/qmi_host.cpp (the plan's choices, the table's descriptors, the walk of
// every window address, the apply order and its read-backs).
#pragma once
#include <stdint.h>
#include "WifiHw.h"

namespace pianowifi {
// Level 5+ hands firmware DMA addresses to a 32-bit endpoint, so translating IOVA is the safe default.
// Keep an explicit boot-arg override for focused bypass diagnostics.
constexpr bool iovaEnabled(unsigned level, bool hasOverride, uint32_t overrideValue)
{
  return hasOverride ? overrideValue != 0 : level >= 5;
}

// Opt-in hardware-coherent DMA maintenance skip (piano-wifi-coherent=1, default 0):
// only skip CPU dc civac cache clean/invalidate when explicitly opted in, translating
// IOVA is requested AND its live page table is installed, AND SMMU_IDR0.CTTW (bit 14)
// confirms coherent translation table walks. Fails closed to non-coherent clean otherwise.
constexpr bool coherentDmaActive(bool optIn, bool iovaActive, bool cttwSupported = false, bool iovaTableLive = false)
{
  return optIn && iovaActive && cttwSupported && iovaTableLive;
}
constexpr bool shouldCleanForDma(bool coherentActive)
{
  return !coherentActive;
}

namespace iova {

// ---- the apps SMMU's registers (ARM IHI 0062: global space, then a page per context bank) ----
constexpr uint32_t kIdr0 = 0x020, kIdr1 = 0x024, kIdr2 = 0x028;
constexpr uint32_t kIdr0S1ts = 1u << 30, kIdr0Cttw = 1u << 14, kIdr2Ptfs4k = 1u << 12;
constexpr bool idr0HasCttw(uint32_t idr0) { return (idr0 & kIdr0Cttw) != 0u; }
constexpr uint32_t kTlbiAllNsNh = 0x68, kTlbGSync = 0x70, kTlbGStatus = 0x74;
constexpr uint32_t smrOffset(unsigned n) { return 0x800 + 4 * n; }
constexpr uint32_t s2crOffset(unsigned n) { return 0xc00 + 4 * n; }
constexpr uint32_t cbarOffset(unsigned n) { return 0x1000 + 4 * n; }
constexpr uint32_t cba2rOffset(unsigned n) { return 0x1800 + 4 * n; }
constexpr uint32_t kCbSctlr = 0x000, kCbTcr2 = 0x010, kCbTtbr0Lo = 0x020, kCbTtbr0Hi = 0x024, kCbTtbr1Lo = 0x028, kCbTcr = 0x030,
                   kCbContextIdr = 0x034, kCbMair0 = 0x038, kCbMair1 = 0x03c, kCbFsr = 0x058, kCbTlbiAll = 0x618,
                   kCbTlbSync = 0x7f0, kCbTlbStatus = 0x7f4;
// SCTLR: M translation on, TRE, AFE, CFRE (a fault aborts the transaction rather than stalling it), HUPCF, ASIDPNE, and coherent
// SM8635 arm_smmu.ko cacheability/shareability attributes (WACFG=2, RACFG=2, SHCFG=1 OSH, MTCFG=1, MEMATTR=0xf Normal IWB/OWB).
// piano's SMMU keeps ASIDPNE at 0 (wifi-l5ib, 2026-11-12: wrote 0x1027, read 0x27): the ASID namespace is then shared between
// banks, so the window's ASID is its own bank number (as Linux's arm-smmu gives each stage-1 bank), and only kSctlrRequired must
// read back.
constexpr uint32_t kSctlrM = 1u << 0;
constexpr uint32_t kSctlrTre = 1u << 1;
constexpr uint32_t kSctlrAfe = 1u << 2;
constexpr uint32_t kSctlrCfre = 1u << 5;
constexpr uint32_t kSctlrHupcf = 1u << 8;
constexpr uint32_t kSctlrAsidpne = 1u << 12;
// SM8635 stock arm_smmu.ko for dma-coherent pcie0 (stall-disable, HUPCF, polled CFIE=0):
// WACFG=2 (27:26), RACFG=2 (25:24), SHCFG=1 OSH (23:22), MTCFG=1 (20), MEMATTR=0xf Normal IWB/OWB (19:16).
constexpr uint32_t kSctlrCoherent = (2u << 26) | (2u << 24) | (1u << 22) | (1u << 20) | (0xfu << 16);
constexpr uint32_t kSctlrWindow = kSctlrCoherent | kSctlrAsidpne | kSctlrHupcf | kSctlrCfre | kSctlrAfe | kSctlrTre | kSctlrM;
constexpr uint32_t kSctlrRequired = kSctlrM | kSctlrTre | kSctlrAfe | kSctlrCfre;
constexpr uint32_t ttbr0Hi(uint64_t tablePa, unsigned bank) { return uint32_t(tablePa >> 32) | (bank & 0xffu) << 16; }   // ASID 55:48
constexpr uint32_t kCbarStage1 = 1u << 16 | 0xfu << 12 | 3u << 8;   // stage 1 with stage 2 bypass; MemAttr, BPSHCFG
constexpr uint32_t kFsrFaults = 0xc00001feu;
// TCR (VA64): T0SZ 5:0, IRGN0 9:8, ORGN0 11:10, SH0 13:12, TG0 15:14 (0 = 4 KiB), EPD1 23. Coherent WB-RWA ISH walks.
constexpr uint32_t kT0sz = 32;
constexpr uint32_t kTcrIrgn0WbRwa = 1u << 8, kTcrOrgn0WbRwa = 1u << 10, kTcrSh0Ish = 3u << 12;
constexpr uint32_t kTcrWindow = kT0sz | kTcrIrgn0WbRwa | kTcrOrgn0WbRwa | kTcrSh0Ish | (1u << 23);
static_assert((kTcrWindow & (3u << 14)) == 0u, "Wi-Fi SMMU TCR TG0 must select 4 KiB granule");
constexpr uint32_t kTcr2As16 = 1u << 4;
constexpr uint32_t tcr2Window(unsigned pasize) { return uint32_t(pasize) | kTcr2As16 | (7u << 15); }   // output size, AS=1, SEP=7
constexpr uint32_t kMair0Wb = 0x000000ffu;   // attribute 0: Normal, inner & outer WB-RWA (coherent PCIe0)
inline unsigned idr2Oas(uint32_t idr2) { return (idr2 >> 4) & 0xfu; }
constexpr unsigned kPaBits[6] = {32, 36, 40, 42, 44, 48};

// ---- the descriptors ----
constexpr uint64_t kOutMask = 0x0000fffffffff000ull;
constexpr uint64_t kDescTable = 3, kDescBlock = 1, kDescPage = 3;
constexpr uint64_t kAttrIdx1 = 1ull << 2;   // MAIR0[15:8] = 0x00 (Device-nGnRnE in kMair0Wb)
constexpr uint64_t kAf = 1ull << 10, kShOsh = 2ull << 8, kShIsh = 3ull << 8, kXn = 1ull << 54, kPxn = 1ull << 53;
// Stage 1, attribute index 0 (Normal WB-RWA), Inner Shareable, read-write at any privilege level, accessed, never executable.
constexpr uint64_t kLeafRw = kAf | kShIsh | (1ull << 6) | kXn | kPxn;
// Stage 1, attribute index 1 (Device-nGnRnE), Outer Shareable, read-write at any privilege level, accessed, never executable.
constexpr uint64_t kLeafDeviceRw = kAf | kShOsh | (1ull << 6) | kAttrIdx1 | kXn | kPxn;
constexpr uint64_t blockDesc(uint64_t pa) { return (pa & kOutMask) | kLeafRw | kDescBlock; }
constexpr uint64_t tableDesc(uint64_t pa) { return (pa & kOutMask) | kDescTable; }
constexpr uint64_t devicePageDesc(uint64_t pa) { return (pa & kOutMask) | kLeafDeviceRw | kDescPage; }

// ---- the table: one level-1 page (4 entries of 1 GiB for a 32-bit input space), one level-2 page (512 blocks of 2 MiB),
//      and an optional level-3 page (512 x 4 KiB) for the Device-nGnRnE MSI doorbell (GICD_SETSPI_NSR). ----
constexpr unsigned kTablePages = 2, kTablePagesWithMsi = 3, kL1Entries = 4, kL2Entries = 512, kL3Entries = 512;
constexpr uint64_t kTableBytes = uint64_t(kTablePages) * kWifiIommuGranule;
constexpr uint64_t kTableBytesWithMsi = uint64_t(kTablePagesWithMsi) * kWifiIommuGranule;

struct Window {
  uint64_t tablePa = 0;        // the level-1 page (the level-2 page follows it; optional level-3 page follows level-2)
  uint64_t *l1 = nullptr, *l2 = nullptr, *l3 = nullptr;
  uint64_t l3Pa = 0, devicePa = 0;
  uint32_t deviceIova = 0;
  uint32_t base = kIovaWindowBase, bytes = 0, blocks = 0;
  uint64_t arenaPa = 0;
};

// The window's blocks over one contiguous physical range. False when the range or the window does not fit the rule: both 2 MiB
// aligned, the window within a single 1 GiB slot of the 32-bit input space, and the whole range inside one level-2 page.
inline bool buildWindow(Window &w, uint64_t *l1, uint64_t *l2, uint64_t tablePa, uint64_t arenaPa, uint32_t arenaBytes,
                        uint32_t base)
{
  if (!l1 || !l2 || (tablePa & kWifiIommuGranuleMask) || (arenaPa & (kIovaBlockBytes - 1)) || (base & (kIovaBlockBytes - 1)) || !arenaBytes)
    return false;
  const uint32_t blocks = arenaBytes / kIovaBlockBytes;
  if (!blocks || arenaBytes % kIovaBlockBytes) return false;
  const uint32_t gig = base >> 30;
  const uint32_t first = (base >> 21) & (kL2Entries - 1u);
  if (gig >= kL1Entries || blocks > kL2Entries - first) return false;
  for (unsigned i = 0; i < kL1Entries; ++i) l1[i] = 0;
  for (unsigned i = 0; i < kL2Entries; ++i) l2[i] = 0;
  l1[gig] = tableDesc(tablePa + kWifiIommuGranule);
  for (uint32_t i = 0; i < blocks; ++i) l2[first + i] = blockDesc(arenaPa + uint64_t(i) * kIovaBlockBytes);
  w.tablePa = tablePa;
  w.l1 = l1;
  w.l2 = l2;
  w.l3 = nullptr;
  w.l3Pa = 0;
  w.deviceIova = 0;
  w.devicePa = 0;
  w.base = base;
  w.bytes = blocks * kIovaBlockBytes;
  w.blocks = blocks;
  w.arenaPa = arenaPa;
  return true;
}

// The window's blocks over an explicit list of 2 MiB-aligned physical blocks (supports multi-segment or >64 MiB UPL-split
// allocations). False when any block or the window does not fit the rule: page-aligned table, 2 MiB-aligned base and blocks
// within kOutMask, non-zero block count, window within a single 1 GiB slot, and all blocks inside one level-2 page.
inline bool buildWindowBlocks(Window &w, uint64_t *l1, uint64_t *l2, uint64_t tablePa, const uint64_t *blockPas, uint32_t blocks,
                              uint32_t base)
{
  if (!l1 || !l2 || !blockPas || (tablePa & kWifiIommuGranuleMask) || (base & (kIovaBlockBytes - 1)) || !blocks) return false;
  const uint32_t gig = base >> 30;
  const uint32_t first = (base >> 21) & (kL2Entries - 1u);
  if (gig >= kL1Entries || blocks > kL2Entries - first) return false;
  for (uint32_t i = 0; i < blocks; ++i) {
    if (!blockPas[i] || (blockPas[i] & (kIovaBlockBytes - 1)) || (blockPas[i] & ~kOutMask)) return false;
  }
  for (unsigned i = 0; i < kL1Entries; ++i) l1[i] = 0;
  for (unsigned i = 0; i < kL2Entries; ++i) l2[i] = 0;
  l1[gig] = tableDesc(tablePa + kWifiIommuGranule);
  for (uint32_t i = 0; i < blocks; ++i) l2[first + i] = blockDesc(blockPas[i]);
  w.tablePa = tablePa;
  w.l1 = l1;
  w.l2 = l2;
  w.l3 = nullptr;
  w.l3Pa = 0;
  w.deviceIova = 0;
  w.devicePa = 0;
  w.base = base;
  w.bytes = blocks * kIovaBlockBytes;
  w.blocks = blocks;
  w.arenaPa = blockPas[0];
  return true;
}

// Maps one 4 KiB Device-nGnRnE page (for GICD_SETSPI_NSR MBI doorbell) inside the same 1 GiB L1 slot as the DMA window,
// using a dedicated level-3 table page at an L2 slot that does not collide with any 2 MiB DMA block.
inline bool mapDevicePage4k(Window &w, uint64_t *l3, uint64_t l3Pa, uint32_t iova, uint64_t pa)
{
  if (!w.l1 || !w.l2 || !l3 || !w.tablePa) return false;
  if (!l3Pa || (l3Pa & kWifiIommuGranuleMask) || (l3Pa & ~kOutMask)) return false;
  if (!pa || (iova & kWifiIommuGranuleMask) || (pa & kWifiIommuGranuleMask) || (pa & ~kOutMask)) return false;
  const uint32_t gig = iova >> 30;
  const uint32_t l2Idx = (iova >> 21) & (kL2Entries - 1u);
  const uint32_t l3Idx = (iova >> 12) & (kL3Entries - 1u);
  if (gig >= kL1Entries || (w.l1[gig] & 3) != kDescTable) return false;
  if (w.l2[l2Idx] != 0) return false;
  for (unsigned i = 0; i < kL3Entries; ++i) l3[i] = 0;
  l3[l3Idx] = devicePageDesc(pa);
  w.l2[l2Idx] = tableDesc(l3Pa);
  w.l3 = l3;
  w.l3Pa = l3Pa;
  w.deviceIova = iova;
  w.devicePa = pa;
  return true;
}

// What the table translates an address of the window to (0 when it is not mapped): the self-check before the chip is given any
// address of it.
inline uint64_t translate(const Window &w, uint64_t iova)
{
  if (!w.l1 || !w.l2 || (iova >> 32)) return 0;
  const uint64_t l1 = w.l1[(iova >> 30) & 3];
  if ((l1 & 3) != kDescTable) return 0;
  const uint64_t l2 = w.l2[(iova >> 21) & 511];
  if ((l2 & 3) == kDescBlock)
    return (l2 & kOutMask & ~(uint64_t(kIovaBlockBytes) - 1)) | (iova & (kIovaBlockBytes - 1));
  if ((l2 & 3) == kDescTable && w.l3 && (l2 & kOutMask) == (w.l3Pa & kOutMask)) {
    const uint64_t l3 = w.l3[(iova >> 12) & 511];
    if ((l3 & 3) == kDescPage)
      return (l3 & kOutMask) | (iova & kWifiIommuGranuleMask);
  }
  return 0;
}

// The chip's address for an offset in the window (0 when it is outside what was mapped).
inline uint64_t busOf(const Window &w, uint64_t offset)
{
  return offset < w.bytes ? uint64_t(w.base) + offset : 0;
}

// ---- the plan: a stream-match group and a context bank for the stream ----
struct Plan {
  unsigned groups = 0, banks = 0, pages = 0, slot = ~0u, bank = ~0u, pasize = 0;
  bool reuse = false;          // the stream's own exact entry is redirected in place (level 3 may have left a bypass one)
  bool cttw = false;           // SMMU_IDR0.CTTW (bit 14): coherent translation table walks supported
  uint32_t smr = 0, s2cr = 0, idr0 = 0, idr2 = 0, cb = 0;
  const char *error = nullptr;
};

template <class Read>
inline Plan plan(uint16_t stream, uint64_t windowBytes, Read rd)
{
  Plan p;
  p.idr0 = rd(kIdr0);
  p.cttw = idr0HasCttw(p.idr0);
  p.idr2 = rd(kIdr2);
  const uint32_t idr1 = rd(kIdr1);
  if (!(p.idr0 & kIdr0S1ts) || !(p.idr2 & kIdr2Ptfs4k)) {
    p.error = "no stage 1 translation with 4 KiB pages";
    return p;
  }
  p.groups = p.idr0 & 0xffu;
  if (p.groups > 128) p.groups = 128;   // groups above 128 do not behave architecturally on this SMMU
  p.banks = idr1 & 0xffu;
  p.pages = 1u << (((idr1 >> 28) & 7u) + 1);
  if ((idr1 >> 31) || !p.groups || p.banks < 2 || p.banks > 128 || p.pages > 128 ||
      uint64_t(p.pages + p.banks) * kWifiIommuGranule > windowBytes) {
    p.error = "unsupported SMMU geometry";
    return p;
  }
  const unsigned oas = idr2Oas(p.idr2);
  if (oas < 1) {
    p.error = "the SMMU's output size is 32 bits: XNU's memory lies above 4 GiB";
    return p;
  }
  p.pasize = oas > 5 ? 5 : oas;
  uint64_t used[2] = {0, 0};
  unsigned freeSlot = ~0u, matches = 0;
  for (unsigned i = 0; i < p.groups; ++i) {
    const uint32_t smr = rd(smrOffset(i));
    if (!(smr & 0x80000000u)) {
      if (freeSlot == ~0u) freeSlot = i;
      continue;
    }
    const uint32_t s2cr = rd(s2crOffset(i)), mask = (smr >> 16) & 0x7fffu;
    if (((smr ^ stream) & 0x7fffu & ~mask) == 0) {
      ++matches;
      p.slot = i;
      p.smr = smr;
      p.s2cr = s2cr;
      continue;
    }
    if (((s2cr >> 16) & 3u) == 0) used[(s2cr & 127u) / 64] |= 1ull << ((s2cr & 127u) % 64);
  }
  if (matches > 1) {
    p.error = "the stream matches several stream-match groups";
    return p;
  }
  if (matches == 1) {
    if ((p.smr >> 16) & 0x7fffu) {
      p.error = "the stream sits in a masked stream-match group";
      return p;
    }
    p.reuse = true;
  } else if (freeSlot == ~0u) {
    p.error = "no free stream-match group";
    return p;
  } else {
    p.slot = freeSlot;
  }
  // The stream's own bank (a bypass bank level 3 gave it) counts as free; any other bank with translation on belongs to someone.
  const unsigned own = p.reuse && ((p.s2cr >> 16) & 3u) == 0 ? (p.s2cr & 255u) : ~0u;
  for (unsigned b = p.banks - 1; b-- > 0;) {
    if ((used[b / 64] >> (b % 64)) & 1u) continue;
    if ((rd((p.pages + b) * kWifiIommuGranule + kCbSctlr) & kSctlrM) && b != own) continue;
    p.bank = b;
    p.cb = (p.pages + b) * kWifiIommuGranule;
    return p;
  }
  p.error = "no free context bank";
  return p;
}

// The bank programmed completely, then the one store that points the stream at it (and, for a new group, the match that makes the
// entry live). Returns nullptr on success, else what failed; nothing is left half-programmed with the stream pointing at it.
template <class Read, class Write, class Expired>
inline const char *apply(const Plan &p, uint16_t stream, uint64_t tablePa, Read rd, Write wr, Expired expired,
                         uint64_t tableBytes = kTableBytes, bool verifyMair0 = false)
{
  if (p.error) return p.error;
  if (!tablePa || (tablePa & kWifiIommuGranuleMask)) return "the table is not page aligned";
  if (tableBytes < kTableBytes || tablePa > UINT64_MAX - (tableBytes - 1)) return "the table size is invalid";
  if ((tablePa + tableBytes - 1) >> kPaBits[p.pasize]) return "the table lies outside the SMMU's output size";
  const uint32_t cb = p.cb;
  wr(cb + kCbSctlr, 0);                      // translation off while the bank is programmed
  wr(cba2rOffset(p.bank), 1);                // 64-bit descriptors
  wr(cbarOffset(p.bank), kCbarStage1);
  wr(cb + kCbTcr2, tcr2Window(p.pasize));
  wr(cb + kCbTcr, kTcrWindow);
  wr(cb + kCbTtbr0Lo, uint32_t(tablePa));
  wr(cb + kCbTtbr0Hi, ttbr0Hi(tablePa, p.bank));
  wr(cb + kCbTtbr1Lo, 0);
  wr(cb + kCbTtbr1Lo + 4, 0);
  wr(cb + kCbContextIdr, 0);
  wr(cb + kCbMair0, kMair0Wb);
  wr(cb + kCbMair1, 0);
  wr(cb + kCbTlbiAll, 0xffffffffu);
  wr(cb + kCbTlbSync, 0xffffffffu);
  while (rd(cb + kCbTlbStatus) & 1u)
    if (expired()) return "context TLB sync timeout";
  const uint32_t fsr = rd(cb + kCbFsr);
  if (fsr & kFsrFaults) wr(cb + kCbFsr, fsr & kFsrFaults);   // stale faults cleared (write one to clear)
  wr(cb + kCbSctlr, kSctlrWindow);
  if ((rd(cb + kCbSctlr) & kSctlrRequired) != kSctlrRequired || rd(cba2rOffset(p.bank)) != 1 ||
      rd(cbarOffset(p.bank)) != kCbarStage1 || rd(cb + kCbTtbr0Lo) != uint32_t(tablePa) ||
      rd(cb + kCbTtbr0Hi) != ttbr0Hi(tablePa, p.bank) || rd(cb + kCbTcr) != kTcrWindow)
    return "context bank readback";
  if (verifyMair0 && rd(cb + kCbMair0) != kMair0Wb) return "context bank MAIR0 readback";
  wr(s2crOffset(p.slot), p.bank);            // translate through the bank
  if ((rd(s2crOffset(p.slot)) & 0x300ffu) != p.bank) return "stream context readback";
  if (!p.reuse) wr(smrOffset(p.slot), 0x80000000u | stream);
  if (rd(smrOffset(p.slot)) != (0x80000000u | stream)) return "stream match readback";
  wr(kTlbiAllNsNh, 0xffffffffu);
  wr(kTlbGSync, 0xffffffffu);
  while (rd(kTlbGStatus) & 1u)
    if (expired()) return "TLB sync timeout";
  return nullptr;
}

// The bank's fault registers, for the log after a failure that may have been a translation fault.
struct Fault {
  uint32_t fsr = 0, farLo = 0, farHi = 0, fsynr0 = 0, gfsr = 0;
};
template <class Read>
inline Fault fault(const Plan &p, Read rd)
{
  Fault f;
  if (p.error) return f;
  f.fsr = rd(p.cb + kCbFsr);
  f.farLo = rd(p.cb + 0x060);
  f.farHi = rd(p.cb + 0x064);
  f.fsynr0 = rd(p.cb + 0x068);
  f.gfsr = rd(0x048);
  return f;
}

}  // namespace iova

// Whether piano-wifi-coherent=1 may skip the initial SMMU page-table cache clean before
// gIovaTable is published: requires opt-in, translating IOVA, and SMMU_IDR0.CTTW (bit 14).
constexpr bool coherentPageTableSkip(bool optIn, bool iovaActive, uint32_t idr0)
{
  return optIn && iovaActive && iova::idr0HasCttw(idr0);
}
}  // namespace pianowifi
