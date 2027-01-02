// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi level 4, what comes before the boot loader's doorbell and what tells afterwards why it refused (
// §10.23, the fourth round of 2026-11-12). Portable over the owner's register callbacks; host tests: tests/bringup_host.cpp.
//
// The boot loader (the chip's PBL) took the image's address and refused 45 ms after the doorbell, `BHI status ffffffff, error code
// ef0e0003, debug 20000000 00000000 00080000` (the address and the size it was given), in every boot of the day, with physical and
// with 32-bit addresses, with the NoC vote and with the partial chip reset; no PCI, AER or SMMU fault anywhere. What the chip's
// own host does before that doorbell and this driver did not (Ubuntu's ath12k `pci.c` power-up and the MHI host's
// `mhi_prepare_for_power_up` / `mhi_async_power_up`, behaviour only, nothing copied), and the measurements that decide between
// "the chip never read the image" and "it read it and refused it":
//   chipPowerOnReset  the whole power-on recipe (WifiHw.h has the registers): the chip's PARF LTSSM word, its GCC hot-reset bit,
//                     the PCIe interrupts, the QFPROM's fuse-blow supply (VDD4BLOW) off, the BHIe vector words, the Q6 cookie, the
//                     warm-boot entry, the reset cause, the SoC global reset, MHICTRL's reset. Every value before and after is kept.
//   msiEnable         the endpoint's MSI on, one vector, its address a sink page in the DMA window: the MHI host runs the boot with
//                     MSI enabled, and the sink says afterwards whether the chip's writes reach the window at all.
//   rasDes*           the DesignWare TLP counters of either end of the link: how many reads the chip sent and the root port
//                     received, how many completions with and without data came back, and the error counts.
//   imageHash         the image as the chip would read it (through the window's write-combined mapping, i.e. from DRAM) against the
//                     stock file's pinned identity.
#pragma once
#include <stdint.h>
#include <stddef.h>
#if __has_include(<stdio.h>)
#include <stdio.h>
#endif
#include "WifiHw.h"
#include "WifiCe.h"
#include "WifiSha256.h"

