// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for Track D3 (full-speed Wi-Fi datapath, ASPM L1/L1.2, coherent gating,
// checksum/TSO flags, RX batching contract, sheng=1023, AWDL ROC backoff, Wave C6 invariants).
#include <assert.h>
#include <initializer_list>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "AwdlContract.h"
#include "PianoWifiNet.h"
#include "WifiApple80211.h"
#include "WifiAssoc.h"
#include "WifiBringup.h"
#include "WifiDp.h"
#include "WifiFastRejoin.h"
#include "WifiNet.h"
#include "WifiPbl.h"
#include "WifiScanPolicy.h"
#include "WifiSmmuWindow.h"

using namespace pianowifi;

namespace {

struct FakeMmio {
  uint32_t writes = 0;
  uint32_t lastAddr = 0;
  uint32_t lastVal = 0;
  uint32_t writeOrder[64] = {};
  uint32_t writeAddr[64] = {};
  uint32_t writeWin[64] = {};
  uint32_t writeCount = 0;
  uint32_t regs[kWinCount][0x1000 / 4] = {};
  uint32_t gccGdsc = 0, gccGdscCfg = 0, gccVote8 = 0;

  static uint32_t ioRead(void *ctx, uint32_t) { (void)ctx; return 0; }
  static void ioWrite(void *ctx, uint32_t addr, uint32_t val)
  {
    auto *m = static_cast<FakeMmio *>(ctx);
    ++m->writes;
    m->lastAddr = addr;
    m->lastVal = val;
  }

