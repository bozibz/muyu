// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for WifiMsiIrq (WifiPbl.h): DesignWare PCIe iMSI status decode, W1C mask,
// empty-IRQ storm fallback, wake-flag gating, and idle watchdog sleep calculation.
#include "WifiCe.h"
#include "WifiDp.h"
#include "WifiHtt.h"
#include "WifiPbl.h"
#include "WifiSmmuWindow.h"
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <utility>
#include <vector>

using namespace pianowifi;

static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static void testConstants()
{
  CHECK(kDwMsiAddrLo == 0x820u);
  CHECK(kDwMsiAddrHi == 0x824u);
  CHECK(kDwMsiEnable0 == 0x828u);
  CHECK(kDwMsiMask0 == 0x82cu);
  CHECK(kDwMsiStatus0 == 0x830u);
  CHECK(kDwMsiAddrLoParked == 0xfffff000u);
  CHECK(kDwMsiAddrHiParked == 0xffffffffu);
  CHECK(kDwMsiAllVectors == 0xffffffffu);
  CHECK(kDwMsiSpi == 141u);
  CHECK(kDwMsiIntid == 173u);
  CHECK(kDwMsiEmptyStormLimit == 100000u);
}

static void testStatusDecodeAndW1c()
{
  WifiMsiIrq st;
  const WifiMsiIrqAction a1 = msiIrqStatusClear(st, 1u << 1);
  CHECK(a1.clearBits == (1u << 1));
  CHECK(!a1.disableReceiver);
  CHECK(a1.wake);
  CHECK(st.irqs == 1u);
  CHECK(st.empty == 0u);
  CHECK(st.emptyRun == 0u);
  CHECK(st.vectors == (1u << 1));
  CHECK(!st.stormFallback);

  // Multiple latched vectors accumulated into sticky mask and returned verbatim for W1C.
  const uint32_t multi = (1u << 2) | (1u << 0x1bu) | (1u << 0x1cu);
  const WifiMsiIrqAction a2 = msiIrqStatusClear(st, multi);
  CHECK(a2.clearBits == multi);
  CHECK(!a2.disableReceiver);
  CHECK(a2.wake);
  CHECK(st.irqs == 2u);
  CHECK(st.empty == 0u);
  CHECK(st.vectors == ((1u << 1) | multi));
  CHECK(!st.stormFallback);

  // Reset clears all counters and flags.
  st.reset();
  CHECK(st.irqs == 0u && st.empty == 0u && st.emptyRun == 0u && st.vectors == 0u && !st.stormFallback);
}

static void testEmptyStormFallback()
{
  // Exact default threshold: 100000 empty IRQs do not trigger fallback; 100001st does.
  WifiMsiIrq st;
  for (uint32_t i = 0; i < kDwMsiEmptyStormLimit; ++i) {
    const WifiMsiIrqAction a = msiIrqStatusClear(st, 0u);
    CHECK(a.clearBits == 0u);
    CHECK(!a.disableReceiver);
    CHECK(!a.wake);
    CHECK(!st.stormFallback);
  }
  CHECK(st.irqs == kDwMsiEmptyStormLimit);
  CHECK(st.empty == kDwMsiEmptyStormLimit);
  CHECK(st.emptyRun == kDwMsiEmptyStormLimit);

  // A real vector resets emptyRun before hitting the threshold.
  const WifiMsiIrqAction real = msiIrqStatusClear(st, 1u << 2);
  CHECK(real.clearBits == (1u << 2));
  CHECK(!real.disableReceiver);
  CHECK(real.wake);
  CHECK(st.emptyRun == 0u);
  CHECK(!st.stormFallback);

  // Now run past the threshold without any real vector.
  for (uint32_t i = 0; i < kDwMsiEmptyStormLimit; ++i) {
    const WifiMsiIrqAction a = msiIrqStatusClear(st, 0u);
    CHECK(!a.disableReceiver);
    CHECK(!st.stormFallback);
  }
  const WifiMsiIrqAction trip = msiIrqStatusClear(st, 0u);
  CHECK(trip.clearBits == 0u);
  CHECK(trip.disableReceiver);
  CHECK(trip.wake);
  CHECK(st.stormFallback);
  CHECK(st.emptyRun == kDwMsiEmptyStormLimit + 1u);

  // Subsequent empty IRQ stays in stormFallback without overflowing emptyRun.
  const WifiMsiIrqAction after = msiIrqStatusClear(st, 0u);
  CHECK(after.disableReceiver);
  CHECK(after.wake);
  CHECK(st.stormFallback);
  CHECK(st.emptyRun == kDwMsiEmptyStormLimit + 1u);
  CHECK(st.irqs == uint64_t(2u) * kDwMsiEmptyStormLimit + 3u);
  CHECK(st.empty == uint64_t(2u) * kDwMsiEmptyStormLimit + 2u);

  // Custom small limit works the same way.
  WifiMsiIrq small;
  CHECK(!msiIrqStatusClear(small, 0u, 2u).disableReceiver);
  CHECK(!msiIrqStatusClear(small, 0u, 2u).disableReceiver);
  CHECK(msiIrqStatusClear(small, 0u, 2u).disableReceiver);
  CHECK(small.stormFallback);
}

static void testWakeFlagGating()
{
  volatile uint32_t wake = 0;
  CHECK(!msiIrqConsumeWake(nullptr));
  msiIrqSignalWake(nullptr);
  msiIrqClearWake(nullptr);

  CHECK(!msiIrqConsumeWake(&wake));
  msiIrqSignalWake(&wake);
  CHECK(wake == 1u);
  CHECK(msiIrqConsumeWake(&wake));
  CHECK(wake == 0u);
  CHECK(!msiIrqConsumeWake(&wake));

  // Multiple signals coalesce to a single wakeup token.
  msiIrqSignalWake(&wake);
  msiIrqSignalWake(&wake);
  CHECK(msiIrqConsumeWake(&wake));
  CHECK(!msiIrqConsumeWake(&wake));

  // Explicit clear drops pending token.
  msiIrqSignalWake(&wake);
  msiIrqClearWake(&wake);
  CHECK(!msiIrqConsumeWake(&wake));
}

