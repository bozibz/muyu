// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for WifiNameScan.h (active directed-probe scan state machine across 5 GHz
// then 2.4 GHz, multi-SSID WMI start-scan encoding, LiveAsks coalescing, and WifiApple80211
// ScanAsk / scanAskProbes parsing for SCAN_REQ and SCAN_REQ_MULTIPLE).
#include <cstdio>
#include <cstring>
#include "WifiNameScan.h"
#include "WifiApple80211.h"

using namespace pianowifi;

static int gFailures = 0;

#define CHECK(cond)                                                                         \
  do {                                                                                      \
    if (!(cond)) {                                                                          \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                  \
      ++gFailures;                                                                          \
    }                                                                                       \
  } while (0)

static ChanList makeDualBandChans()
{
  ChanList c;
  // Active 2.4 GHz (ch 1, 6), passive 2.4 GHz (ch 12), active 5 GHz (ch 36, 149), passive/radar 5 GHz (ch 52)
  const uint32_t freqs[] = {2412, 2437, 2467, 5180, 5260, 5745};
  const uint32_t infos[] = {0, 0, kWmiChanInfoPassive, 0, kWmiChanInfoPassive, 0};
  c.count = 6;
  for (uint32_t i = 0; i < c.count; ++i) {
    c.entry[i].freq = freqs[i];
    c.entry[i].info = infos[i];
  }
  return c;
}

static void testNameScan5Then24()
{
  const ChanList chans = makeDualBandChans();
  NameScan n;
  uint8_t ssids[3][kSsidMax] = {};
  uint8_t lens[3] = {6, 0, 7};   // middle empty SSID must be skipped
  std::memcpy(ssids[0], "Hidden", 6);
  std::memcpy(ssids[2], "CorpNet", 7);

  nameScanBegin(n, ssids, lens, 3);
  CHECK(nameScanActive(n) && n.nameCount == 2 && n.kind == 1);

  // Step 1: 5 GHz active directed probe (only active 5 GHz channels: 5180, 5745)
  WmiScanRequest req;
  CHECK(nameScanRun(n, &chans, 0, 1000, 100, req) == kNameScanSend);
  CHECK(!req.passive && req.scanId == kNameScanId);
  CHECK(req.channelCount == 2 && req.channels[0] == 5180 && req.channels[1] == 5745);
  CHECK(req.ssidCount == 2 && req.ssids == n.names);
  CHECK(req.extraIe == stadetail::kProbeIes5 && req.extraIeLength == sizeof(stadetail::kProbeIes5));

  // Verify WMI start-scan encodes both SSIDs cleanly.
  uint8_t cmdBuf[1024] = {};
  WmiWriter w;
  const uint32_t cmdLen = wmiBuildStartScan(w, cmdBuf, sizeof cmdBuf, req);
  CHECK(cmdLen > 0);
  uint32_t fixedLen = 0;
  const uint8_t *fixed = wmiFind(cmdBuf + 4, cmdLen - 4, kWmiTagStartScanCmd, &fixedLen);
  CHECK(fixed && wmiGet(fixed, 0) == kNameScanId && wmiGet(fixed, 18) == 2u);

  nameScanSent(n, req, 100);
  CHECK(nameScanRun(n, &chans, 0, 1000, 500, req) == kNameScanWait);

  // Stale scanId event is consumed as ours (returns true) without completing current scan.
  WmiScanEvent ev;
  ev.scanId = kNameScanId + 1;
  ev.type = kWmiScanEvCompleted;
  CHECK(nameScanEvent(n, ev) && !n.done);

  // Unrelated scanId (e.g. background scan) returns false.
  ev.scanId = kBgScanId;
  CHECK(!nameScanEvent(n, ev));

  // Matching scanId completes 5 GHz band.
  ev.scanId = kNameScanId;
  ev.type = kWmiScanEvCompleted;
  CHECK(nameScanEvent(n, ev) && n.done && n.ran == 1);

  // Step 2: 2.4 GHz active directed probe (only active 2.4 GHz channels: 2412, 2437), alternating scanId.
  CHECK(nameScanRun(n, &chans, 0, 1000, 600, req) == kNameScanSend);
  CHECK(!req.passive && req.scanId == kNameScanId + 1);
  CHECK(req.channelCount == 2 && req.channels[0] == 2412 && req.channels[1] == 2437);
  CHECK(req.extraIe == kProbeIes24 && req.extraIeLength == sizeof(kProbeIes24));
  nameScanSent(n, req, 600);

  ev.scanId = kNameScanId + 1;
  ev.type = kWmiScanEvCompleted;
  CHECK(nameScanEvent(n, ev) && n.done && n.ran == 2);

  // Step 3: Done, state wiped and idle.
  CHECK(nameScanRun(n, &chans, 0, 1000, 700, req) == kNameScanOver);
  CHECK(!nameScanActive(n) && n.nameCount == 0 && n.ran == 2 && n.refused == 0 && n.late == 0);
  CHECK(n.names[0].bytes[0] == 0 && n.names[1].bytes[0] == 0);
}