namespace pianowifi {

// ------------------------------------------------------------------------------------------- the chip-side power-on reset
struct ChipReset {
  uint32_t ltssmBefore = 0, ltssm = 0, hotResetBefore = 0, hotReset = 0, qfpromBefore = 0, qfprom = 0;
  uint32_t cookie = 0, warm = 0, warmAfter = 0, cause = 0, globalBefore = 0, globalAfter = 0;
  uint32_t mhiStatusBefore = 0, mhiStatusAfter = 0, ee = 0;
  unsigned ltssmWrites = 0;
  bool linkLost = false;   // the global reset's last read was all ones: the link went down under it
};

// Software reset tail shared by power-up (chipPowerOnReset) and opt-in L2 suspend quiesce (chipQuiesce).
// Mechanism reference: erhai-full commit 46a19dd (clean-room). Clears BHIe vector words, records Q6 cookie,
// clears warm-boot entry, drains reset cause, pulses SoC global reset (10 ms each way), and asserts MHICTRL reset.
template <class Delay>
inline void chipSwReset(const ChipIo &io, Delay delayMs, ChipReset &r)
{
  auto rd = [&](uint32_t a) { return io.read(io.ctx, a); };
  auto wr = [&](uint32_t a, uint32_t v) { io.write(io.ctx, a, v); };
  wr(kChipTxVecDb, 0);
  wr(kChipTxVecStatus, 0);
  wr(kChipRxVecDb, 0);
  wr(kChipRxVecStatus, 0);
  r.cookie = rd(kChipQ6Cookie);
  r.warm = rd(kChipWlaonWarmSwEntry);
  delayMs(kChipSocResetMs);
  wr(kChipWlaonWarmSwEntry, 0);   // keeps the Q6 off the warm-boot path
  delayMs(kChipSocResetMs);
  r.warmAfter = rd(kChipWlaonWarmSwEntry);
  r.cause = rd(kChipWlaonResetCause);   // clears on read
  r.globalBefore = rd(kChipSocGlobalReset);
  wr(kChipSocGlobalReset, r.globalBefore | kChipSocGlobalResetBit);
  (void)rd(kChipSocGlobalReset);
  delayMs(kChipSocResetMs);
  wr(kChipSocGlobalReset, r.globalBefore & ~kChipSocGlobalResetBit);
  (void)rd(kChipSocGlobalReset);
  delayMs(kChipSocResetMs);
  r.globalAfter = rd(kChipSocGlobalReset);
  r.linkLost = r.globalAfter == 0xffffffffu;
  r.mhiStatusBefore = rd(kMhiStatus);
  wr(kMhiCtrl, kMhiCtrlReset);   // clears a SYSERR the global reset may leave
  delayMs(kChipSocResetMs);
  r.mhiStatusAfter = rd(kMhiStatus);
}

// io reaches chip addresses (BAR0 directly below 0x80000, the rest through the window register); delayMs sleeps. bhiOff is the BHI
// block's offset (for the execution environment read at the end).
template <class Delay>
inline void chipPowerOnReset(const ChipIo &io, Delay delayMs, uint32_t bhiOff, ChipReset &r)
{
  auto rd = [&](uint32_t a) { return io.read(io.ctx, a); };
  auto wr = [&](uint32_t a, uint32_t v) { io.write(io.ctx, a, v); };
  renew(r);
  // The chip's PARF LTSSM word: retried while it does not read back, with a pause when the link does not answer.
  uint32_t v = r.ltssmBefore = rd(kChipParfLtssm);
  for (unsigned i = 0; v != kChipParfLtssmValue && i < kChipLtssmTries; ++i) {
    if (v == 0xffffffffu) delayMs(kChipLtssmSettleMs);
    wr(kChipParfLtssm, kChipParfLtssmValue);
    ++r.ltssmWrites;
    v = rd(kChipParfLtssm);
  }
  r.ltssm = v;
  r.hotResetBefore = rd(kChipGccHotReset);
  wr(kChipGccHotReset, r.hotResetBefore | kChipGccHotResetBit);
  r.hotReset = rd(kChipGccHotReset);
  delayMs(kChipLtssmSettleMs);
  wr(kChipPcieIntAllClear, 0xffffffffu);
  r.qfpromBefore = rd(kChipQfpromPwrCtrl);
  wr(kChipQfpromPwrCtrl, r.qfpromBefore & ~kChipQfpromVdd4Blow);
  r.qfprom = rd(kChipQfpromPwrCtrl);
  chipSwReset(io, delayMs, r);
  r.ee = bhiOff ? rd(bhiOff + kBhiExecEnv) : 0;
}

// ------------------------------------------------------------------------------------------------- the endpoint's MSI
struct MsiSetup {
  uint32_t cap = 0, ctlBefore = 0, ctl = 0, addressLo = 0, addressHi = 0, data = 0, command = 0, vectors = 0;
  bool is64 = false, enabled = false;
  const char *why = nullptr;   // why it was not enabled
};
// rd/wr reach the endpoint's configuration space (dword offsets). cap is the MSI capability level 3 found (0: none).
// Enables all advertised MSI vectors (MME = min(MMC, 5), up to 32 vectors, matching MHI ER[0]=1 / ER[1]=2 and CE/DP vectors)
// with Message Data aligned so the low MME bits are zero for vector substitution.
template <class Read, class Write>
inline bool msiEnable(MsiSetup &m, Read rd, Write wr, uint32_t cap, uint64_t address, uint16_t data)
{
  renew(m);
  m.cap = cap;
  if (!cap || (cap & 3) || cap < 0x40 || cap > 0xf0) return m.why = "no MSI capability", false;
  const uint32_t head = rd(cap);
  if ((head & 0xffu) != 0x05) return m.why = "the capability is not MSI", false;
  m.ctlBefore = head >> 16;
  m.is64 = (m.ctlBefore & kMsiCtl64) != 0;
  if ((address & 3) || (!m.is64 && (address >> 32))) return m.why = "the sink's address does not fit the capability", false;
  uint32_t mme = (m.ctlBefore & kMsiCtlMmcMask) >> kMsiCtlMmcShift;
  if (mme > 5) mme = 5;   // PCI MSI spec: 0..5 encode 1..32 vectors; 6..7 are reserved
  const uint32_t vectors = 1u << mme;
  const uint16_t baseData = uint16_t(data & ~(vectors - 1u));
  wr(cap, (head & 0xffffu) | (m.ctlBefore & ~(kMsiCtlEnable | kMsiCtlMmeMask)) << 16);   // off while it is programmed
  wr(cap + 4, uint32_t(address));
  if (m.is64) wr(cap + 8, uint32_t(address >> 32));
  wr(cap + (m.is64 ? 0xc : 8), baseData);
  if (m.ctlBefore & kMsiCtlMask) wr(cap + (m.is64 ? 0x10 : 0xc), 0);   // no vector masked
  wr(0x04, (rd(0x04) & 0xffffu) | kCommandIntxDisable);                 // INTx off; the status half is write-one-to-clear: 0
  wr(cap, (head & 0xffffu) | ((m.ctlBefore & ~kMsiCtlMmeMask) | (mme << kMsiCtlMmeShift) | kMsiCtlEnable) << 16);
  m.ctl = rd(cap) >> 16;
  m.addressLo = rd(cap + 4);
  m.addressHi = m.is64 ? rd(cap + 8) : 0;
  m.data = rd(cap + (m.is64 ? 0xc : 8)) & 0xffffu;
  m.command = rd(0x04);
  const uint32_t mmeRead = (m.ctl & kMsiCtlMmeMask) >> kMsiCtlMmeShift;
  m.vectors = mmeRead <= 5 ? (1u << mmeRead) : 0;
  m.enabled = (m.ctl & kMsiCtlEnable) && mmeRead == mme && m.addressLo == uint32_t(address) &&
              m.addressHi == uint32_t(address >> 32) && m.data == baseData;
  if (!m.enabled) m.why = "the capability did not read back";
  return m.enabled;
}

// ------------------------------------------------------------------------------------- the TLP counters (RAS DES)
struct RasDes {
  uint32_t at = 0;              // the capability's offset (0: not found)
  uint32_t on = 0;              // the events whose counter reads as enabled, a bit each (kRasEvents order)
  uint32_t start[kRasEventCount] = {}, delta[kRasEventCount] = {};
};
// The vendor-specific capability with ID 2 revision 4 in the extended list, on a controller whose vendor is Qualcomm.
template <class Read>
inline uint32_t rasDesFind(Read rd)
{
  if ((rd(0) & 0xffffu) != kEndpointVendor) return 0;   // Qualcomm's vendor ID, the root port's and the chip's alike
  uint32_t at = kExtCapStart;
  for (unsigned guard = 0; at >= kExtCapStart && at + 0x10 <= 0x1000 && !(at & 3) && guard < 48; ++guard) {
    const uint32_t h = rd(at);
    if (!h || h == 0xffffffffu) return 0;
    if ((h & 0xffffu) == kExtCapVendor) {
      const uint32_t v = rd(at + 4);
      if ((v & 0xffffu) == kRasDesVsecId && ((v >> 16) & 0xfu) == kRasDesVsecRev) return at;
    }
    at = (h >> 20) & 0xffcu;
  }
  return 0;
}
inline uint32_t rasDesSelect(const RasEvent &e) { return uint32_t(e.group) << 24 | uint32_t(e.event) << 16; }
// Each event's counter switched on and its starting value kept (the counters are never cleared: a delta is what level 4 logs).
template <class Read, class Write>
inline void rasDesArm(RasDes &r, Read rd, Write wr)
{
  const uint32_t at = r.at;
  renew(r);
  r.at = at;
  if (!at) return;
  for (unsigned i = 0; i < kRasEventCount; ++i) {
    wr(at + kRasDesCtrl, rasDesSelect(kRasEvents[i]) | kRasDesEnableOn);
    if (rd(at + kRasDesCtrl) & kRasDesStatus) r.on |= 1u << i;
    r.start[i] = rd(at + kRasDesData);
  }
}
template <class Read, class Write>
inline void rasDesRead(RasDes &r, Read rd, Write wr)
{
  if (!r.at) return;
  for (unsigned i = 0; i < kRasEventCount; ++i) {
    wr(r.at + kRasDesCtrl, rasDesSelect(kRasEvents[i]));   // the enable field 0: select only
    r.delta[i] = rd(r.at + kRasDesData) - r.start[i];
  }
}
inline bool rasOn(const RasDes &r, uint8_t group, uint8_t event)
{
  for (unsigned i = 0; i < kRasEventCount; ++i)
    if (kRasEvents[i].group == group && kRasEvents[i].event == event) return r.at && ((r.on >> i) & 1u);
  return false;
}
inline uint32_t rasDelta(const RasDes &r, uint8_t group, uint8_t event)
{
  for (unsigned i = 0; i < kRasEventCount; ++i)
    if (kRasEvents[i].group == group && kRasEvents[i].event == event) return (r.on >> i) & 1u ? r.delta[i] : 0;
  return 0;
}

// ------------------------------------------------------------------- what the boot loader says it read from its fuses
// The MSM hardware ID and the OEM public key hash as BHI reports them, summarised without their values: the non-zero words and the
// first four bytes of a SHA-256 over all of them (the same summary in two boots, or before and after the doorbell, means the same
// words).
struct BhiIdentity {
  unsigned hwIdNonZero = 0, pkHashNonZero = 0, pkHashAllOnes = 0;
  uint32_t digest = 0;
};
template <class Read>
inline BhiIdentity bhiIdentity(Read rd, uint32_t bhiOff)
{
  BhiIdentity id;
  Sha256 s;
  for (uint32_t i = 0; i < kBhiMsmHwIdWords + kBhiOemPkHashWords; ++i) {
    const bool hw = i < kBhiMsmHwIdWords;
    const uint32_t w = rd(bhiOff + (hw ? kBhiMsmHwId + 4 * i : kBhiOemPkHash + 4 * (i - kBhiMsmHwIdWords)));
    if (w && hw) ++id.hwIdNonZero;
    if (w && !hw) ++id.pkHashNonZero;
    if (w == 0xffffffffu && !hw) ++id.pkHashAllOnes;
    const uint8_t b[4] = {uint8_t(w), uint8_t(w >> 8), uint8_t(w >> 16), uint8_t(w >> 24)};
    sha256Update(s, b, 4);
  }
  uint8_t d[32];
  sha256Final(s, d);
  id.digest = uint32_t(d[0]) << 24 | uint32_t(d[1]) << 16 | uint32_t(d[2]) << 8 | d[3];
  return id;
}

// ------------------------------------------------------------------------------- the image as the chip would read it
// The parts in file order (the boot loader's buffer, then each segment), each read through a bounce buffer the owner gives (the
// window is write-combined: a byte loop over it would be one bus read per byte).
struct Span { const uint8_t *at; uint32_t bytes; };
template <class Copy>
inline void hashSpans(const Span *spans, unsigned count, uint8_t *bounce, uint32_t bounceBytes, Copy copy, uint8_t digest[32])
{
  Sha256 s;
  if (!bounce || !bounceBytes || (!spans && count)) { sha256Final(s, digest); return; }
  for (unsigned i = 0; i < count; ++i)
    for (uint32_t done = 0; done < spans[i].bytes;) {
      const uint32_t n = spans[i].bytes - done < bounceBytes ? spans[i].bytes - done : bounceBytes;
      copy(bounce, spans[i].at + done, n);
      sha256Update(s, bounce, n);
      done += n;
    }
  sha256Final(s, digest);
}

// ----------------------------------------------------------------- DesignWare root-complex iMSI receiver (SPI 141)
// The DesignWare PCIe root complex's integrated MSI controller 0 intercepts inbound writes matching DBI[0x820:0x824],
// latches bit (data & 0x1f) into DBI[0x830] (write-one-to-clear), and raises PCIe0's level-high "msi0" SPI 141 (INTID 173).
constexpr uint32_t kDwMsiAddrLo = 0x820u;
constexpr uint32_t kDwMsiAddrHi = 0x824u;
constexpr uint32_t kDwMsiEnable0 = 0x828u;
constexpr uint32_t kDwMsiMask0 = 0x82cu;
constexpr uint32_t kDwMsiStatus0 = 0x830u;
constexpr uint32_t kDwMsiAddrLoParked = 0xfffff000u;
constexpr uint32_t kDwMsiAddrHiParked = 0xffffffffu;
constexpr uint32_t kDwMsiAllVectors = 0xffffffffu;
constexpr uint32_t kDwMsiSpi = 141u;
constexpr uint32_t kDwMsiIntid = 32u + kDwMsiSpi;
// SM8635 live-fdt pcie0 int_global_int = SPI 140 (0x8c, INTID 172, level-high).
constexpr uint32_t kDwMsiSpi140 = 140u;
constexpr uint32_t kDwMsiIntid140 = 32u + kDwMsiSpi140;
// SM8635 native GICv3 MBI doorbell (live-fdt pcie0_msi: GICD_SETSPI_NSR = 0x17110040, SPI 768..799, INTID 800..831, edge-rising).
constexpr uint64_t kGicdBase = 0x17100000ull;
constexpr uint32_t kGicdTyperOffset = 0x04u;
constexpr uint32_t kGicdTyperMbis = 1u << 16;
constexpr uint64_t kGicdSetSpiNsrPage = 0x17110000ull;
constexpr uint32_t kGicdSetSpiNsrOffset = 0x40u;
constexpr uint64_t kGicdSetSpiNsr = kGicdSetSpiNsrPage + kGicdSetSpiNsrOffset;
constexpr uint32_t kMsiMbiSpiBase = 768u;
constexpr uint32_t kMsiMbiIntidBase = 32u + kMsiMbiSpiBase;   // 800 (0x320, low 5 bits == 0)
constexpr uint32_t kMsiMbiVecCount = 32u;
static_assert((kMsiMbiIntidBase & 0x1fu) == 0u, "MBI base INTID must be 32-aligned for low-5-bit vector encoding");
constexpr uint32_t kDwMsiEmptyStormLimit = 100000u;

// Boot-arg piano-wifi-msi-mode selector values.
constexpr uint32_t kWifiMsiModeLegacySpi141 = 0u;
constexpr uint32_t kWifiMsiModeSm8635Spi140 = 1u;
constexpr uint32_t kWifiMsiModeMbi = 2u;

inline constexpr bool gicdTyperHasMbis(uint32_t typer) { return (typer & kGicdTyperMbis) != 0u; }

inline constexpr uint32_t mbiIntidForVector(uint32_t vec) { return kMsiMbiIntidBase + (vec & 0x1fu); }

// Active data-phase MBI vector mask. Vector 0 (BHI) is intentionally excluded because mhiBegin()
// uses vector 0 only during the synchronously polled level-4 boot phase, never for data-phase IRQs.
inline constexpr uint32_t mbiActiveVecMask(bool dpFull23)
{
  uint32_t mask = (1u << 1u) | (1u << 2u) |                                // MHI ER[0/1]
                  (1u << (kMsiVecCeBase + 1u)) |                           // CE1
                  (1u << (kMsiVecCeBase + 2u)) |                           // CE2
                  (1u << (kMsiVecCeBase + 7u)) |                           // CE7
                  (1u << kMsiVecTxComp0) | (1u << kMsiVecTxComp4) | (1u << kMsiVecTxComp2) |
                  (1u << kMsiVecReoBase) | (1u << (kMsiVecReoBase + 1u)) |
                  (1u << (kMsiVecReoBase + 2u)) | (1u << (kMsiVecReoBase + 3u)) |
                  (1u << kMsiVecReoStatus) | (1u << kMsiVecRel3);          // shared with REO_EXC / HTT
  if (dpFull23) {
    mask |= (1u << kMsiVecTxComp5) |
            (1u << (kMsiVecReoBase + 4u)) | (1u << (kMsiVecReoBase + 5u)) |
            (1u << (kMsiVecReoBase + 6u)) | (1u << (kMsiVecReoBase + 7u));
  }
  return mask;
}

struct WifiMsiModeConfig {
  uint32_t mode = kWifiMsiModeLegacySpi141;
  uint32_t spi = kDwMsiSpi;
  uint32_t intid = kDwMsiIntid;
  uint16_t dataBase = 0x4d40u;
  uint64_t targetBus = 0;   // 0 means use DMA sink page bus
  bool edge = false;
  bool useMbi = false;
  bool failClosed = false;
  const char *reason = nullptr;
};

inline constexpr WifiMsiModeConfig resolveMsiModeConfig(uint32_t requestedMode, uint16_t legacyDataBase, bool gicdMbisOk,
                                                        bool iovaEnabled, bool mbiIovaMapped, uint32_t mbiIovaDoorbellBase)
{
  WifiMsiModeConfig c;
  c.dataBase = legacyDataBase;
  if (requestedMode == kWifiMsiModeSm8635Spi140) {
    c.mode = kWifiMsiModeSm8635Spi140;
    c.spi = kDwMsiSpi140;
    c.intid = kDwMsiIntid140;
    return c;
  }
  if (requestedMode == kWifiMsiModeMbi) {
    if (!gicdMbisOk) {
      c.failClosed = true;
      c.reason = "GICD_TYPER.MBIS is 0 or unreadable";
      return c;
    }
    if (iovaEnabled && !mbiIovaMapped) {
      c.failClosed = true;
      c.reason = "SMMU Device-nGnRnE page for GICD_SETSPI_NSR not mapped";
      return c;
    }
    c.mode = kWifiMsiModeMbi;
    c.spi = kMsiMbiSpiBase;
    c.intid = kMsiMbiIntidBase;
    c.dataBase = uint16_t(kMsiMbiIntidBase);
    c.targetBus = iovaEnabled ? (uint64_t(mbiIovaDoorbellBase) + kGicdSetSpiNsrOffset) : kGicdSetSpiNsr;
    c.edge = true;
    c.useMbi = true;
    return c;
  }
  return c;
}

struct WifiMsiDiagSnapshot {
  uint32_t msiMode = 0;
  uint32_t requestedMode = 0;
  uint32_t spi = kDwMsiSpi;
  uint32_t intid = kDwMsiIntid;
  uint32_t attached = 0;
  uint64_t irqs = 0;
  uint64_t vectors = 0;
  bool dbiValid = false;
  uint32_t dbiAddrLo = 0, dbiAddrHi = 0, dbiEnable0 = 0, dbiMask0 = 0, dbiStatus0 = 0;
  bool sinkValid = false;
  uint32_t sinkWords[4] = {};
  uint64_t msiSinkBus = 0;
  bool epValid = false;
  uint32_t epCommand = 0;
  uint32_t msiCap = 0, msiCtl = 0, msiAddrHi = 0, msiAddrLo = 0, msiData = 0;
  bool gicdValid = false;
  uint32_t gicdTyper = 0;
  uint32_t mbiAttachedMask = 0;
};

inline size_t formatMsiIrqDiag(char *buf, size_t cap, const WifiMsiDiagSnapshot &s)
{
  if (!buf || !cap) return 0;
  char dbi[96];
  if (s.dbiValid)
    snprintf(dbi, sizeof dbi, "0x%08x/0x%08x/0x%08x/0x%08x/0x%08x",
             s.dbiAddrLo, s.dbiAddrHi, s.dbiEnable0, s.dbiMask0, s.dbiStatus0);
  else
    snprintf(dbi, sizeof dbi, "unavailable");
  char sink[64];
  if (s.sinkValid)
    snprintf(sink, sizeof sink, "%08x %08x %08x %08x",
             s.sinkWords[0], s.sinkWords[1], s.sinkWords[2], s.sinkWords[3]);
  else
    snprintf(sink, sizeof sink, "unavailable");
  char gicd[48];
  if (s.gicdValid)
    snprintf(gicd, sizeof gicd, "0x%08x(mbis=%u)", s.gicdTyper, gicdTyperHasMbis(s.gicdTyper) ? 1u : 0u);
  else
    snprintf(gicd, sizeof gicd, "unavailable");
  const int n = snprintf(
      buf, cap,
      "msi_mode=%u(req=%u) attached=%u spi=%u intid=%u irqs=%llu vectors=0x%08x "
      "dbi_820_830=%s sink16=[%s] msi_bus=0x%llx "
      "ep_cmd=0x%08x(bm=%u,intx_dis=%u)%s msi_cap=0x%x ctl=0x%04x addr=0x%08x:%08x data=0x%04x "
      "gicd_typer=%s mbi_mask=0x%08x",
      s.msiMode, s.requestedMode, s.attached, s.spi, s.intid,
      (unsigned long long)s.irqs, uint32_t(s.vectors),
      dbi, sink, (unsigned long long)s.msiSinkBus,
      s.epCommand, (s.epCommand & 0x4u) ? 1u : 0u, (s.epCommand & 0x400u) ? 1u : 0u,
      s.epValid ? "" : "(cached)", s.msiCap, s.msiCtl & 0xffffu, s.msiAddrHi, s.msiAddrLo, s.msiData & 0xffffu,
      gicd, s.mbiAttachedMask);
  if (n < 0) {
    buf[0] = '\0';
    return 0;
  }
  return size_t(n) >= cap ? cap - 1 : size_t(n);
}

struct WifiMsiIrq {
  uint64_t irqs = 0;
  uint64_t empty = 0;
  uint32_t emptyRun = 0;
  uint32_t vectors = 0;
  bool stormFallback = false;