static void testWatchdogSleepUs()
{
  // Polled fallback (irqActive=false): always returns fallbackSleepUs unchanged.
  CHECK(msiIrqEffectiveSleepUs(false, false, true, 16u, 2000u) == 2000u);
  CHECK(msiIrqEffectiveSleepUs(false, true, false, 100u, 500u) == 500u);

  // Active traffic window or backoff disallowed (e.g. TX blocked / control busy): keep fallbackSleepUs.
  CHECK(msiIrqEffectiveSleepUs(true, true, true, 100u, 500u) == 500u);
  CHECK(msiIrqEffectiveSleepUs(true, false, false, 100u, 2000u) == 2000u);

  // Completely idle with IRQ active: jump straight to safety watchdog (idlePollMaxMs, clamped to [2, 100] ms).
  CHECK(msiIrqEffectiveSleepUs(true, false, true, 16u, 2000u) == 16000u);
  CHECK(msiIrqEffectiveSleepUs(true, false, true, 100u, 2000u) == 100000u);
  CHECK(msiIrqEffectiveSleepUs(true, false, true, 0u, 500u) == 2000u);
  CHECK(msiIrqEffectiveSleepUs(true, false, true, 500u, 2000u) == 100000u);

  // dp_msi idle watchdog helper: preserves polled maxIdleMs when inactive, raises to 100 ms when live (mode 0/1),
  // raises to clamped [100, 1000] ms (default 250 ms -> 4 Hz) when native GICv3 MBI (mode 2) is live,
  // and keeps bgScan cap (32 ms) when a background scan is in flight.
  CHECK(kMsiMbiWatchdogMinMs == 100u && kMsiMbiWatchdogDefaultMs == 250u && kMsiMbiWatchdogMaxMs == 1000u);
  CHECK(clampMsiMbiWatchdogMs(0u) == 100u);
  CHECK(clampMsiMbiWatchdogMs(16u) == 100u);
  CHECK(clampMsiMbiWatchdogMs(99u) == 100u);
  CHECK(clampMsiMbiWatchdogMs(100u) == 100u);
  CHECK(clampMsiMbiWatchdogMs(250u) == 250u);
  CHECK(clampMsiMbiWatchdogMs(500u) == 500u);
  CHECK(clampMsiMbiWatchdogMs(1000u) == 1000u);
  CHECK(clampMsiMbiWatchdogMs(1001u) == 1000u);
  CHECK(clampMsiMbiWatchdogMs(5000u) == 1000u);
  CHECK(clampMsiMbiWatchdogMs(~0u) == 1000u);

  // Relaxing the watchdog strictly requires irqActive AND gDp.msiEnabled (CE-only MSI must not relax it).
  CHECK(!dpMsiWatchdogActive(false, false));
  CHECK(!dpMsiWatchdogActive(true, false));
  CHECK(!dpMsiWatchdogActive(false, true));
  CHECK(dpMsiWatchdogActive(true, true));

  CHECK(msiIrqIdleWatchdogMs(false, false, 32u, 16u, 100u) == 16u);
  CHECK(msiIrqIdleWatchdogMs(false, true, 32u, 16u, 100u) == 16u);
  CHECK(msiIrqIdleWatchdogMs(true, false, 32u, 16u, 100u) == 100u);
  CHECK(msiIrqIdleWatchdogMs(true, true, 32u, 16u, 100u) == 32u);
  CHECK(msiIrqIdleWatchdogMs(true, true, 32u, 64u, 100u) == 64u);

  // Mode 2 (mbiActive=true): default 250 ms, clamped [100, 1000], gated by dpMsiActive, capped to 32 ms during bgScan.
  CHECK(msiIrqIdleWatchdogMs(false, false, 32u, 16u, 100u, true, 250u) == 16u);
  CHECK(msiIrqIdleWatchdogMs(dpMsiWatchdogActive(true, false), false, 32u, 16u, 100u, true, 250u) == 16u);
  CHECK(msiIrqIdleWatchdogMs(true, false, 32u, 16u, 100u, false, 250u) == 100u);
  CHECK(msiIrqIdleWatchdogMs(true, false, 32u, 16u, 100u, true) == 250u);
  CHECK(msiIrqIdleWatchdogMs(true, false, 32u, 16u, 100u, true, 50u) == 100u);
  CHECK(msiIrqIdleWatchdogMs(true, false, 32u, 16u, 100u, true, 500u) == 500u);
  CHECK(msiIrqIdleWatchdogMs(true, false, 32u, 16u, 100u, true, 1000u) == 1000u);
  CHECK(msiIrqIdleWatchdogMs(true, false, 32u, 16u, 100u, true, 2500u) == 1000u);
  CHECK(msiIrqIdleWatchdogMs(true, true, 32u, 16u, 100u, true, 250u) == 32u);
  CHECK(msiIrqIdleWatchdogMs(true, true, 32u, 16u, 100u, true, 1000u) == 32u);

  // Explicit maxWatchdogMs enables >100 ms idle sleep only when IRQ active, idle, and backoff allowed.
  CHECK(msiIrqEffectiveSleepUs(true, false, true, 250u, 2000u, kMsiMbiWatchdogMaxMs) == 250000u);
  CHECK(msiIrqEffectiveSleepUs(true, false, true, 500u, 2000u, kMsiMbiWatchdogMaxMs) == 500000u);
  CHECK(msiIrqEffectiveSleepUs(true, false, true, 1000u, 2000u, kMsiMbiWatchdogMaxMs) == 1000000u);
  CHECK(msiIrqEffectiveSleepUs(true, false, true, 2000u, 2000u, kMsiMbiWatchdogMaxMs) == 1000000u);
  CHECK(msiIrqEffectiveSleepUs(true, true, true, 250u, 500u, kMsiMbiWatchdogMaxMs) == 500u);
  // With full GICv3 MBI + DP SRNG MSIs active (mbiDpIrqActive=true), disable 2,000 Hz active polling.
  CHECK(msiIrqEffectiveSleepUs(true, true, true, 250u, 500u, kMsiMbiWatchdogMaxMs, true) == 250000u);
  CHECK(msiIrqEffectiveSleepUs(true, true, false, 250u, 500u, kMsiMbiWatchdogMaxMs, true) == 500u);
  CHECK(msiIrqEffectiveSleepUs(false, true, true, 250u, 500u, kMsiMbiWatchdogMaxMs, true) == 500u);
  CHECK(msiIrqEffectiveSleepUs(true, false, false, 250u, 2000u, kMsiMbiWatchdogMaxMs) == 2000u);
  CHECK(msiIrqEffectiveSleepUs(false, false, true, 250u, 2000u, kMsiMbiWatchdogMaxMs) == 2000u);
}