static void testNameScanSingleBandTimeoutAndRefusal()
{
  // 2.4 GHz-only channel list skips 5 GHz cleanly.
  ChanList only24;
  only24.count = 1;
  only24.entry[0].freq = 2412;
  only24.entry[0].info = 0;

  NameScan n;
  uint8_t ssids[1][kSsidMax] = {};
  uint8_t lens[1] = {4};
  std::memcpy(ssids[0], "Solo", 4);
  nameScanBegin(n, ssids, lens, 1);

  WmiScanRequest req;
  CHECK(nameScanRun(n, &only24, 0, 300, 1000, req) == kNameScanSend);
  CHECK(n.kind == 2 && req.channelCount == 1 && req.channels[0] == 2412);
  nameScanSent(n, req, 1000);
  // Timeout after 300 ms -> counted as late and finishes.
  CHECK(nameScanRun(n, &only24, 0, 300, 1300, req) == kNameScanWait);
  CHECK(nameScanRun(n, &only24, 0, 300, 1301, req) == kNameScanOver);
  CHECK(n.late == 1 && n.ran == 0);

  // Start-failed on 5 GHz + transport refusal on 2.4 GHz.
  const ChanList dual = makeDualBandChans();
  nameScanBegin(n, ssids, lens, 1);
  CHECK(nameScanRun(n, &dual, 0, 1000, 2000, req) == kNameScanSend && n.kind == 1);
  nameScanSent(n, req, 2000);
  WmiScanEvent ev;
  ev.scanId = req.scanId;
  ev.type = kWmiScanEvStartFailed;
  CHECK(nameScanEvent(n, ev) && n.done && n.refused == 1);
  CHECK(nameScanRun(n, &dual, 0, 1000, 2100, req) == kNameScanSend && n.kind == 2);
  nameScanNotSent(n);
  CHECK(nameScanRun(n, &dual, 0, 1000, 2100, req) == kNameScanOver && n.refused == 2 && n.ran == 0);
}