  void reset()
  {
    irqs = 0;
    empty = 0;
    emptyRun = 0;
    vectors = 0;
    stormFallback = false;
  }
};

// Pure edge-rising MBI ISR accounting + unconsumed-run storm fallback guard.
inline bool mbiIrqRecord(WifiMsiIrq &state, uint32_t vec, uint32_t &unconsumedRun, uint32_t stormLimit = kDwMsiEmptyStormLimit)
{
  state.irqs += 1u;
  state.vectors |= (1u << (vec & 0x1fu));
  if (unconsumedRun <= stormLimit) unconsumedRun += 1u;
  if (unconsumedRun > stormLimit) {
    state.stormFallback = true;
    return true;   // trigger storm-fallback disarm
  }
  return false;
}

struct WifiMsiIrqAction {
  uint32_t clearBits = 0;       // write-one-to-clear value for DBI[0x830] (0 if nothing latched)
  bool disableReceiver = false; // true once emptyRun > emptyLimit (write 0x828=0, 0x82c=0xffffffff)
  bool wake = false;            // true when the waiting thread should be woken
};

// Pure primary-ISR decode: takes DBI[0x830] status, returns W1C mask and empty-IRQ storm fallback action.
// Zero locks, zero allocations.
inline WifiMsiIrqAction msiIrqStatusClear(WifiMsiIrq &state, uint32_t status, uint32_t emptyLimit = kDwMsiEmptyStormLimit)
{
  WifiMsiIrqAction action;
  state.irqs += 1u;
  if (status) {
    action.clearBits = status;
    state.vectors |= status;
    state.emptyRun = 0;
    action.wake = true;
    return action;
  }
  state.empty += 1u;
  if (state.emptyRun <= emptyLimit) state.emptyRun += 1u;
  if (state.emptyRun > emptyLimit) {
    state.stormFallback = true;
    action.disableReceiver = true;
    action.wake = true;   // wake waiter so it transitions promptly to polled fallback
  }
  return action;
}

// Lock-free wake flag helpers shared between primary ISR and waitForTx().
inline void msiIrqSignalWake(volatile uint32_t *wakeFlag)
{
  if (wakeFlag) __atomic_store_n(wakeFlag, 1u, __ATOMIC_RELEASE);
}

inline bool msiIrqConsumeWake(volatile uint32_t *wakeFlag)
{
  if (!wakeFlag) return false;
  return __atomic_exchange_n(wakeFlag, 0u, __ATOMIC_ACQ_REL) != 0u;
}

inline void msiIrqClearWake(volatile uint32_t *wakeFlag)
{
  if (wakeFlag) __atomic_store_n(wakeFlag, 0u, __ATOMIC_RELEASE);
}

// Idle safety watchdog bounds when native GICv3 MBI (mode 2) and DP SRNG MSIs are live.
constexpr uint32_t kMsiMbiWatchdogMinMs = 100u;
constexpr uint32_t kMsiMbiWatchdogDefaultMs = 250u;
constexpr uint32_t kMsiMbiWatchdogMaxMs = 1000u;

inline constexpr uint32_t clampMsiMbiWatchdogMs(uint32_t raw)
{
  if (raw < kMsiMbiWatchdogMinMs) return kMsiMbiWatchdogMinMs;
  if (raw > kMsiMbiWatchdogMaxMs) return kMsiMbiWatchdogMaxMs;
  return raw;
}

// Relaxing the idle safety watchdog requires live IRQ delivery AND armed DP RX/TX SRNG MSIs;
// CE-only MSI must not relax waitForTx()'s watchdog.
inline constexpr bool dpMsiWatchdogActive(bool irqActive, bool dpMsiEnabled)
{
  return irqActive && dpMsiEnabled;
}

// Computes waitForTx() sleep duration (us) when MSI IRQ delivery is active:
// when idle backoff is allowed and either we are outside the active traffic window OR full
// GICv3 MBI + DP SRNG MSIs are live (mbiDpIrqActive, so TX/RX completions wake waitForTx via IRQ
// without 2,000 Hz active polling), sleeps up to idlePollMaxMs (capped at maxWatchdogMs: 100 ms
// legacy, up to 1000 ms for verified live GICv3 MBI) as a safety watchdog; otherwise fallbackSleepUs.
inline uint32_t msiIrqEffectiveSleepUs(bool irqActive, bool active, bool allowBackoff, uint32_t idlePollMaxMs,
                                       uint32_t fallbackSleepUs, uint32_t maxWatchdogMs = 100u,
                                       bool mbiDpIrqActive = false)
{
  if (!irqActive || !allowBackoff) return fallbackSleepUs;
  if (active && !mbiDpIrqActive) return fallbackSleepUs;
  const uint32_t capMs = maxWatchdogMs < 2u ? 2u : (maxWatchdogMs > kMsiMbiWatchdogMaxMs ? kMsiMbiWatchdogMaxMs : maxWatchdogMs);
  const uint32_t watchdogMs = idlePollMaxMs < 2u ? 2u : (idlePollMaxMs > capMs ? capMs : idlePollMaxMs);
  return watchdogMs * 1000u;
}

// When data-path SRNG MSIs are live (dpMsiActive=true) and not scanning in background, allow the idle
// safety watchdog to back off to dpMsiMaxMs (100 ms -> 10 Hz for legacy SPI 140/141) or clamped mbiWatchdogMs
// (default 250 ms -> 4 Hz, range [100, 1000] ms) when native GICv3 MBI (mode 2) is active.
inline constexpr uint32_t msiIrqIdleWatchdogMs(bool dpMsiActive, bool bgScanInFlight, uint32_t bgScanCapMs,
                                               uint32_t maxIdleMs, uint32_t dpMsiMaxMs,
                                               bool mbiActive = false,
                                               uint32_t mbiWatchdogMs = kMsiMbiWatchdogDefaultMs)
{
  if (!dpMsiActive) return maxIdleMs;
  const uint32_t idleTarget = mbiActive ? clampMsiMbiWatchdogMs(mbiWatchdogMs) : dpMsiMaxMs;
  const uint32_t target = bgScanInFlight ? bgScanCapMs : idleTarget;
  return target > maxIdleMs ? target : maxIdleMs;
}

}  // namespace pianowifi
