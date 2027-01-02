// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests (ASan+UBSan) for WifiAwdlBridge STA-mode AWDL VDEV bringup, channel switch,
// periodic PSF/MIF template stamping (including full 2048 B MIF), WMI Data TX,
// per-radio HTT RX filter management, send-state timeout guards, and deterministic teardown.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "WifiAwdlBridge.h"

namespace {

using namespace pianowifi;

struct MockRadio {
  std::vector<uint32_t> wmiCmds;
  std::vector<std::vector<uint8_t>> wmiPayloads;
  int32_t credits = -1;  // -1 = unlimited, >= 0 = bounded HTC credit pool
  uint32_t wmiPerStep = 0;
  uint32_t maxWmiPerStep = 0;
  uint32_t creditStalls = 0;
  uint32_t chanChanges = 0;
  uint32_t peerActiveEvents = 0;
  uint32_t peerRemovedEvents = 0;
  uint32_t rxActions = 0;
  uint8_t rxFilterFailMask = 0;  // bit r = fail setRxFilter for radio r
  uint8_t rxFilterApplied = 0;   // bit r = radio r currently has awdlRx=true
  uint32_t rxFilterCalls = 0;

  static int sendWmi(void *ctx, const uint8_t *buf, uint32_t len)
  {
    auto *m = static_cast<MockRadio *>(ctx);
    assert(len >= 4);
    if (m->credits == 0) {
      ++m->creditStalls;
      return 0;
    }
    if (m->credits > 0) --m->credits;
    ++m->wmiPerStep;
    if (m->wmiPerStep > m->maxWmiPerStep) m->maxWmiPerStep = m->wmiPerStep;
    m->wmiCmds.push_back(wmiGet(buf, 0));
    m->wmiPayloads.emplace_back(buf, buf + len);
    return 1;
  }
  static void onChan(void *ctx, uint32_t, uint8_t, uint8_t) { ++static_cast<MockRadio *>(ctx)->chanChanges; }
  static void onPeer(void *ctx, const uint8_t[6], bool active)
  {
    auto *m = static_cast<MockRadio *>(ctx);
    if (active) ++m->peerActiveEvents;
    else ++m->peerRemovedEvents;
  }
  static void onRxAct(void *ctx, const piano_wifi_awdl_rx_action *, const uint8_t *, uint32_t)
  {
    ++static_cast<MockRadio *>(ctx)->rxActions;
  }
  static bool setRxFilter(void *ctx, uint32_t radio, bool awdlRx)
  {
    auto *m = static_cast<MockRadio *>(ctx);
    ++m->rxFilterCalls;
    const uint8_t bit = uint8_t(1u << radio);
    if ((m->rxFilterFailMask & bit) != 0u) return false;
    if (awdlRx) m->rxFilterApplied |= bit;
    else m->rxFilterApplied &= uint8_t(~bit);
    return true;
  }
};

static void feedVdevStartResp(WifiAwdlBridge &b, uint32_t vdevId, uint32_t status, uint64_t hostUs)
{
  uint8_t ev[64] = {};
  WmiWriter w;
  wmiBegin(w, ev, sizeof ev, kWmiEvtVdevStartResp);
  uint8_t *p = wmiStruct(w, kWmiTagVdevStartRespEvent, 6);
  wmiPut(p, 0, vdevId);
  wmiPut(p, 3, status);
  const uint32_t len = wmiEnd(w);
  assert(b.onWmiEvent(kWmiEvtVdevStartResp, ev + 4, len - 4, hostUs));
}

static void feedVdevStopped(WifiAwdlBridge &b, uint32_t vdevId, uint64_t hostUs)
{
  uint8_t ev[32] = {};
  WmiWriter w;
  wmiBegin(w, ev, sizeof ev, kWmiEvtVdevStopped);
  uint8_t *p = wmiStruct(w, kWmiTagVdevStoppedEvent, 1);
  wmiPut(p, 0, vdevId);
  const uint32_t len = wmiEnd(w);
  assert(b.onWmiEvent(kWmiEvtVdevStopped, ev + 4, len - 4, hostUs));
}

static void feedVdevDeleteResp(WifiAwdlBridge &b, uint32_t vdevId, uint64_t hostUs)
{
  uint8_t ev[32] = {};
  WmiWriter w;
  wmiBegin(w, ev, sizeof ev, kWmiEvtVdevDeleteResp);
  uint8_t *p = wmiStruct(w, kWmiTagVdevDeleteRespEvent, 1);
  wmiPut(p, 0, vdevId);
  const uint32_t len = wmiEnd(w);
  assert(b.onWmiEvent(kWmiEvtVdevDeleteResp, ev + 4, len - 4, hostUs));
}

static void feedPeerDeleteResp(WifiAwdlBridge &b, uint32_t vdevId, const uint8_t mac[6], uint64_t hostUs)
{
  uint8_t ev[48] = {};
  WmiWriter w;
  wmiBegin(w, ev, sizeof ev, kWmiEvtPeerDeleteResp);
  uint8_t *p = wmiStruct(w, kWmiTagPeerDeleteRespEvent, 3);
  wmiPut(p, 0, vdevId);
  for (unsigned i = 0; i < 6; ++i) p[4 + i] = mac[i];
  const uint32_t len = wmiEnd(w);
  assert(b.onWmiEvent(kWmiEvtPeerDeleteResp, ev + 4, len - 4, hostUs));
}

static void pushHttPeer(HttRx &htt, bool unmap, uint32_t vdevId, uint16_t peerId, uint16_t hwPeer, uint16_t hash,
                        const uint8_t mac[6])
{
  HttPeerMap &p = htt.peer[htt.peerEvents % kHttPeerMapsKept];
  p = HttPeerMap{};
  p.unmapped = unmap;
  p.vdevId = vdevId;
  p.peerId = peerId;
  p.hwPeerId = hwPeer;
  p.astHash = hash;
  p.hasSearch = !unmap;
  macCopy(p.mac, mac);
  ++htt.peerEvents;
}

static void testFullLifecycleAndData()
{
  const uint32_t memBytes = 256 * 1024;
  uint8_t *mem = static_cast<uint8_t *>(std::aligned_alloc(4096, memBytes));
  std::memset(mem, 0, memBytes);
  Arena arena;
  arenaInit(arena, mem, 0x90000000ull, memBytes);

  auto *bridge = new WifiAwdlBridge();
  HttRx htt;
  MockRadio radio;
  AwdlBridgeIo io{&radio, MockRadio::sendWmi, MockRadio::onChan,
                  MockRadio::onPeer, nullptr, nullptr, MockRadio::setRxFilter};

  assert(bridge->initDma(arena));
  bridge->setRadioReady(true, 2, 0);

  const uint8_t selfMac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
  const uint8_t peerMac[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
  piano_wifi_awdl_config cfg{};
  cfg.enabled = 1;
  cfg.master_channel = 149;
  cfg.sync_enabled = 1;
  cfg.bw_mhz = 80;
  macCopy(cfg.self_mac, selfMac);
  macCopy(cfg.bssid, kAwdlDefaultBssid);
  bridge->setDesiredConfig(cfg);

  // Step through bringup: Off -> CreatingVdev (9 paced WMI cmds) -> CreatingBssPeer -> WaitingBssMap.
  uint64_t t = 1000;
  auto stepAt = [&](uint64_t dt = 1) {
    t += dt;
    radio.wmiPerStep = 0;
    bridge->step(io, t, t * 1000, &htt);
  };
  auto stepUntil = [&](AwdlState want, int maxSteps = 20) {
    for (int i = 0; i < maxSteps && bridge->state != want; ++i) stepAt();
    assert(bridge->state == want);
  };
  stepUntil(AwdlState::WaitingBssMap, 16);
  assert(radio.maxWmiPerStep == 1u);

  // Feed HTT_PEER_MAP2 for BSSID peer -> StartingVdev (4 paced WMI cmds) -> WaitingStartResp.
  pushHttPeer(htt, false, kAwdlVdevId, 10, 0x100, 0x3, kAwdlDefaultBssid);
  stepUntil(AwdlState::WaitingStartResp, 8);
  assert(radio.maxWmiPerStep == 1u);

  // Feed VDEV_START_RESP(ok) -> FinishingUp (3 paced WMI cmds) -> Running.
  feedVdevStartResp(*bridge, kAwdlVdevId, 0, t * 1000);
  stepUntil(AwdlState::Running, 8);
  assert(bridge->state == AwdlState::Running && bridge->rxActive());
  assert(radio.maxWmiPerStep == 1u);
  assert(radio.chanChanges == 1 && bridge->stats.vdev_up == 1 && bridge->stats.freq_mhz == 5745);

  // Set sync template (PSF with TLV 0x04) and observe TSF + SyncParams timing stamping using HW TSF anchor.
  bridge->observeHwTsf(0x12340000ull, t * 1000);
  uint8_t tmpl[98] = {};
  tmpl[0] = 0xd0u;
  tmpl[24] = kAwdlActionCategoryVendor;
  tmpl[25] = 0x00u; tmpl[26] = 0x17u; tmpl[27] = 0xf2u; tmpl[28] = kAwdlActionType;
  tmpl[29] = kAwdlActionVersion;
  tmpl[40] = 0x04u;  // SyncParams TLV (valid 55 B value length >= 39 B)
  tmpl[41] = 55u;
  tmpl[42] = 0u;
  bridge->setSyncTemplate(tmpl, sizeof tmpl, 100);
  stepAt(5);
  assert(bridge->mgmtInFlight == 1u);
  assert(bridge->lastMgmtTxFreq == 0u);  // on-channel WMI_MGMT_TX_SEND uses chanfreq=0
  assert(bridge->lastMgmtTxLen == sizeof tmpl);
  // Check stamped PhyTxTime in DMA slot 0 equals 0x12340000 + 5000.
  const uint32_t phyTx = wmiGet(bridge->mgmtSlots[0].dma.va + 32, 0);
  assert(phyTx == 0x12340000u + 5000u);
  const uint16_t stampedSeq = uint16_t(bridge->mgmtSlots[0].dma.va[40 + 0x20]) |
                              (uint16_t(bridge->mgmtSlots[0].dma.va[40 + 0x21]) << 8);
  assert(stampedSeq == uint16_t(((phyTx >> 14) + 1u) & 0xffffu));

  // STA-mode AWDL must NOT issue a second WMI_PEER_CREATE; route 1500B IPv6 over dedicated 6-slot WMI Data TX (0xc000).
  const size_t wmiBeforePeer = radio.wmiCmds.size();
  assert(bridge->enqueuePeerCmd(true, peerMac, 0));
  stepAt();
  assert(radio.peerActiveEvents == 1u && bridge->stats.peers_active == 1u);
  for (size_t i = wmiBeforePeer; i < radio.wmiCmds.size(); ++i) {
    assert(radio.wmiCmds[i] != kWmiCmdPeerCreate);
  }

  // Feed 16-bit WMI_MGMT_TX_COMPLETION for the PSF action frame (0x8001).
  {
    WmiWriter cw;
    uint8_t ev[64] = {};
    wmiBegin(cw, ev, sizeof ev, kWmiEvtMgmtTxCompletion);
    uint8_t *p = wmiStruct(cw, kWmiTagMgmtTxComplEvent, 5);
    wmiPut(p, 0, bridge->mgmtSlots[0].descId);
    wmiPut(p, 1, kWmiMgmtTxStatusOk);
    wmiPut(p, 2, 0);
    wmiPut(p, 3, 0);
    wmiPut(p, 4, uint32_t(-45));
    const uint32_t elen = wmiEnd(cw);
    assert(bridge->onWmiEvent(kWmiEvtMgmtTxCompletion, ev + kWmiCmdHeaderBytes, elen - kWmiCmdHeaderBytes, t * 1000, &io));
    assert(bridge->mgmtInFlight == 0u && bridge->stats.tx_action_ok == 1u);
  }

  // Enqueue 1500B IPv6 data frame (1540B Native-WiFi <= 2048B DMA slot) and verify WMI Data TX + 0xc001 completion.
  uint8_t ipv6[1500] = {};
  ipv6[0] = 0x60u;
  assert(bridge->enqueueData(peerMac, 0x86ddu, ipv6, sizeof ipv6));
  stepAt();
  assert(bridge->dataWmiInFlight == 1u && bridge->stats.tx_data_ok == 1u);
  const uint32_t dataDesc = bridge->mgmtSlots[kAwdlActionSlotCount].descId;
  assert(awdlIsDataDesc(dataDesc));
  assert(macEquals(bridge->mgmtSlots[kAwdlActionSlotCount].dma.va + 4, peerMac));
  {
    WmiWriter cw;
    uint8_t ev[64] = {};
    wmiBegin(cw, ev, sizeof ev, kWmiEvtMgmtTxCompletion);
    uint8_t *p = wmiStruct(cw, kWmiTagMgmtTxComplEvent, 5);
    wmiPut(p, 0, dataDesc);
    wmiPut(p, 1, kWmiMgmtTxStatusOk);
    const uint32_t elen = wmiEnd(cw);
    assert(bridge->onWmiEvent(kWmiEvtMgmtTxCompletion, ev + kWmiCmdHeaderBytes, elen - kWmiCmdHeaderBytes, t * 1000, &io));
    assert(bridge->dataWmiInFlight == 0u && bridge->stats.tx_data_tqm_ok == 1u);
  }

  // IPv6 Solicited-Node Multicast (33:33:ff:xx:yy:zz) must be sent verbatim (no unicast rewrite).
  const uint8_t snm[6] = {0x33, 0x33, 0xff, peerMac[3], peerMac[4], peerMac[5]};
  assert(bridge->enqueueData(snm, 0x86ddu, ipv6, 64));
  assert(bridge->hasReadyTx());
  stepAt();
  assert(bridge->dataWmiInFlight == 1u);
  assert(macEquals(bridge->mgmtSlots[kAwdlActionSlotCount].dma.va + 4, snm));

  // VDEV 1 Roam / PeerAssocConf / Kickout events are isolated from STA (vdev 0), while vdev 0 passes through.
  {
    WmiWriter rw;
    uint8_t ev[64] = {};
    wmiBegin(rw, ev, sizeof ev, kWmiEvtRoam);
    uint8_t *p = wmiStruct(rw, kWmiTagRoamEvent, 3);
    wmiPut(p, 0, kAwdlVdevId);
    wmiPut(p, 1, 1);
    wmiPut(p, 2, 0);
    const uint32_t elen = wmiEnd(rw);
    assert(bridge->onWmiEvent(kWmiEvtRoam, ev + kWmiCmdHeaderBytes, elen - kWmiCmdHeaderBytes, t * 1000, &io));
    wmiPut(p, 0, 0u);  // vdev 0 belongs to STA
    assert(!bridge->onWmiEvent(kWmiEvtRoam, ev + kWmiCmdHeaderBytes, elen - kWmiCmdHeaderBytes, t * 1000, &io));
  }
  {
    WmiWriter aw;
    uint8_t ev[64] = {};
    wmiBegin(aw, ev, sizeof ev, kWmiEvtPeerAssocConf);
    uint8_t *p = wmiStruct(aw, kWmiTagPeerAssocConfEvent, 4);
    wmiPut(p, 0, kAwdlVdevId);
    const uint32_t elen = wmiEnd(aw);
    assert(bridge->onWmiEvent(kWmiEvtPeerAssocConf, ev + kWmiCmdHeaderBytes, elen - kWmiCmdHeaderBytes, t * 1000, &io));
    wmiPut(p, 0, 0u);
    assert(!bridge->onWmiEvent(kWmiEvtPeerAssocConf, ev + kWmiCmdHeaderBytes, elen - kWmiCmdHeaderBytes, t * 1000, &io));
  }
  {
    WmiWriter kw;
    uint8_t ev[64] = {};
    wmiBegin(kw, ev, sizeof ev, kWmiEvtPeerStaKickout);
    uint8_t *p = wmiStruct(kw, kWmiTagPeerStaKickoutEvent, 3);
    for (unsigned i = 0; i < 6; ++i) p[i] = kAwdlDefaultBssid[i];
    const uint32_t elen = wmiEnd(kw);
    assert(bridge->onWmiEvent(kWmiEvtPeerStaKickout, ev + kWmiCmdHeaderBytes, elen - kWmiCmdHeaderBytes, t * 1000, &io));
    const uint8_t staAp[6] = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60};
    for (unsigned i = 0; i < 6; ++i) p[i] = staAp[i];
    assert(!bridge->onWmiEvent(kWmiEvtPeerStaKickout, ev + kWmiCmdHeaderBytes, elen - kWmiCmdHeaderBytes, t * 1000, &io));
  }

  // Channel switch 149 -> 44 (5220 MHz) via VDEV_DOWN -> VDEV_STOP -> START -> UP.
  cfg.master_channel = 44;
  cfg.bw_mhz = 80;
  bridge->setDesiredConfig(cfg);
  stepUntil(AwdlState::WaitingSwitchStop, 6);
  feedVdevStopped(*bridge, kAwdlVdevId, t * 1000);
  stepUntil(AwdlState::WaitingSwitchStart, 4);
  feedVdevStartResp(*bridge, kAwdlVdevId, 0, t * 1000);
  stepUntil(AwdlState::Running, 4);
  assert(bridge->state == AwdlState::Running && bridge->activeFreq == 5220u && radio.chanChanges == 2u);

  // Deterministic teardown: PeerFlushTids -> PeerDelete -> UNMAP + DELETE_RESP -> VDEV_DELETE.
  bridge->beginShutdown(++t);
  stepUntil(AwdlState::WaitingTeardownStop, 6);
  feedVdevStopped(*bridge, kAwdlVdevId, t * 1000);
  stepUntil(AwdlState::TeardownBssPeer, 4);

  stepAt();  // PeerFlushTids for BSSID peer
  const int bssIdx = bridge->peers.findByVdevMac(kAwdlVdevId, kAwdlDefaultBssid);
  assert(bssIdx >= 0 && bridge->peers.slots[bssIdx].state == PeerState::Flushing);
  stepAt();  // PeerDelete for BSSID peer
  assert(bridge->peers.slots[bssIdx].state == PeerState::Deleting);
  pushHttPeer(htt, true, kAwdlVdevId, 10, 0, 0, kAwdlDefaultBssid);
  feedPeerDeleteResp(*bridge, kAwdlVdevId, kAwdlDefaultBssid, t * 1000);
  stepUntil(AwdlState::WaitingTeardownDelete, 6);
  feedVdevDeleteResp(*bridge, kAwdlVdevId, t * 1000);
  stepUntil(AwdlState::Off, 4);
  assert(bridge->state == AwdlState::Off && bridge->stats.teardowns == 1u && bridge->peers.usedCount() == 0u);
  assert(bridge->mgmtInFlight == 0u && bridge->dataWmiInFlight == 0u);
  assert(radio.maxWmiPerStep == 1u);

  delete bridge;
  std::free(mem);
}

static void testRxFilterRetryAndTeardownTimeouts()
{
  const uint32_t memBytes = 256 * 1024;
  uint8_t *mem = static_cast<uint8_t *>(std::aligned_alloc(4096, memBytes));
  std::memset(mem, 0, memBytes);
  Arena arena;
  arenaInit(arena, mem, 0x92000000ull, memBytes);

  auto *bridge = new WifiAwdlBridge();
  HttRx htt;
  MockRadio radio;
  AwdlBridgeIo io{&radio, MockRadio::sendWmi, MockRadio::onChan,
                  MockRadio::onPeer, nullptr, nullptr, MockRadio::setRxFilter};

  assert(bridge->initDma(arena));
  bridge->setRadioReady(true, 2, 0);

  const uint8_t selfMac[6] = {0x02, 0x31, 0x32, 0x33, 0x34, 0x35};
  piano_wifi_awdl_config cfg{};
  cfg.enabled = 1;
  cfg.master_channel = 149;
  cfg.sync_enabled = 0;
  cfg.bw_mhz = 80;
  macCopy(cfg.self_mac, selfMac);
  macCopy(cfg.bssid, kAwdlDefaultBssid);
  bridge->setDesiredConfig(cfg);

  uint64_t t = 9000;
  auto stepAt = [&](uint64_t dt = 1) {
    t += dt;
    radio.wmiPerStep = 0;
    bridge->step(io, t, t * 1000, &htt);
  };

  // Fail radio 1 RX filter enable once a peer is heard; idle Running MUST NOT enable MD/MO RX filters.
  radio.rxFilterFailMask = 0x2u;
  for (int i = 0; i < 16 && bridge->state != AwdlState::WaitingBssMap; ++i) stepAt();
  assert(bridge->state == AwdlState::WaitingBssMap);
  pushHttPeer(htt, false, kAwdlVdevId, 20, 0x200, 0x1, kAwdlDefaultBssid);
  for (int i = 0; i < 10 && bridge->state != AwdlState::WaitingStartResp; ++i) stepAt();
  feedVdevStartResp(*bridge, kAwdlVdevId, 0, t * 1000);
  for (int i = 0; i < 10 && bridge->state != AwdlState::Running; ++i) stepAt();
  assert(bridge->state == AwdlState::Running);
  // Idle AWDL (no peerHeard) must keep rxFilterMask == 0 so en0 frames stay on REO.
  assert(!bridge->peerHeard && bridge->rxFilterMask == 0u && radio.rxFilterApplied == 0u);
  stepAt();
  assert(!bridge->peerHeard && bridge->rxFilterMask == 0u && radio.rxFilterApplied == 0u);

  // Incoming AWDL peer action frame latches peerHeard; Running then enables & retries RX filters.
  {
    const uint8_t peerMac[6] = {0x02, 0x61, 0x62, 0x63, 0x64, 0x65};
    uint8_t rxEv[256] = {};
    WmiWriter w;
    wmiBegin(w, rxEv, sizeof rxEv, kWmiEvtMgmtRx);
    uint8_t *hdr = wmiStruct(w, kWmiTagMgmtRxHeader, 17);
    wmiPut(hdr, 0, 149);
    wmiPut(hdr, 4, 48);
    wmiPut(hdr, 5, 0u);
    wmiPut(hdr, 11, uint32_t(-50));
    wmiPut(hdr, 16, 5745);
    uint8_t *arr = wmiTlv(w, kWmiTagArrayByte, 48);
    arr[0] = 0xd0u;
    macCopy(arr + 4, kAwdlDefaultBssid);
    macCopy(arr + 10, peerMac);
    macCopy(arr + 16, kAwdlDefaultBssid);
    arr[24] = kAwdlActionCategoryVendor;
    arr[25] = 0x00u; arr[26] = 0x17u; arr[27] = 0xf2u; arr[28] = kAwdlActionType;
    arr[29] = kAwdlActionVersion;
    arr[30] = kAwdlActionSubtypePsf;
    const uint32_t rxLen = wmiEnd(w);
    assert(bridge->onWmiEvent(kWmiEvtMgmtRx, rxEv + 4, rxLen - 4, t * 1000, &io));
  }
  assert(bridge->peerHeard);
  stepAt();
  assert(bridge->rxFilterMask == 0x1u && radio.rxFilterApplied == 0x1u);

  radio.rxFilterFailMask = 0u;
  stepAt();
  assert(bridge->rxFilterMask == kAwdlRxFilterAllRadios && radio.rxFilterApplied == kAwdlRxFilterAllRadios);

  // Teardown with credit starvation on VDEV_DOWN / VDEV_STOP / VDEV_DELETE MUST attempt VDEV_STOP
  // after VDEV_DOWN times out, reset vdevStarted/vdevCreated/bssPeerCreated in finishTeardown(),
  // retry per-radio RX filter restoration in Off, and latch bringup disabled until resetRadioPass().
  radio.rxFilterFailMask = 0x1u;  // block radio 0 FP-only restore on finishTeardown
  radio.credits = 0;              // starve WMI on every teardown send state
  bridge->beginShutdown(++t);
  stepAt();  // TeardownPeers -> TeardownVdevStop
  assert(bridge->state == AwdlState::TeardownVdevStop && bridge->vdevUp && bridge->vdevStarted);
  stepAt(kAwdlStepTimeoutMs);  // VDEV_DOWN times out -> clears vdevUp, stays in TeardownVdevStop to attempt VDEV_STOP
  assert(bridge->state == AwdlState::TeardownVdevStop && !bridge->vdevUp && bridge->vdevStarted);
  stepAt(kAwdlStepTimeoutMs);  // VDEV_STOP times out -> TeardownBssPeer
  assert(bridge->state == AwdlState::TeardownBssPeer && !bridge->vdevStarted);
  stepAt(kAwdlStepTimeoutMs);  // BSSID peer teardown times out -> TeardownVdevDelete
  assert(bridge->state == AwdlState::TeardownVdevDelete);
  stepAt(kAwdlStepTimeoutMs);  // VDEV_DELETE send times out -> Off (delete unconfirmed!)
  assert(bridge->state == AwdlState::Off);
  assert(!bridge->vdevStarted && !bridge->vdevCreated && !bridge->bssPeerCreated);
  assert(bridge->rxFilterDirty() && bridge->rxFilterMask == 0x1u && radio.rxFilterApplied == 0x1u);
  assert(bridge->vdevDeleteStuck && bridge->bringupFailures == kAwdlMaxBringupFailures);

  // Off retries restoring radio 0 RX filter once credits/HTT succeed, and stays latched Off even after setDesiredConfig().
  radio.rxFilterFailMask = 0u;
  radio.credits = -1;
  bridge->setDesiredConfig(cfg);
  stepAt();
  assert(!bridge->rxFilterDirty() && bridge->rxFilterMask == 0u && radio.rxFilterApplied == 0u);
  assert(bridge->state == AwdlState::Off && bridge->vdevDeleteStuck && !bridge->peerHeard && !bridge->bringupDue());
  // Queuing TX while Off & !bringupDue() must NOT keep needsFastWake() stuck true, and step() drops queued frames.
  {
    const uint8_t peerMac[6] = {0x02, 0x61, 0x62, 0x63, 0x64, 0x65};
    const uint8_t payload[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    assert(bridge->enqueueData(peerMac, 0x86ddu, payload, sizeof payload));
    assert(!bridge->needsFastWake());
    const uint32_t dropsBefore = bridge->stats.tx_data_drop;
    stepAt();
    assert(bridge->dataCount == 0u && bridge->stats.tx_data_drop == dropsBefore + 1u && !bridge->needsFastWake());
  }

  // Resetting the radio pass clears the unconfirmed-delete latch and peerHeard.
  bridge->setRadioReady(false, 2, 0);
  assert(!bridge->vdevDeleteStuck && bridge->bringupFailures == 0u && !bridge->rxFilterDirty() && !bridge->peerHeard);

  delete bridge;
  std::free(mem);
}

static void testTwoCreditHtcBudget()
{
  const uint32_t memBytes = 256 * 1024;
  uint8_t *mem = static_cast<uint8_t *>(std::aligned_alloc(4096, memBytes));
  std::memset(mem, 0, memBytes);
  Arena arena;
  arenaInit(arena, mem, 0x91000000ull, memBytes);

  auto *bridge = new WifiAwdlBridge();
  HttRx htt;
  MockRadio radio;
  radio.credits = 2;  // Live WCN7850 WMI endpoint only advertises 2 HTC credits.
  AwdlBridgeIo io{&radio, MockRadio::sendWmi, MockRadio::onChan,
                  MockRadio::onPeer, nullptr, nullptr, MockRadio::setRxFilter};

  assert(bridge->initDma(arena));
  bridge->setRadioReady(true, 2, 0);

  const uint8_t selfMac[6] = {0x02, 0x21, 0x22, 0x23, 0x24, 0x25};
  piano_wifi_awdl_config cfg{};
  cfg.enabled = 1;
  cfg.master_channel = 6;
  cfg.sync_enabled = 1;
  cfg.bw_mhz = 20;
  macCopy(cfg.self_mac, selfMac);
  macCopy(cfg.bssid, kAwdlDefaultBssid);
  bridge->setDesiredConfig(cfg);

  uint64_t t = 5000;
  uint32_t tick = 0;
  auto stepWithDelayedCredits = [&]() {
    ++tick;
    t += 2;
    radio.wmiPerStep = 0;
    // Replenish 1 credit every 3rd tick (simulating delayed firmware HTC credit return while STA is active).
    if ((tick % 3u) == 0u && radio.credits < 2) ++radio.credits;
    bridge->step(io, t, t * 1000, &htt);
  };

  for (int i = 0; i < 60 && bridge->state != AwdlState::WaitingBssMap; ++i) stepWithDelayedCredits();
  assert(bridge->state == AwdlState::WaitingBssMap);
  assert(radio.creditStalls > 0u);  // Confirmed we actually hit 0-credit stalls and recovered cleanly.

  pushHttPeer(htt, false, kAwdlVdevId, 12, 0x102, 0x5, kAwdlDefaultBssid);
  for (int i = 0; i < 40 && bridge->state != AwdlState::WaitingStartResp; ++i) stepWithDelayedCredits();
  assert(bridge->state == AwdlState::WaitingStartResp);

  feedVdevStartResp(*bridge, kAwdlVdevId, 0, t * 1000);
  for (int i = 0; i < 40 && bridge->state != AwdlState::Running; ++i) stepWithDelayedCredits();
  assert(bridge->state == AwdlState::Running && bridge->rxActive() && bridge->activeFreq == 2437u);
  assert(radio.maxWmiPerStep == 1u);

  // Verify 2.4 GHz sendPeerAssoc encodes htRateCount == 16 for 2x2 chains on the wire.
  bool checked2gPeerAssoc = false;
  for (const auto &pkt : radio.wmiPayloads) {
    if (wmiGet(pkt.data(), 0) != kWmiCmdPeerAssoc) continue;
    uint32_t sz = 0;
    const uint8_t *pa = wmiFind(pkt.data() + 4, uint32_t(pkt.size()) - 4, kWmiTagPeerAssocCmd, &sz);
    assert(pa && sz >= 19 * 4);
    assert((wmiGet(pa, 5) & kWmiPeerFlagHt) != 0u);
    assert(wmiGet(pa, 18) == 16u);
    checked2gPeerAssoc = true;
  }
  assert(checked2gPeerAssoc);

  delete bridge;
  std::free(mem);
}

static void testAuditSafetyGuards()
{
  const uint32_t memBytes = 256 * 1024;
  uint8_t *mem = static_cast<uint8_t *>(std::aligned_alloc(4096, memBytes));
  std::memset(mem, 0, memBytes);
  Arena arena;
  arenaInit(arena, mem, 0x93000000ull, memBytes);

  auto *bridge = new WifiAwdlBridge();
  HttRx htt;
  MockRadio radio;
  AwdlBridgeIo io{&radio, MockRadio::sendWmi, MockRadio::onChan,
                  MockRadio::onPeer, MockRadio::onRxAct, nullptr, MockRadio::setRxFilter};
  assert(bridge->initDma(arena));
  bridge->setRadioReady(true, 2, 0);

  const uint8_t selfMac[6] = {0x02, 0x41, 0x42, 0x43, 0x44, 0x45};
  const uint8_t peerMac[6] = {0x02, 0x51, 0x52, 0x53, 0x54, 0x55};

  // Helper to build a WMI_MGMT_RX AWDL Action event with configurable rx.status and source MAC.
  auto makeMgmtRx = [](uint8_t *out, uint32_t cap, uint32_t status, const uint8_t src[6], uint64_t tsf) {
    WmiWriter w;
    wmiBegin(w, out, cap, kWmiEvtMgmtRx);
    uint8_t *hdr = wmiStruct(w, kWmiTagMgmtRxHeader, 17);
    wmiPut(hdr, 0, 149);
    wmiPut(hdr, 4, 48);
    wmiPut(hdr, 5, status);
    wmiPut(hdr, 11, uint32_t(-50));
    wmiPut(hdr, 13, uint32_t(tsf & 0xffffffffu));
    wmiPut(hdr, 14, uint32_t(tsf >> 32));
    wmiPut(hdr, 16, 5745);
    uint8_t *arr = wmiTlv(w, kWmiTagArrayByte, 48);
    arr[0] = 0xd0u;
    macCopy(arr + 10, src);
    arr[24] = kAwdlActionCategoryVendor;
    arr[25] = 0x00u; arr[26] = 0x17u; arr[27] = 0xf2u; arr[28] = kAwdlActionType;
    arr[29] = kAwdlActionVersion;
    arr[30] = kAwdlActionSubtypePsf;
    return wmiEnd(w);
  };

  // MGMT RX while AWDL is Off must return false without mutating stats or anchorHwTsf.
  uint8_t rxEv[256] = {};
  uint32_t rxLen = makeMgmtRx(rxEv, sizeof rxEv, 0u, peerMac, 0x11112222ull);
  assert(!bridge->onWmiEvent(kWmiEvtMgmtRx, rxEv + 4, rxLen - 4, 1000, &io));
  assert(bridge->stats.rx_action == 0u && !bridge->hwTsfValid && radio.rxActions == 0u);

  // 16-bit desc_id boundaries never accept 0x8000, 0xc000, or 0xffff.
  assert(!awdlIsMgmtDesc(0x8000u) && awdlIsMgmtDesc(0x8001u) && awdlIsMgmtDesc(0xbffeu) && !awdlIsMgmtDesc(0xbfffu));
  assert(!awdlIsDataDesc(0xc000u) && awdlIsDataDesc(0xc001u) && awdlIsDataDesc(0xfffeu) && !awdlIsDataDesc(0xffffu));

  // WaitingBssMap timeout must fail bringup and enter TeardownBssPeer (never StartingVdev).
  piano_wifi_awdl_config cfg{};
  cfg.enabled = 1;
  cfg.master_channel = 149;
  cfg.sync_enabled = 0;
  cfg.bw_mhz = 80;
  macCopy(cfg.self_mac, selfMac);
  macCopy(cfg.bssid, kAwdlDefaultBssid);
  bridge->setDesiredConfig(cfg);
  uint64_t t = 1000;
  auto tick = [&](uint64_t dt = 1) {
    t += dt;
    bridge->step(io, t, t * 1000, &htt);
  };
  for (int i = 0; i < 16 && bridge->state != AwdlState::WaitingBssMap; ++i) tick();
  assert(bridge->state == AwdlState::WaitingBssMap);
  tick(kAwdlStepTimeoutMs);
  assert(bridge->state == AwdlState::TeardownBssPeer && bridge->bringupFailures == 1u);
  // Complete teardown back to Off.
  tick(kAwdlStepTimeoutMs);
  tick();
  feedVdevDeleteResp(*bridge, kAwdlVdevId, t * 1000);
  tick();
  assert(bridge->state == AwdlState::Off);

  // WaitingStartResp timeout must fail bringup and enter TeardownPeers (never FinishingUp).
  t += 1200;  // past 1000 ms backoff
  for (int i = 0; i < 16 && bridge->state != AwdlState::WaitingBssMap; ++i) tick();
  assert(bridge->state == AwdlState::WaitingBssMap);
  pushHttPeer(htt, false, kAwdlVdevId, 30, 0x300, 0x1, kAwdlDefaultBssid);
  for (int i = 0; i < 8 && bridge->state != AwdlState::WaitingStartResp; ++i) tick();
  assert(bridge->state == AwdlState::WaitingStartResp);
  tick(kAwdlStepTimeoutMs);
  assert(bridge->state == AwdlState::TeardownPeers && bridge->bringupFailures == 2u);
  // Complete teardown back to Off (also exercises reoqSlotIdx advancing to a fresh REO slot!).
  tick();  // TeardownVdevStop
  tick();  // WaitingTeardownStop
  feedVdevStopped(*bridge, kAwdlVdevId, t * 1000);
  tick();  // TeardownBssPeer
  tick();  // flush
  tick();  // delete
  pushHttPeer(htt, true, kAwdlVdevId, 30, 0, 0, kAwdlDefaultBssid);
  feedPeerDeleteResp(*bridge, kAwdlVdevId, kAwdlDefaultBssid, t * 1000);
  tick();  // TeardownVdevDelete
  tick();  // WaitingTeardownDelete
  feedVdevDeleteResp(*bridge, kAwdlVdevId, t * 1000);
  tick();
  assert(bridge->state == AwdlState::Off && bridge->reoqSlotIdx == 1u);

  // Now bring up cleanly to Running.
  bridge->setDesiredConfig(cfg);  // resets bringupFailures
  for (int i = 0; i < 16 && bridge->state != AwdlState::WaitingBssMap; ++i) tick();
  pushHttPeer(htt, false, kAwdlVdevId, 31, 0x301, 0x2, kAwdlDefaultBssid);
  for (int i = 0; i < 8 && bridge->state != AwdlState::WaitingStartResp; ++i) tick();
  feedVdevStartResp(*bridge, kAwdlVdevId, 0, t * 1000);
  for (int i = 0; i < 8 && bridge->state != AwdlState::Running; ++i) tick();
  assert(bridge->state == AwdlState::Running && bridge->reoqSlotIdx == 2u);

  // Bad RX status must be rejected even while Running; self-echo must be swallowed without incrementing rx_action.
  rxLen = makeMgmtRx(rxEv, sizeof rxEv, kWmiRxStatusBad, peerMac, 0xdeadbeefull);
  assert(!bridge->onWmiEvent(kWmiEvtMgmtRx, rxEv + 4, rxLen - 4, t * 1000, &io));
  assert(!bridge->hwTsfValid && bridge->stats.rx_action == 0u);
  rxLen = makeMgmtRx(rxEv, sizeof rxEv, 0u, selfMac, 0x22223333ull);
  assert(bridge->onWmiEvent(kWmiEvtMgmtRx, rxEv + 4, rxLen - 4, t * 1000, &io));
  assert(bridge->hwTsfValid && bridge->stats.rx_action == 0u && radio.rxActions == 0u);
  rxLen = makeMgmtRx(rxEv, sizeof rxEv, 0u, peerMac, 0x22224444ull);
  assert(bridge->onWmiEvent(kWmiEvtMgmtRx, rxEv + 4, rxLen - 4, t * 1000, &io));
  assert(bridge->stats.rx_action == 1u && radio.rxActions == 1u);

  // Off-channel freq validation and mgmtSeq preservation on failed WMI submit:
  uint8_t shortTlv[98] = {};
  shortTlv[0] = 0xd0u;
  shortTlv[24] = kAwdlActionCategoryVendor;
  shortTlv[25] = 0x00u; shortTlv[26] = 0x17u; shortTlv[27] = 0xf2u; shortTlv[28] = kAwdlActionType;
  shortTlv[29] = kAwdlActionVersion;
  shortTlv[40] = 0x04u;
  shortTlv[41] = 8u;  // Short TLV 0x04 (< 39 B) — bytes at 40+0x20 MUST NOT be overwritten!
  shortTlv[40 + 0x20] = 0x5au;
  shortTlv[40 + 0x21] = 0xa5u;
  const uint16_t seqBefore = bridge->mgmtSeq;
  radio.credits = 0;  // force WMI submit failure
  assert(bridge->enqueueAction(shortTlv, sizeof shortTlv, 2437u));
  tick();
  assert(bridge->mgmtSeq == seqBefore && bridge->actionCount == 1u);  // seq not burned on failed submit
  radio.credits = -1;
  tick();
  assert(bridge->mgmtSeq == uint16_t(seqBefore + 1u) && bridge->actionCount == 0u);
  assert(bridge->lastMgmtTxFreq == 2437u);  // off-channel freq passed verbatim
  assert(bridge->mgmtSlots[0].dma.va[40 + 0x20] == 0x5au && bridge->mgmtSlots[0].dma.va[40 + 0x21] == 0xa5u);

  // Timeout quarantines mgmtSlots[0] (busy=true, orphaned=true) so DMA is not overwritten.
  // Fill slot 1 too, then time out slot 0 and verify slot 0 stays busy until late completion or VDEV_STOPPED.
  const uint32_t slot0Desc = bridge->mgmtSlots[0].descId;
  assert(bridge->enqueueAction(shortTlv, sizeof shortTlv, 5745u));
  tick();
  assert(bridge->mgmtInFlight == 2u && bridge->mgmtSlots[0].busy && bridge->mgmtSlots[1].busy);
  tick(kAwdlMgmtSlotTimeoutMs);
  assert(bridge->mgmtSlots[0].busy && bridge->mgmtSlots[0].orphaned);
  assert(bridge->mgmtSlots[1].busy && bridge->mgmtSlots[1].orphaned);
  assert(bridge->mgmtInFlight == 0u && bridge->stats.tx_action_timeout == 2u);
  // Queueing another action MUST NOT overwrite either orphaned DMA slot!
  assert(bridge->enqueueAction(shortTlv, sizeof shortTlv, 5745u));
  assert(!bridge->hasReadyTx());  // no free action slot
  tick();
  assert(bridge->actionCount == 1u && bridge->mgmtSlots[0].descId == slot0Desc);
  // Late completion for slot 0 safely reclaims it without double-counting tx_action_ok!
  {
    WmiWriter cw;
    uint8_t ev[64] = {};
    wmiBegin(cw, ev, sizeof ev, kWmiEvtMgmtTxCompletion);
    uint8_t *p = wmiStruct(cw, kWmiTagMgmtTxComplEvent, 5);
    wmiPut(p, 0, slot0Desc);
    wmiPut(p, 1, kWmiMgmtTxStatusOk);
    const uint32_t elen = wmiEnd(cw);
    assert(bridge->onWmiEvent(kWmiEvtMgmtTxCompletion, ev + 4, elen - 4, t * 1000, &io));
    assert(!bridge->mgmtSlots[0].busy && !bridge->mgmtSlots[0].orphaned && bridge->stats.tx_action_ok == 0u);
    assert(bridge->mgmtSlots[1].busy && bridge->mgmtSlots[1].orphaned);
  }
  // Verify dataDescSeq wrap skips 0xffff (wraps 0xfffe -> 0xc001).
  bridge->dataDescSeq = kAwdlDescSpan - 1u;  // next = 0x3ffe -> 0xfffe, then next = 1 -> 0xc001
  uint8_t payload[32] = {0x60};
  assert(bridge->enqueueData(peerMac, 0x86ddu, payload, sizeof payload));
  assert(bridge->enqueueData(peerMac, 0x86ddu, payload, sizeof payload));
  bridge->actionCount = 0;  // drain data directly
  tick();
  assert(bridge->mgmtSlots[kAwdlActionSlotCount].descId == 0xfffeu);
  tick();
  assert(bridge->mgmtSlots[kAwdlActionSlotCount + 1].descId == 0xc001u);

  // WaitingSwitchStart timeout enters TeardownPeers (never Running); VDEV_STOPPED reclaims all orphaned slots.
  cfg.master_channel = 44;
  cfg.bw_mhz = 80;
  bridge->setDesiredConfig(cfg);
  for (int i = 0; i < 6 && bridge->state != AwdlState::WaitingSwitchStop; ++i) tick();
  assert(bridge->state == AwdlState::WaitingSwitchStop);
  feedVdevStopped(*bridge, kAwdlVdevId, t * 1000);
  // Confirmed VDEV_STOPPED reclaimed ALL slots (including orphaned slot 1 and data slots)!
  for (uint32_t i = 0; i < kAwdlMgmtBufCount; ++i) assert(!bridge->mgmtSlots[i].busy && !bridge->mgmtSlots[i].orphaned);
  tick();
  assert(bridge->state == AwdlState::WaitingSwitchStart);
  tick(kAwdlStepTimeoutMs);
  assert(bridge->state == AwdlState::TeardownPeers);

  delete bridge;
  std::free(mem);
}

static void testMifTemplateSchedule()
{
  const uint32_t memBytes = 256 * 1024;
  uint8_t *mem = static_cast<uint8_t *>(std::aligned_alloc(4096, memBytes));
  std::memset(mem, 0, memBytes);
  Arena arena;
  arenaInit(arena, mem, 0x94000000ull, memBytes);

  auto *bridge = new WifiAwdlBridge();
  HttRx htt;
  MockRadio radio;
  AwdlBridgeIo io{&radio, MockRadio::sendWmi, MockRadio::onChan,
                  MockRadio::onPeer, nullptr, nullptr, MockRadio::setRxFilter};
  assert(bridge->initDma(arena));
  bridge->setRadioReady(true, 2, 0);

  const uint8_t selfMac[6] = {0x02, 0x41, 0x42, 0x43, 0x44, 0x45};
  piano_wifi_awdl_config cfg{};
  cfg.enabled = 1;
  cfg.master_channel = 149;
  cfg.sync_enabled = 1;
  cfg.bw_mhz = 80;
  macCopy(cfg.self_mac, selfMac);
  macCopy(cfg.bssid, kAwdlDefaultBssid);
  bridge->setDesiredConfig(cfg);

  uint8_t psf[48] = {};
  psf[0] = 0xd0u;
  psf[24] = kAwdlActionCategoryVendor;
  psf[25] = 0x00u; psf[26] = 0x17u; psf[27] = 0xf2u; psf[28] = kAwdlActionType;
  psf[29] = kAwdlActionVersion; psf[30] = kAwdlActionSubtypePsf;
  uint8_t mif[64] = {};
  mif[0] = 0xd0u;
  mif[24] = kAwdlActionCategoryVendor;
  mif[25] = 0x00u; mif[26] = 0x17u; mif[27] = 0xf2u; mif[28] = kAwdlActionType;
  mif[29] = kAwdlActionVersion; mif[30] = kAwdlActionSubtypeMif;
  bridge->setSyncTemplate(psf, sizeof psf, 100);
  bridge->setMifTemplate(mif, sizeof mif, 100);

  uint64_t t = 5000;
  auto tick = [&](uint64_t dt = 1) {
    t += dt;
    radio.wmiPerStep = 0;
    bridge->step(io, t, t * 1000, &htt);
  };
  for (int i = 0; i < 20 && bridge->state != AwdlState::WaitingBssMap; ++i) tick();
  pushHttPeer(htt, false, kAwdlVdevId, 10, 0x100, 0x1, kAwdlDefaultBssid);
  for (int i = 0; i < 10 && bridge->state != AwdlState::WaitingStartResp; ++i) tick();
  feedVdevStartResp(*bridge, kAwdlVdevId, 0, t * 1000);
  for (int i = 0; i < 10 && bridge->state != AwdlState::Running; ++i) tick();
  assert(bridge->state == AwdlState::Running);

  // First turn sends MIF (64 B) and staggers PSF by 50 ms
  tick();
  assert(bridge->lastMgmtTxLen == sizeof mif && bridge->mgmtSlots[0].dma.va[30] == kAwdlActionSubtypeMif);
  // Complete slot 0, advance 50 ms -> PSF (48 B) goes out cleanly interleaved
  {
    WmiWriter cw;
    uint8_t ev[64] = {};
    wmiBegin(cw, ev, sizeof ev, kWmiEvtMgmtTxCompletion);
    uint8_t *p = wmiStruct(cw, kWmiTagMgmtTxComplEvent, 5);
    wmiPut(p, 0, bridge->mgmtSlots[0].descId);
    wmiPut(p, 1, kWmiMgmtTxStatusOk);
    const uint32_t elen = wmiEnd(cw);
    assert(bridge->onWmiEvent(kWmiEvtMgmtTxCompletion, ev + 4, elen - 4, t * 1000, &io));
  }
  tick(50);
  assert(bridge->lastMgmtTxLen == sizeof psf && bridge->mgmtSlots[0].dma.va[30] == kAwdlActionSubtypePsf);
  // Updating MIF triggers immediate re-transmit on next turn (without waiting 100 ms),
  // including a full 2048 B MIF (txScratch must hold PIANO_WIFI_AWDL_MAX_TEMPLATE).
  uint8_t bigMif[PIANO_WIFI_AWDL_MAX_TEMPLATE] = {};
  bigMif[0] = 0xd0u;
  bigMif[24] = kAwdlActionCategoryVendor;
  bigMif[25] = 0x00u; bigMif[26] = 0x17u; bigMif[27] = 0xf2u; bigMif[28] = kAwdlActionType;
  bigMif[29] = kAwdlActionVersion; bigMif[30] = kAwdlActionSubtypeMif;
  bigMif[sizeof(bigMif) - 1] = 0x5au;
  bridge->setMifTemplate(bigMif, sizeof bigMif, 100);
  assert(bridge->hasReadyTx());
  tick(1);
  assert(bridge->lastMgmtTxLen == sizeof bigMif);
  assert(bridge->mgmtSlots[1].dma.va[sizeof(bigMif) - 1] == 0x5au);
  // Clearing MIF stops periodic MIF
  bridge->setMifTemplate(nullptr, 0, 0);
  assert(bridge->mifTemplateLen == 0u);

  delete bridge;
  std::free(mem);
}

static void testUnicastNoAckRetryAndAmsduRx()
{
  void *mem = std::aligned_alloc(4096, 2u << 20);
  assert(mem);
  std::memset(mem, 0, 2u << 20);
  Arena arena{};
  arenaInit(arena, static_cast<uint8_t *>(mem), 0x84000000ull, 2u << 20);

  auto *bridge = new WifiAwdlBridge();
  MockRadio radio;
  HttRx htt;
  uint32_t rxDataCount = 0;
  std::vector<uint32_t> rxDataLens;
  struct RxCtx {
    uint32_t *cnt;
    std::vector<uint32_t> *lens;
  } rxCtx{&rxDataCount, &rxDataLens};

  AwdlBridgeIo io{&radio, MockRadio::sendWmi, MockRadio::onChan, MockRadio::onPeer, nullptr, nullptr,
                  MockRadio::setRxFilter};
  assert(bridge->initDma(arena));
  bridge->setRadioReady(true, 2, 0);

  const uint8_t selfMac[6] = {0x02, 0x51, 0x52, 0x53, 0x54, 0x55};
  const uint8_t peerMac[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x02};
  const uint8_t mcastMac[6] = {0x33, 0x33, 0x00, 0x00, 0x00, 0xfb};
  piano_wifi_awdl_config cfg{};
  cfg.enabled = 1;
  cfg.master_channel = 149;
  cfg.sync_enabled = 1;
  cfg.bw_mhz = 80;
  macCopy(cfg.self_mac, selfMac);
  macCopy(cfg.bssid, kAwdlDefaultBssid);
  bridge->setDesiredConfig(cfg);

  uint64_t t = 8000;
  auto tick = [&](uint64_t dt = 1) {
    t += dt;
    radio.wmiPerStep = 0;
    bridge->step(io, t, t * 1000, &htt);
  };
  for (int i = 0; i < 20 && bridge->state != AwdlState::WaitingBssMap; ++i) tick();
  pushHttPeer(htt, false, kAwdlVdevId, 11, 0x101, 0x1, kAwdlDefaultBssid);
  for (int i = 0; i < 10 && bridge->state != AwdlState::WaitingStartResp; ++i) tick();
  feedVdevStartResp(*bridge, kAwdlVdevId, 0, t * 1000);
  for (int i = 0; i < 10 && bridge->state != AwdlState::Running; ++i) tick();
  assert(bridge->state == AwdlState::Running);

  auto feedCompl = [&](uint32_t descId, uint32_t status, uint64_t evNowMs = 0) {
    WmiWriter cw;
    uint8_t ev[64] = {};
    wmiBegin(cw, ev, sizeof ev, kWmiEvtMgmtTxCompletion);
    uint8_t *p = wmiStruct(cw, kWmiTagMgmtTxComplEvent, 5);
    wmiPut(p, 0, descId);
    wmiPut(p, 1, status);
    const uint32_t elen = wmiEnd(cw);
    assert(bridge->onWmiEvent(kWmiEvtMgmtTxCompletion, ev + 4, elen - 4, (evNowMs ? evNowMs : t) * 1000, &io, evNowMs));
  };

  // 1. Unicast AWDL Data NO_ACK (status=3) schedules retry after 35 ms, sets 802.11 FC Retry bit (0x08),
  //    and succeeds on retry #2 -> tx_data_tqm_ok == 1, tx_data_tqm_err == 0, txDataRetries == 2.
  const uint8_t payload[16] = {0x60, 0x00, 0x00, 0x00, 0x00, 0x08};
  assert(bridge->enqueueData(peerMac, 0x86ddu, payload, sizeof payload));
  tick(1);
  const uint32_t dSlot = kAwdlActionSlotCount;
  assert(bridge->mgmtSlots[dSlot].busy && !bridge->mgmtSlots[dSlot].retryWait);
  assert((bridge->mgmtSlots[dSlot].dma.va[1] & 0x08u) == 0u);  // Initial attempt: Retry bit clear
  const uint32_t d1 = bridge->mgmtSlots[dSlot].descId;
  feedCompl(d1, 3u);  // NO_ACK #1
  assert(bridge->mgmtSlots[dSlot].busy && bridge->mgmtSlots[dSlot].retryWait);
  assert(bridge->dataWmiInFlight == 0u && bridge->stats.tx_data_tqm_err == 0u && bridge->needsFastWake());
  tick(20);  // Before 35 ms backoff -> still waiting
  assert(bridge->mgmtSlots[dSlot].retryWait && bridge->txDataRetries == 0u);
  tick(20);  // At +40 ms >= 35 ms -> resubmitted with Retry bit set and fresh descId
  assert(!bridge->mgmtSlots[dSlot].retryWait && bridge->txDataRetries == 1u);
  assert((bridge->mgmtSlots[dSlot].dma.va[1] & 0x08u) == 0x08u);
  const uint32_t d2 = bridge->mgmtSlots[dSlot].descId;
  assert(d2 != d1);
  feedCompl(d2, 3u);  // NO_ACK #2
  tick(35);
  assert(!bridge->mgmtSlots[dSlot].retryWait && bridge->txDataRetries == 2u);
  const uint32_t d3 = bridge->mgmtSlots[dSlot].descId;
  feedCompl(d3, kWmiMgmtTxStatusOk);  // ACKed on retry #2!
  assert(!bridge->mgmtSlots[dSlot].busy && bridge->stats.tx_data_tqm_ok == 1u && bridge->stats.tx_data_tqm_err == 0u);

  // 2. Unicast exhausting all 3 retries (4 total attempts) frees slot and increments tx_data_tqm_err == 1.
  assert(bridge->enqueueData(peerMac, 0x86ddu, payload, sizeof payload));
  tick(1);
  for (uint32_t attempt = 0; attempt < kAwdlDataMaxRetries; ++attempt) {
    feedCompl(bridge->mgmtSlots[dSlot].descId, 3u);
    assert(bridge->mgmtSlots[dSlot].retryWait);
    tick(kAwdlDataRetryDelayMs);
    assert(!bridge->mgmtSlots[dSlot].retryWait);
  }
  feedCompl(bridge->mgmtSlots[dSlot].descId, 3u);  // Final attempt failed
  assert(!bridge->mgmtSlots[dSlot].busy && bridge->stats.tx_data_tqm_err == 1u);

  // 3. Multicast AWDL Data does NOT retry on NO_ACK.
  assert(bridge->enqueueData(mcastMac, 0x86ddu, payload, sizeof payload));
  tick(1);
  const uint32_t retriesBefore = bridge->txDataRetries;
  feedCompl(bridge->mgmtSlots[dSlot].descId, 3u);
  assert(!bridge->mgmtSlots[dSlot].busy && !bridge->mgmtSlots[dSlot].retryWait);
  assert(bridge->txDataRetries == retriesBefore && bridge->stats.tx_data_tqm_err == 2u);

  // 3b. Transient MCC DISCARD (status=1) retries with current event nowMs (not stale lastStepMs),
  //     and succeeds on retry #1.
  assert(bridge->enqueueData(peerMac, 0x86ddu, payload, sizeof payload));
  tick(1);
  const uint64_t staleStepMs = t;
  // Event arrives 15 ms after lastStepMs: retry deadline must be staleStepMs + 15 + 35 (not staleStepMs + 35).
  feedCompl(bridge->mgmtSlots[dSlot].descId, kWmiMgmtTxStatusDiscard, staleStepMs + 15u);
  assert(bridge->mgmtSlots[dSlot].busy && bridge->mgmtSlots[dSlot].retryWait);
  assert(bridge->mgmtSlots[dSlot].retryAtMs == staleStepMs + 15u + kAwdlDataRetryDelayMs);
  tick(40);  // t = staleStepMs + 40 < staleStepMs + 50 -> still waiting
  assert(bridge->mgmtSlots[dSlot].retryWait && bridge->txDataRetries == retriesBefore);
  tick(10);  // t = staleStepMs + 50 -> resubmitted
  assert(!bridge->mgmtSlots[dSlot].retryWait && bridge->txDataRetries == retriesBefore + 1u);
  feedCompl(bridge->mgmtSlots[dSlot].descId, kWmiMgmtTxStatusOk, t);
  assert(!bridge->mgmtSlots[dSlot].busy && bridge->stats.tx_data_tqm_ok == 2u && bridge->stats.tx_data_tqm_err == 2u);

  // 3c. Non-retryable error status (e.g. status=2 INSPECT or status=4) does not burn 3x35 ms retries.
  const uint32_t retriesAfterDiscard = bridge->txDataRetries;
  assert(bridge->enqueueData(peerMac, 0x86ddu, payload, sizeof payload));
  tick(1);
  feedCompl(bridge->mgmtSlots[dSlot].descId, 2u, t);
  assert(!bridge->mgmtSlots[dSlot].busy && !bridge->mgmtSlots[dSlot].retryWait);
  assert(bridge->txDataRetries == retriesAfterDiscard && bridge->stats.tx_data_tqm_err == 3u);

  // 4. Raw QoS A-MSDU RX delivers both peer subframes (skipping any self-SA subframe) and counts rxAmsduSubframes.
  AwdlBridgeIo rxIo = io;
  rxIo.ctx = &rxCtx;
  rxIo.onRxData = [](void *c, const piano_wifi_awdl_rx_data *, const uint8_t *, uint32_t len) {
    auto *rc = static_cast<RxCtx *>(c);
    ++(*rc->cnt);
    rc->lens->push_back(len);
  };
  {
    std::vector<uint8_t> mpdu(26u, 0u);
    mpdu[0] = 0x88u;
    macCopy(mpdu.data() + 4, selfMac);
    macCopy(mpdu.data() + 10, peerMac);
    macCopy(mpdu.data() + 16, kAwdlDefaultBssid);
    mpdu[24] = 0x80u;  // A-MSDU Present
    auto appendSub = [&](const uint8_t sa[6], uint16_t pLen, bool pad) {
      const uint16_t subLen = uint16_t(kAwdlSnapAndDataBytes + pLen);
      const size_t st = mpdu.size();
      mpdu.resize(st + 14u + subLen, 0x55u);
      macCopy(mpdu.data() + st, selfMac);
      macCopy(mpdu.data() + st + 6, sa);
      mpdu[st + 12] = uint8_t(subLen >> 8);
      mpdu[st + 13] = uint8_t(subLen & 0xffu);
      std::memcpy(mpdu.data() + st + 14u, kAwdlAppleSnap, sizeof(kAwdlAppleSnap));
      mpdu[st + 22u] = 0x03u;
      mpdu[st + 23u] = 0x04u;
      mpdu[st + 28u] = 0x86u;
      mpdu[st + 29u] = 0xddu;
      if (pad) {
        const size_t pad4 = (4u - ((14u + subLen) & 3u)) & 3u;
        mpdu.resize(mpdu.size() + pad4, 0u);
      }
    };
    appendSub(peerMac, 40u, true);
    appendSub(selfMac, 20u, true);   // Self-originated subframe must be filtered
    appendSub(peerMac, 88u, false);
    mpdu.resize(mpdu.size() + 4u, 0x00u);  // FCS
    DpRxMeta rm;
    rm.decap = kRxDecapRaw;
    assert(bridge->onRxData(rxIo, rm, mpdu.data(), uint32_t(mpdu.size())));
    assert(rxDataCount == 2u && rxDataLens.size() == 2u && rxDataLens[0] == 40u && rxDataLens[1] == 88u);
    assert(bridge->rxAmsduSubframes == 2u && bridge->stats.rx_data == 2u);
  }

  // 5. Leaving Running cancels any slot in retryWait cleanly.
  assert(bridge->enqueueData(peerMac, 0x86ddu, payload, sizeof payload));
  tick(1);
  feedCompl(bridge->mgmtSlots[dSlot].descId, 3u);
  assert(bridge->mgmtSlots[dSlot].busy && bridge->mgmtSlots[dSlot].retryWait);
  bridge->beginShutdown(t + 1, 200u);
  assert(!bridge->mgmtSlots[dSlot].busy && !bridge->mgmtSlots[dSlot].retryWait);
  assert(bridge->stats.tx_data_tqm_err == 4u);
  // Subsequent beginShutdown with looser default timeout must preserve the tighter 200 ms suspend budget.
  bridge->beginShutdown(t + 1, kAwdlStepTimeoutMs);
  assert(bridge->shutdownStepTimeoutMs == 200u);
  // Bounded fast-shutdown step timeout (200 ms) completes unresponsive teardown inside power-hook budget.
  for (int i = 0; i < 10 && bridge->state != AwdlState::Off; ++i) tick(200);
  assert(bridge->state == AwdlState::Off);

  delete bridge;
  std::free(mem);
}

static void testWaveZ84Icmpv6SleepQuiesceAndBlindBreathSync()
{
  // 1. ICMPv6 NDP/MLD wake protection predicate (Ethernet II + payload form).
  const uint8_t selfMac[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x01};
  const uint8_t peerMac[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x02};
  auto makeIp6Eth = [&](uint8_t nextHdr, uint8_t icmpType, uint16_t plen) {
    std::vector<uint8_t> eth(14u + 40u + 8u, 0u);
    macCopy(eth.data(), peerMac);
    macCopy(eth.data() + 6, selfMac);
    eth[12] = 0x86u;
    eth[13] = 0xddu;
    eth[14] = 0x60u;
    eth[14 + 4] = uint8_t(plen >> 8);
    eth[14 + 5] = uint8_t(plen & 0xffu);
    eth[14 + 6] = nextHdr;
    eth[14 + 40] = icmpType;
    return eth;
  };
  for (uint8_t ndpType : {130u, 131u, 133u, 134u, 135u, 136u, 143u}) {
    auto f = makeIp6Eth(58u, ndpType, 8u);
    assert(AwdlCoexPolicy::isBackgroundIcmpv6NdpMld(f.data(), uint32_t(f.size())));
    assert(AwdlCoexPolicy::isBackgroundIcmpv6NdpMldPayload(0x86ddu, f.data() + 14u, uint32_t(f.size() - 14u)));
    assert(!AwdlCoexPolicy::isActiveIpv6UnicastSession(f.data(), uint32_t(f.size()), peerMac, true));
  }
  for (uint8_t echoType : {128u, 129u}) {
    auto f = makeIp6Eth(58u, echoType, 8u);
    assert(!AwdlCoexPolicy::isBackgroundIcmpv6NdpMld(f.data(), uint32_t(f.size())));
    assert(!AwdlCoexPolicy::isBackgroundIcmpv6NdpMldPayload(0x86ddu, f.data() + 14u, uint32_t(f.size() - 14u)));
    assert(AwdlCoexPolicy::isActiveIpv6UnicastSession(f.data(), uint32_t(f.size()), peerMac, true));
  }
  {
    auto tcp = makeIp6Eth(6u, 0u, 20u);
    assert(!AwdlCoexPolicy::isBackgroundIcmpv6NdpMld(tcp.data(), uint32_t(tcp.size())));
    assert(AwdlCoexPolicy::isActiveIpv6UnicastSession(tcp.data(), uint32_t(tcp.size()), peerMac, true));
  }

  // Bring up WifiAwdlBridge on blind channel 36 (5180 MHz, non-social) to test NDP filter, 4.5s breath-sync, and <45ms quiesce.
  uint8_t *mem = static_cast<uint8_t *>(std::calloc(1, 2u * 1024u * 1024u));
  Arena arena{mem, 0x20000000ull, 2u * 1024u * 1024u, 0};
  auto *bridge = new WifiAwdlBridge();
  assert(bridge->initDma(arena));
  bridge->setRadioReady(true, 2u, kWmiPdevIdSoc);
  std::vector<uint32_t> sentCmds;
  AwdlBridgeIo io{};
  io.ctx = &sentCmds;
  io.sendWmi = [](void *c, const uint8_t *b, uint32_t len) -> int {
    static_cast<std::vector<uint32_t> *>(c)->push_back(len >= 4 ? (wmiGet(b, 0) & kWmiCmdIdMask) : 0u);
    return 1;
  };
  piano_wifi_awdl_config cfg{};
  cfg.enabled = 1;
  cfg.sync_enabled = 1;
  cfg.master_channel = 36;  // Blind channel 5180 MHz (not 6/44/149)
  cfg.bw_mhz = 80;
  macCopy(cfg.self_mac, selfMac);
  macCopy(cfg.bssid, kAwdlDefaultBssid);
  bridge->setDesiredConfig(cfg);

  HttRx htt;
  uint64_t t = 1000;
  auto tick = [&](uint64_t dt) {
    t += dt;
    bridge->step(io, t, t * 1000ull, &htt);
  };
  // Complete bringup to Running on ch 36 (5180 MHz).
  for (int i = 0; i < 12; ++i) tick(1);
  assert(bridge->state == AwdlState::WaitingBssMap);
  {
    HttPeerMap &pm = htt.peer[htt.peerEvents % kHttPeerMapsKept];
    pm = HttPeerMap{};
    pm.vdevId = kAwdlVdevId;
    pm.peerId = 5u;
    macCopy(pm.mac, kAwdlDefaultBssid);
    ++htt.peerEvents;
  }
  for (int i = 0; i < 5; ++i) tick(1);
  assert(bridge->state == AwdlState::WaitingStartResp);
  feedVdevStartResp(*bridge, kAwdlVdevId, kWmiVdevStartOk, t * 1000ull);
  for (int i = 0; i < 5; ++i) tick(1);
  assert(bridge->state == AwdlState::Running && bridge->activeFreq == 5180u && bridge->activeChannel == 36u);

  // 2. Background ICMPv6 Neighbor Solicitation (type 135) increments icmpv6NdpMldIgnored without arming activeDataUntilMs.
  auto nsEth = makeIp6Eth(58u, 135u, 8u);
  assert(bridge->enqueueData(peerMac, 0x86ddu, nsEth.data() + 14u, uint32_t(nsEth.size() - 14u), t));
  assert(bridge->icmpv6NdpMldIgnored == 1u && bridge->activeDataUntilMs == 0u);
  auto echoEth = makeIp6Eth(58u, 128u, 8u);
  assert(bridge->enqueueData(peerMac, 0x86ddu, echoEth.data() + 14u, uint32_t(echoEth.size() - 14u), t));
  assert(bridge->icmpv6NdpMldIgnored == 1u && bridge->activeDataUntilMs == t + kAwdlActivePeerBoostMs);

  // 3. 4.5 s blind-channel stall -> 250 ms social channel breath-sync (ch 36 -> ch 44 -> ch 36).
  tick(1);  // ensures blindChanEnteredMs is latched
  const uint64_t blindStart = bridge->blindChanEnteredMs;
  assert(blindStart > 0u && blindStart <= t && !bridge->breathSyncActive);
  tick((blindStart + kAwdlBlindChanStallMs - 1u) - t);
  assert(!bridge->breathSyncActive && bridge->state == AwdlState::Running);
  tick(1);  // hits 4500 ms without mgmt RX -> enters social breath-sync on ch 44 (5220 MHz)
  assert(bridge->breathSyncActive && bridge->breathSyncCount == 1u);
  assert(bridge->activeChannel == 44u && bridge->activeFreq == 5220u);
  assert(bridge->state == AwdlState::SwitchingDown);
  // Complete channel switch to social ch 44.
  tick(1);
  tick(1);
  assert(bridge->state == AwdlState::WaitingSwitchStop);
  feedVdevStopped(*bridge, kAwdlVdevId, t * 1000ull);
  tick(1);
  assert(bridge->state == AwdlState::WaitingSwitchStart);
  feedVdevStartResp(*bridge, kAwdlVdevId, kWmiVdevStartOk, t * 1000ull);
  tick(1);
  assert(bridge->state == AwdlState::Running && bridge->breathSyncActive && bridge->activeChannel == 44u);
  // After 250 ms social pause elapses, bridge switches back to ch 36 (5180 MHz).
  tick(kAwdlBlindChanPauseMs);
  assert(!bridge->breathSyncActive && bridge->activeChannel == 36u && bridge->activeFreq == 5180u);
  assert(bridge->state == AwdlState::SwitchingDown);
  tick(1);
  tick(1);
  feedVdevStopped(*bridge, kAwdlVdevId, t * 1000ull);
  tick(1);
  feedVdevStartResp(*bridge, kAwdlVdevId, kWmiVdevStartOk, t * 1000ull);
  tick(1);
  assert(bridge->state == AwdlState::Running && bridge->activeChannel == 36u);

  // 4. Synchronous <45 ms sleep quiesce: unresponsive FW is forced to Off by t + 45 ms.
  const uint64_t sleepStart = t;
  bridge->beginSleepQuiesce(sleepStart);
  assert(bridge->urgentQuiesce && bridge->shutdownStepTimeoutMs == kAwdlSleepQuiesceStepMs);
  while (bridge->state != AwdlState::Off && (t - sleepStart) < 100u) tick(5);
  assert(bridge->state == AwdlState::Off);
  assert((t - sleepStart) <= kAwdlSleepQuiesceBudgetMs);
  assert(bridge->quiesceTimeouts >= 1u);

  delete bridge;
  std::free(mem);
}

}  // namespace

int main()
{
  testFullLifecycleAndData();
  testRxFilterRetryAndTeardownTimeouts();
  testTwoCreditHtcBudget();
  testAuditSafetyGuards();
  testMifTemplateSchedule();
  testUnicastNoAckRetryAndAmsduRx();
  testWaveZ84Icmpv6SleepQuiesceAndBlindBreathSync();
  std::puts("awdl_bridge_host: bringup, TSF/2048B MIF stamping, peer WMI data TX/retry, A-MSDU RX, RX filter retry, timeouts, audit guards, z84 NDP/breath-sync/<45ms quiesce, and teardown PASS");
  return 0;
}