static void testLiveAsksAndAppleScanAsk()
{
  LiveAsks a;
  uint8_t n1[1][kSsidMax] = {}, n2[2][kSsidMax] = {};
  uint8_t l1[1] = {5}, l2[2] = {5, 6};
  std::memcpy(n1[0], "Alpha", 5);
  std::memcpy(n2[0], "Alpha", 5);   // duplicate must coalesce
  std::memcpy(n2[1], "Beta99", 6);

  const uint32_t s1 = liveAskAdd(a, n1, l1, 1);
  const uint32_t s2 = liveAskAdd(a, n2, l2, 2);
  CHECK(s1 == 1 && s2 == 2 && a.count == 2);

  uint8_t outNames[kScanNamesMax][kSsidMax] = {};
  uint8_t outLens[kScanNamesMax] = {};
  uint32_t outCount = 0, outSerial = 0;

  // Blocked while background scan is running.
  CHECK(liveAskTake(a, true, true, false, outNames, outLens, outCount, outSerial) == kLiveIdle);
  // Taken once radio is free.
  CHECK(liveAskTake(a, true, false, false, outNames, outLens, outCount, outSerial) == kLiveNames);
  CHECK(outCount == 2 && outSerial == 2 && outLens[0] == 5 && outLens[1] == 6);
  CHECK(a.count == 0);

  // Broadcast ask arriving while name scan is active rides the name scan.
  const uint32_t s3 = liveAskAdd(a, nullptr, nullptr, 0);
  CHECK(s3 == 3);
  CHECK(liveAskTake(a, true, false, true, outNames, outLens, outCount, outSerial) == kLiveRideScan);
  CHECK(liveAskScanEnded(a, outSerial, true) == 3 && a.answered == 3 && a.result == 0);

  // Busy radio ends pending ask with EBUSY.
  const uint32_t s4 = liveAskAdd(a, n1, l1, 1);
  CHECK(s4 == 4);
  CHECK(liveAskTake(a, false, false, false, outNames, outLens, outCount, outSerial) == kLiveBusy);
  CHECK(a.answered == 4 && a.result == kLiveBusyError);

  // Test WifiApple80211 ScanAsk / scanAskProbes on SCAN_REQ_MULTIPLE.
  a80211::State st;
  st.power = true;
  st.scan.count = 1;
  st.scan.bss[0].hidden = false;
  st.scan.bss[0].ssidLength = 5;
  std::memcpy(st.scan.bss[0].ssid, "Known", 5);

  uint8_t multiBuf[0x220] = {};
  auto put32 = [&](uint32_t off, uint32_t v) {
    multiBuf[off] = uint8_t(v);
    multiBuf[off + 1] = uint8_t(v >> 8);
    multiBuf[off + 2] = uint8_t(v >> 16);
    multiBuf[off + 3] = uint8_t(v >> 24);
  };
  put32(a80211::kScanMultiCountAt, 2);
  // Entry 0: "Known" (already in scan list -> should NOT be probed)
  put32(a80211::kScanMultiEntriesAt + 4, 5);
  std::memcpy(multiBuf + a80211::kScanMultiEntriesAt + 8, "Known", 5);
  // Entry 1: "Secret" (missing from scan list -> MUST be probed)
  put32(a80211::kScanMultiEntriesAt + a80211::kScanMultiEntryBytes + 4, 6);
  std::memcpy(multiBuf + a80211::kScanMultiEntriesAt + a80211::kScanMultiEntryBytes + 8, "Secret", 6);
  put32(a80211::kScanMultiTypeAt, 1);   // active scan (not cached=3)

  a80211::Req rq{};
  rq.type = a80211::kScanReqMultiple;
  rq.length = sizeof multiBuf;
  rq.data = reinterpret_cast<uint64_t>(multiBuf);
  a80211::UserIo io{};
  io.copyIn = [](void *, uint64_t from, void *to, uint32_t n) -> int {
    std::memcpy(to, reinterpret_cast<const void *>(from), n);
    return 0;
  };
  uint8_t scratch[a80211::kScratchBytes] = {};
  a80211::ScanAsk ask, probe;
  a80211::scanReqInfo(rq, io, ask, scratch);
  CHECK(ask.nameCount == 2 && ask.scanType == 1);
  CHECK(a80211::scanAskProbes(st, ask, probe) == 1);
  CHECK(probe.nameCount == 1 && probe.nameLength[0] == 6 && std::memcmp(probe.names[0], "Secret", 6) == 0);
  // Cached scan type (3) must never trigger active probes.
  ask.scanType = a80211::kScanTypeCached;
  CHECK(a80211::scanAskProbes(st, ask, probe) == 0);
  a80211::scanAskWipe(ask);
  CHECK(ask.nameCount == 0 && ask.names[0][0] == 0);
}

int main()
{
  testNameScan5Then24();
  testNameScanSingleBandTimeoutAndRefusal();
  testLiveAsksAndAppleScanAsk();
  if (gFailures) {
    std::printf("name_scan_host: %d check(s) failed\n", gFailures);
    return 1;
  }
  std::printf("name_scan_host: all passed\n");
  return 0;
}