struct MockIo {
  std::map<uint32_t, uint32_t> regs;
  std::vector<std::pair<uint32_t, uint32_t>> writes;
  static uint32_t rd(void *ctx, uint32_t addr)
  {
    auto *m = static_cast<MockIo *>(ctx);
    auto it = m->regs.find(addr);
    return it == m->regs.end() ? 0u : it->second;
  }
  static void wr(void *ctx, uint32_t addr, uint32_t val)
  {
    auto *m = static_cast<MockIo *>(ctx);
    m->regs[addr] = val;
    m->writes.push_back({addr, val});
  }
  ChipIo io() { return ChipIo{this, rd, wr}; }
};

static uint32_t getLe32(const uint8_t *p)
{
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

static void testSrngMsiConstantsAndGating()
{
  // Verified WCN7850 SRNG R0 MSI1/MSI2 offsets and enable bit (SM8635 qca_cld3_kiwi_v2 MMIO trace).
  CHECK(kRingMsi1BaseLo == 0x48u);
  CHECK(kRingMsi1BaseHi == 0x4cu);
  CHECK(kRingMsi1Data == 0x50u);
  CHECK(kDstRingProducerInt2 == 0x54u);
  CHECK(kRingMsi1Enable == (1u << 8));
  CHECK(kRingMiscEnable == 0x40u);
  CHECK(kRingMiscLoopCountDisable == 0x02u);

  // Safe batch/timer thresholds encoded in PRODUCER_INT_SETUP (+0x24).
  CHECK(kDstIntReoRx == 0x00400000u);
  CHECK(kDstIntWbmTx == 0x00200000u);
  CHECK(kDstIntRelOrExc == 0x00010008u);
  CHECK(kDstIntReoStatus == 0x0001001cu);
  CHECK(kDstIntCeStatus == 0x00000004u);

  // Vector encoding preserves high base bits and replaces low 5 vector bits.
  CHECK(msiEncodeData(0x4d40u, 0x13u) == 0x4d53u);
  CHECK(msiEncodeData(0x4d5fu, 0x0eu) == 0x4d4eu);
  CHECK(msiEncodeData(0x4d40u, 0x3cu) == 0x4d5cu);
  CHECK(msiEncodeData(0u, 0x04u) == 0x04u);

  // All assigned CE/DP vectors sit cleanly inside [3..31] without colliding with MHI ER[0/1] (1/2) or WAKE (13).
  uint32_t used = 0;
  auto checkVec = [&](uint32_t v, bool allowShared = false) {
    CHECK(v >= 3u && v <= 31u && v != 13u);
    if (!allowShared) CHECK((used & (1u << v)) == 0u);
    used |= (1u << v);
  };
  checkVec(kMsiVecCeBase + 1u);
  checkVec(kMsiVecCeBase + 2u);
  checkVec(kMsiVecCeBase + 7u);
  checkVec(kMsiVecTxComp0);
  checkVec(kMsiVecTxComp4);
  checkVec(kMsiVecTxComp2);
  for (uint32_t i = 0; i < 8u; ++i) checkVec(kMsiVecReoBase + i);
  checkVec(kMsiVecReoStatus);
  checkVec(kMsiVecRel3);
  checkVec(kMsiVecReoExc, true);   // intentionally shared with rel3 (0x1c)
  checkVec(kMsiVecTxComp5);

  // Opt-in gating: requires dp_msi=1 AND irq=1 AND attached=1 AND msiBus != 0.
  CHECK(!dpMsiShouldEnable(false, true, true, 0x98000000ull));
  CHECK(!dpMsiShouldEnable(true, false, true, 0x98000000ull));
  CHECK(!dpMsiShouldEnable(true, true, false, 0x98000000ull));
  CHECK(!dpMsiShouldEnable(true, true, true, 0ull));
  CHECK(dpMsiShouldEnable(true, true, true, 0x98000000ull));
}

static void testCeSrngMsiProgramming()
{
  constexpr size_t kArenaBytes = 4u << 20;
  std::vector<uint8_t> memOff(kArenaBytes), memOffRepeat(kArenaBytes), memOn(kArenaBytes);
  Arena arenaOff, arenaOffRepeat, arenaOn;
  arenaInit(arenaOff, memOff.data(), 0x99000000ull, kArenaBytes);
  arenaInit(arenaOffRepeat, memOffRepeat.data(), 0x99000000ull, kArenaBytes);
  arenaInit(arenaOn, memOn.data(), 0x99000000ull, kArenaBytes);

  auto ceOff = std::make_unique<Ce>();
  auto ceOffRepeat = std::make_unique<Ce>();
  auto ceOn = std::make_unique<Ce>();
  CHECK(cePlan(*ceOff, arenaOff, kCePipeMaskWithHtt));
  CHECK(cePlan(*ceOffRepeat, arenaOffRepeat, kCePipeMaskWithHtt));
  CHECK(cePlan(*ceOn, arenaOn, kCePipeMaskWithHtt));

  // Default (dp_msi=0): zero MSI writes, kDstRingProducerInt == 0, bit-identical to explicit ceConfigureMsi(false).
  MockIo ioOff, ioOffRepeat;
  ceProgram(*ceOff, ioOff.io());
  ceConfigureMsi(*ceOffRepeat, false, 0x98001000ull, 0x4d40u);
  ceProgram(*ceOffRepeat, ioOffRepeat.io());
  CHECK(ceOff->msiRings == 0u && !ceOff->msiEnabled);
  CHECK(ceOffRepeat->msiRings == 0u && !ceOffRepeat->msiEnabled);
  CHECK(ioOff.writes == ioOffRepeat.writes);
  for (unsigned i = 0; i < kCeHostPipeCount; ++i) {
    const CePipe &p = ceOff->pipes[i];
    if (!p.hasDst) continue;
    CHECK(ioOff.regs[p.status.r0 + kDstRingProducerInt] == 0u);
    CHECK(ioOff.regs.count(p.status.r0 + kRingMsi1BaseLo) == 0u);
    CHECK(ioOff.regs.count(p.status.r0 + kRingMsi1BaseHi) == 0u);
    CHECK(ioOff.regs.count(p.status.r0 + kRingMsi1Data) == 0u);
    CHECK(ioOff.regs.count(p.status.r0 + kDstRingProducerInt2) == 0u);
  }

  // Opt-in (dp_msi=1): only CE1/2/7_DST_ST receive MSI1 registers; SRC and DST producer rings remain polled.
  constexpr uint64_t kMsiBus = 0x198001000ull;   // test 36-bit upper address masking too
  constexpr uint32_t kDataBase = 0x4d40u;
  MockIo ioOn;
  ceConfigureMsi(*ceOn, true, kMsiBus, kDataBase);
  ceProgram(*ceOn, ioOn.io());
  CHECK(ceOn->msiEnabled && ceOn->msiRings == 3u);
  CHECK(ioOn.writes.size() == ioOff.writes.size() + 3u * 4u);
  for (unsigned i = 0; i < kCeHostPipeCount; ++i) {
    const CePipe &p = ceOn->pipes[i];
    if (p.hasSrc) {
      CHECK(ioOn.regs.count(p.src.r0 + kRingMsi1BaseHi) == 0u);
      CHECK(ioOn.regs[p.src.r0 + kRingMisc] == (kRingMiscEnable | kRingMiscLoopCountDisable));
    }
    if (!p.hasDst) continue;
    CHECK(ioOn.regs.count(p.dst.r0 + kRingMsi1BaseHi) == 0u);
    CHECK(ioOn.regs[p.dst.r0 + kRingMisc] == (kRingMiscEnable | kRingMiscLoopCountDisable));
    CHECK(ioOn.regs[p.status.r0 + kRingMisc] == kRingMiscEnable);
    CHECK(ioOn.regs[p.status.r0 + kRingMsi1BaseLo] == uint32_t(kMsiBus & 0xffffffffu));
    CHECK(ioOn.regs[p.status.r0 + kRingMsi1BaseHi] == (uint32_t(kMsiBus >> 32) | kRingMsi1Enable));
    CHECK(ioOn.regs[p.status.r0 + kRingMsi1Data] == msiEncodeData(kDataBase, kMsiVecCeBase + p.pipe));
    CHECK(ioOn.regs[p.status.r0 + kDstRingProducerInt] == kDstIntCeStatus);
    CHECK(ioOn.regs[p.status.r0 + kDstRingProducerInt2] == 0u);
  }

  // Storm-fallback disarm clears threshold + MSI1 registers on all CE DST-status rings.
  ceDisableMsi(*ceOn, ioOn.io());
  CHECK(!ceOn->msiEnabled && ceOn->msiRings == 0u);
  for (unsigned i = 0; i < kCeHostPipeCount; ++i) {
    const CePipe &p = ceOn->pipes[i];
    if (!p.hasDst) continue;
    CHECK(ioOn.regs[p.status.r0 + kDstRingProducerInt] == 0u);
    CHECK(ioOn.regs[p.status.r0 + kRingMsi1BaseHi] == 0u);
    CHECK(ioOn.regs[p.status.r0 + kRingMsi1BaseLo] == 0u);
    CHECK(ioOn.regs[p.status.r0 + kRingMsi1Data] == 0u);
  }
}

static void checkDpDstMsi(const MockIo &io, const CeRing &r, uint64_t bus, uint32_t dataBase, uint32_t vec,
                          uint32_t expectedInt)
{
  CHECK(io.regs.at(r.r0 + kRingMisc) == kRingMiscEnable);
  CHECK(io.regs.at(r.r0 + kRingMsi1BaseLo) == uint32_t(bus & 0xffffffffu));
  CHECK(io.regs.at(r.r0 + kRingMsi1BaseHi) == (uint32_t((bus >> 32) & 0xffu) | kRingMsi1Enable));
  CHECK(io.regs.at(r.r0 + kRingMsi1Data) == msiEncodeData(dataBase, vec));
  CHECK(io.regs.at(r.r0 + kDstRingProducerInt) == expectedInt);
  CHECK(io.regs.at(r.r0 + kDstRingProducerInt2) == 0u);
}

static void testDpSrngMsiProgramming(bool full23)
{
  constexpr size_t kArenaBytes = 16u << 20;
  std::vector<uint8_t> memOff(kArenaBytes), memOn(kArenaBytes);
  Arena arenaOff, arenaOn;
  arenaInit(arenaOff, memOff.data(), 0x9a000000ull, kArenaBytes);
  arenaInit(arenaOn, memOn.data(), 0x9a000000ull, kArenaBytes);

  auto dpOff = std::make_unique<Dp>();
  auto dpOn = std::make_unique<Dp>();
  CHECK(dpPlan(*dpOff, arenaOff, nullptr, RxLayout::Port, full23));
  CHECK(dpPlan(*dpOn, arenaOn, nullptr, RxLayout::Port, full23));

  MockIo ioOff, ioOn;
  dpProgram(*dpOff, ioOff.io());
  const uint32_t expectedRings = full23 ? 15u : 10u;   // WBM(3[+1]) + rel3 + exc + status + REO(4[+4])
  CHECK(dpOff->msiRings == 0u && !dpOff->msiEnabled);
  CHECK(ioOff.regs.count(dpOff->reo.r0 + kRingMsi1BaseHi) == 0u);
  CHECK(ioOff.regs[dpOff->reo.r0 + kDstRingProducerInt] == 0u);
  CHECK(ioOff.regs[dpOff->txComp.r0 + kDstRingProducerInt] == 0u);
  CHECK(ioOff.regs[dpOff->rel3.r0 + kDstRingProducerInt] == 0u);

  constexpr uint64_t kMsiBus = 0x98002000ull;
  constexpr uint32_t kDataBase = 0x4d40u;
  dpConfigureMsi(*dpOn, true, kMsiBus, kDataBase);
  dpProgram(*dpOn, ioOn.io());
  CHECK(dpOn->msiEnabled && dpOn->msiRings == expectedRings);
  CHECK(ioOn.writes.size() == ioOff.writes.size() + expectedRings * 4u);

  // TX completion rings, RX release, exception, status, and REO2SW1..4(+5..8).
  checkDpDstMsi(ioOn, dpOn->txComp, kMsiBus, kDataBase, kMsiVecTxComp0, kDstIntWbmTx);
  checkDpDstMsi(ioOn, dpOn->txCompExtra[0], kMsiBus, kDataBase, kMsiVecTxComp2, kDstIntWbmTx);
  checkDpDstMsi(ioOn, dpOn->txCompExtra[1], kMsiBus, kDataBase, kMsiVecTxComp4, kDstIntWbmTx);
  checkDpDstMsi(ioOn, dpOn->rel3, kMsiBus, kDataBase, kMsiVecRel3, kDstIntRelOrExc);
  checkDpDstMsi(ioOn, dpOn->reoExc, kMsiBus, kDataBase, kMsiVecReoExc, kDstIntRelOrExc);
  checkDpDstMsi(ioOn, dpOn->reoStatus, kMsiBus, kDataBase, kMsiVecReoStatus, kDstIntReoStatus);
  checkDpDstMsi(ioOn, dpOn->reo, kMsiBus, kDataBase, kMsiVecReoBase, kDstIntReoRx);
  for (uint32_t i = 0; i < kDpReoDstRings - 1; ++i)
    checkDpDstMsi(ioOn, dpOn->reoExtra[i], kMsiBus, kDataBase, kMsiVecReoBase + 1u + i, kDstIntReoRx);
  if (full23) {
    checkDpDstMsi(ioOn, dpOn->wbm2sw5, kMsiBus, kDataBase, kMsiVecTxComp5, kDstIntWbmTx);
    for (uint32_t i = 0; i < kDpFullReoExtraRings; ++i)
      checkDpDstMsi(ioOn, dpOn->reoFullExtra[i], kMsiBus, kDataBase, kMsiVecReoBase + kDpReoDstRings + i, kDstIntReoRx);
  }
  // Host-producer rings (TCL, idle, sw2wbm, reoCmd) never receive MSI1 registers.
  CHECK(ioOn.regs.count(dpOn->tcl.r0 + kRingMsi1BaseHi) == 0u);
  CHECK(ioOn.regs.count(dpOn->idle.r0 + kRingMsi1BaseHi) == 0u);
  CHECK(ioOn.regs.count(dpOn->sw2wbm.r0 + kRingMsi1BaseHi) == 0u);
  CHECK(ioOn.regs.count(dpOn->reoCmd.r0 + kRingMsi1BaseHi) == 0u);

  // Storm-fallback disarm clears all DP DST MSI registers and drops back to polled state.
  dpDisableMsi(*dpOn, ioOn.io());
  CHECK(!dpOn->msiEnabled && dpOn->msiRings == 0u);
  CHECK(ioOn.regs[dpOn->reo.r0 + kDstRingProducerInt] == 0u);
  CHECK(ioOn.regs[dpOn->reo.r0 + kRingMsi1BaseHi] == 0u);
  CHECK(ioOn.regs[dpOn->rel3.r0 + kRingMsi1BaseHi] == 0u);
  CHECK(ioOn.regs[dpOn->txComp.r0 + kRingMsi1BaseHi] == 0u);
}

static void testHttBuildSrngSetupMsiBytes()
{
  auto makeRing = [](uint32_t htt, uint32_t kind, uint32_t radio, uint32_t entries, uint32_t words) {
    HttRing r;
    r.bus = 0x9b000000ull;
    r.headBus = 0x9c000000ull;
    r.tailBus = 0x9c000004ull;
    r.entries = entries;
    r.entryWords = words;
    r.htt = htt;
    r.kind = kind;
    r.radio = radio;
    r.w11 = kHttSrngW11RxdmaErr;
    r.w12 = kHttSrngW12RxdmaErr;
    r.planned = true;
    return r;
  };
  constexpr uint64_t kBus = 0x98004000ull;
  constexpr uint32_t kDataBase = 0x4d40u;
  uint8_t msg[kHttSrngSetupWords56 * 4] = {};

  // Non-MSI (default 52-byte message): W8..W10 stay zero.
  const HttRing err = makeRing(kHttRingRxdmaNonMonitorDest, kHttHwToSw, 1, 1024, 8);
  CHECK(httBuildSrngSetup(msg, sizeof msg, err, true, false, kBus, kDataBase) == kHttSrngSetupWords * 4u);
  CHECK(getLe32(msg + 32) == 0u && getLe32(msg + 36) == 0u && getLe32(msg + 40) == 0u);

  // 56-byte stock MSI mode: ERR_DST, TX_MON_DST, and MON_STATUS encode W8..W10; REFILL and MAC_BUF stay zero.
  CHECK(httBuildSrngSetup(msg, sizeof msg, err, true, true, kBus, kDataBase) == kHttSrngSetupWords56 * 4u);
  CHECK(getLe32(msg + 32) == uint32_t(kBus & 0xffffffffu));
  CHECK(getLe32(msg + 36) == uint32_t(kBus >> 32));
  CHECK(getLe32(msg + 40) == (kDataBase | kHttMsiVecErrDst));

  const HttRing txMon = makeRing(kHttRingTxMonDst, kHttHwToSw, 1, 2048, 4);
  CHECK(httBuildSrngSetup(msg, sizeof msg, txMon, true, true, kBus, kDataBase) == kHttSrngSetupWords56 * 4u);
  CHECK(getLe32(msg + 32) == uint32_t(kBus & 0xffffffffu) && getLe32(msg + 40) == (kDataBase | kHttMsiVecErrDst));

  const HttRing mon = makeRing(kHttRingRxdmaMonitorStatus, kHttSwToHw, 1, 1024, 2);
  CHECK(httBuildSrngSetup(msg, sizeof msg, mon, true, true, kBus, kDataBase) == kHttSrngSetupWords56 * 4u);
  CHECK(getLe32(msg + 32) == uint32_t(kBus & 0xffffffffu) && getLe32(msg + 40) == (kDataBase | kHttMsiVecMonStatus));

  const HttRing refill = makeRing(kHttRingHost1ToFwRxbuf, kHttSwToSw, 0, 16384, 2);
  CHECK(httBuildSrngSetup(msg, sizeof msg, refill, true, true, kBus, kDataBase) == kHttSrngSetupWords56 * 4u);
  CHECK(getLe32(msg + 32) == 0u && getLe32(msg + 36) == 0u && getLe32(msg + 40) == 0u);

  const HttRing macBuf = makeRing(kHttRingRxdmaHostBuf, kHttSwToHw, 1, 4096, 2);
  CHECK(httBuildSrngSetup(msg, sizeof msg, macBuf, true, true, kBus, kDataBase) == kHttSrngSetupWords56 * 4u);
  CHECK(getLe32(msg + 32) == 0u && getLe32(msg + 36) == 0u && getLe32(msg + 40) == 0u);

  // Zero msiBus suppresses W8..W10 even when stock56Msi=true.
  CHECK(httBuildSrngSetup(msg, sizeof msg, err, true, true, 0ull, kDataBase) == kHttSrngSetupWords56 * 4u);
  CHECK(getLe32(msg + 32) == 0u && getLe32(msg + 36) == 0u && getLe32(msg + 40) == 0u);

  // Mode 2 (MBI): dataBase = 800 (0x320) encodes exact GICD_SETSPI_NSR INTID 800 + vec.
  const uint64_t kMbiBus = uint64_t(kIovaMsiDoorbellBase) + kGicdSetSpiNsrOffset;
  CHECK(httBuildSrngSetup(msg, sizeof msg, err, true, true, kMbiBus, kMsiMbiIntidBase) == kHttSrngSetupWords56 * 4u);
  CHECK(getLe32(msg + 32) == uint32_t(kMbiBus & 0xffffffffu));
  CHECK(getLe32(msg + 36) == 0u);
  CHECK(getLe32(msg + 40) == (kMsiMbiIntidBase + kHttMsiVecErrDst));
  CHECK(httBuildSrngSetup(msg, sizeof msg, mon, true, true, kMbiBus, kMsiMbiIntidBase) == kHttSrngSetupWords56 * 4u);
  CHECK(getLe32(msg + 40) == (kMsiMbiIntidBase + kHttMsiVecMonStatus));
}

static void testMsiModesAndMbis()
{
  // SM8635 DT constants: int_global_int = SPI 140 (INTID 172), pcie0_msi = 0x17110040 SPI 768..799 (INTID 800..831).
  CHECK(kDwMsiSpi140 == 140u && kDwMsiIntid140 == 172u);
  CHECK(kGicdBase == 0x17100000ull && kGicdTyperOffset == 0x04u && kGicdTyperMbis == (1u << 16));
  CHECK(kGicdSetSpiNsrPage == 0x17110000ull && kGicdSetSpiNsrOffset == 0x40u && kGicdSetSpiNsr == 0x17110040ull);
  CHECK(kMsiMbiSpiBase == 768u && kMsiMbiIntidBase == 800u && kMsiMbiVecCount == 32u);
  CHECK(kIovaMsiDoorbellBase == 0xb0000000u);

  // GICD_TYPER.MBIS bit 16 check.
  CHECK(!gicdTyperHasMbis(0u));
  CHECK(!gicdTyperHasMbis(0x0000ffffu));
  CHECK(!gicdTyperHasMbis(0xfffeffffu));
  CHECK(gicdTyperHasMbis(1u << 16));
  CHECK(gicdTyperHasMbis(0x0379001fu));

  // Mode 0: legacy SPI 141 / INTID 173, level-high, RAM sink page bus.
  const WifiMsiModeConfig m0 = resolveMsiModeConfig(0u, 0x4d40u, false, true, false, kIovaMsiDoorbellBase);
  CHECK(m0.mode == 0u && m0.spi == 141u && m0.intid == 173u && m0.dataBase == 0x4d40u);
  CHECK(m0.targetBus == 0u && !m0.edge && !m0.useMbi && !m0.failClosed);

  // Mode 1: SM8635 int_global_int SPI 140 / INTID 172, level-high, RAM sink page bus.
  const WifiMsiModeConfig m1 = resolveMsiModeConfig(1u, 0x4d40u, false, true, false, kIovaMsiDoorbellBase);
  CHECK(m1.mode == 1u && m1.spi == 140u && m1.intid == 172u && m1.dataBase == 0x4d40u);
  CHECK(m1.targetBus == 0u && !m1.edge && !m1.useMbi && !m1.failClosed);

  // Mode 2 with MBIS=0: must fail closed!
  const WifiMsiModeConfig m2NoMbis = resolveMsiModeConfig(2u, 0x4d40u, false, true, true, kIovaMsiDoorbellBase);
  CHECK(m2NoMbis.failClosed && !m2NoMbis.useMbi && m2NoMbis.reason != nullptr);
  CHECK(m2NoMbis.mode == 0u && m2NoMbis.targetBus == 0u);

  // Mode 2 with iova=1 and unmapped SMMU Device-nGnRnE page: must fail closed!
  const WifiMsiModeConfig m2NoSmmu = resolveMsiModeConfig(2u, 0x4d40u, true, true, false, kIovaMsiDoorbellBase);
  CHECK(m2NoSmmu.failClosed && !m2NoSmmu.useMbi && m2NoSmmu.reason != nullptr);

  // Mode 2 with MBIS=1 and iova=1 + mapped page: uses IOVA doorbell 0xb0000040, edge-rising INTID 800..831.
  const WifiMsiModeConfig m2Iova = resolveMsiModeConfig(2u, 0x4d40u, true, true, true, kIovaMsiDoorbellBase);
  CHECK(!m2Iova.failClosed && m2Iova.useMbi && m2Iova.edge && m2Iova.mode == 2u);
  CHECK(m2Iova.spi == 768u && m2Iova.intid == 800u && m2Iova.dataBase == 800u);
  CHECK(m2Iova.targetBus == 0xb0000040ull);

  // Mode 2 with MBIS=1 and iova=0 (bypass): uses physical GICD_SETSPI_NSR 0x17110040 directly.
  const WifiMsiModeConfig m2Bypass = resolveMsiModeConfig(2u, 0x4d40u, true, false, false, kIovaMsiDoorbellBase);
  CHECK(!m2Bypass.failClosed && m2Bypass.useMbi && m2Bypass.edge && m2Bypass.targetBus == 0x17110040ull);
  CHECK(m2Bypass.dataBase == 800u);

  // GICD_SETSPI_NSR INTID encoding matches msiEncodeData(800, vec) for all 32 vectors.
  for (uint32_t vec = 0; vec < 32u; ++vec) {
    CHECK(mbiIntidForVector(vec) == 800u + vec);
    CHECK(msiEncodeData(kMsiMbiIntidBase, vec) == 800u + vec);
  }
  CHECK(mbiIntidForVector(32u) == 800u);

  // Active vector mask contains MHI, CE1/2/7, TX_COMP, REO, REO_STATUS, REL3/REO_EXC; full23 adds TX_COMP5 + REO5..8.
  const uint32_t baseMask = mbiActiveVecMask(false);
  const uint32_t fullMask = mbiActiveVecMask(true);
  CHECK((baseMask & (1u << 1u)) != 0u && (baseMask & (1u << 2u)) != 0u);
  CHECK((baseMask & (1u << (kMsiVecCeBase + 1u))) != 0u);
  CHECK((baseMask & (1u << (kMsiVecCeBase + 2u))) != 0u);
  CHECK((baseMask & (1u << (kMsiVecCeBase + 7u))) != 0u);
  CHECK((baseMask & (1u << kMsiVecTxComp0)) != 0u && (baseMask & (1u << kMsiVecTxComp2)) != 0u);
  CHECK((baseMask & (1u << kMsiVecTxComp4)) != 0u && (baseMask & (1u << kMsiVecTxComp5)) == 0u);
  CHECK((baseMask & (1u << kMsiVecReoStatus)) != 0u && (baseMask & (1u << kMsiVecRel3)) != 0u);
  CHECK((fullMask & baseMask) == baseMask);
  CHECK((fullMask & (1u << kMsiVecTxComp5)) != 0u);
  for (uint32_t i = 0; i < 4u; ++i) {
    CHECK((baseMask & (1u << (kMsiVecReoBase + i))) != 0u);
    CHECK((baseMask & (1u << (kMsiVecReoBase + 4u + i))) == 0u);
    CHECK((fullMask & (1u << (kMsiVecReoBase + 4u + i))) != 0u);
  }

  // Pure MBI ISR accounting and storm-fallback guard.
  WifiMsiIrq st;
  uint32_t run = 0;
  CHECK(!mbiIrqRecord(st, 1u, run, 3u));
  CHECK(!mbiIrqRecord(st, 0x13u, run, 3u));
  CHECK(!mbiIrqRecord(st, 0x1cu, run, 3u));
  CHECK(st.irqs == 3u && st.vectors == ((1u << 1u) | (1u << 0x13u) | (1u << 0x1cu)) && !st.stormFallback);
  CHECK(mbiIrqRecord(st, 2u, run, 3u));
  CHECK(st.stormFallback && st.irqs == 4u && (st.vectors & (1u << 2u)) != 0u);
}

static void testSmmuMbiDevicePageMapping()
{
  CHECK(iova::kTablePages == 2u && iova::kTablePagesWithMsi == 3u);
  CHECK(iova::kTableBytes == 8192u && iova::kTableBytesWithMsi == 12288u);
  // MAIR0 byte 1 must be 0x00 (Device-nGnRnE) while byte 0 remains 0xff (Normal WB-RWA).
  CHECK(((iova::kMair0Wb >> 8) & 0xffu) == 0x00u && (iova::kMair0Wb & 0xffu) == 0xffu);

  std::vector<uint64_t> table(iova::kTablePagesWithMsi * 512u, 0ull);
  const uint64_t tablePa = 0x8c0100000ull;
  const uint64_t l3Pa = tablePa + 2ull * kWifiIommuGranule;
  const uint64_t arenaPa = 0x8c2000000ull;
  iova::Window w;
  CHECK(iova::buildWindow(w, table.data(), table.data() + 512, tablePa, arenaPa, 128u << 20, kIovaWindowBase));
  CHECK(iova::mapDevicePage4k(w, table.data() + 1024, l3Pa, kIovaMsiDoorbellBase, kGicdSetSpiNsrPage));

  // Verify L2 table descriptor at 0xb0000000 and L3 Device-nGnRnE page descriptor at offset 0.
  const uint32_t l2Idx = (kIovaMsiDoorbellBase >> 21) & 511u;
  const uint32_t l3Idx = (kIovaMsiDoorbellBase >> 12) & 511u;
  CHECK(l2Idx == 384u && l3Idx == 0u);
  CHECK(table[512 + l2Idx] == iova::tableDesc(l3Pa));
  const uint64_t leaf = table[1024 + l3Idx];
  CHECK(leaf == iova::devicePageDesc(kGicdSetSpiNsrPage));
  CHECK((leaf & 3ull) == iova::kDescPage);
  CHECK((leaf & iova::kOutMask) == kGicdSetSpiNsrPage);
  CHECK(((leaf >> 2) & 7ull) == 1ull);       // MAIR0 AttrIndx = 1 (Device-nGnRnE)
  CHECK((leaf & iova::kShOsh) == iova::kShOsh);
  CHECK((leaf & iova::kAf) != 0ull && (leaf & iova::kXn) != 0ull && (leaf & iova::kPxn) != 0ull);

  // Translation: MSI doorbell page maps to 0x17110000 (+0x40 -> 0x17110040), adjacent 4K page stays unmapped, DMA blocks intact.
  CHECK(iova::translate(w, kIovaMsiDoorbellBase) == kGicdSetSpiNsrPage);
  CHECK(iova::translate(w, kIovaMsiDoorbellBase + kGicdSetSpiNsrOffset) == kGicdSetSpiNsr);
  CHECK(iova::translate(w, kIovaMsiDoorbellBase + 0x1000u) == 0u);
  CHECK(iova::translate(w, kIovaWindowBase + 0x1234u) == arenaPa + 0x1234u);
  CHECK(iova::translate(w, kIovaWindowBase + (128u << 20) - 0x1000u) == arenaPa + (128u << 20) - 0x1000u);

  // Rejections: DMA window collision, wrong 1 GiB slot, unaligned IOVA/PA/L3PA, null L3.
  iova::Window w2;
  std::vector<uint64_t> table2(iova::kTablePagesWithMsi * 512u, 0ull);
  CHECK(iova::buildWindow(w2, table2.data(), table2.data() + 512, tablePa, arenaPa, 128u << 20, kIovaWindowBase));
  CHECK(!iova::mapDevicePage4k(w2, nullptr, l3Pa, kIovaMsiDoorbellBase, kGicdSetSpiNsrPage));
  CHECK(!iova::mapDevicePage4k(w2, table2.data() + 1024, l3Pa + 1, kIovaMsiDoorbellBase, kGicdSetSpiNsrPage));
  CHECK(!iova::mapDevicePage4k(w2, table2.data() + 1024, l3Pa, kIovaMsiDoorbellBase + 0x40, kGicdSetSpiNsrPage));
  CHECK(!iova::mapDevicePage4k(w2, table2.data() + 1024, l3Pa, kIovaMsiDoorbellBase, kGicdSetSpiNsr));
  CHECK(!iova::mapDevicePage4k(w2, table2.data() + 1024, l3Pa, kIovaWindowBase, kGicdSetSpiNsrPage));   // collides with DMA block 0
  CHECK(!iova::mapDevicePage4k(w2, table2.data() + 1024, l3Pa, 0x20000000u, kGicdSetSpiNsrPage));       // wrong L1 slot
  CHECK(!iova::mapDevicePage4k(w2, table2.data() + 1024, l3Pa, kIovaMsiDoorbellBase, 0ull));

  // iova::apply() bounds check uses 12 KiB (kTableBytesWithMsi) when MBI L3 page is requested.
  std::map<uint32_t, uint32_t> smmuRegs;
  smmuRegs[iova::kIdr0] = iova::kIdr0S1ts | 4u;
  smmuRegs[iova::kIdr1] = 4u;                                  // 2 global pages, 4 context banks
  smmuRegs[iova::kIdr2] = iova::kIdr2Ptfs4k | (1u << 4);       // OAS = 1 -> 36-bit output size (64 GiB)
  auto smmuRd = [&](uint32_t off) {
    auto it = smmuRegs.find(off);
    return it == smmuRegs.end() ? 0u : it->second;
  };
  auto smmuWr = [&](uint32_t off, uint32_t val) {
    if (off == iova::kCbTlbStatus || off == iova::kTlbGStatus) return;
    smmuRegs[off] = val;
  };
  auto never = [] { return false; };
  const iova::Plan p36 = iova::plan(0x1401u, 0x100000ull, smmuRd);
  CHECK(!p36.error && p36.pasize == 1u);
  const uint64_t paLimit36 = 1ull << 36;
  const uint64_t pa8kOnly = paLimit36 - iova::kTableBytes;
  const uint64_t pa12kFit = paLimit36 - iova::kTableBytesWithMsi;
  CHECK(iova::apply(p36, 0x1401u, pa8kOnly, smmuRd, smmuWr, never, iova::kTableBytes) == nullptr);
  CHECK(iova::apply(p36, 0x1401u, pa8kOnly, smmuRd, smmuWr, never, iova::kTableBytesWithMsi) != nullptr);
  CHECK(iova::apply(p36, 0x1401u, pa12kFit, smmuRd, smmuWr, never, iova::kTableBytesWithMsi) == nullptr);
  CHECK(iova::apply(p36, 0x1401u, pa12kFit, smmuRd, smmuWr, never, kWifiIommuGranule) != nullptr);
  CHECK(iova::apply(p36, 0x1401u, ~0xfffull, smmuRd, smmuWr, never, iova::kTableBytesWithMsi) != nullptr);
}

static void testIrqDiagFormatting()
{
  WifiMsiDiagSnapshot s;
  s.msiMode = 1u;
  s.requestedMode = 1u;
  s.spi = 140u;
  s.intid = 172u;
  s.attached = 1u;
  s.irqs = 42u;
  s.vectors = 0x18080006u;
  s.dbiValid = true;
  s.dbiAddrLo = 0x98004000u;
  s.dbiAddrHi = 0u;
  s.dbiEnable0 = 0xffffffffu;
  s.dbiMask0 = 0u;
  s.dbiStatus0 = 0x00000002u;
  s.sinkValid = true;
  s.sinkWords[0] = 0xa5a5a5a5u;
  s.sinkWords[1] = 0xa5a5a5a5u;
  s.sinkWords[2] = 0xa5a5a5a5u;
  s.sinkWords[3] = 0xa5a5a5a5u;
  s.msiSinkBus = 0x98004000ull;
  s.epValid = true;
  s.epCommand = 0x00100406u;   // BM=1, INTx_DIS=1
  s.msiCap = 0x50u;
  s.msiCtl = 0x00b1u;
  s.msiAddrHi = 0u;
  s.msiAddrLo = 0x98004000u;
  s.msiData = 0x4d40u;
  s.gicdValid = true;
  s.gicdTyper = 0x0379001fu;   // MBIS=1
  s.mbiAttachedMask = 0u;

  char buf[512];
  const size_t n = formatMsiIrqDiag(buf, sizeof buf, s);
  CHECK(n > 0 && n < sizeof buf && n == std::strlen(buf));
  CHECK(std::strstr(buf, "msi_mode=1(req=1) attached=1 spi=140 intid=172 irqs=42 vectors=0x18080006") != nullptr);
  CHECK(std::strstr(buf, "dbi_820_830=0x98004000/0x00000000/0xffffffff/0x00000000/0x00000002") != nullptr);
  CHECK(std::strstr(buf, "sink16=[a5a5a5a5 a5a5a5a5 a5a5a5a5 a5a5a5a5]") != nullptr);
  CHECK(std::strstr(buf, "msi_bus=0x98004000") != nullptr);
  CHECK(std::strstr(buf, "ep_cmd=0x00100406(bm=1,intx_dis=1) msi_cap=0x50 ctl=0x00b1 addr=0x00000000:98004000 data=0x4d40") != nullptr);
  CHECK(std::strstr(buf, "gicd_typer=0x0379001f(mbis=1) mbi_mask=0x00000000") != nullptr);

  // Unavailable/cached fallback formatting + truncation safety.
  WifiMsiDiagSnapshot empty;
  const size_t n2 = formatMsiIrqDiag(buf, sizeof buf, empty);
  CHECK(n2 > 0 && std::strstr(buf, "dbi_820_830=unavailable") != nullptr);
  CHECK(std::strstr(buf, "sink16=[unavailable]") != nullptr);
  CHECK(std::strstr(buf, "(cached)") != nullptr);
  CHECK(std::strstr(buf, "gicd_typer=unavailable") != nullptr);
  char tiny[16];
  CHECK(formatMsiIrqDiag(tiny, sizeof tiny, s) == sizeof tiny - 1);
  CHECK(tiny[sizeof tiny - 1] == '\0');
  CHECK(formatMsiIrqDiag(nullptr, 16, s) == 0);
  CHECK(formatMsiIrqDiag(tiny, 0, s) == 0);
}

int main()
{
  testConstants();
  testStatusDecodeAndW1c();
  testEmptyStormFallback();
  testWakeFlagGating();
  testWatchdogSleepUs();
  testSrngMsiConstantsAndGating();
  testCeSrngMsiProgramming();
  testDpSrngMsiProgramming(false);
  testDpSrngMsiProgramming(true);
  testHttBuildSrngSetupMsiBytes();
  testMsiModesAndMbis();
  testSmmuMbiDevicePageMapping();
  testIrqDiagFormatting();
  if (failures) {
    std::printf("%d failure(s)\n", failures);
    return 1;
  }
  std::printf("msi_irq_host: ok\n");
  return 0;
}