  static uint32_t hwRead(void *ctx, unsigned win, uint32_t off)
  {
    auto *m = static_cast<FakeMmio *>(ctx);
    if (win == kWinGcc) {
      if (off == kGccPcie0Gdsc) return m->gccGdsc;
      if (off == kGccPcie0Gdsc + kGdscCfgOff) return m->gccGdscCfg;
      if (off == kGccVote8) return m->gccVote8;
      return 0;
    }
    if (win >= kWinCount || off >= 0x1000) return 0xffffffffu;
    return m->regs[win][off / 4];
  }
  static void hwWrite(void *ctx, unsigned win, uint32_t off, uint32_t val, const char *)
  {
    auto *m = static_cast<FakeMmio *>(ctx);
    if (win == kWinGcc) {
      if (off == kGccPcie0Gdsc) m->gccGdsc = val;
      else if (off == kGccPcie0Gdsc + kGdscCfgOff) m->gccGdscCfg = val;
      else if (off == kGccVote8) m->gccVote8 = val;
    } else if (win < kWinCount && off < 0x1000) {
      m->regs[win][off / 4] = val;
    }
    if (m->writeCount < 64) {
      m->writeWin[m->writeCount] = win;
      m->writeAddr[m->writeCount] = off;
      m->writeOrder[m->writeCount] = val;
      ++m->writeCount;
    }
  }
  static void hwUdelay(void *, unsigned) {}
  static void hwMsleep(void *, unsigned) {}
  static uint64_t hwNowMs(void *) { return 0; }
};

struct SyncCounts {
  uint32_t devCleans = 0;
  uint32_t cpuCleans = 0;
  static void onDev(void *ctx, const void *, uint32_t) { ++static_cast<SyncCounts *>(ctx)->devCleans; }
  static void onCpu(void *ctx, const void *, uint32_t) { ++static_cast<SyncCounts *>(ctx)->cpuCleans; }
};

void testCsumHelpers()
{
  assert(dpTclCksumBits(0) == 0);
  assert(dpTclCksumBits(PIANO_WIFI_CSUM_IP4) == kDpTclCksumIp4);
  assert(dpTclCksumBits(PIANO_WIFI_CSUM_TCP4) == kDpTclCksumTcp4);
  assert(dpTclCksumBits(PIANO_WIFI_CSUM_UDP4) == kDpTclCksumUdp4);
  assert(dpTclCksumBits(PIANO_WIFI_CSUM_TCP6) == kDpTclCksumTcp6);
  assert(dpTclCksumBits(PIANO_WIFI_CSUM_UDP6) == kDpTclCksumUdp6);
  assert(dpTclCksumBits(PIANO_WIFI_CSUM_ALL) ==
         (kDpTclCksumIp4 | kDpTclCksumTcp4 | kDpTclCksumUdp4 | kDpTclCksumTcp6 | kDpTclCksumUdp6));

  // Valid IPv4/IPv6 TCP/UDP
  const uint32_t v4Tcp = kRxDescIpFixedHdrValid | kRxDescIpv4 | kRxDescTcp | kRxDescTcpUdpHdrValid;
  assert(dpRxCksumValid(v4Tcp, 0) == (PIANO_WIFI_CSUM_IP4 | PIANO_WIFI_CSUM_TCP4));
  const uint32_t v4Udp = kRxDescIpFixedHdrValid | kRxDescIpv4 | kRxDescUdp | kRxDescTcpUdpHdrValid;
  assert(dpRxCksumValid(v4Udp, 0) == (PIANO_WIFI_CSUM_IP4 | PIANO_WIFI_CSUM_UDP4));
  const uint32_t v6Tcp = kRxDescIpFixedHdrValid | kRxDescIpv6 | kRxDescTcp | kRxDescTcpUdpHdrValid;
  assert(dpRxCksumValid(v6Tcp, 0) == PIANO_WIFI_CSUM_TCP6);
  const uint32_t v6Udp = kRxDescIpFixedHdrValid | kRxDescIpv6 | kRxDescUdp | kRxDescTcpUdpHdrValid;
  assert(dpRxCksumValid(v6Udp, 0) == PIANO_WIFI_CSUM_UDP6);

  // Fail-closed cases
  assert(dpRxCksumValid(v4Tcp | kRxDescIpFrag, 0) == 0);
  assert(dpRxCksumValid(v4Tcp | kRxDescIpExtnHdrValid, 0) == 0);
  assert(dpRxCksumValid(v4Tcp & ~kRxDescIpFixedHdrValid, 0) == 0);
  assert(dpRxCksumValid(v4Tcp | kRxDescIpv6, 0) == 0);
  assert(dpRxCksumValid(v4Tcp, kRxDescIpCksumFail) == 0);
  assert(dpRxCksumValid(v4Tcp, kRxDescTcpUdpCksumFail) == 0);
  // Missing L4 header valid still keeps verified IPv4 header checksum
  assert(dpRxCksumValid(v4Tcp & ~kRxDescTcpUdpHdrValid, 0) == PIANO_WIFI_CSUM_IP4);
  // Ensure checksum failure bits remain outside kRxDescErrors (frames still reach stack un-offloaded)
  assert((kRxDescErrors & (kRxDescIpCksumFail | kRxDescTcpUdpCksumFail)) == 0);
}

void testCoherentGatingAndDoorbellCoalescing()
{
  static uint8_t txBufs[8][kDpTxBufferBytes];
  static uint8_t tclRingMem[16 * kDpTclEntryWords * 4];
  uint32_t theirsWord = 0;

  Dp dp;
  dp.txReady = true;
  dp.tcl.va = tclRingMem;
  dp.tcl.entries = 16;
  dp.tcl.words = kDpTclEntryWords;
  dp.tcl.ours = 0;
  dp.tcl.theirs = &theirsWord;
  dp.tcl.r2 = 0x2000;
  for (uint32_t i = 0; i < 8; ++i) {
    dp.tx[i].va = txBufs[i];
    dp.tx[i].bus = 0x80000000ull + i * kDpTxBufferBytes;
    dp.tx[i].nextFree = uint16_t(i + 1 < 8 ? i + 1 : kDpTxBuffers);
  }
  dp.freeTx = 0;

  FakeMmio mmio;
  ChipIo io{&mmio, FakeMmio::ioRead, FakeMmio::ioWrite};
  SyncCounts sc;
  dp.syncCtx = &sc;
  dp.syncForDevice = SyncCounts::onDev;
  dp.syncForCpu = SyncCounts::onCpu;

  // Strict SMMU_IDR0.CTTW (bit 14) gating matrix
  dpSetCoherentMode(dp, false, true, iova::kIdr0Cttw, true);
  assert(!dp.coherentActive);
  dpSetCoherentMode(dp, true, false, iova::kIdr0Cttw, true);
  assert(!dp.coherentActive);
  dpSetCoherentMode(dp, true, true, 0u, true);  // CTTW bit 14 clear -> MUST fail closed
  assert(!dp.coherentActive);
  dpSetCoherentMode(dp, true, true, iova::kIdr0Cttw, false);
  assert(!dp.coherentActive);
  dpSetCoherentMode(dp, true, true, iova::kIdr0Cttw, true);
  assert(dp.coherentActive);

  uint8_t frame[64] = {};
  frame[12] = 0x08; frame[13] = 0x00;

  // Flushing with nothing staged produces zero doorbells.
  dpFlushTx(dp, io);
  assert(mmio.writes == 0);
  assert(dp.st.txDoorbells == 0);

  // Coherent active: 4 staged frames -> 0 cache cleans, 4 skips, 1 coalesced doorbell write!
  for (int i = 0; i < 4; ++i)
    assert(dpStageTx(dp, frame, sizeof frame, PIANO_WIFI_CSUM_IP4 | PIANO_WIFI_CSUM_TCP4));
  assert(mmio.writes == 0);
  assert(dp.txStaged == 4);
  assert(dp.st.txCacheCleans == 0 && dp.st.txCacheSkips == 4);
  assert(dp.st.txCsumOffload == 4);
  // Check TCL descriptor info2 carries checksum bits
  const uint32_t info2 = dpdetail::get32(tclRingMem + 16);
  assert((info2 & 0xffffu) == sizeof frame);
  assert((info2 & (kDpTclCksumIp4 | kDpTclCksumTcp4)) == (kDpTclCksumIp4 | kDpTclCksumTcp4));

  dpFlushTx(dp, io);
  assert(mmio.writes == 1);
  assert(mmio.lastAddr == dp.tcl.r2);
  assert(mmio.lastVal == 4 * kDpTclEntryWords);
  assert(dp.st.txDoorbells == 1);
  assert(dp.txStaged == 0);

  // Non-coherent (CTTW bit 14 missing): MUST fall back to clean callbacks!
  dpSetCoherentMode(dp, true, true, 0u, true);
  assert(!dp.coherentActive);
  assert(dpStageTx(dp, frame, sizeof frame, 0));
  dpFlushTx(dp, io);
  assert(dp.st.txCacheCleans == 1);
  assert(sc.devCleans == 2);  // payload + descriptor
  assert(mmio.writes == 2);

  // Defense-in-depth: EAPOL TX MUST force csumBits == 0 even if caller passed checksum flags.
  uint8_t eapol[64] = {};
  eapol[12] = 0x88; eapol[13] = 0x8e;
  const uint32_t csumBefore = dp.st.txCsumOffload;
  const uint32_t eapolBefore = dp.st.txEapol;
  const uint32_t slotOffset = dp.tcl.ours * dp.tcl.words * 4;
  assert(dpStageTx(dp, eapol, sizeof eapol, PIANO_WIFI_CSUM_ALL));
  const uint32_t eapolInfo2 = dpdetail::get32(tclRingMem + slotOffset + 16);
  assert((eapolInfo2 & (kDpTclCksumIp4 | kDpTclCksumTcp4 | kDpTclCksumUdp4 | kDpTclCksumTcp6 | kDpTclCksumUdp6)) == 0u);
  assert(dp.st.txCsumOffload == csumBefore);
  assert(dp.st.txEapol == eapolBefore + 1);
  dpFlushTx(dp, io);
}

void testNetQueueBatchAndCsum()
{
  static NetFrame slots[8];
  NetQueue q;
  q.slot = slots;
  q.slots = 8;

  uint8_t data[60] = {};
  data[12] = 0x08;
  assert(netOffer(q, true, false, false, sizeof data, [&](NetFrame &f) {
    memcpy(f.bytes, data, sizeof data);
    return true;
  }, PIANO_WIFI_CSUM_IP4 | PIANO_WIFI_CSUM_UDP4) == NetOffer::queued);
  // Control (EAPOL) frames MUST strip checksum flags.
  assert(netOffer(q, true, true, false, sizeof data, [&](NetFrame &f) {
    memcpy(f.bytes, data, sizeof data);
    return true;
  }, PIANO_WIFI_CSUM_ALL) == NetOffer::queued);

  const NetBatchSpan span = netQueueSnapshot(q, 16);
  assert(span.count == 2);
  const NetFrame *f0 = netQueueSlotAt(q, span, 0);
  const NetFrame *f1 = netQueueSlotAt(q, span, 1);
  assert(f0 && !f0->eapol && f0->csumFlags == (PIANO_WIFI_CSUM_IP4 | PIANO_WIFI_CSUM_UDP4));
  assert(f1 && f1->eapol && f1->csumFlags == 0u);
  assert(netQueueSlotAt(q, span, 2) == nullptr);
  netQueuePop(q, true);
  netQueuePop(q, true);
  assert(netQueueCount(q) == 0);

  // Confirm RX flush enum value exists alongside TX actions.
  assert(PIANO_WIFI_TX_RESUME != PIANO_WIFI_RX_FLUSH);
  assert(PIANO_WIFI_TX_DROP_COUNT != PIANO_WIFI_RX_FLUSH);
}

void testAspmStateMachine()
{
  FakeMmio mmio;
  Hw hw;
  hw.ctx = &mmio;
  hw.read = FakeMmio::hwRead;
  hw.write = FakeMmio::hwWrite;
  hw.udelay = FakeMmio::hwUdelay;
  hw.msleep = FakeMmio::hwMsleep;
  hw.now_ms = FakeMmio::hwNowMs;

  // Make controller accessible and link up
  mmio.gccGdsc = kGdscPwrOn;
  mmio.gccGdscCfg = kGdscPowerUpComplete;
  mmio.gccVote8 = 1u << kBranches[kCfgAhb].bit;
  mmio.regs[kWinDbi][kPortDebug1 / 4] = kPortDebug1LinkUp;

  // Standard PCIe cap at 0x70 on RP & EP, L1SS extended cap at 0x160 on RP & EP
  const uint32_t expCap = 0x70, l1ssCap = 0x160;
  for (unsigned win : {kWinDbi, kWinCfg}) {
    mmio.regs[win][0x34 / 4] = expCap;
    mmio.regs[win][expCap / 4] = kPciCapPcie;
    mmio.regs[win][(expCap + kExpLinkCap) / 4] = kExpLinkCapAspmL1 | kExpLinkCapCpm;
    mmio.regs[win][(expCap + kExpLinkCtlSta) / 4] = kExpLinkCtlCommonClk;
    mmio.regs[win][(expCap + kExpDevCap2) / 4] = kExpDevCap2Ltr;
    mmio.regs[win][(expCap + kExpDevCtl2) / 4] = 0x00000005u;
    mmio.regs[win][kExtCapStart / 4] = (l1ssCap << 20) | 0x0001u;
    mmio.regs[win][l1ssCap / 4] = kExtCapL1ss;
    const uint32_t cmrt = (win == kWinDbi) ? 0x20u : 0x30u;
    const uint32_t tpoVal = (win == kWinDbi) ? 5u : 10u;
    mmio.regs[win][(l1ssCap + kL1ssCap) / 4] = kL1ssCapSupported | kL1ssCapAspmL11 | kL1ssCapAspmL12 |
                                               kL1ssCapPciPmL11 | kL1ssCapPciPmL12 |
                                               (cmrt << kL1ssCapCmrtShift) |
                                               (1u << kL1ssCapTpoScaleShift) |
                                               (tpoVal << kL1ssCapTpoValShift);
    mmio.regs[win][(l1ssCap + kL1ssCtl1) / 4] = 0;
    mmio.regs[win][(l1ssCap + kL1ssCtl2) / 4] = 0;
  }

  assert(pcieFindCap(hw, kWinDbi, uint8_t(kPciCapPcie)) == expCap);
  assert(pcieFindExtCap(hw, kWinCfg, uint16_t(kExtCapL1ss)) == l1ssCap);

  // Opt-in disabled -> zero writes
  PcieAspmState st;
  assert(!pcieAspmEnable(hw, st, false));
  assert(!st.active && mmio.writeCount == 0);

  // Endpoint missing L1 -> fail closed
  mmio.regs[kWinCfg][(expCap + kExpLinkCap) / 4] = 0;
  assert(!pcieAspmEnable(hw, st, true));
  assert(!st.active && mmio.writeCount == 0);

  // Full L1 + L1.1 + L1.2 + LTR + CPM enable
  mmio.regs[kWinCfg][(expCap + kExpLinkCap) / 4] = kExpLinkCapAspmL1 | kExpLinkCapCpm;
  assert(pcieAspmEnable(hw, st, true));
  assert(st.active && st.l1Active && st.l1ssActive && st.l12Active && st.cpmActive && st.ltrModified);
  // Check DT-verified LTR_L1.2_THRESHOLD scale=2 val=150 and max(CMRT) = 0x30
  const uint32_t rpL1ssCtl1 = mmio.regs[kWinDbi][(l1ssCap + kL1ssCtl1) / 4];
  assert(((rpL1ssCtl1 >> kL1ssCtl1CmrtShift) & kL1ssCtl1CmrtMask) == 0x30u);
  assert(((rpL1ssCtl1 >> kL1ssCtl1LtrValShift) & kL1ssCtl1LtrValMask) == kL1ssSm8635LtrValue);
  assert(((rpL1ssCtl1 >> kL1ssCtl1LtrScaleShift) & kL1ssCtl1LtrScaleMask) == kL1ssSm8635LtrScale);
  // Check LinkCtl: EP written before RP
  assert(mmio.writeCount >= 2);
  assert(mmio.writeWin[mmio.writeCount - 2] == kWinCfg &&
         mmio.writeAddr[mmio.writeCount - 2] == expCap + kExpLinkCtlSta);
  assert(mmio.writeWin[mmio.writeCount - 1] == kWinDbi &&
         mmio.writeAddr[mmio.writeCount - 1] == expCap + kExpLinkCtlSta);

  // Restore reverses order (RP before EP) and restores exact saved registers
  mmio.writeCount = 0;
  assert(pcieAspmRestore(hw, st));
  assert(!st.active && st.restored);
  assert(mmio.writeWin[0] == kWinDbi && mmio.writeAddr[0] == expCap + kExpLinkCtlSta);
  assert(mmio.writeWin[1] == kWinCfg && mmio.writeAddr[1] == expCap + kExpLinkCtlSta);
  assert(mmio.regs[kWinDbi][(expCap + kExpLinkCtlSta) / 4] == kExpLinkCtlCommonClk);
  assert(mmio.regs[kWinCfg][(expCap + kExpLinkCtlSta) / 4] == kExpLinkCtlCommonClk);
  assert(mmio.regs[kWinDbi][(l1ssCap + kL1ssCtl1) / 4] == 0u);
  assert(mmio.regs[kWinCfg][(l1ssCap + kL1ssCtl1) / 4] == 0u);
  // Idempotent restore
  assert(!pcieAspmRestore(hw, st));

  // Verify pcieSuspend(..., &aspm) restores ASPM L1 before ELBI+0x04 PME_Turn_Off write!
  mmio.regs[kWinParf][kParfLtssm / 4] = kLtssmL2Idle;
  assert(pcieAspmEnable(hw, st, true));
  mmio.writeCount = 0;
  PowerState pwr;
  Options opt;
  (void)pcieSuspend(hw, pwr, opt, [] {}, true, &st);
  assert(!st.active && st.restored);
  int rpAspmIdx = -1, pmeIdx = -1;
  for (uint32_t i = 0; i < mmio.writeCount; ++i) {
    if (rpAspmIdx < 0 && mmio.writeWin[i] == kWinDbi && mmio.writeAddr[i] == expCap + kExpLinkCtlSta)
      rpAspmIdx = int(i);
    if (pmeIdx < 0 && mmio.writeWin[i] == kWinDbi && mmio.writeAddr[i] == kElbiSysCtrlOffCandidate &&
        (mmio.writeOrder[i] & kElbiPmeTurnOffBitCandidate))
      pmeIdx = int(i);
  }
  assert(rpAspmIdx >= 0 && pmeIdx >= 0 && rpAspmIdx < pmeIdx);

  // Surprise link-down: pcieAspmRestore() MUST restore RP (kWinDbi) and MUST NOT write EP (kWinCfg).
  mmio.gccGdsc = kGdscPwrOn;
  mmio.gccGdscCfg = kGdscPowerUpComplete;
  mmio.gccVote8 = 1u << kBranches[kCfgAhb].bit;
  mmio.regs[kWinDbi][kPortDebug1 / 4] = kPortDebug1LinkUp;
  assert(pcieAspmEnable(hw, st, true));
  assert(st.active);
  mmio.regs[kWinDbi][kPortDebug1 / 4] = 0u;  // link down
  mmio.writeCount = 0;
  assert(pcieAspmRestore(hw, st));
  assert(!st.active && st.restored);
  bool sawRpRestore = false, sawEpWrite = false;
  for (uint32_t i = 0; i < mmio.writeCount; ++i) {
    if (mmio.writeWin[i] == kWinDbi && mmio.writeAddr[i] == expCap + kExpLinkCtlSta) sawRpRestore = true;
    if (mmio.writeWin[i] == kWinCfg) sawEpWrite = true;
  }
  assert(sawRpRestore && !sawEpWrite);
}

void testDeliverBufferExCsumAndRfc1042()
{
  static uint8_t buf[kRxBufferBytes];
  memset(buf, 0, sizeof buf);
  Dp dp;
  dp.rxLayout = RxLayout::Port;
  const uint32_t v4Tcp = (kRxDecapEthernet << kRxDescDecapShift) | kRxDescIpFixedHdrValid | kRxDescIpv4 |
                         kRxDescTcp | kRxDescTcpUdpHdrValid;
  dpdetail::put32(buf + kRxDescInfo14, kRxDescMsduDone);
  dpdetail::put32(buf + kRxDescInfo13, 0);
  dpdetail::put32(buf + kRxDescInfo11, v4Tcp);
  dpdetail::put32(buf + kRxDescInfo10, 64u);
  uint8_t *frame = buf + rxPacketOffset(dp.rxLayout);
  frame[12] = 0x08; frame[13] = 0x00;

  uint32_t gotCount = 0, gotCsum = 0;
  auto deliver = [&](uint32_t, const uint8_t *, uint32_t, uint32_t csum) {
    ++gotCount;
    gotCsum = csum;
  };
  assert(dpdetail::deliverBufferEx(dp, buf, true, true, false, true, deliver));
  assert(gotCount == 1 && gotCsum == (PIANO_WIFI_CSUM_IP4 | PIANO_WIFI_CSUM_TCP4));

  // EAPOL frames must never carry IP/L4 hardware checksum offload flags.
  frame[12] = 0x88; frame[13] = 0x8e;
  assert(dpdetail::deliverBufferEx(dp, buf, true, true, false, true, deliver));
  assert(gotCount == 2 && gotCsum == 0u);

  // CVE-2020-24588 RFC 1042 DA on first A-MSDU subframe MUST fail closed (dropped).
  frame[12] = 0x08; frame[13] = 0x00;
  const uint8_t rfc1042[6] = {0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00};
  memcpy(frame, rfc1042, 6);
  const uint32_t dropsBefore = dp.st.rxAmsduDrop;
  assert(!dpdetail::deliverBufferEx(dp, buf, true, false, false, true, deliver));
  assert(dp.st.rxAmsduDrop == dropsBefore + 1);
  assert(gotCount == 2);
}

void testShengAwdlAndInvariants()
{
  // kShengInterfaceName=0x200 and piano-wifi-sheng=1023
  assert(a80211::kShengInterfaceName == 0x200u);
  assert(a80211::kShengAll == 1023u);

  // AWDL social channels & STA ROC backoff
  assert(awdl_contract::isSocialChannelFreq(2437u));
  assert(awdl_contract::isSocialChannelFreq(5220u));
  assert(awdl_contract::isSocialChannelFreq(5745u));
  assert(!awdl_contract::isSocialChannelFreq(2412u));

  awdl_contract::RocBackoffState roc;
  assert(!roc.allowRoc(false, false, false, 0));   // opt-in off -> deferred
  assert(roc.allowRoc(true, false, false, 0));     // unassociated -> allowed
  assert(!roc.allowRoc(true, true, true, 100));    // idle action 1 -> deferred
  assert(!roc.allowRoc(true, true, true, 250));    // idle action 2 -> deferred
  assert(!roc.allowRoc(true, true, true, 400));    // idle action 3 -> escalate
  assert(roc.backoffMs == 200u);
  assert(roc.allowRoc(true, true, false, 700));    // real peer traffic -> allowed & resets
  assert(roc.backoffMs == awdl_contract::RocBackoffState::kBaseBackoffMs);

  // Wave C6 fast rejoin cache 150 ms constant preserved
  assert(kFastRejoinProbeMs == 150u);

  // Native GICv3 MBI constants preserved (spi=768, intid=800, wdt_ms=250)
  assert(kMsiMbiSpiBase == 768u);
  assert(kMsiMbiIntidBase == 800u);
  assert(kMsiMbiWatchdogDefaultMs == 250u);

  // On-demand scan policy: empty cache or unassociated always goes on air
  ScanAirHistory air;
  assert(scanShouldGoOnAir(air, ScanLinkState::None, 0, true, nullptr, 0, 1000));
  assert(scanShouldGoOnAir(air, ScanLinkState::Up, 30000, false, nullptr, 0, 1000));
}

}  // namespace

int main()
{
  testCsumHelpers();
  testCoherentGatingAndDoorbellCoalescing();
  testNetQueueBatchAndCsum();
  testAspmStateMachine();
  testDeliverBufferExCsumAndRfc1042();
  testShengAwdlAndInvariants();
  printf("perf_aspm_host: ALL TESTS PASSED\n");
  return 0;
}
