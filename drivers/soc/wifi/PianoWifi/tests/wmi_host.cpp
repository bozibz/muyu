// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PianoWifi level 6: the copy engine (WifiCe.h), the host transport (WifiHtc.h), the firmware's message interface
// (WifiWmi.h) and the ladder that drives all three (WifiLink.h). What it holds the code to:
//   the copy engine: the rings and buffers out of the arena; the registers the driver programs (base and size, the descriptor
//             size, where the chip writes its own pointer, the largest buffer of a destination ring, the enable bit) read back
//             from a model of the chip's register space; a message sent and the completion that frees its buffer; a buffer
//             filled by the chip and the status entry that reports it; the one element a ring always leaves free; the rings
//             disabled by the teardown;
//   the transport: the firmware's ready message, a service connected and the endpoint its answer gives, set-up complete, the
//             credit accounting (a command costs credits, the firmware gives them back in a trailer), a refused service, a
//             header that does not fit its buffer, a trailer that does not fit its message;
//   the message interface: the initialisation command's TLVs (the fixed structure, the 83-word resource configuration with this
//             chip's own values, the empty memory-chunk array), the chip's capability and ready events, a station virtual
//             device with its two stream entries, a passive scan request (channel list, dwell times, the passive flag), the
//             scan's events and its management frames;
//   the scan list: a beacon's name and address, a hidden network, a probe answer, the same network twice (the stronger signal
//             kept), a frame that is not a scan result, a truncated frame, more networks than the list holds, and the masked
//             form of an address for a log line;
//   the faults: a firmware that refuses the service, one that asks for memory this level does not hand out, a scan that never
//             starts (the step times out), a scan that starts and never ends (the results stand and the teardown runs), an
//             event in the wrong step, and the teardown of a ladder that is given up on.
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. wmi_host.cpp -o /tmp/wmi_host && /tmp/wmi_host
#include "WifiLink.h"
#include "WifiSta.h"
#include "WifiWlfw.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace pianowifi;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static constexpr uint64_t kBusBase = 0x20000000;        // the window's bus address, as piano-wifi-iova=1 gives it
static constexpr uint32_t kWindowBytes = 64u << 20;

static uint32_t get32(const uint8_t *at)
{
  uint32_t v = 0;
  for (unsigned i = 0; i < 4; ++i) v |= uint32_t(at[i]) << (8 * i);
  return v;
}
static void put32(uint8_t *at, uint32_t v)
{
  for (unsigned i = 0; i < 4; ++i) at[i] = uint8_t(v >> (8 * i));
}

// ======================================================================== the chip: its register space and its copy engine
struct Device {
  std::vector<uint8_t> memory;                  // the DMA window as the chip sees it
  std::map<uint32_t, uint32_t> regs;            // the chip's register space above the window's start
  unsigned writes = 0, reads = 0;
  std::vector<std::pair<uint8_t, std::vector<uint8_t>>> toHost;   // (pipe, message) the firmware wants to send
  std::vector<std::pair<uint8_t, std::vector<uint8_t>>> fromHost; // what it has taken from the host
  bool stalled = false;                         // a chip that takes nothing (for the timeout tests)

  Device() : memory(kWindowBytes, 0) {}

  uint8_t *at(uint64_t bus, uint32_t bytes)
  {
    if (bus < kBusBase || bus + bytes > kBusBase + memory.size()) return nullptr;
    return memory.data() + (bus - kBusBase);
  }
  static uint32_t read(void *ctx, uint32_t address)
  {
    Device &d = *static_cast<Device *>(ctx);
    ++d.reads;
    return d.regs.count(address) ? d.regs[address] : 0;
  }
  static void write(void *ctx, uint32_t address, uint32_t value)
  {
    Device &d = *static_cast<Device *>(ctx);
    ++d.writes;
    d.regs[address] = value;
  }
  ChipIo io() { return ChipIo{this, &Device::read, &Device::write}; }

  // ---- one ring as the chip reads its registers ----
  struct Ring {
    uint64_t base = 0, pointer = 0;
    uint32_t entries = 0, words = 0, r2 = 0, ringId = 0;
    bool enabled = false;
    uint32_t own = 0;                           // the chip's own slot
  };
  Ring ring(uint32_t r0, uint32_t r2, bool hostProduces)
  {
    Ring r;
    const uint32_t msb = regs.count(r0 + kRingBaseMsb) ? regs[r0 + kRingBaseMsb] : 0;
    r.base = uint64_t(regs.count(r0) ? regs[r0] : 0) | uint64_t(msb & kRingBaseMsbAddrHi) << 32;
    const uint32_t sizeWords = (msb >> kRingBaseMsbSizeShift) & kRingBaseMsbSizeMask;
    const uint32_t id = regs.count(r0 + kRingId) ? regs[r0 + kRingId] : 0;
    r.words = id & kRingIdEntrySizeMask;
    r.ringId = (id >> kRingIdRingIdShift) & 0xffu;
    r.entries = r.words ? sizeWords / r.words : 0;
    const uint32_t lo = hostProduces ? kSrcRingTpAddrLo : kDstRingHpAddrLo;
    const uint32_t hi = hostProduces ? kSrcRingTpAddrHi : kDstRingHpAddrHi;
    r.pointer = uint64_t(regs.count(r0 + lo) ? regs[r0 + lo] : 0) | uint64_t(regs.count(r0 + hi) ? regs[r0 + hi] : 0) << 32;
    r.enabled = (regs.count(r0 + kRingMisc) ? regs[r0 + kRingMisc] : 0) & kRingMiscEnable;
    r.r2 = r2;
    return r;
  }
  uint32_t hostSlot(const Ring &r, uint32_t r2) { return r.words && regs.count(r2) ? (regs[r2] / r.words) % (r.entries ? r.entries : 1) : 0; }
  void putPointer(const Ring &r, uint32_t slot)
  {
    uint8_t *p = at(r.pointer, 4);
    if (p) put32(p, slot * r.words);
  }

  // What the chip does between two polls of the driver: take what the host put on the source rings, fill buffers with what the
  // firmware wants to send, and report each one in the destination-status ring.
  std::map<uint8_t, uint32_t> srcOwn, dstOwn, statusOwn;
  void run()
  {
    if (stalled) return;
    for (const CeHostPipe &want : kCeHostPipes) {
      const uint32_t srcUnit = kUnitCe0Src + want.pipe * kCeUnitStride;
      const uint32_t dstUnit = kUnitCe0Dst + want.pipe * kCeUnitStride;
      if (want.srcEntries) {
        Ring src = ring(srcUnit, srcUnit + kCeR2Hp, true);
        src.own = srcOwn[want.pipe];
        if (src.enabled && src.entries) {
          const uint32_t host = hostSlot(src, src.r2);
          while (src.own != host) {
            const uint8_t *desc = at(src.base + uint64_t(src.own) * src.words * 4, src.words * 4);
            if (desc) {
              const uint64_t address = uint64_t(get32(desc)) | uint64_t(get32(desc + 4) & kCeDescAddrHiMask) << 32;
              const uint32_t length = (get32(desc + 4) >> kCeDescLenShift) & kCeDescLenMask;
              const uint8_t *payload = at(address, length);
              if (payload) fromHost.push_back({want.pipe, std::vector<uint8_t>(payload, payload + length)});
            }
            src.own = (src.own + 1) % src.entries;
            srcOwn[want.pipe] = src.own;
            putPointer(src, src.own);
          }
        }
      }
      if (!want.dstEntries) continue;
      Ring dst = ring(dstUnit, dstUnit + kCeR2Hp, true);
      Ring status = ring(dstUnit + kCeStatusRingBase, dstUnit + kCeStatusR2Hp, false);
      dst.own = dstOwn[want.pipe];
      status.own = statusOwn[want.pipe];
      if (!dst.enabled || !status.enabled || !dst.entries) continue;
      const uint32_t hostDst = hostSlot(dst, dst.r2);
      while (!toHost.empty() && dst.own != hostDst) {
        if (toHost.front().first != want.pipe) break;
        const uint8_t *desc = at(dst.base + uint64_t(dst.own) * dst.words * 4, dst.words * 4);
        if (!desc) break;
        const uint64_t address = uint64_t(get32(desc)) | uint64_t(get32(desc + 4) & kCeDescAddrHiMask) << 32;
        std::vector<uint8_t> message = toHost.front().second;
        if (message.size() > want.bufferBytes) break;
        uint8_t *buffer = at(address, uint32_t(message.size()));
        if (!buffer) break;
        std::memcpy(buffer, message.data(), message.size());
        toHost.erase(toHost.begin());
        dst.own = (dst.own + 1) % dst.entries;
        dstOwn[want.pipe] = dst.own;
        putPointer(dst, dst.own);
        uint8_t *entry = at(status.base + uint64_t(status.own) * status.words * 4, status.words * 4);
        if (entry) {
          std::memset(entry, 0, status.words * 4);
          put32(entry, uint32_t(message.size()) << kCeStatusLenShift);
          put32(entry + 12, 0);
        }
        status.own = (status.own + 1) % status.entries;
        statusOwn[want.pipe] = status.own;
        putPointer(status, status.own);
      }
    }
  }
};

// ==================================================================================== the firmware above the copy engine
struct Firmware {
  Device *device = nullptr;
  uint32_t credits = 4, creditSize = 1024, endpoints = 8;
  uint8_t wmiEndpoint = 2;
  uint8_t mac[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x02};
  uint8_t extraMac[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x03};
  uint32_t extraMacs = 0;              // how many addresses the array behind the ready event carries
  // what it has seen, and what it checks
  bool readySent = false, connectSeen = false, setupSeen = false, initSeen = false, vdevSeen = false, scanSeen = false,
       stopSeen = false, deleteSeen = false;
  // the radio's set-up (P22): the hardware mode, the parameters and the channel list
  bool hwModeSeen = false, chanListSeen = false, answerHwMode = true, sendReg = true, regExtended = false, macConfigSeen = false;
  // The domain it is in, and what it does with a country asked for: an event of that country's domain, a refusal with
  // refuseCountry's status (its domain kept), or nothing at all; every country asked, in order
  char regCountry[3] = {'C', 'N', 0};
  bool answerCountry = true;
  uint32_t refuseCountry = 0, chanLists = 0;
  std::vector<std::string> countriesAsked;
  uint32_t hwModeIndex = 0, hwModePdev = 0, hwModeBands = 0, hwModeStatus = 0;
  uint32_t paramsSeen = 0, chanListCount = 0, chanListFlags = 0, chanListPdev = 0;
  std::vector<std::pair<uint32_t, uint32_t>> params;     // (parameter, value) in the order they arrived
  std::vector<std::pair<uint32_t, uint32_t>> chanEntries;   // (frequency, information word)
  std::vector<uint32_t> commandOrder;                    // every command identifier, in order
  std::vector<std::pair<uint32_t, uint32_t>> vdevParams;  // level 7's device parameters (the hand-off test)
  uint32_t initWords = 0, scanChannels = 0, scanFlags = 0, scanBssids = 0, scanSsids = 0, vdevStreams = 0, vdevType = 0;
  std::vector<uint32_t> channelList;
  uint8_t vdevMac[6] = {};
  uint32_t cfg[kWmiResourceConfigWords] = {};
  uint32_t wmiConnectAlloc = 0;
  uint32_t fwAbi[6] = {}, initAbi[6] = {};
  bool initHwModeSeen = false;
  uint32_t initHwMode = 0;
  std::vector<WmiBandToMac> initBands;
  uint32_t createNss[2] = {};
  bool sendFullExt = false, sendServiceAvail = true, sendPdevService = false;
  uint32_t baseW19 = 2;  // bit 77 announces EXT
  uint32_t radioChains = 2;
  uint32_t serviceAvailExt2[6] = {};
  uint32_t serviceAvailExt1[4] = {};
  uint32_t ext2TargetCapFlags = 0;
  // what it does
  uint8_t connectStatus = 0;
  uint32_t memRequests = 0;
  bool answerScanStarted = true, answerScanCompleted = true, sendBeacons = true, badFrameLength = false,
       shortBeacon = false, manyNetworks = false, wrongStepEvent = false, sendExtended = true, badStatus = false;
  uint32_t creditsGivenBack = 0;
  // P23: the data interface, its rings as the firmware reads them from the set-up messages, and a radio that — like the chip
  // on the tablet — keeps no frame unless the host gave it receive buffers (rxNeedsRings).
  uint8_t httEndpoint = 1;
  bool httConnectSeen = false, httVersionSeen = false, rxNeedsRings = true, answerStats = true, answerHtt = true;
  bool answerVersion = true;
  uint32_t versionBytes = 0, versionCalls = 0;
  uint32_t scanIdSeen = kWmiScanId, scansSeen = 0;
  bool expectBatches = false;
  bool expectSingle = false;
  bool expectProbeFirst = false;
  std::vector<uint32_t> visited;
  uint32_t httOption = 0, statsRequests = 0, framesDelivered = 0, framesDropped = 0, statusTaken = 0, chanInfoSent = 0;
  struct Ring {
    bool seen = false;
    uint32_t msgBytes = 0, kind = 0, htt = 0, radio = 0, sizeWords = 0, entryWords = 0, flags = 0, w11 = 0, w12 = 0;
    uint64_t base = 0, head = 0, tail = 0, msiAddr = 0;
    uint32_t msiData = 0, w13 = 0;
  };
  struct RxSel {
    uint32_t length = 0, radio = 0;
    std::vector<uint32_t> words;
  };
  std::vector<Ring> rings;
  std::vector<RxSel> rxSels;
  std::vector<uint32_t> httTypes;
  std::vector<std::vector<uint8_t>> httPackets;
  uint32_t httAtVdevCreate = 0;
  uint32_t srngSeen = 0, refillRbm = 0xff, refillCookieMax = 0;
  bool lroSeen = false, dfsPhyerrSeen = false, fstSeen = false, fisaSeen = false, httVdev25Seen = false;
  uint32_t lroCount = 0, lroEnable = 0, lroTcpFlags = 0, lroPdev = 0, lroTlvLen = 0, dfsPhyerrPdev = 0xffffffffu,
           httVdev25Word = 0;
  uint32_t lroIpv4[kWmiLroIpv4SeedWords] = {}, lroIpv6[kWmiLroIpv6SeedWords] = {};
  uint32_t dualMacScanCfg = 0, dualMacFwModeCfg = 0, fisaWord1 = 0, fisaWord2 = 0;
  struct MultiParamCall {
    uint32_t length = 0, isVdev = 0, id = 0;
    std::vector<WmiParamPair> pairs;
  };
  std::vector<MultiParamCall> multiParamCalls;
  std::vector<uint32_t> fstWords;

  Ring *ringOf(uint32_t htt, uint32_t radio)
  {
    for (Ring &r : rings)
      if (r.htt == htt && r.radio == radio) return &r;
    return nullptr;
  }
  uint32_t word(uint64_t bus)
  {
    const uint8_t *at = device->at(bus, 4);
    return at ? get32(at) : 0;
  }
  void setWord(uint64_t bus, uint32_t v)
  {
    uint8_t *at = device->at(bus, 4);
    if (at) put32(at, v);
  }
  // One receive buffer taken from the refill ring, as the firmware does before the receive DMA can write a frame: false when
  // the host gave none (or none is left). The entry must name a buffer inside the window and the manager the host chose.
  bool takeRefillBuffer()
  {
    Ring *refill = ringOf(kHttRingHost1ToFwRxbuf, 0);
    if (!refill || !refill->entryWords) return false;
    const uint32_t head = word(refill->head), tail = word(refill->tail);
    if (head == tail) return false;
    const uint8_t *entry = device->at(refill->base + uint64_t(tail) * 4, 8);
    if (!entry) return false;
    const uint64_t bus = uint64_t(get32(entry)) | uint64_t(get32(entry + 4) & kRxBufAddrHiMask) << 32;
    CHECK(device->at(bus, kRxBufferBytes) != nullptr);
    refillRbm = (get32(entry + 4) >> kRxBufRbmShift) & 0xfu;
    const uint32_t cookie = get32(entry + 4) >> kRxBufCookieShift;
    if (cookie > refillCookieMax) refillCookieMax = cookie;
    setWord(refill->tail, (tail + refill->entryWords) % refill->sizeWords);
    return true;
  }
  // One status buffer of a radio taken by the receive DMA (its tail moved), as the hardware does for every PPDU it receives.
  void takeStatusBuffer(uint32_t radio)
  {
    Ring *status = ringOf(kHttRingRxdmaMonitorStatus, radio + 1);
    if (!status || !status->entryWords) return;
    const uint32_t head = word(status->head), tail = word(status->tail);
    if (head == tail) return;
    setWord(status->tail, (tail + status->entryWords) % status->sizeWords);
    ++statusTaken;
  }
  // An error entry from the receive DMA (its head moved), which the host must give back by moving its tail.
  void pushError(uint32_t radio = 1)
  {
    Ring *errors = ringOf(kHttRingRxdmaNonMonitorDest, radio);
    if (!errors || !errors->entryWords) return;
    const uint32_t head = word(errors->head);
    setWord(errors->head, (head + errors->entryWords) % errors->sizeWords);
  }

  // A message to the host (on pipe 2, or pipe 1 for the data interface), with the transport's header and (for the message
  // interface's endpoint) a credit report.
  void toHost(uint8_t endpoint, const uint8_t *payload, uint32_t length, bool giveCredit, uint8_t pipe = 2)
  {
    std::vector<uint8_t> message(kHtcHeaderBytes + length, 0);
    const uint32_t trailerBytes = giveCredit ? kHtcRecordHeaderBytes + kHtcCreditReportBytes : 0;
    if (trailerBytes) message.resize(kHtcHeaderBytes + length + trailerBytes, 0);
    if (length) std::memcpy(message.data() + kHtcHeaderBytes, payload, length);
    if (trailerBytes) {
      uint8_t *trailer = message.data() + kHtcHeaderBytes + length;
      trailer[0] = kHtcRecordCredits;
      trailer[1] = kHtcCreditReportBytes;
      trailer[kHtcRecordHeaderBytes] = wmiEndpoint;
      trailer[kHtcRecordHeaderBytes + 1] = 1;
      ++creditsGivenBack;
    }
    const uint32_t payloadLength = length + trailerBytes;
    put32(message.data(), uint32_t(endpoint) | (trailerBytes ? uint32_t(kHtcFlagTrailerPresent) << kHtcHdrFlagsShift : 0u) |
                              (payloadLength & 0xffffu) << kHtcHdrLengthShift);
    put32(message.data() + 4, trailerBytes & 0xffu);
    device->toHost.push_back({pipe, message});
  }

  void sendReady()
  {
    uint8_t payload[12] = {};
    put32(payload, uint32_t(kHtcMsgReady) | credits << kHtcReadyCreditCountShift);
    put32(payload + 4, creditSize | endpoints << kHtcReadyEndpointsShift);
    put32(payload + 8, 1u | 1u << 8);
    toHost(0, payload, sizeof payload, false);
    readySent = true;
  }

  void onControl(const uint8_t *payload, uint32_t length)
  {
    CHECK(length >= 8);
    const uint32_t word0 = get32(payload);
    const uint16_t id = uint16_t(word0 & kHtcMsgIdMask);
    if (id == kHtcMsgConnectService) {
      const uint16_t service = uint16_t(word0 >> kHtcServiceShift);
      const uint32_t flags = get32(payload + 4);
      uint8_t answer[12] = {};
      put32(answer, uint32_t(kHtcMsgConnectServiceResp) | uint32_t(service) << kHtcServiceShift);
      if (service == kSvcHttData) {
        // The data interface, which must come before the message interface: no credit flow control, no credits.
        httConnectSeen = true;
        CHECK(!connectSeen);
        CHECK((flags & kHtcConnFlagDisableCreditFlow) != 0);
        CHECK(((flags >> kHtcConnRecvAllocShift) & 0xffu) == 0);
        put32(answer + 4, uint32_t(answerHtt ? 0 : 1) | uint32_t(httEndpoint) << kHtcRespEndpointShift |
                              uint32_t(256) << kHtcRespMaxMessageShift);
        toHost(0, answer, sizeof answer, false);
        return;
      }
      connectSeen = true;
      wmiConnectAlloc = (flags >> kHtcConnRecvAllocShift) & 0xffu;
      CHECK(service == kSvcWmiControl);
      CHECK((flags & kHtcConnFlagDisableCreditFlow) == 0);   // the message interface keeps credit flow control
      put32(answer + 4, uint32_t(connectStatus) | uint32_t(wmiEndpoint) << kHtcRespEndpointShift |
                            uint32_t(2048) << kHtcRespMaxMessageShift);
      toHost(0, answer, sizeof answer, false);
      return;
    }
    if (id == kHtcMsgSetupCompleteEx) {
      setupSeen = true;
      sendServiceReady();
      return;
    }
    CHECK(false);   // a control message this firmware does not know
  }

  void event(uint32_t id, const uint8_t *tlvs, uint32_t length)
  {
    std::vector<uint8_t> message(kWmiCmdHeaderBytes + length, 0);
    put32(message.data(), id & kWmiCmdIdMask);
    if (length) std::memcpy(message.data() + kWmiCmdHeaderBytes, tlvs, length);
    toHost(wmiEndpoint, message.data(), uint32_t(message.size()), true);
  }

  static std::vector<uint8_t> buildExtPayload(bool include5g, uint32_t padBytes)
  {
    std::vector<uint8_t> buf(4096, 0);
    WmiWriter w;
    wmiBegin(w, buf.data(), uint32_t(buf.size()), kWmiEvtServiceReadyExt);
    uint8_t *fixed = wmiStruct(w, kWmiTagServiceReadyExtEvent, 4);
    if (fixed) {
      wmiPut(fixed, 0, 0x11u);
      wmiPut(fixed, 1, 0x22u);
    }
    uint8_t *modes = wmiStruct(w, kWmiTagSocMacPhyHwModeCaps, 2);
    if (modes) wmiPut(modes, 0, 1);
    uint8_t *regSoc = wmiStruct(w, kWmiTagSocHalRegCapabilities, 1);
    if (regSoc) wmiPut(regSoc, 0, 2);
    // arrays[0]: HW_MODE_CAPABILITIES (1 row: mode 1 DBS, phy_map 0x3)
    uint8_t *arr0 = wmiTlv(w, kWmiTagArrayStruct, 16);
    if (arr0) {
      wmiPut(arr0, 0, (3u * 4u) | (uint32_t(kWmiTagHwModeCapabilities) << kWmiTlvTagShift));
      wmiPut(arr0 + 4, 0, 1);
      wmiPut(arr0 + 4, 1, 0x3);
      wmiPut(arr0 + 4, 2, 0);
    }
    // arrays[1]: MAC_PHY_CAPABILITIES (2 rows, 60 words each -> total 488 bytes)
    const uint32_t macWords = 60, macStride = 4 + macWords * 4;
    uint8_t *arr1 = wmiTlv(w, kWmiTagArrayStruct, 2 * macStride);
    if (arr1) {
      for (uint32_t i = 0; i < 2; ++i) {
        uint8_t *entry = arr1 + i * macStride;
        wmiPut(entry, 0, (macWords * 4u) | (uint32_t(kWmiTagMacPhyCapabilities) << kWmiTlvTagShift));
        uint8_t *f = entry + 4;
        wmiPut(f, 0, 1);                                  // hw_mode_id = 1 (DBS)
        wmiPut(f, 1, 0x1234ab00u | (i + 1u));             // Kiwi reads the low byte only
        wmiPut(f, 2, i);                                  // phy_id = 0, 1
        wmiPut(f, 3, 1u << 5);                            // WMI_MAC_PHY_CAPABILITY_11AX
        wmiPut(f, 4, (i == 1 && include5g) ? 2u : 1u);    // 2G on phy 0; 5G on phy 1 if include5g
        wmiPut(f, 14, 2);                                 // WMI_CHAN_WIDTH_80
        wmiPut(f, 19, 0xfffau);                           // HE MCS map (2 SS)
        wmiPut(f, 20, 0x3u);                              // tx chains
        wmiPut(f, 21, 0x3u);                              // rx chains
        wmiPut(f, 25, kHePhyCap0Bw80);                    // phy5[0]
      }
    }
    // arrays[2]: HAL_REG_CAPABILITIES_EXT (2 rows, 10 words each)
    const uint32_t regWords = 10, regStride = 4 + regWords * 4;
    uint8_t *arr2 = wmiTlv(w, kWmiTagArrayStruct, 2 * regStride);
    if (arr2) {
      for (uint32_t i = 0; i < 2; ++i) {
        uint8_t *entry = arr2 + i * regStride;
        wmiPut(entry, 0, (regWords * 4u) | (uint32_t(kWmiTagHalRegCapabilitiesExt) << kWmiTlvTagShift));
        uint8_t *f = entry + 4;
        wmiPut(f, 0, i);
        wmiPut(f, 6, 2402);
        wmiPut(f, 7, 2482);
        wmiPut(f, 8, 5170);
        wmiPut(f, 9, 5835);
      }
    }
    if (padBytes) (void)wmiTlv(w, kWmiTagArrayByte, padBytes);
    const uint32_t total = wmiEnd(w);
    return std::vector<uint8_t>(buf.data() + kWmiCmdHeaderBytes, buf.data() + total);
  }

  void sendServiceReady()
  {
    if (sendServiceAvail) {
      uint8_t avail[4 + 20 + 4 + 24] = {};
      put32(avail, 20u | uint32_t(kWmiTagServiceAvailableEvent) << kWmiTlvTagShift);
      for (unsigned i = 0; i < 4; ++i) put32(avail + 8 + 4 * i, serviceAvailExt1[i]);
      put32(avail + 4 + 20, 24u | uint32_t(kWmiTagArrayUint32) << kWmiTlvTagShift);
      for (unsigned i = 0; i < 6; ++i) put32(avail + 4 + 20 + 4 + 4 * i, serviceAvailExt2[i]);
      event(kWmiEvtServiceAvailable, avail, sizeof avail);
    }
    uint8_t buffer[4 + 128 + 4 + 128] = {};
    uint8_t *at = buffer;
    const uint32_t words = 32;
    put32(at, (words * 4) | uint32_t(kWmiTagServiceReadyEvent) << kWmiTlvTagShift);
    for (unsigned i = 0; i < 6; ++i) put32(at + 4 + 4 * (1 + i), fwAbi[i]);
    put32(at + 4 + 4 * 9, radioChains);
    put32(at + 4 + 4 * 10, 0x11);        // the high-throughput capability
    put32(at + 4 + 4 * 15, 0x5);         // the system capability
    put32(at + 4 + 4 * 18, memRequests); // how much memory it wants
    put32(at + 4 + 4 * 19, 32);          // the channels it can scan
    put32(at + 4 + 4 * 20, 0x21);        // the board identifier
    put32(at + 4 + 4 * 26, 1);
    put32(at + 4 + 4 * 29, 3);           // the chain mask
    at += 4 + words * 4;
    const uint32_t bitmapBytes = sendPdevService ? 128u : 16u;
    put32(at, bitmapBytes | uint32_t(kWmiTagArrayUint32) << kWmiTlvTagShift);
    put32(at + 4, 0x1);
    if (sendPdevService) {
      put32(at + 4 + 19 * 4, baseW19);
      put32(at + 4 + 24 * 4, 8);
    }
    at += 4 + bitmapBytes;
    event(kWmiEvtServiceReady, buffer, uint32_t(at - buffer));
    if (!sendExtended) return;
    if (sendFullExt) {
      const std::vector<uint8_t> extFull = buildExtPayload(true, 1700);
      CHECK(extFull.size() > 2200);
      event(kWmiEvtServiceReadyExt, extFull.data(), uint32_t(extFull.size()));
      uint8_t ext2[4 + 12 * 4] = {};
      put32(ext2, (12u * 4u) | uint32_t(kWmiTagServiceReadyExt2Event) << kWmiTlvTagShift);
      put32(ext2 + 4 + 4 * 7, ext2TargetCapFlags);
      event(kWmiEvtServiceReadyExt2, ext2, sizeof ext2);
      return;
    }
    // Legacy fixture: one short EXT and no advertised EXT2.
    uint8_t ext[32] = {};
    put32(ext, 16u | uint32_t(kWmiTagServiceReadyExtEvent) << kWmiTlvTagShift);
    event(kWmiEvtServiceReadyExt, ext, 4 + 16);
  }

  void sendReadyEvent()
  {
    uint8_t buffer[256] = {};
    const uint32_t words = 15;
    put32(buffer, (words * 4) | uint32_t(kWmiTagReadyEvent) << kWmiTlvTagShift);
    std::memcpy(buffer + 4 + 24, mac, 6);
    put32(buffer + 4 + 4 * 8, 0);        // status: the firmware came up
    put32(buffer + 4 + 4 * 10, extraMacs);
    put32(buffer + 4 + 4 * 11, 16);      // the peers it has room for
    uint32_t length = 4 + words * 4;
    if (extraMacs) {   // the array of addresses behind it, as the chip on the tablet sends one (P22)
      put32(buffer + length, (extraMacs * 8) | uint32_t(kWmiTagArrayFixedStruct) << kWmiTlvTagShift);
      std::memcpy(buffer + length + 4, extraMac, 6);
      length += 4 + extraMacs * 8;
    }
    event(kWmiEvtReady, buffer, length);
    if (sendReg) sendRegEvent();
  }

  // The firmware's regulatory domain, which it sends by itself after the initialisation: fourteen words and then its rules,
  // each an own-header structure of three words (four in the extended form).
  void sendRegEvent(uint32_t status = 0)
  {
    uint8_t buffer[512] = {};
    const uint32_t words = regExtended ? kRegExtEventWords : kRegEventWords;
    const uint32_t ruleWords = regExtended ? kRegRuleExtWords : kRegRuleWords;
    const uint32_t tag = regExtended ? uint32_t(kWmiTagRegChanListCcExtEvent) : uint32_t(kWmiTagRegChanListCcEvent);
    // the domain: "CN" (and every other) has the three rules below; "US" a fourth, 5490-5730 MHz with radar detection
    const bool us = regCountry[0] == 'U' && regCountry[1] == 'S';
    const uint32_t ruleCount = us ? 4 : 3;
    put32(buffer, (words * 4) | tag << kWmiTlvTagShift);
    put32(buffer + 4, status);                                       // 0: the domain is set
    put32(buffer + 4 + 4 * 2, uint32_t(uint8_t(regCountry[0])) | uint32_t(uint8_t(regCountry[1])) << 8);   // the country
    put32(buffer + 4 + 4 * 3, 1);                                    // one radio
    put32(buffer + 4 + 4 * 6, 2);                                    // its radar region
    put32(buffer + 4 + 4 * 8, 20);
    put32(buffer + 4 + 4 * 9, 40);
    put32(buffer + 4 + 4 * 10, 20);
    put32(buffer + 4 + 4 * 11, 80);
    put32(buffer + 4 + 4 * 12, 1);                                   // one rule of the 2.4 GHz band
    put32(buffer + 4 + 4 * 13, ruleCount - 1);                       // the others of the 5 GHz band
    uint32_t length = 4 + words * 4;
    const uint32_t stride = 4 + ruleWords * 4;
    put32(buffer + length, (ruleCount * stride) | uint32_t(kWmiTagArrayStruct) << kWmiTlvTagShift);
    length += 4;
    struct Rule { uint32_t start, end, bw, power, flags; };
    // 2412-2472 the whole lower band; 5170-5250 of the upper one; 5250-5330 with radar detection (passive).
    const Rule rules[4] = {{2402, 2482, 40, 20, 0}, {5170, 5250, 80, 23, 0}, {5250, 5330, 80, 23, kRegRuleFlagRadar},
                           {5490, 5730, 160, 27, kRegRuleFlagRadar}};
    for (unsigned i = 0; i < ruleCount; ++i) {
      uint8_t *at = buffer + length + i * stride;
      put32(at, (ruleWords * 4) | uint32_t(regExtended ? kWmiTagRegRuleExt : kWmiTagRegRule) << kWmiTlvTagShift);
      put32(at + 4, rules[i].start | rules[i].end << 16);
      put32(at + 8, rules[i].bw | rules[i].power << 16);
      put32(at + 12, rules[i].flags);
    }
    length += ruleCount * stride;
    event(regExtended ? kWmiEvtRegChanListCcExt : kWmiEvtRegChanListCc, buffer, length);
  }

  void sendScanEvent(uint32_t type, uint32_t reason, uint32_t freq)
  {
    uint8_t buffer[64] = {};
    const uint32_t words = 7;
    put32(buffer, (words * 4) | uint32_t(kWmiTagScanEvent) << kWmiTlvTagShift);
    put32(buffer + 4, type);
    put32(buffer + 8, reason);
    put32(buffer + 12, freq);
    put32(buffer + 16, kWmiScanRequestorId);
    put32(buffer + 20, scanIdSeen);
    put32(buffer + 24, 0);
    event(kWmiEvtScan, buffer, 4 + words * 4);
  }

  // A beacon (or a probe answer) as the firmware hands it over: the header with the channel and the signal strength, then the
  // frame itself. A radio that needs the host's receive buffers keeps none without them (P23).
  void sendBeacon(const char *ssid, const uint8_t *bssid, uint32_t freq, int32_t rssi, uint8_t channel, bool probe,
                  bool truncate = false)
  {
    if (rxNeedsRings && !takeRefillBuffer()) {
      ++framesDropped;
      return;
    }
    ++framesDelivered;
    std::vector<uint8_t> frame;
    const uint32_t ssidLength = ssid ? uint32_t(std::strlen(ssid)) : 0;
    frame.resize(kDot11HeaderBytes + kDot11BeaconFixedBytes + 2 + ssidLength + 3, 0);
    frame[0] = uint8_t(probe ? kDot11SubtypeProbeResponse : kDot11SubtypeBeacon);
    std::memcpy(frame.data() + 16, bssid, 6);                  // the third address: the network's own
    frame[kDot11HeaderBytes + 10] = 0x11;                      // the capability, low byte
    uint32_t at = kDot11HeaderBytes + kDot11BeaconFixedBytes;
    frame[at] = kDot11ElementSsid;
    frame[at + 1] = uint8_t(ssidLength);
    if (ssidLength) std::memcpy(frame.data() + at + 2, ssid, ssidLength);
    at += 2 + ssidLength;
    frame[at] = kDot11ElementDsParams;
    frame[at + 1] = 1;
    frame[at + 2] = channel;
    if (truncate) frame.resize(kDot11HeaderBytes + 4);         // a frame that ends in the middle of its body
    uint8_t buffer[512] = {};
    const uint32_t words = 17;
    put32(buffer, (words * 4) | uint32_t(kWmiTagMgmtRxHeader) << kWmiTlvTagShift);
    put32(buffer + 4 + 4 * 0, channel);
    put32(buffer + 4 + 4 * 1, uint32_t(rssi - kNoiseFloorDbm));   // the ratio the firmware reports, not the strength
    put32(buffer + 4 + 4 * 4, badFrameLength ? uint32_t(frame.size() + 64) : uint32_t(frame.size()));
    put32(buffer + 4 + 4 * 5, badStatus ? uint32_t(kWmiRxStatusErrCrc) : 0u);
    put32(buffer + 4 + 4 * 11, uint32_t(rssi));
    put32(buffer + 4 + 4 * 16, freq);
    uint32_t length = 4 + words * 4;
    put32(buffer + length, uint32_t(frame.size()) | uint32_t(kWmiTagArrayByte) << kWmiTlvTagShift);
    std::memcpy(buffer + length + 4, frame.data(), frame.size());
    length += 4 + ((uint32_t(frame.size()) + 3u) & ~3u);
    event(kWmiEvtMgmtRx, buffer, length);
  }

  // The channel-information events of one visit: its start, then its end with the counters (the radio hears the air whether
  // or not it has buffers: the counters are not zero either way, which is what tells "no buffers" from "a deaf radio").
  void sendChanInfo(uint32_t freq, bool end)
  {
    uint8_t buffer[96] = {};
    put32(buffer, (14 * 4) | uint32_t(kWmiTagChanInfoEvent) << kWmiTlvTagShift);
    put32(buffer + 4 + 4 * 1, freq);
    put32(buffer + 4 + 4 * 2, end ? 1u : 0u);
    put32(buffer + 4 + 4 * 3, uint32_t(-96));
    put32(buffer + 4 + 4 * 4, end ? 4000u : 0u);
    put32(buffer + 4 + 4 * 5, end ? 10000u : 0u);
    put32(buffer + 4 + 4 * 8, end ? 1500u : 0u);
    put32(buffer + 4 + 4 * 12, 160);
    event(kWmiEvtChanInfo, buffer, 4 + 14 * 4);
    ++chanInfoSent;
  }

  void runScan()
  {
    if (answerScanStarted) sendScanEvent(kWmiScanEvStarted, 0, 2412);
    for (uint32_t freq : channelList) {
      if (expectBatches) {
        visited.push_back(freq);
        sendScanEvent(kWmiScanEvForeignChannel, 7, freq);
      }
      sendChanInfo(freq, false);
      takeStatusBuffer(0);
      sendChanInfo(freq, true);
    }
    for (uint32_t radio = 1; radio <= kRxRadios; ++radio)
      if (ringOf(kHttRingRxdmaNonMonitorDest, radio)) pushError(radio);
    if (sendBeacons) {
      const uint8_t one[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
      const uint8_t two[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x66};
      const uint8_t three[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x77};
      sendBeacon("piano-test", one, 2437, -42, 6, false, shortBeacon);
      sendBeacon("piano-test", one, 2437, -30, 6, false, shortBeacon);   // the same network, a stronger signal
      sendBeacon(nullptr, two, 5180, -70, 36, false);                    // a network that does not say its name
      sendBeacon("piano-probe", three, 2462, -55, 11, true);             // a probe answer
      if (manyNetworks)
        for (unsigned i = 0; i < kScanEntriesMax + 4; ++i) {
          const uint8_t other[6] = {0x02, 0x11, 0x22, 0x33, 0x55, uint8_t(i)};
          sendBeacon("piano-many", other, 2412, -80, 1, false);
        }
    }
    if (wrongStepEvent) sendReadyEvent();   // a ready event long after the step that waits for one
    if (answerScanCompleted) sendScanEvent(kWmiScanEvCompleted, kWmiScanReasonCompleted, 0);
  }

  void onCommand(const uint8_t *payload, uint32_t length)
  {
    CHECK(length >= kWmiCmdHeaderBytes);
    const uint32_t id = get32(payload) & kWmiCmdIdMask;
    const uint8_t *tlvs = payload + kWmiCmdHeaderBytes;
    const uint32_t left = length - kWmiCmdHeaderBytes;
    commandOrder.push_back(id);
    switch (id) {
    case kWmiCmdPdevSetHwMode: {
      hwModeSeen = true;
      uint32_t size = 0;
      const uint8_t *cmd = wmiFind(tlvs, left, kWmiTagPdevSetHwModeCmd, &size);
      CHECK(cmd && size == 3 * 4);
      if (!cmd) return;
      hwModePdev = wmiGet(cmd, 0);
      hwModeIndex = wmiGet(cmd, 1);
      hwModeBands = wmiGet(cmd, 2);
      if (!answerHwMode) return;
      uint8_t buffer[64] = {};
      put32(buffer, (6 * 4) | uint32_t(kWmiTagPdevSetHwModeResp) << kWmiTlvTagShift);
      put32(buffer + 4, kWmiPdevIdSoc);
      put32(buffer + 8, hwModeStatus);
      event(kWmiEvtPdevSetHwModeResp, buffer, 4 + 6 * 4);
      return;
    }
    case kWmiCmdPdevSetDualMacConfig: {   // SET_MAC_CONFIG, after the extended capability (no answer)
      macConfigSeen = true;
      uint32_t size = 0;
      const uint8_t *cmd = wmiFind(tlvs, left, kWmiTagPdevSetDualMacConfigCmd, &size);
      CHECK(cmd && size == 3 * 4);
      if (cmd) {
        dualMacScanCfg = wmiGet(cmd, 1);
        dualMacFwModeCfg = wmiGet(cmd, 2);
      }
      return;
    }
    case kWmiCmdSetCurrentCountry: {   // The radio and the two characters; answered by a regulatory event
      uint32_t size = 0;
      const uint8_t *cmd = wmiFind(tlvs, left, kWmiTagSetCurrentCountryCmd, &size);
      CHECK(cmd && size == 2 * 4);
      if (!cmd) return;
      CHECK(wmiGet(cmd, 0) == kWmiPdevIdSoc && (wmiGet(cmd, 1) >> 16) == 0);
      const char asked[3] = {char(wmiGet(cmd, 1) & 0xff), char((wmiGet(cmd, 1) >> 8) & 0xff), 0};
      countriesAsked.push_back(asked);
      if (!answerCountry) return;
      if (refuseCountry) {
        sendRegEvent(refuseCountry);
        return;
      }
      regCountry[0] = asked[0];
      regCountry[1] = asked[1];
      sendRegEvent();
      return;
    }
    case kWmiCmdPdevSetParam: {
      uint32_t size = 0;
      const uint8_t *cmd = wmiFind(tlvs, left, kWmiTagPdevSetParamCmd, &size);
      CHECK(cmd && size == 3 * 4);
      if (!cmd) return;
      CHECK(wmiGet(cmd, 0) == kWmiPdevIdSoc);
      params.push_back({wmiGet(cmd, 1), wmiGet(cmd, 2)});
      ++paramsSeen;
      return;
    }
    case kWmiCmdLroConfig: {
      uint32_t size = 0;
      const uint8_t *cmd = wmiFind(tlvs, left, kWmiTagLroInfoCmd, &size);
      CHECK(cmd && size == 19u * 4u);
      if (!cmd) return;
      lroSeen = true;
      ++lroCount;
      lroTlvLen = size + 4u;
      lroEnable = wmiGet(cmd, 0);
      lroTcpFlags = wmiGet(cmd, 1);
      for (unsigned i = 0; i < kWmiLroIpv4SeedWords; ++i) lroIpv4[i] = wmiGet(cmd, 2 + i);
      for (unsigned i = 0; i < kWmiLroIpv6SeedWords; ++i) lroIpv6[i] = wmiGet(cmd, 7 + i);
      lroPdev = wmiGet(cmd, 18);
      return;
    }
    case kWmiCmdDfsPhyerrOffloadEn: {
      uint32_t size = 0;
      const uint8_t *cmd = wmiFind(tlvs, left, kWmiTagDfsPhyerrOffloadEnCmd, &size);
      CHECK(cmd && size == 4u);
      if (!cmd) return;
      dfsPhyerrSeen = true;
      dfsPhyerrPdev = wmiGet(cmd, 0);
      return;
    }
    case kWmiCmdPdevVdevMultiSetParam: {
      uint32_t size = 0;
      const uint8_t *cmd = wmiFind(tlvs, left, kWmiTagMultiPdevVdevSetParamCmd, &size);
      CHECK(cmd && size == 2u * 4u);
      uint32_t arrSize = 0;
      const uint8_t *arr = wmiFind(tlvs, left, kWmiTagArrayStruct, &arrSize);
      CHECK(arr && (arrSize % 12u) == 0u);
      MultiParamCall call;
      call.length = left;
      if (cmd) {
        call.isVdev = wmiGet(cmd, 0);
        call.id = wmiGet(cmd, 1);
      }
      if (arr) {
        for (uint32_t off = 0; off + 12u <= arrSize; off += 12u) {
          CHECK(get32(arr + off) == (8u | (uint32_t(kWmiTagMultiParamEntry) << kWmiTlvTagShift)));
          call.pairs.push_back({wmiGet(arr + off, 1), wmiGet(arr + off, 2)});
        }
      }
      multiParamCalls.push_back(call);
      return;
    }
    case kWmiCmdRequestStats: {
      ++statsRequests;
      uint32_t size = 0;
      const uint8_t *cmd = wmiFind(tlvs, left, kWmiTagRequestStatsCmd, &size);
      CHECK(cmd && size == 5 * 4);
      if (!cmd) return;
      CHECK(wmiGet(cmd, 0) == kWmiStatsPdev && wmiGet(cmd, 4) == kWmiPdevIdSoc);
      if (!answerStats) return;
      // the fixed structure, then one radio record in a byte array
      std::vector<uint8_t> buffer(4 + kWmiStatsEventWords * 4 + 4 + kWmiPdevStatsWords * 4, 0);
      put32(buffer.data(), (kWmiStatsEventWords * 4) | uint32_t(kWmiTagStatsEvent) << kWmiTlvTagShift);
      put32(buffer.data() + 4 + 4 * 0, kWmiStatsPdev);
      put32(buffer.data() + 4 + 4 * 1, 1);
      uint8_t *array = buffer.data() + 4 + kWmiStatsEventWords * 4;
      put32(array, (kWmiPdevStatsWords * 4) | uint32_t(kWmiTagArrayByte) << kWmiTlvTagShift);
      uint8_t *record = array + 4;
      put32(record + 4 * 0, uint32_t(-96));
      put32(record + 4 * 2, 30000);            // receiving cycles: the radio hears
      put32(record + 4 * 3, 80000);
      put32(record + 4 * 4, 200000);
      uint8_t *rx = record + kWmiPdevStatsRxAt * 4;
      put32(rx + 4 * 1, 40 + framesDelivered);  // statuses received
      put32(rx + 4 * 9, framesDelivered);       // MPDUs delivered to the firmware itself
      put32(rx + 4 * 13, framesDropped);        // MPDU errors
      event(kWmiEvtUpdateStats, buffer.data(), uint32_t(buffer.size()));
      return;
    }
    case kWmiCmdScanChanList: {
      chanListSeen = true;
      ++chanLists;
      uint32_t size = 0;
      const uint8_t *cmd = wmiFind(tlvs, left, kWmiTagScanChanListCmd, &size);
      CHECK(cmd && size == 3 * 4);
      if (!cmd) return;
      chanListCount = wmiGet(cmd, 0);
      chanListFlags = wmiGet(cmd, 1);
      chanListPdev = wmiGet(cmd, 2);
      uint32_t arraySize = 0;
      const uint8_t *array = wmiFind(tlvs, left, kWmiTagArrayStruct, &arraySize);
      const uint32_t stride = kWmiTlvHeaderBytes + kWmiChannelWords * 4;
      CHECK(array && arraySize == chanListCount * stride);
      chanEntries.clear();
      if (array)
        for (uint32_t i = 0; i < chanListCount; ++i) {
          const uint8_t *at = array + i * stride;
          CHECK((get32(at) >> kWmiTlvTagShift) == uint32_t(kWmiTagChannel));
          CHECK((get32(at) & kWmiTlvLenMask) == kWmiChannelWords * 4);
          const uint8_t *fields = at + kWmiTlvHeaderBytes;
          CHECK(wmiGet(fields, 1) == wmiGet(fields, 0));   // a 20 MHz channel is its own centre frequency
          chanEntries.push_back({wmiGet(fields, 0), wmiGet(fields, 3)});
        }
      return;
    }
    case kWmiCmdInit: {
      initSeen = true;
      initHwModeSeen = false;
      initHwMode = 0;
      initBands.clear();
      uint32_t size = 0;
      const uint8_t *fixed = wmiFind(tlvs, left, kWmiTagInitCmd, &size);
      CHECK(fixed && size == 7 * 4);
      if (fixed) {
        for (unsigned i = 0; i < 6; ++i) initAbi[i] = wmiGet(fixed, i);
        CHECK(wmiGet(fixed, 6) == 0);        // no memory chunks
      }
      const uint8_t *cfgTlv = wmiFind(tlvs, left, kWmiTagResourceConfig, &size);
      CHECK(cfgTlv && size == kWmiResourceConfigWords * 4);
      initWords = size / 4;
      if (cfgTlv)
        for (uint32_t i = 0; i < initWords && i < kWmiResourceConfigWords; ++i) cfg[i] = wmiGet(cfgTlv, i);
      const uint8_t *chunks = wmiFind(tlvs, left, kWmiTagArrayStruct, &size);
      CHECK(chunks && size == 0);
      const uint8_t *p = tlvs;
      uint32_t rem = left;
      WmiTlvRef t;
      while (wmiNext(p, rem, t)) {
        if (t.tag == uint32_t(kWmiTagPdevSetHwModeCmd)) {
          CHECK(t.length == 3 * 4);
          if (t.length == 3 * 4) {
            CHECK(wmiGet(t.value, 0) == kWmiPdevIdSoc);
            initHwModeSeen = true;
            initHwMode = wmiGet(t.value, 1);
            const uint32_t numBands = wmiGet(t.value, 2);
            WmiTlvRef arr;
            CHECK(wmiNext(p, rem, arr) && arr.tag == uint32_t(kWmiTagArrayStruct));
            CHECK(arr.length == numBands * 16);
            if (arr.tag == uint32_t(kWmiTagArrayStruct) && arr.length == numBands * 16) {
              for (uint32_t i = 0; i < numBands; ++i) {
                const uint8_t *entry = arr.value + i * 16;
                CHECK((get32(entry) >> kWmiTlvTagShift) == uint32_t(kWmiTagPdevBandToMac));
                CHECK((get32(entry) & kWmiTlvLenMask) == 3 * 4);
                initBands.push_back(WmiBandToMac{wmiGet(entry + 4, 0), wmiGet(entry + 4, 1), wmiGet(entry + 4, 2)});
              }
            }
          }
        }
      }
      CHECK(rem == 0);
      sendReadyEvent();
      return;
    }
    case kWmiCmdVdevCreate: {
      vdevSeen = true;
      httAtVdevCreate = uint32_t(httTypes.size());
      uint32_t size = 0;
      const uint8_t *cmd = wmiFind(tlvs, left, kWmiTagVdevCreateCmd, &size);
      CHECK(cmd && size == 11 * 4);
      if (!cmd) return;
      CHECK(wmiGet(cmd, 0) == 0);
      vdevType = wmiGet(cmd, 1);
      std::memcpy(vdevMac, cmd + 12, 6);
      // No firmware of this family is ever given an all-zero device address (P22, docs section 10.27).
      CHECK(vdevMac[0] || vdevMac[1] || vdevMac[2] || vdevMac[3] || vdevMac[4] || vdevMac[5]);
      vdevStreams = wmiGet(cmd, 5);
      CHECK(wmiGet(cmd, 6) == kWmiPdevIdSoc);
      const uint8_t *p = tlvs;
      uint32_t rem = left;
      WmiTlvRef t;
      CHECK(wmiNext(p, rem, t) && t.tag == uint32_t(kWmiTagVdevCreateCmd) && t.length == 11 * 4);
      CHECK(wmiNext(p, rem, t) && t.tag == uint32_t(kWmiTagArrayStruct) && t.length == kWmiBandCount * 16);
      if (t.tag == uint32_t(kWmiTagArrayStruct) && t.length == kWmiBandCount * 16)
        for (uint32_t band = 0; band < kWmiBandCount; ++band) {
          const uint8_t *entry = t.value + band * 16;
          CHECK((get32(entry) >> kWmiTlvTagShift) == uint32_t(kWmiTagVdevTxrxStreams));
          CHECK((get32(entry) & kWmiTlvLenMask) == 12);
          CHECK(wmiGet(entry + 4, 0) == band);
          createNss[band] = wmiGet(entry + 4, 1);
          CHECK(wmiGet(entry + 4, 2) == createNss[band]);
        }
      CHECK(wmiNext(p, rem, t) && t.tag == uint32_t(kWmiTagArrayStruct) && t.length == 0);
      CHECK(rem == 0);
      return;
    }
    case kWmiCmdStartScan: {
      scanSeen = true;
      uint32_t size = 0;
      const uint8_t *cmd = wmiFind(tlvs, left, kWmiTagStartScanCmd, &size);
      CHECK(cmd && size == kWmiStartScanWords * 4);
      if (!cmd) return;
      scanIdSeen = wmiGet(cmd, 0);
      ++scansSeen;
      if (expectBatches) CHECK(scanIdSeen == kWmiScanId + 2 * (scansSeen - 1));
      else CHECK(scanIdSeen == kWmiScanId || scanIdSeen == kWmiScanId + 2);
      CHECK(wmiGet(cmd, 1) == kWmiScanRequestorId);
      CHECK(wmiGet(cmd, 2) == 0);
      CHECK(wmiGet(cmd, 5) == kWmiScanDwellActiveMs && wmiGet(cmd, 6) == (expectSingle ? 350u : kWmiScanDwellPassiveMs));
      CHECK(wmiGet(cmd, 12) == kWmiScanMaxTimeMs);
      CHECK(wmiGet(cmd, 3) == kWmiScanPriorityZero);
      CHECK(wmiGet(cmd, 35) == kWmiScanDwellActive2GhzMs && wmiGet(cmd, 36) == kWmiScanDwell6GhzMs);
      CHECK(wmiGet(cmd, 37) == kWmiScanDwell6GhzMs);
      scanFlags = wmiGet(cmd, 14);
      scanChannels = wmiGet(cmd, 16);
      scanBssids = wmiGet(cmd, 17);
      scanSsids = wmiGet(cmd, 18);
      const uint8_t *channels = wmiFind(tlvs, left, kWmiTagArrayUint32, &size);
      CHECK(channels && size == scanChannels * 4);
      channelList.clear();
      if (channels)
        for (uint32_t i = 0; i < scanChannels; ++i) channelList.push_back(wmiGet(channels, i));
      const uint8_t *bssid = wmiFind(tlvs, left, kWmiTagArrayFixedStruct, &size);
      CHECK(bssid && size == 0);   // the first such array is the list of names, which is empty
      const uint8_t *p = tlvs;
      uint32_t rem = left;
      WmiTlvRef t;
      CHECK(wmiNext(p, rem, t) && t.tag == uint32_t(kWmiTagStartScanCmd) && t.length == kWmiStartScanWords * 4);
      CHECK(wmiNext(p, rem, t) && t.tag == uint32_t(kWmiTagArrayUint32) && t.length == scanChannels * 4);
      CHECK(wmiNext(p, rem, t) && t.tag == uint32_t(kWmiTagArrayFixedStruct));
      CHECK(wmiNext(p, rem, t) && t.tag == uint32_t(kWmiTagArrayFixedStruct) && t.length == 8);
      CHECK(wmiNext(p, rem, t) && t.tag == uint32_t(kWmiTagArrayByte));
      if (expectProbeFirst) {
        CHECK(bool(scanFlags & kWmiScanFlagPassive) == (scansSeen > 1));
        CHECK(!scanSsids && t.length == (scansSeen == 1 ? sizeof kProbeIes24 : 0));
      }
      CHECK(wmiNext(p, rem, t) && t.tag == uint32_t(kWmiTagArrayStruct) && t.length == 0);
      CHECK(wmiNext(p, rem, t) && t.tag == uint32_t(kWmiTagArrayByte) && t.length == 0);
      CHECK(wmiNext(p, rem, t) && t.tag == uint32_t(kWmiTagArrayFixedStruct) && t.length == 0);
      CHECK(wmiNext(p, rem, t) && t.tag == uint32_t(kWmiTagArrayFixedStruct) && t.length == 0);
      CHECK(rem == 0);
      runScan();
      return;
    }
    case kWmiCmdStopScan: {
      stopSeen = true;
      uint32_t size = 0;
      const uint8_t *cmd = wmiFind(tlvs, left, kWmiTagStopScanCmd, &size);
      CHECK(cmd && size == 5 * 4);
      if (cmd) CHECK(wmiGet(cmd, 1) == scanIdSeen && wmiGet(cmd, 2) == kWmiStopScanOne);
      if (cmd) CHECK(wmiGet(cmd, 0) == 0 && wmiGet(cmd, 3) == 0 && wmiGet(cmd, 4) == kWmiPdevIdSoc);
      sendScanEvent(kWmiScanEvCompleted, kWmiScanReasonCancelled, 0);
      return;
    }
    case kWmiCmdVdevSetParam: {   // level 7's (the hand-off test sends one through linkSendWmi)
      uint32_t size = 0;
      const uint8_t *cmd = wmiFind(tlvs, left, kWmiTagVdevSetParamCmd, &size);
      CHECK(cmd && size == 3 * 4);
      if (cmd) vdevParams.push_back({wmiGet(cmd, 1), wmiGet(cmd, 2)});
      return;
    }
    case kWmiCmdVdevDelete: {
      deleteSeen = true;
      uint32_t size = 0;
      const uint8_t *cmd = wmiFind(tlvs, left, kWmiTagVdevDeleteCmd, &size);
      CHECK(cmd && size == 4);
      return;
    }
    default:
      CHECK(false);   // a command this firmware does not know
      return;
    }
  }

  // The data interface's messages: the version request answered on pipe 1, a ring's set-up read the way the firmware reads it.
  void onHtt(const uint8_t *payload, uint32_t length)
  {
    CHECK(length >= 4);
    const uint32_t type = get32(payload) & 0xffu;
    httTypes.push_back(type);
    httPackets.emplace_back(payload, payload + length);
    if (type == kHttMsgVersionReq) {
      CHECK((length == 4 || length == 8) && get32(payload) == 0);
      httVersionSeen = true;
      versionBytes = length;
      ++versionCalls;
      httOption = length == 8 ? get32(payload + 4) : 0;
      if (!answerVersion) return;
      uint8_t answer[8] = {};
      put32(answer, kHttT2hVersionConf | 0x1u << 8 | kHttVersionMajor << 16);
      toHost(httEndpoint, answer, 4, false, 1);
      return;
    }
    if (type == kHttMsgSrngSetup) {
      CHECK(length == kHttSrngSetupWords * 4 || length == kHttSrngSetupWords56 * 4);
      ++srngSeen;
      Ring r;
      r.seen = true;
      r.msgBytes = length;
      const uint32_t w0 = get32(payload);
      r.radio = (w0 >> 8) & 0xffu;
      r.htt = (w0 >> 16) & 0xffu;
      r.kind = (w0 >> 24) & 0xffu;
      r.base = uint64_t(get32(payload + 4)) | uint64_t(get32(payload + 8)) << 32;
      const uint32_t w3 = get32(payload + 12);
      r.sizeWords = w3 & 0xffffu;
      r.entryWords = (w3 >> 16) & 0xffu;
      r.flags = w3 & ~0xffffffu;
      r.head = uint64_t(get32(payload + 16)) | uint64_t(get32(payload + 20)) << 32;
      r.tail = uint64_t(get32(payload + 24)) | uint64_t(get32(payload + 28)) << 32;
      // what the firmware would check before it programs anything: everything inside the window, whole entries
      CHECK(r.entryWords && r.sizeWords % r.entryWords == 0);
      CHECK(device->at(r.base, r.sizeWords * 4) != nullptr);
      CHECK(device->at(r.head, 4) != nullptr && device->at(r.tail, 4) != nullptr);
      CHECK((r.kind == kHttSwToHw) == ((r.flags & kHttSrngLoopCountDisable) != 0));
      r.msiAddr = uint64_t(get32(payload + 32)) | uint64_t(get32(payload + 36)) << 32;
      r.msiData = get32(payload + 40);
      if (length == kHttSrngSetupWords * 4) CHECK(r.msiAddr == 0 && r.msiData == 0);
      r.w11 = get32(payload + 44);
      r.w12 = get32(payload + 48);
      if (length == kHttSrngSetupWords56 * 4) r.w13 = get32(payload + 52);
      rings.push_back(r);
      return;
    }
    if (type == kHttMsgRxRingSelectionCfg) {
      CHECK(length == kHttRxSelectionWords * 4 || length == kHttRxSelectionKiwiWords * 4 ||
            length == kHttRxSelectionQwzWords * 4);
      RxSel s;
      s.length = length;
      s.radio = (get32(payload) >> 8) & 0xffu;
      for (uint32_t off = 0; off + 4 <= length; off += 4) s.words.push_back(get32(payload + off));
      rxSels.push_back(s);
      return;
    }
    if (type == kHttH2tRxFlowFstSetup) {
      CHECK(length == kHttRxFlowFstBytes);
      fstSeen = true;
      fstWords.clear();
      for (uint32_t off = 0; off + 4 <= length; off += 4) fstWords.push_back(get32(payload + off));
      return;
    }
    if (type == kHttH2tRxFisaConfig) {
      CHECK(length == kHttRxFisaBytes);
      fisaSeen = true;
      fisaWord1 = get32(payload + 4);
      fisaWord2 = get32(payload + 8);
      return;
    }
    if (type == kHttH2tVdevStatsCfg) {
      CHECK(length == 4);
      httVdev25Seen = true;
      httVdev25Word = get32(payload);
      return;
    }
    CHECK(false);   // a data-interface message this firmware does not know
  }

  // Everything the chip took from the host this turn.
  void drain()
  {
    while (!device->fromHost.empty()) {
      const std::vector<uint8_t> message = device->fromHost.front().second;
      device->fromHost.erase(device->fromHost.begin());
      CHECK(message.size() >= kHtcHeaderBytes);
      const uint32_t word0 = get32(message.data());
      const uint8_t endpoint = uint8_t(word0 & kHtcHdrEndpointMask);
      const uint32_t payload = (word0 >> kHtcHdrLengthShift) & 0xffffu;
      CHECK(payload + kHtcHeaderBytes <= message.size());
      if (endpoint == 0) {
        onControl(message.data() + kHtcHeaderBytes, payload);
      } else if (endpoint == httEndpoint && httConnectSeen) {
        CHECK(payload + kHtcHeaderBytes == message.size());
        onHtt(message.data() + kHtcHeaderBytes, payload);
      } else if (endpoint == wmiEndpoint) {
        onCommand(message.data() + kHtcHeaderBytes, payload);
        // The credit the firmware gives back when it has taken a message out of one of its receive buffers: without it a
        // host that sends several commands in a row (the radio's set-up of P22) would run out of credits.
        if ((word0 >> kHtcHdrFlagsShift) & kHtcFlagNeedCreditUpdate) toHost(wmiEndpoint, nullptr, 0, true);
      } else {
        CHECK(false);
      }
    }
  }
};

// ========================================================================================= the driver's side of the test
struct Host {
  Device device;
  Arena arena;
  Ce ce;
  std::unique_ptr<HttRx> httStorage = std::make_unique<HttRx>();
  HttRx &htt = *httStorage;
  bool hasHtt = false;
  Link link;
  ScanEntry scanStorage[kScanEntriesMax];   // the list's entries, the owner's as the kext's are
  Firmware firmware;
  uint64_t now = 1000;
  std::vector<std::pair<int, std::string>> steps;

  Host()
  {
    link.scan.entries = scanStorage;
    link.scan.capacity = kScanEntriesMax;
  }
  Host(const Host &) = delete;

  static void note(void *ctx, int step, const char *what)
  {
    Host &h = *static_cast<Host *>(ctx);
    h.steps.push_back({step, what});
  }

  // The receive rings, planned and filled the way the kext does it when piano-wifi-l6pre asks for them (P23); withHtt=false
  // is the level 6 of the first two tablet boots (four pipes, no rings).
  bool start(bool withHtt = true, bool rbmSw1 = false, bool planStockExtra = false)
  {
    arenaInit(arena, device.memory.data(), kBusBase, uint32_t(device.memory.size()));
    if (!cePlan(ce, arena, withHtt ? kCePipeMaskWithHtt : kCePipeMaskLevel6)) return false;
    ceProgram(ce, device.io());
    for (unsigned i = 0; i < kCeHostPipeCount; ++i) cePostRx(ce, device.io(), i);
    hasHtt = withHtt && httPlan(htt, arena, rbmSw1, planStockExtra);
    if (hasHtt) httFill(htt);
    firmware.device = &device;
    link.note = &Host::note;
    link.noteCtx = this;
    return withHtt ? hasHtt : true;
  }
  void begin(LinkOptions options = LinkOptions{})
  {
    if (hasHtt) options.htt = &htt;
    linkBegin(link, ce, device.io(), options, now);
  }
  // One turn: the chip, the firmware, then the driver.
  void turn(uint32_t ms = 5)
  {
    device.run();
    firmware.drain();
    device.run();
    now += ms;
    linkRun(link, now);
  }
  int run(unsigned turns = 400)
  {
    for (unsigned i = 0; i < turns; ++i) {
      turn();
      if (link.step == kLinkDone || link.step == kLinkStopped || link.step == kLinkHandOff) break;
    }
    settle();
    return link.step;
  }
  // The chip and the firmware take what the last turn put on the rings (the driver is done, the hardware is not).
  void settle()
  {
    for (unsigned i = 0; i < 2; ++i) {
      device.run();
      firmware.drain();
    }
  }
};

// ============================================================================================ the copy engine's registers
static void testRings()
{
  Host h;
  CHECK(h.start());
  // Every pipe of kCeHostPipes has the rings its entry asks for, and nothing else.
  for (unsigned i = 0; i < kCeHostPipeCount; ++i) {
    const CeHostPipe &want = kCeHostPipes[i];
    const CePipe &pipe = h.ce.pipes[i];
    CHECK(pipe.pipe == want.pipe);
    CHECK(pipe.hasSrc == (want.srcEntries != 0) && pipe.hasDst == (want.dstEntries != 0));
    if (pipe.hasSrc) {
      const uint32_t unit = kUnitCe0Src + want.pipe * kCeUnitStride;
      Device::Ring ring = h.device.ring(unit, unit + kCeR2Hp, true);
      CHECK(ring.base == pipe.src.bus && ring.entries == want.srcEntries && ring.words == kCeSrcDescWords);
      CHECK(ring.enabled && ring.pointer == pipe.src.theirsBus);
      CHECK((h.device.regs[unit + kRingMisc] & kRingMiscLoopCountDisable) != 0);
      CHECK(h.device.regs[unit + kSrcRingConsumerInt0] == 0 && h.device.regs[unit + kSrcRingConsumerInt1] == 0);
    }
    if (!pipe.hasDst) continue;
    const uint32_t unit = kUnitCe0Dst + want.pipe * kCeUnitStride;
    Device::Ring dst = h.device.ring(unit, unit + kCeR2Hp, true);
    CHECK(dst.base == pipe.dst.bus && dst.entries == want.dstEntries && dst.words == kCeDstDescWords && dst.enabled);
    CHECK((h.device.regs[unit + kCeDstRingCtrl] & kCeDstRingCtrlMaxLen) == want.bufferBytes);
    Device::Ring status = h.device.ring(unit + kCeStatusRingBase, unit + kCeStatusR2Hp, false);
    CHECK(status.base == pipe.status.bus && status.entries == want.dstEntries && status.words == kCeStatusDescWords);
    CHECK(status.enabled && status.pointer == pipe.status.theirsBus);
    CHECK(status.ringId == ((kRingIdCe0DstStatus + want.pipe) & 0xffu));   // only the rings the chip produces into carry one
    // Every buffer but the two elements a ring leaves free was posted.
    CHECK(pipe.rxCount == want.dstEntries - kCeDstKeepFree);
    CHECK(h.device.regs[unit + kCeR2Hp] == pipe.rxCount * kCeDstDescWords);
  }
  // A message out and its completion.
  const int buffer = ceClaim(h.ce);
  CHECK(buffer == 0);
  std::memset(h.ce.tx[buffer].va, 0x5a, 64);
  CHECK(ceSend(h.ce, h.device.io(), kCePipeMsgOut, unsigned(buffer), 64, 0x1234));
  CHECK(h.ce.tx[buffer].busy);
  h.device.run();
  CHECK(h.device.fromHost.size() == 1 && h.device.fromHost[0].first == 3 && h.device.fromHost[0].second.size() == 64);
  unsigned sent = 0, received = 0;
  cePoll(h.ce, h.device.io(), [&](uint32_t kind, uint32_t, uint8_t *, uint32_t, uint32_t) {
    if (kind == kCeSent) ++sent;
    if (kind == kCeReceived) ++received;
  });
  CHECK(sent == 1 && received == 0 && !h.ce.tx[buffer].busy);
  // A message in: the chip fills a posted buffer and reports it in the status ring.
  std::vector<uint8_t> message(100, 0xa5);
  h.device.toHost.push_back({2, message});
  h.device.run();
  uint32_t length = 0;
  cePoll(h.ce, h.device.io(), [&](uint32_t kind, uint32_t pipe, uint8_t *va, uint32_t bytes, uint32_t) {
    if (kind != kCeReceived) return;
    ++received;
    length = bytes;
    CHECK(pipe == 2 && va[0] == 0xa5);
  });
  CHECK(received == 1 && length == 100);
  CHECK(h.ce.received == 1 && h.ce.sent == 1 && h.ce.dropped == 0);
  // The buffer is free again once it has been given back.
  CHECK(cePostRx(h.ce, h.device.io(), kCePipeMsgIn) == 1);

  // Pipe 7 (kCePipeDiagIn, index 5) plans, posts 30 RX buffers, receives, and reposts cleanly.
  CHECK(kCeHostPipes[kCePipeDiagIn].pipe == 7 && h.ce.pipes[kCePipeDiagIn].pipe == 7);
  std::vector<uint8_t> diagMsg(128, 0x5c);
  h.device.toHost.push_back({7, diagMsg});
  h.device.run();
  uint32_t diagLen = 0, diagPipe = 0;
  cePoll(h.ce, h.device.io(), [&](uint32_t kind, uint32_t pipe, uint8_t *va, uint32_t bytes, uint32_t) {
    if (kind == kCeReceived && pipe == 7) {
      diagPipe = pipe;
      diagLen = bytes;
      CHECK(va[0] == 0x5c);
    }
  });
  CHECK(diagPipe == 7 && diagLen == 128 && h.ce.dropped == 0);
  CHECK(cePostRx(h.ce, h.device.io(), kCePipeDiagIn) == 1);

  // A ring never has every element filled: the last claim is refused.
  Host full;
  CHECK(full.start());
  unsigned claims = 0;
  for (;;) {
    const int slot = ceClaim(full.ce);
    if (slot < 0) break;
    if (!ceSend(full.ce, full.device.io(), kCePipeCtrlOut, unsigned(slot), 16, 0)) break;
    ++claims;
  }
  CHECK(claims == kCeSendBuffers);     // our own send buffers run out before pipe 0's sixteen elements do
  CHECK(full.ce.refused >= 1);

  // Opt-in CE4_SRC=256 (piano-wifi-dp-full23=1) vs default 32 entries.
  {
    Host hCe4;
    arenaInit(hCe4.arena, hCe4.device.memory.data(), kBusBase, uint32_t(hCe4.device.memory.size()));
    CHECK(cePlan(hCe4.ce, hCe4.arena, kCePipeMaskWithHtt, true));
    CHECK(hCe4.ce.pipes[kCePipeHttOut].src.entries == 256u);
    ceProgram(hCe4.ce, hCe4.device.io());
    Device::Ring ce4 = hCe4.device.ring(kUnitCe0Src + 4u * kCeUnitStride, kUnitCe0Src + 4u * kCeUnitStride + kCeR2Hp, true);
    CHECK(ce4.entries == 256u && ce4.words == kCeSrcDescWords && ce4.enabled);
    CHECK((hCe4.device.regs[kUnitCe0Src + 4u * kCeUnitStride + kRingBaseMsb] & ~0xffu) == 0x40000u);
    CHECK(h.ce.pipes[kCePipeHttOut].src.entries == 32u);
  }

  // The teardown disables every ring.
  ceStop(h.ce, h.device.io());
  for (unsigned i = 0; i < kCeHostPipeCount; ++i) {
    const CeHostPipe &want = kCeHostPipes[i];
    if (want.srcEntries) CHECK(h.device.regs[kUnitCe0Src + want.pipe * kCeUnitStride + kRingMisc] == 0);
    if (want.dstEntries) CHECK(h.device.regs[kUnitCe0Dst + want.pipe * kCeUnitStride + kRingMisc] == 0);
  }

  // An arena with no room is refused, and nothing of it is used.
  Ce small;
  Arena tiny;
  std::vector<uint8_t> little(32 * 1024, 0);
  arenaInit(tiny, little.data(), kBusBase, uint32_t(little.size()));
  CHECK(!cePlan(small, tiny));
}

// ================================================================================================ the ladder, end to end
static void testLadder()
{
  Host h;
  CHECK(h.start());
  LinkOptions options;
  h.begin(options);
  h.firmware.sendReady();
  CHECK(h.run() == kLinkDone);
  CHECK(h.link.error == kLinkErrNone && linkFinished(h.link));
  // The transport's handshake.
  CHECK(h.firmware.connectSeen && h.firmware.setupSeen);
  CHECK(h.link.htc.credits == h.firmware.credits && h.link.htc.creditSize == h.firmware.creditSize);
  CHECK(h.link.endpoint == int(h.firmware.wmiEndpoint));
  CHECK(h.link.htc.ep[h.firmware.wmiEndpoint].ulPipe == 3 && h.link.htc.ep[h.firmware.wmiEndpoint].dlPipe == 2);
  CHECK(h.link.htc.creditReports >= 1 && h.link.htc.creditsGiven >= 1);
  // The chip's capability, as the firmware answered it.
  CHECK(h.link.caps.seen && h.link.caps.rfChains == 2 && h.link.caps.boardId == 0x21 && h.link.caps.memRequests == 0);
  CHECK(h.link.caps.bitmapSeen && h.link.caps.serviceBitmap[0] == 0x1);
  // The initialisation command the firmware read back: the resource configuration of this chip's own entry.
  CHECK(h.firmware.initSeen && h.firmware.initWords == kWmiResourceConfigWords);
  CHECK(h.firmware.cfg[0] == kWmiCfgNumVdevs && h.firmware.cfg[1] == kWmiCfgNumPeers && h.firmware.cfg[5] == kWmiCfgNumTids);
  CHECK(h.firmware.cfg[2] == kWmiCfgNumOffloadPeers && h.firmware.cfg[3] == kWmiCfgNumOffloadReorderBuffs);
  CHECK(h.firmware.cfg[7] == 3 && h.firmware.cfg[8] == 3);                      // two chains: the mask is 0b11
  CHECK(h.firmware.cfg[9] == kWmiCfgRxTimeoutLoPri && h.firmware.cfg[12] == kWmiCfgRxTimeoutHiPri);
  CHECK(h.firmware.cfg[13] == kWmiCfgDecapModeEthernet && h.firmware.cfg[53] == kWmiCfgUsePdevId);
  CHECK(h.firmware.cfg[35] == kWmiCfgNumKeepAlivePattern && h.firmware.cfg[59] == kWmiCfgMaxBssidRxFilters);
  CHECK(h.firmware.cfg[56] == kWmiCfgPeerMapUnmapVersion);
  CHECK(h.firmware.cfg[43] == kWmiCfgFlag1 && h.firmware.cfg[62] == kWmiCfgNumMaxStaVdevs &&
        h.firmware.cfg[67] == kWmiCfgFlags2);
  CHECK(h.firmware.cfg[68] == kWmiCfgHostSvcFlagsBase && h.firmware.cfg[69] == kWmiCfgMaxRnrNeighbours);
  CHECK(h.firmware.cfg[80] == kWmiCfgNumMaxActiveVdevs && h.firmware.cfg[81] == kWmiCfgNumMaxMloLinkPerBss);
  CHECK(h.firmware.wmiConnectAlloc == h.firmware.credits - 1);
  CHECK(h.firmware.cfg[28] == kWmiCfgNumMsduDesc && h.firmware.cfg[21] == kWmiCfgTxDbgLogSize);
  // The ready event: the chip's own address, which the macOS side will publish.
  CHECK(h.link.ready.seen && std::memcmp(h.link.ready.mac, h.firmware.mac, 6) == 0);
  // The virtual device: a station, with the chip's address and one stream entry per band.
  CHECK(h.firmware.vdevSeen && h.firmware.vdevType == kWmiVdevTypeStation && h.firmware.vdevStreams == kWmiBandCount);
  CHECK(h.firmware.createNss[0] == 2 && h.firmware.createNss[1] == 2);
  CHECK(std::memcmp(h.firmware.vdevMac, h.firmware.mac, 6) == 0);
  // The scan: passive, every channel of the two bands, and no network asked for by name.
  CHECK(h.firmware.scanSeen && (h.firmware.scanFlags & kWmiScanFlagPassive));
  CHECK(h.firmware.scanFlags & kWmiScanFlagChanStatEvent);
  // P23b: the channels the firmware's regulatory event allows (the model's: the lower band, 5180-5240 and the radar channels
  // 5260-5320), not the static 22 — the radar ones included, which a passive scan may listen on.
  CHECK(h.link.chanListFromEvent && h.firmware.scanChannels == h.link.chanList.count && h.firmware.scanChannels == 21);
  CHECK(h.firmware.channelList.size() == 21 && h.firmware.channelList[0] == kScanChannels24[0]);
  CHECK(h.firmware.channelList[kScanChannelCount24] == kScanChannels5[0]);
  CHECK(std::find(h.firmware.channelList.begin(), h.firmware.channelList.end(), 5260u) != h.firmware.channelList.end());
  CHECK(h.firmware.scanSsids == 0 && h.firmware.scanBssids == 1);
  // What the scan found: three networks, the strongest signal of the repeated one, the one with no name marked.
  CHECK(h.link.scanStarted && h.link.scanCompleted && h.link.scanReason == kWmiScanReasonCompleted);
  CHECK(h.link.scan.count == 3 && h.link.scan.frames == 4 && h.link.scan.beacons == 3 && h.link.scan.probes == 1);
  CHECK(std::string(h.link.scan.entries[0].ssid) == "piano-test" && h.link.scan.entries[0].rssi == -30);
  CHECK(h.link.scan.entries[0].beacons == 2 && h.link.scan.entries[0].channel == 6 && h.link.scan.entries[0].freq == 2437);
  CHECK(h.link.scan.entries[1].hidden && h.link.scan.entries[1].ssidLength == 0 && h.link.scan.entries[1].freq == 5180);
  CHECK(std::string(h.link.scan.entries[2].ssid) == "piano-probe" && h.link.scan.entries[2].probes == 1);
  CHECK(h.link.scan.dropped == 0 && h.link.scan.ignored == 0);
  // The teardown: nothing to stop (the scan ended by itself), the virtual device deleted.
  CHECK(!h.firmware.stopSeen && h.firmware.deleteSeen);
  CHECK(h.link.unexpected == 0 && h.ce.dropped == 0 && h.ce.refused == 0);
  // Every step was announced, in the ladder's order: 601, the data interface (625), 602 to 606, the radio's set-up (620-623),
  // the data interface's version and the receive rings (627, 628) before VDEV creation, then 607 to 609, stats (626),
  // teardown and done.
  static const int expected[] = {kLinkTransport,  kLinkConnectHtt, kLinkConnect,    kLinkSetup,      kLinkCapability,
                                 kLinkInit,       kLinkReadyWait,  kLinkHwMode,     kLinkPdevParams, kLinkChanList,
                                 kLinkHttVersion, kLinkRxRings,    kLinkVdev,       kLinkScanStart,  kLinkScanning,
                                 kLinkStats,      kLinkTeardown,   kLinkDone};
  CHECK(h.steps.size() == sizeof expected / sizeof expected[0]);
  for (unsigned i = 0; i < h.steps.size() && i < sizeof expected / sizeof expected[0]; ++i) CHECK(h.steps[i].first == expected[i]);
  // The address in a log line: masked unless the owner asked for all of it.
  char masked[32] = {}, full[32] = {};
  scanFormatBssid(h.link.scan.entries[0], false, masked, sizeof masked);
  scanFormatBssid(h.link.scan.entries[0], true, full, sizeof full);
  CHECK(std::string(masked) == "02:11:22:**:**:**");
  CHECK(std::string(full) == "02:11:22:33:44:55");
}

// ====================================================== the radio's set-up before the virtual device (P22, section 10.27)
static void testRadioSetup()
{
  {   // the whole order: the hardware mode, the six parameters, the regulatory event, the channel list, the device, the scan
    Host h;
    CHECK(h.start());
    h.begin(LinkOptions{});
    h.firmware.sendReady();
    CHECK(h.run(800) == kLinkDone);
    CHECK(h.firmware.hwModeSeen && h.firmware.hwModeIndex == kWmiHwModeDbs && h.firmware.hwModePdev == kWmiPdevIdSoc);
    CHECK(h.firmware.hwModeBands == 0);
    CHECK(h.link.hwModeSent && h.link.hwModeAnswered && h.link.hwModeStatus == 0);
    CHECK(h.firmware.paramsSeen == kPdevParamCount && h.firmware.params.size() == kPdevParamCount);
    CHECK(h.firmware.params[0].first == kWmiPdevParamPmfQos && h.firmware.params[0].second == 1);
    CHECK(h.firmware.params[1].first == kWmiPdevParamDynamicBw && h.firmware.params[1].second == 1);
    CHECK(h.firmware.params[2].first == kWmiPdevParamArpAcOverride && h.firmware.params[2].second == 0);
    CHECK(h.firmware.params[3].first == kWmiPdevParamMeshMcastEnable && h.firmware.params[3].second == 1);
    CHECK(h.firmware.params[4].first == kWmiPdevParamTxChainMask && h.firmware.params[4].second == 0x3);
    CHECK(h.firmware.params[5].first == kWmiPdevParamRxChainMask && h.firmware.params[5].second == 0x3);
    // The regulatory event the firmware sent, as the driver read it.
    CHECK(h.link.reg.seen && !h.link.reg.extended && std::string(h.link.reg.alpha2) == "CN");
    CHECK(h.link.reg.rules24 == 1 && h.link.reg.rules5 == 2 && h.link.reg.ruleCount == 3 && h.link.reg.rulesDropped == 0);
    CHECK(h.link.reg.dfsRegion == 2 && h.link.reg.maxBw5 == 80);
    // The channel list: only the channels its rules allow, the radar ones marked passive.
    CHECK(h.firmware.chanListSeen && h.link.chanListSent && h.link.chanListFromEvent);
    CHECK(h.firmware.chanListPdev == kWmiPdevIdSoc && h.firmware.chanListFlags == kWmiChanListRegDomainUpdate);
    CHECK(h.firmware.chanListCount == h.link.chanList.count && h.firmware.chanListCount > 0);
    CHECK(h.link.chanList.count == 13 + 4 + 4);     // the lower band whole, 5180-5240 and 5260-5320
    CHECK(h.link.chanList.radar == 4 && h.link.chanList.passive == 4);
    CHECK(h.link.chanList.left5 == 17);             // every 5 GHz channel outside the rules
    bool found5180 = false, found5260Passive = false, found5500 = false;
    for (const auto &entry : h.firmware.chanEntries) {
      if (entry.first == 5180) found5180 = (entry.second & kWmiChanInfoModeMask) == kWmiModeLegacy5;
      if (entry.first == 5260) found5260Passive = (entry.second & kWmiChanInfoPassive) && (entry.second & kWmiChanInfoDfs);
      if (entry.first == 5500) found5500 = true;
    }
    CHECK(found5180 && found5260Passive && !found5500);
    // The order the commands went out in: the mode, the parameters, the list, the device, the scan.
    const std::vector<uint32_t> &order = h.firmware.commandOrder;
    // (the MAC configuration follows the mode, the firmware's extended capability having announced one)
    CHECK(order.size() >= 11);
    CHECK(order[0] == uint32_t(kWmiCmdInit));
    CHECK(order[1] == uint32_t(kWmiCmdPdevSetHwMode));
    CHECK(order[2] == uint32_t(kWmiCmdPdevSetHwMode) + 1);
    for (unsigned i = 0; i < kPdevParamCount; ++i) CHECK(order[3 + i] == uint32_t(kWmiCmdPdevSetParam));
    CHECK(order[3 + kPdevParamCount] == uint32_t(kWmiCmdScanChanList));
    CHECK(order[4 + kPdevParamCount] == uint32_t(kWmiCmdVdevCreate));
    CHECK(order[5 + kPdevParamCount] == uint32_t(kWmiCmdStartScan));
    CHECK(h.link.scan.count == 3 && h.link.unexpected == 0 && h.link.unknownEvents == 0);
  }
  {   // the extended regulatory event: the same rules, read through the longer header and the wider rule
    Host h;
    CHECK(h.start());
    h.firmware.regExtended = true;
    h.begin(LinkOptions{});
    h.firmware.sendReady();
    CHECK(h.run(800) == kLinkDone);
    CHECK(h.link.reg.seen && h.link.reg.extended && h.link.reg.ruleCount == 3);
    CHECK(h.link.chanListFromEvent && h.link.chanList.count == 21 && h.link.chanList.radar == 4);
  }
  {   // a firmware that sends no regulatory event: the wait runs out and the list is this driver's own
    Host h;
    CHECK(h.start());
    h.firmware.sendReg = false;
    LinkOptions options;
    options.regWaitMs = 60;
    h.begin(options);
    h.firmware.sendReady();
    CHECK(h.run(800) == kLinkDone);
    CHECK(!h.link.reg.seen && h.link.chanListSent && !h.link.chanListFromEvent);
    CHECK(h.link.chanList.count == kAssocChannelCount && h.link.chanList.radar > 0);
    CHECK(h.firmware.chanListCount == kAssocChannelCount);
  }
  {   // the address of the virtual device: the firmware's own when it has one
    Host h;
    CHECK(h.start());
    h.begin(LinkOptions{});
    h.firmware.sendReady();
    CHECK(h.run(800) == kLinkDone);
    CHECK(std::memcmp(h.firmware.vdevMac, h.firmware.mac, 6) == 0);
    CHECK(std::string(h.link.vdevMacFrom).find("ready event") != std::string::npos);
  }
  {   // the firmware's own address is all zeros but one address follows the event: that one is used (the tablet's case)
    Host h;
    CHECK(h.start());
    std::memset(h.firmware.mac, 0, sizeof h.firmware.mac);
    h.firmware.extraMacs = 1;
    h.begin(LinkOptions{});
    h.firmware.sendReady();
    CHECK(h.run(800) == kLinkDone);
    CHECK(h.link.ready.extraMacSeen);
    CHECK(std::memcmp(h.firmware.vdevMac, h.firmware.extraMac, 6) == 0);
  }
  {   // no address anywhere: a locally administered one of piano's own, and never all zeros
    Host h;
    CHECK(h.start());
    std::memset(h.firmware.mac, 0, sizeof h.firmware.mac);
    h.begin(LinkOptions{});
    h.firmware.sendReady();
    CHECK(h.run(800) == kLinkDone);
    CHECK(std::memcmp(h.firmware.vdevMac, kLocalMac, 6) == 0);
    CHECK((h.firmware.vdevMac[0] & 0x3) == 0x2);   // locally administered, not a group address
  }
  {   // every piece off: the ladder is the one of the first level 6 boot (a device straight after the ready event)
    Host h;
    CHECK(h.start());
    LinkOptions options;
    options.pre = 0;
    h.begin(options);
    h.firmware.sendReady();
    CHECK(h.run(800) == kLinkDone);
    CHECK(!h.firmware.hwModeSeen && h.firmware.paramsSeen == 0 && !h.firmware.chanListSeen);
    // (the MAC configuration the extended capability announced goes out whatever bit 0 says)
    CHECK(h.firmware.commandOrder[1] == uint32_t(kWmiCmdPdevSetHwMode) + 1);
    CHECK(h.firmware.commandOrder[2] == uint32_t(kWmiCmdVdevCreate));
  }
  {   // bit 6: no scan at all — the device is created, the level holds, then the teardown deletes it
    Host h;
    CHECK(h.start());
    LinkOptions options;
    options.pre = kPreDefault | kPreNoScan;
    options.holdMs = 60;
    h.begin(options);
    h.firmware.sendReady();
    CHECK(h.run(800) == kLinkDone);
    CHECK(h.firmware.vdevSeen && !h.firmware.scanSeen && h.firmware.deleteSeen);
    CHECK(h.link.scan.count == 0 && h.link.error == kLinkErrNone);
  }
  {   // a hardware mode the firmware refuses: logged, and the ladder goes on (its own host does not wait for the answer)
    Host h;
    CHECK(h.start());
    h.firmware.hwModeStatus = 1;
    h.begin(LinkOptions{});
    h.firmware.sendReady();
    CHECK(h.run(800) == kLinkDone);
    CHECK(h.link.hwModeAnswered && h.link.hwModeStatus == 1 && h.link.error == kLinkErrNone);
  }
  {   // an event this level knows nothing about: its identifier is kept for the log
    Host h;
    CHECK(h.start());
    h.begin(LinkOptions{});
    h.firmware.sendReady();
    for (unsigned i = 0; i < 800 && h.link.step != kLinkScanning; ++i) h.turn();
    uint8_t buffer[32] = {};
    put32(buffer, 16u | uint32_t(0x123) << kWmiTlvTagShift);
    h.firmware.event(0x04044, buffer, 4 + 16);
    h.turn();
    h.turn();
    CHECK(h.link.unknownEvents == 1 && h.link.unknownEvent[0] == 0x04044);
    CHECK(h.run(800) == kLinkDone);
  }
}

// ================================================= the receive buffers and the scan's diagnostics (P23, section 10.28)
static void testReceiveBuffers()
{
  {   // the monitor-status rings left out (piano-wifi-l6pre bit 10): five rings announced, the ladder still completes
    Host h;
    CHECK(h.start());
    LinkOptions options;
    options.pre = kPreDefault | kPreNoMonStatus;
    h.begin(options);
    h.firmware.sendReady();
    CHECK(h.run(1200) == kLinkDone);
    CHECK(h.link.error == kLinkErrNone && h.link.srngSent == kHttRings);
    CHECK(h.firmware.versionBytes == 4 && h.firmware.httOption == 0 && h.firmware.versionCalls == 1);
    CHECK(h.htt.announced == kHttRings - 2);
    CHECK(!h.htt.ring[kHttStatus0].announced && !h.htt.ring[kHttStatus1].announced);
  }
  CHECK((kPreDefault & kPreRbmSw1) != 0);
  {   // RBM=4 (firmware manager) when kPreRbmSw1 is cleared, plus all seven RXDMA rings announced before VDEV/scan
    Host h;
    CHECK(h.start());
    LinkOptions options;
    options.pre = kPreDefault & ~kPreRbmSw1;
    options.requestTclV2 = true;
    h.begin(options);
    h.firmware.sendReady();
    CHECK(h.run(1200) == kLinkDone);
    CHECK(h.link.error == kLinkErrNone);
    // the data interface, before the message interface, then its version
    CHECK(h.firmware.httConnectSeen && h.link.httEndpoint == int(h.firmware.httEndpoint) && !h.link.httRefused);
    CHECK(h.link.endpoint == int(h.firmware.wmiEndpoint));
    CHECK(h.link.htc.ep[h.firmware.httEndpoint].ulPipe == 4 && h.link.htc.ep[h.firmware.httEndpoint].dlPipe == 1);
    CHECK(!h.link.htc.ep[h.firmware.httEndpoint].creditFlow);
    CHECK(h.firmware.httVersionSeen && h.htt.versionSeen && h.htt.versionMajor == kHttVersionMajor);
    CHECK(h.firmware.versionBytes == 8 && h.firmware.httOption == 0x00020405);
    // the seven rings, as the firmware read them (refill0 + per-MAC buf/err/mon x 2)
    CHECK(h.firmware.srngSeen == kHttRings && h.htt.announced == kHttRings && h.link.srngSent == kHttRings);
    const auto *refill = h.firmware.ringOf(kHttRingHost1ToFwRxbuf, 0);
    CHECK(refill && refill->kind == kHttSwToSw && refill->entryWords == kRxBufEntryWords);
    CHECK(refill && refill->sizeWords == kRxRefillEntries * kRxBufEntryWords && !(refill->flags & kHttSrngLoopCountDisable));
    CHECK(refill && refill->w11 == kHttSrngW11RxdmaBuf && refill->w12 == kHttSrngW12RxdmaBuf);
    for (uint32_t radio = 1; radio <= kRxRadios; ++radio) {
      const auto *mac = h.firmware.ringOf(kHttRingRxdmaHostBuf, radio);
      CHECK(mac && mac->kind == kHttSwToHw && mac->sizeWords == kRxMacBufEntries * kRxBufEntryWords);
      CHECK(mac && (mac->flags & kHttSrngLoopCountDisable));
      CHECK(mac && mac->w11 == kHttSrngW11RxdmaBuf && mac->w12 == kHttSrngW12RxdmaBuf);
      const auto *errors = h.firmware.ringOf(kHttRingRxdmaNonMonitorDest, radio);
      CHECK(errors && errors->kind == kHttHwToSw && errors->entryWords == kRxDmaDstEntryWords);
      CHECK(errors && errors->sizeWords == kRxErrDstEntries * kRxDmaDstEntryWords);
      CHECK(errors && errors->w11 == kHttSrngW11RxdmaErr && errors->w12 == kHttSrngW12RxdmaErr);
      const auto *status = h.firmware.ringOf(kHttRingRxdmaMonitorStatus, radio);
      CHECK(status && status->kind == kHttSwToHw && status->sizeWords == kRxMonStatusEntries * kRxBufEntryWords);
      CHECK(status && status->w11 == kHttSrngW11MonStatus && status->w12 == kHttSrngW12MonStatus);
    }
    // the scan round runs with HTT version and RX rings already announced before VDEV/scan
    CHECK(h.link.rounds[0].ran && h.link.rounds[0].completed && h.link.rounds[0].mgmtFrames == 4);
    CHECK(!h.link.rounds[1].ran);
    CHECK(h.link.rounds[0].networks == 3 && h.link.scan.count == 3);
    CHECK(h.firmware.framesDropped == 0 && h.firmware.framesDelivered == 4 && h.firmware.scansSeen == 1);
    // the buffers the firmware took are the refill ring's; the manager they return to is the firmware's own by default
    CHECK(h.firmware.refillRbm == kRxBufRbmFw && h.firmware.refillCookieMax < kRxRefillEntries);
    // the status buffers the hardware took were given back, and so was every error entry on both MACs
    CHECK(h.firmware.statusTaken > 0 && h.htt.statusRecycled == h.firmware.statusTaken);
    CHECK(h.htt.errorsSeen == kRxRadios);
    for (uint32_t radio = 1; radio <= kRxRadios; ++radio) {
      const auto *errors = h.firmware.ringOf(kHttRingRxdmaNonMonitorDest, radio);
      CHECK(errors && h.firmware.word(errors->tail) == h.firmware.word(errors->head));
    }
    // the channel visits and the radio's statistics: the radio hears in round 0
    CHECK(h.link.rounds[0].visits == 21);   // the regulatory list's channels
    CHECK(h.link.rounds[0].visitStarts == 21);
    CHECK(h.link.rounds[0].visit[0].freq == kScanChannels24[0] && h.link.rounds[0].visit[0].rxFrames == 1500);
    CHECK(h.link.rounds[0].visit[0].noiseFloor == -96 && h.link.rounds[0].visit[0].busy == 4000);
    CHECK(h.link.rounds[0].stats.seen && h.link.rounds[0].stats.locMpdus == 4 && h.link.rounds[0].stats.rxCycles == 30000);
    CHECK(h.link.rounds[0].stats.mpduErrs == 0);
    CHECK(h.firmware.statsRequests == 1);
    // the event counts: every channel-information event and every management frame, by identifier
    uint32_t chanInfo = 0, mgmt = 0, stats = 0;
    for (uint32_t i = 0; i < h.link.eventKinds; ++i) {
      if (h.link.eventCount[i].id == kWmiEvtChanInfo) chanInfo = h.link.eventCount[i].count;
      if (h.link.eventCount[i].id == kWmiEvtMgmtRx) mgmt = h.link.eventCount[i].count;
      if (h.link.eventCount[i].id == kWmiEvtUpdateStats) stats = h.link.eventCount[i].count;
    }
    CHECK(chanInfo == 2 * 21 && mgmt == 4 && stats == 1 && h.link.eventKindsDropped == 0);
    CHECK(h.link.unexpected == 0 && h.link.unknownEvents == 0 && h.ce.dropped == 0);
  }
  {   // default kPreDefault enables RBM=6 (software ring 1) as stock Kiwi has it
    Host h;
    CHECK(h.start(true, true));
    LinkOptions options;
    CHECK((options.pre & kPreRbmSw1) != 0);
    h.begin(options);
    h.firmware.sendReady();
    // A kSVC_WMI_CONTROL_DIAG frame on CE pipe 7 is ignored/counted safely and reposted without error.
    h.device.toHost.push_back({7, std::vector<uint8_t>(64, 0x33)});
    CHECK(h.run(1200) == kLinkDone);
    CHECK(h.firmware.refillRbm == kRxBufRbmSw1 && h.link.rounds[0].mgmtFrames == 4);
    CHECK(h.link.diagCeFrames == 1 && h.link.badMessages == 0 && h.link.unexpected == 0);
  }
  {   // a firmware that refuses the data interface: no rings, one round, and the level still finishes
    Host h;
    CHECK(h.start());
    h.firmware.answerHtt = false;
    h.begin(LinkOptions{});
    h.firmware.sendReady();
    CHECK(h.run(1200) == kLinkDone);
    CHECK(h.link.httRefused && h.link.httEndpoint < 0 && h.firmware.srngSeen == 0);
    CHECK(!h.link.rounds[1].ran && h.link.rounds[0].mgmtFrames == 0 && h.firmware.scansSeen == 1);
  }
  {   // statistics that never come: the wait runs out, scan results stand
    Host h;
    CHECK(h.start());
    h.firmware.answerStats = false;
    LinkOptions options;
    options.statsWaitMs = 40;
    h.begin(options);
    h.firmware.sendReady();
    CHECK(h.run(1200) == kLinkDone);
    CHECK(!h.link.rounds[0].stats.seen && h.firmware.statsRequests == 1);
    CHECK(h.link.rounds[0].mgmtFrames == 4);
  }
  {   // without bit 7: no data interface, four pipes' worth of messages, one round
    Host h;
    CHECK(h.start());
    LinkOptions options;
    options.pre = kPreDefault & ~kPreRxRings;
    h.begin(options);
    h.firmware.sendReady();
    CHECK(h.run(1200) == kLinkDone);
    CHECK(!h.firmware.httConnectSeen && h.link.httEndpoint < 0 && h.firmware.scansSeen == 1);
    CHECK(h.link.rounds[0].stats.seen && h.link.rounds[0].mgmtFrames == 0);
  }
  {   // the first two tablet boots' level 6 (no pipe 4, no rings planned): the bit alone changes nothing
    Host h;
    CHECK(h.start(false));
    h.begin(LinkOptions{});
    h.firmware.sendReady();
    CHECK(h.run(1200) == kLinkDone);
    CHECK(!h.firmware.httConnectSeen && h.firmware.scansSeen == 1 && !h.ce.pipes[4].hasSrc);
  }
  {   // the rings themselves: full before they are announced, one entry always free, the cookies naming their buffers
    Host h;
    CHECK(h.start());
    const HttRing &refill = h.htt.ring[kHttRefill];
    CHECK(*refill.head == (kRxRefillEntries - 1) * kRxBufEntryWords && *refill.tail == 0);
    CHECK(h.htt.refillPosted == kRxRefillEntries - 1);
    // Pin the port's current layout independently of its word counts. These are not stock captures.
    uint8_t message[64];
    std::memset(message, 0xa5, sizeof message);
    Htc transport{};
    transport.ep[3].used = true;
    const uint32_t bytes = httBuildSrngSetup(message + 8, 56, refill);
    CHECK(bytes == 52 && htcPrepare(transport, 3, message, bytes) == 60);
    CHECK(get32(message) == 0x00340003 && get32(message + 8) == 0x0205000b);
    CHECK(get32(message + 12) == refill.bus && get32(message + 16) == 0);
    CHECK(get32(message + 20) == 0x00028000);
    CHECK(get32(message + 24) == refill.headBus && get32(message + 28) == 0);
    CHECK(get32(message + 32) == refill.tailBus && get32(message + 36) == 0);
    for (unsigned i = 40; i < 52; ++i) CHECK(message[i] == 0);
    CHECK(get32(message + 52) == kHttSrngW11RxdmaBuf && get32(message + 56) == kHttSrngW12RxdmaBuf);
    CHECK(get32(message + 60) == 0xa5a5a5a5);
    CHECK(httBuildSrngSetup(message + 8, 56, refill, false) == 52);
    CHECK(get32(message + 52) == 0u && get32(message + 56) == 0u);
    CHECK(httBuildSrngSetup(message, 16, refill) == 0);
    const uint32_t headers[6] = {0x0100010b, 0x0007010b, 0x0101010b, 0x0100020b, 0x0007020b, 0x0101020b};
    const uint32_t sizes[6] = {0x02022000, 0x00082000, 0x02020800, 0x02022000, 0x00082000, 0x02020800};
    const uint32_t w11s[6] = {kHttSrngW11RxdmaBuf, kHttSrngW11RxdmaErr, kHttSrngW11MonStatus,
                              kHttSrngW11RxdmaBuf, kHttSrngW11RxdmaErr, kHttSrngW11MonStatus};
    const uint32_t w12s[6] = {kHttSrngW12RxdmaBuf, kHttSrngW12RxdmaErr, kHttSrngW12MonStatus,
                              kHttSrngW12RxdmaBuf, kHttSrngW12RxdmaErr, kHttSrngW12MonStatus};
    for (unsigned i = 0; i < 6; ++i) {
      CHECK(httBuildSrngSetup(message, sizeof message, h.htt.ring[1 + i], true) == 52);
      CHECK(get32(message) == headers[i] && get32(message + 12) == sizes[i]);
      CHECK(get32(message + 44) == w11s[i] && get32(message + 48) == w12s[i]);
      CHECK(httBuildSrngSetup(message, sizeof message, h.htt.ring[1 + i], false) == 52);
      CHECK(get32(message + 44) == 0u && get32(message + 48) == 0u);
    }
    uint8_t version[16];
    std::memset(version, 0xa5, sizeof version);
    CHECK(!httBuildVersionReq(nullptr, 4) && !httBuildVersionReq(version + 8, 3));
    CHECK(!httBuildVersionReq(version + 8, 7, true) && get32(version + 8) == 0xa5a5a5a5);
    const uint32_t kiwi = httBuildVersionReq(version + 8, 4);
    CHECK(kiwi == 4 && htcPrepare(transport, 3, version, kiwi) == 12);
    CHECK(get32(version) == 0x00040003 && get32(version + 8) == 0 && get32(version + 12) == 0xa5a5a5a5);
    const uint32_t request = httBuildVersionReq(version + 8, 8, true);
    CHECK(request == 8 && htcPrepare(transport, 3, version, request) == 16);
    CHECK(get32(version) == 0x00080003 && get32(version + 8) == 0 && get32(version + 12) == 0x00020405);
    // a status ring uses stock Kiwi RBM=SW3 (8), 0x580 (1408 B) aligned buffers, and in-bounds SPT cookies (< 65536),
    // and when hardware takes everything it is refilled whole, never past the one free entry
    HttRing &status = h.htt.ring[kHttStatus0];
    for (uint32_t radio = 0; radio < kRxRadios; ++radio) {
      const HttRing &st = h.htt.ring[httStatusIndex(radio)];
      const uint32_t w1First = get32(st.va + 4);
      const uint32_t w1Last = get32(st.va + (kRxMonStatusEntries - 2) * st.entryWords * 4 + 4);
      CHECK(((w1First >> kRxBufRbmShift) & 0xfu) == kRxBufRbmSw3);
      CHECK(((w1Last >> kRxBufRbmShift) & 0xfu) == kRxBufRbmSw3);
      CHECK((w1First >> kRxBufCookieShift) == httMonStatusCookie(radio, 0));
      CHECK((w1Last >> kRxBufCookieShift) == httMonStatusCookie(radio, kRxMonStatusEntries - 2));
      CHECK((w1Last >> kRxBufCookieShift) < 65536u);
      CHECK((h.htt.statusBus[radio][0] & 127u) == 0);
      CHECK(h.htt.statusBus[radio][1] - h.htt.statusBus[radio][0] == kRxMonStatusBufferBytes);
    }
    status.announced = true;
    *status.tail = *status.head;   // the hardware took every buffer
    httTurn(h.htt);
    CHECK(h.htt.statusRecycled == kRxMonStatusEntries - 1);
    CHECK(*status.head == ((*status.tail / kRxBufEntryWords + kRxMonStatusEntries - 1) % kRxMonStatusEntries) * kRxBufEntryWords);
    const uint32_t w1Recycled = get32(status.va + (kRxMonStatusEntries - 1) * status.entryWords * 4 + 4);
    CHECK(((w1Recycled >> kRxBufRbmShift) & 0xfu) == kRxBufRbmSw3);
    CHECK((w1Recycled >> kRxBufCookieShift) == httMonStatusCookie(0, 0));
    // a window too small for the rings: refused, and level 6 goes on without them
    HttRx small;
    Arena tiny;
    std::vector<uint8_t> little(256 * 1024, 0);
    arenaInit(tiny, little.data(), kBusBase, uint32_t(little.size()));
    CHECK(!httPlan(small, tiny, false));
  }
}

static void testOneBand(bool shortScan)
{
  Host h;
  CHECK(h.start());
  h.firmware.credits = 2;
  h.firmware.creditSize = 2176;
  LinkOptions options;
  options.with5GHz = false;
  options.shortScan = shortScan;
  options.pre = kPreDefault | kPreNoMonStatus;
  std::memcpy(options.country, "CN", 3);
  h.begin(options);
  h.firmware.sendReady();
  CHECK(h.run() == kLinkDone);
  CHECK(h.link.chanListChannels == kScanChannelCount24);
  const std::vector<uint32_t> expected = shortScan ? std::vector<uint32_t>{2412, 2437, 2462}
      : std::vector<uint32_t>(kScanChannels24, kScanChannels24 + kScanChannelCount24);
  CHECK(h.firmware.scanChannels == expected.size() && h.firmware.channelList == expected);
  CHECK(h.link.scanCompleted && !h.link.scanTimedOut && h.firmware.deleteSeen);
}

static void testScanBatches(bool handOff)
{
  LinkOptions options;
  options.with5GHz = false;
  options.batchScan = true;
  options.handOff = handOff;
  options.firstChannel = handOff ? 11 : 0;
  options.pre = kPreDefault | kPreNoMonStatus;
  std::memcpy(options.country, "CN", 3);
  for (unsigned mode = 0; mode < 3; ++mode) {
    Host h;
    CHECK(h.start());
    h.firmware.credits = 2;
    h.firmware.creditSize = 2176;
    h.firmware.expectBatches = true;
    h.begin(options);
    h.firmware.sendReady();
    for (unsigned i = 0; i < 500 && !h.link.batchIndex; ++i) h.turn();
    CHECK(h.link.batchCount == 5 && h.link.batchIndex == 1 && h.link.batches[0].completed);
    const std::vector<uint32_t> first = handOff ? std::vector<uint32_t>{2462, 2437, 2412}
                                                : std::vector<uint32_t>{2412, 2437, 2462};
    CHECK(h.firmware.channelList == first);
    // An old completion in the gap or during the second request must never advance the batch.
    h.firmware.sendScanEvent(kWmiScanEvCompleted, 0, 2462);
    h.turn();
    CHECK(h.link.batchIndex == 1 && h.firmware.scansSeen == 1);
    if (mode != 0) h.firmware.answerScanCompleted = false;
    for (unsigned i = 0; i < 100 && h.firmware.scansSeen < 2; ++i) h.turn();
    // The model delivers a normal completion in the same turn it receives START_SCAN.
    CHECK(h.firmware.scansSeen == 2 && h.link.batchIndex == (mode == 0 ? 2u : 1u));
    if (mode != 0) {
      h.firmware.scanIdSeen = kWmiScanId;
      h.firmware.sendScanEvent(kWmiScanEvCompleted, 0, 2462);
      h.turn();
      CHECK(h.link.batchIndex == 1 && h.link.step == kLinkScanning);
      h.firmware.scanIdSeen = kWmiScanId + 2;
      if (mode == 1) h.firmware.sendScanEvent(kWmiScanEvCompleted, kWmiScanReasonCancelled, 0);
      else h.turn(options.scanWaitMs + 10);
      CHECK(h.run() == kLinkStopped && h.firmware.scansSeen == 2);
      CHECK(h.link.error == (mode == 1 ? kLinkErrScan : kLinkErrTimeout));
      continue;
    }
    CHECK(h.run(800) == (handOff ? kLinkHandOff : kLinkDone) && h.firmware.scansSeen == 5);
    CHECK(h.link.batchRequested == 13 && h.link.scanChannels == 13);
    std::sort(h.firmware.visited.begin(), h.firmware.visited.end());
    CHECK(h.firmware.visited == std::vector<uint32_t>(kScanChannels24, kScanChannels24 + kScanChannelCount24));
    for (unsigned i = 0; i < h.link.batchCount; ++i) {
      const ScanBatch &b = h.link.batches[i];
      CHECK(b.completed && b.count <= 3 && b.visits == b.count && b.networks == 3);
      if (i) CHECK(b.sentAt >= h.link.batches[i-1].sentAt + h.link.batches[i-1].elapsedMs + 100);
    }
    CHECK(h.link.scan.count == 3 && h.link.scan.frames == 20);
    CHECK(h.firmware.deleteSeen == !handOff && !h.firmware.stopSeen && h.firmware.chanLists == 1);
    if (handOff) {
      CHECK(h.link.vdevSent && !h.link.deleted && h.link.httEndpoint > 0);
      uint8_t msg[128] = {};
      WmiWriter w;
      const uint32_t len = assocBuildVdevSetParam(w, msg, sizeof msg, 0, kWmiVdevParamNss, 2);
      CHECK(len && linkSendWmi(h.link, msg, len) == 1);
      for (unsigned i = 0; i < 4; ++i) h.turn();
      CHECK(h.firmware.vdevParams.size() == 1 && h.link.step == kLinkHandOff);
    }
  }
}

static void testSingleChannel()
{
  LinkOptions opts;
  opts.batchScan = opts.handOff = opts.singleChannel = true;
  opts.with5GHz = false;
  opts.firstChannel = 11;
  opts.pre = kPreDefault | kPreNoMonStatus;
  Host h;
  CHECK(h.start());
  h.firmware.expectSingle = true;
  h.firmware.expectBatches = true;
  h.begin(opts);
  h.firmware.sendReady();
  CHECK(h.run(800) == kLinkHandOff && h.firmware.scansSeen == 1 && !h.firmware.deleteSeen);
  CHECK(h.link.chanListChannels == 13 && h.firmware.visited == std::vector<uint32_t>{2462});
  CHECK(h.firmware.scanFlags & kWmiScanFlagPassive);
  opts.probeFirst = true;
  Host active;
  CHECK(active.start());
  active.firmware.expectSingle = active.firmware.expectBatches = active.firmware.expectProbeFirst = true;
  active.begin(opts);
  active.firmware.sendReady();
  CHECK(active.run(800) == kLinkHandOff && active.firmware.scansSeen == 2);
  CHECK(active.firmware.visited == std::vector<uint32_t>({2462, 2462}));
  CHECK(active.link.batches[1].sentAt >= active.link.batches[0].sentAt + 500);
  Host unavailable;
  unavailable.link.options = opts;
  unavailable.link.request.channelCount = 1;
  unavailable.link.request.channels[0] = 2412;
  unavailable.link.chanListFromEvent = true;
  CHECK(!linkdetail::planScanBatches(unavailable.link));
  unavailable.link.request.channels[0] = 2462;
  unavailable.link.chanListFromEvent = false;
  CHECK(!linkdetail::planScanBatches(unavailable.link));
  unavailable.link.chanListFromEvent = true;
  unavailable.link.chanList.count = 1;
  unavailable.link.chanList.entry[0].freq = 2462;
  unavailable.link.chanList.entry[0].info = kWmiChanInfoPassive;
  CHECK(linkdetail::planScanBatches(unavailable.link));
  CHECK(unavailable.link.batchCount == 1 && !unavailable.link.batches[0].active);
}

static void testChannelComparison()
{
  LinkOptions opts;
  opts.batchScan = opts.handOff = true;
  opts.compareChannels = 1;
  opts.with5GHz = false;
  opts.pre = kPreDefault | kPreNoMonStatus;
  Host h;
  CHECK(h.start());
  h.firmware.expectSingle = h.firmware.expectBatches = true;
  h.begin(opts);
  h.firmware.sendReady();
  CHECK(h.run(1200) == kLinkHandOff && !h.firmware.deleteSeen);
  CHECK(h.firmware.visited == std::vector<uint32_t>({2412, 2437, 2462}));
  CHECK(h.link.batchCount == 3 && h.link.batchRequested == 3);
  for (unsigned i = 0; i < 3; ++i) {
    const ScanBatch &b = h.link.batches[i];
    CHECK(b.completed && b.visits == 1 && !b.active && b.count == 1);
    CHECK(b.mgmt == 4 && b.beacons == 3 && b.probes == 1 && b.otherFreq == (i == 0 ? 4u : i == 1 ? 2u : 3u));
    CHECK(!b.bad && !b.malformed && !b.ignored);
    if (i) CHECK(b.sentAt >= h.link.batches[i-1].sentAt + h.link.batches[i-1].elapsedMs + 500);
  }
  Host restricted;
  restricted.link.options = opts;
  restricted.link.request.channels[0] = 2437;
  restricted.link.request.channelCount = 1;
  CHECK(!linkdetail::planScanBatches(restricted.link));
  restricted.link.chanListFromEvent = true;
  CHECK(linkdetail::planScanBatches(restricted.link));
  CHECK(restricted.link.batchCount == 1 && restricted.link.batches[0].freq[0] == 2437);
  for (unsigned mode : {2u, 3u, 4u}) {
    Host combined;
    CHECK(combined.start());
    opts.compareChannels = mode;
    combined.firmware.expectSingle = mode != 3;
    combined.firmware.expectBatches = true;
    combined.begin(opts);
    combined.firmware.sendReady();
    CHECK(combined.run(800) == kLinkHandOff && combined.firmware.scansSeen == 1);
    const std::vector<uint32_t> expected = mode == 4 ? std::vector<uint32_t>{2412, 2462, 2437}
                                                     : std::vector<uint32_t>{2412, 2437, 2462};
    CHECK(combined.firmware.visited == expected);
    CHECK(combined.link.batchCount == 1 && combined.link.batches[0].completed);
    CHECK(combined.link.compareRx[0] == 0 && combined.link.compareRx[1] == 2 &&
          combined.link.compareRx[2] == 1 && combined.link.compareRx[3] == 1);
  }
}

static void testStartDiag()
{
  StartEventTrace trace;
  std::vector<uint8_t> payload(1505, 0);
  auto send = [&](uint32_t length, uint64_t now, uint32_t tag = 0x11) {
    put32(payload.data(), (tag << 16) | length);
    trace.record(0x1d011, payload.data(), 4 + length, now);
  };
  send(1476, 99);
  CHECK(!trace.diag.count);
  trace.begin(100);
  send(1476, 99);
  CHECK(!trace.total && !trace.diag.count);
  // The stored Boot 46/51 scan summaries contain these lengths. The synthetic bodies are all zero.
  const unsigned sizes[] = {1476, 1468, 1476, 1484, 1484, 1484, 1456, 1484, 1476, 1452, 1480, 1476};
  for (unsigned i = 0; i < 12; ++i) send(sizes[i], 100 + i / 10);
  const auto &d = trace.diag;
  CHECK(trace.total == 12 && d.count == 12 && d.arrays == 12 && d.prefix == 12);
  CHECK(d.firstMs == 0 && d.lastMs == 1 && d.minBytes == 1452 && d.maxBytes == 1484);
  CHECK(trace.events[0].bytes == 1480 && trace.events[7].bytes == 1488);
  trace.endSync(true);
  trace.record(0x1d00d, payload.data(), 1480, 102);
  CHECK(d.count == 12 && !d.afterSync);
  for (unsigned n : {0u, 7u, 8u, 11u, 12u, 15u}) send(n, 103);
  for (unsigned i : {7u, 10u, 11u}) {
    payload[4 + i] = 1;
    send(16, 104);
    payload[4 + i] = 0;
  }
  CHECK(d.prefix == 12);
  send(16, 105);
  send(1500, 106);
  send(1501, 107);
  send(16, 108, 0x12);
  trace.record(0x1d011, payload.data(), 19, 109);
  CHECK(trace.total == 12 && d.count == 26 && d.afterSync == 14 && d.lastMs == 9);
  CHECK(d.arrays == 24 && d.prefix == 15 && d.otherTag == 1 && d.malformed == 1);
  CHECK(d.minBytes == 0 && d.maxBytes == 1501 && d.aboveForwardLimit == 1);
  trace.beforeAuth = false;
  send(16, 111);
  CHECK(d.count == 26 && d.lastMs == 9);
  trace.begin(150);
  CHECK(!d.count && !d.prefix && !d.afterSync && !trace.total);
  trace.endSync(false);
  send(16, 151);
  CHECK(!d.count && !trace.total);
}

static void testScanDiag()
{
  Host h;
  Link &link = h.link;
  link.scanSentAt = 100;
  link.step = kLinkScanning;
  uint8_t event[16] = {};
  wmiPut(event, 0, kWmiEvtDiag);
  wmiPut(event, 1, (kWmiTagArrayByte << kWmiTlvTagShift) | 8u);
  wmiPut(event, 2, 0x1234);
  for (unsigned i = 0; i <= kScanDiagMax; ++i) {
    wmiPut(event, 3, i);
    linkdetail::onEvent(link, event, sizeof event, 100 + i);
  }
  CHECK(link.diagCount == kScanDiagMax + 1 && link.diag[0].atMs == kScanDiagMax);
  CHECK(link.diag[0].first == 0x1234 && link.diag[0].second == kScanDiagMax);
  linkdetail::onEvent(link, event, sizeof event - 1, 200);
  CHECK(link.diag[1].bytes == 11 && !link.diag[1].length && !link.diag[1].first && !link.diag[1].second);
  link.step = kLinkTeardown;
  linkdetail::onEvent(link, event, sizeof event, 201);
  CHECK(link.diagCount == kScanDiagMax + 2);
}

static void testFwlogCapture()
{
  // Default captureFwlog == false must record zero entries for 0x1d011 and 0x1d003.
  {
    Host h;
    CHECK(h.start(false));
    h.now = 500;
    h.begin();
    Link &link = h.link;
    CHECK(!link.options.captureFwlog);
    uint8_t ev[16] = {};
    wmiPut(ev, 0, kWmiEvtDiag);
    wmiPut(ev, 1, (kWmiTagArrayByte << kWmiTlvTagShift) | 8u);
    wmiPut(ev, 2, 0x11112222u);
    wmiPut(ev, 3, 0x33334444u);
    linkdetail::onEvent(link, ev, sizeof ev, 510);
    wmiPut(ev, 0, kWmiEvtDebugMessage);
    linkdetail::onEvent(link, ev, sizeof ev, 511);
    CHECK(link.fwlogCount == 0 && link.fwlogBytes == 0 && link.fwlogDiagCount == 0 && link.fwlogDebugCount == 0);
  }
  // captureFwlog == true captures both event IDs across non-scan steps, caps at kFwlogWords, and wraps safely.
  Host h;
  CHECK(h.start(false));
  h.now = 1000;
  LinkOptions opts;
  opts.captureFwlog = true;
  h.begin(opts);
  Link &link = h.link;
  link.step = kLinkReadyWait;

  uint8_t bigDiag[4 + 4 + (kFwlogWords + 2) * 4] = {};
  wmiPut(bigDiag, 0, kWmiEvtDiag);
  wmiPut(bigDiag, 1, (kWmiTagArrayByte << kWmiTlvTagShift) | uint32_t((kFwlogWords + 2) * 4));
  for (unsigned k = 0; k < kFwlogWords + 2; ++k) wmiPut(bigDiag, 2 + k, 0xA0000000u + k);
  linkdetail::onEvent(link, bigDiag, sizeof bigDiag, 1025);
  CHECK(link.fwlogCount == 1 && link.fwlogDiagCount == 1 && link.fwlogDebugCount == 0);
  CHECK(link.fwlogBytes == sizeof bigDiag - 4);
  CHECK(link.fwlog[0].atMs == 25 && link.fwlog[0].eventId == kWmiEvtDiag && link.fwlog[0].step == kLinkReadyWait);
  CHECK(link.fwlog[0].tag == kWmiTagArrayByte && link.fwlog[0].length == (kFwlogWords + 2) * 4);
  CHECK(link.fwlog[0].wordCount == kFwlogWords);
  for (unsigned k = 0; k < kFwlogWords; ++k) CHECK(link.fwlog[0].words[k] == 0xA0000000u + k);

  uint8_t truncEv[7] = {};
  wmiPut(truncEv, 0, kWmiEvtDebugMessage);
  truncEv[4] = 0x10;
  link.step = kLinkHandOff;
  linkdetail::onEvent(link, truncEv, sizeof truncEv, 1050);
  CHECK(link.fwlogCount == 2 && link.fwlogDiagCount == 1 && link.fwlogDebugCount == 1);
  CHECK(link.fwlog[1].atMs == 50 && link.fwlog[1].eventId == kWmiEvtDebugMessage && link.fwlog[1].step == kLinkHandOff);
  CHECK(link.fwlog[1].wordCount == 0 && link.fwlog[1].tag == 0 && link.fwlog[1].length == 0);

  uint8_t dbgEv[16] = {};
  wmiPut(dbgEv, 0, kWmiEvtDebugMessage);
  wmiPut(dbgEv, 1, (kWmiTagArrayByte << kWmiTlvTagShift) | 8u);
  for (unsigned i = 0; i < kFwlogRingMax + 5; ++i) {
    wmiPut(dbgEv, 2, 0xBEEF0000u + i);
    wmiPut(dbgEv, 3, i);
    linkdetail::onEvent(link, dbgEv, sizeof dbgEv, 1100 + i);
  }
  const uint32_t expectedTotal = 2 + kFwlogRingMax + 5;
  CHECK(link.fwlogCount == expectedTotal);
  const FwlogEntry &last = link.fwlog[(expectedTotal - 1) % kFwlogRingMax];
  CHECK(last.eventId == kWmiEvtDebugMessage && last.wordCount == 2);
  CHECK(last.words[0] == 0xBEEF0000u + kFwlogRingMax + 4 && last.words[1] == kFwlogRingMax + 4);
  CHECK(link.fwlogFullCount == 0 && link.fwlogFullUsed == 0 && link.fwlogFullDropped == 0);

  // External fwlogFullBuf mode: bounded full tlv=0x11 capture with stack-safe metadata & overflow accounting.
  static_assert(sizeof(Link) < 12288u, "Link must fit comfortably in the ladder's 16 KiB stack");
  Host fh;
  CHECK(fh.start(false));
  fh.now = 2000;
  uint8_t extBuf[128] = {};
  std::memset(extBuf, 0xA5, sizeof extBuf);
  FwlogFullMeta fmeta[4] = {};
  LinkOptions fopts;
  fopts.captureFwlog = true;
  fopts.fwlogFullBuf = extBuf;
  fopts.fwlogFullCap = 96;
  fopts.fwlogFullMeta = fmeta;
  fopts.fwlogFullMaxFrames = 4;
  fh.begin(fopts);
  Link &flink = fh.link;
  flink.step = kLinkScanning;

  uint8_t full64[4 + 4 + 64] = {};
  wmiPut(full64, 0, kWmiEvtDiag);
  wmiPut(full64, 1, (kWmiTagArrayByte << kWmiTlvTagShift) | 64u);
  for (unsigned k = 0; k < 16; ++k) wmiPut(full64, 2 + k, 0xD1A00000u + k);
  linkdetail::onEvent(flink, full64, sizeof full64, 2015);
  CHECK(flink.fwlogFullCount == 1 && flink.fwlogFullUsed == 64 && flink.fwlogFullDropped == 0);
  CHECK(fmeta[0].seq == 0 && fmeta[0].offset == 0 && fmeta[0].length == 64);
  CHECK(fmeta[0].eventId == kWmiEvtDiag && fmeta[0].tag == kWmiTagArrayByte);
  for (unsigned k = 0; k < 16; ++k) CHECK(wmiGet(extBuf, k) == 0xD1A00000u + k);

  // Odd 5-byte payload fits inside 96-byte cap, while a third 64-byte payload drops without touching guard bytes.
  uint8_t tail5[4 + 4 + 5] = {};
  wmiPut(tail5, 0, kWmiEvtDiag);
  wmiPut(tail5, 1, (kWmiTagArrayByte << kWmiTlvTagShift) | 5u);
  tail5[8] = 0x11; tail5[9] = 0x22; tail5[10] = 0x33; tail5[11] = 0x44; tail5[12] = 0x55;
  linkdetail::onEvent(flink, tail5, sizeof tail5, 2020);
  CHECK(flink.fwlogFullCount == 2 && flink.fwlogFullUsed == 69 && flink.fwlogFullDropped == 0);
  CHECK(extBuf[64] == 0x11 && extBuf[68] == 0x55);

  linkdetail::onEvent(flink, full64, sizeof full64, 2025);
  CHECK(flink.fwlogFullCount == 2 && flink.fwlogFullUsed == 69 && flink.fwlogFullDropped == 1);
  for (unsigned i = 96; i < sizeof extBuf; ++i) CHECK(extBuf[i] == 0xA5);

  // Boot 83 lossless 64 KiB / 48-frame metadata & byte capacity checks.
  CHECK(kFwlogFullMaxFrames == 48u && kFwlogFullMaxBytes == 65536u);
  Host fh83;
  CHECK(fh83.start(false));
  fh83.now = 3000;
  static uint8_t bigExtBuf[kFwlogFullMaxBytes] = {};
  static FwlogFullMeta bigMeta[kFwlogFullMaxFrames] = {};
  LinkOptions opts83;
  opts83.captureFwlog = true;
  opts83.fwlogFullBuf = bigExtBuf;
  opts83.fwlogFullCap = sizeof bigExtBuf;
  opts83.fwlogFullMeta = bigMeta;
  opts83.fwlogFullMaxFrames = kFwlogFullMaxFrames;
  fh83.begin(opts83);
  Link &link83 = fh83.link;
  link83.step = kLinkScanning;

  uint8_t frame8[4 + 4 + 8] = {};
  wmiPut(frame8, 0, kWmiEvtDiag);
  wmiPut(frame8, 1, (kWmiTagArrayByte << kWmiTlvTagShift) | 8u);
  for (unsigned i = 0; i < 30; ++i) {
    wmiPut(frame8, 2, 0xCA000000u + i);
    wmiPut(frame8, 3, i);
    linkdetail::onEvent(link83, frame8, sizeof frame8, 3010 + i);
  }
  CHECK(link83.fwlogFullCount == 30 && link83.fwlogFullUsed == 240 && link83.fwlogFullDropped == 0);
  CHECK(bigMeta[29].seq == 29 && bigMeta[29].offset == 29 * 8u);

  for (unsigned i = 30; i < kFwlogFullMaxFrames; ++i) {
    wmiPut(frame8, 2, 0xCA000000u + i);
    wmiPut(frame8, 3, i);
    linkdetail::onEvent(link83, frame8, sizeof frame8, 3010 + i);
  }
  CHECK(link83.fwlogFullCount == kFwlogFullMaxFrames && link83.fwlogFullDropped == 0);

  // 49th frame exceeds kFwlogFullMaxFrames (48) even with remaining byte space.
  linkdetail::onEvent(link83, frame8, sizeof frame8, 3099);
  CHECK(link83.fwlogFullCount == kFwlogFullMaxFrames && link83.fwlogFullDropped == 1);
}

// ============================================================== level 7's hand-off: the device kept, the transport its
static unsigned gHooked;
static uint32_t gHookedId;
static bool handOffHook(void *, uint32_t id, const uint8_t *, uint32_t, uint64_t)
{
  ++gHooked;
  gHookedId = id;
  return id == uint32_t(kWmiEvtVdevStartResp);   // the hook takes this one; everything else goes on to the ladder
}

static void testVersionWait()
{
  {
    Host late;
    CHECK(late.start());
    LinkOptions opts;
    opts.httVersionWaitMs = 25;
    late.firmware.answerVersion = false;
    late.begin(opts);
    late.firmware.sendReady();
    for (unsigned i = 0; i < 400 && !late.link.httVersionSent; ++i) late.turn();
    CHECK(late.link.httVersionSent && !late.htt.announced);
    const uint8_t old[] = {0, 129, 3, 0};
    late.firmware.toHost(late.firmware.httEndpoint, old, sizeof old, false, 1);
    late.turn(26);
    CHECK(!late.htt.versionSeen && late.htt.announced == 1 && late.link.step == kLinkRxRings);
    CHECK(late.run(1200) == kLinkDone && late.firmware.versionCalls == 1);
  }
  Host h;
  CHECK(h.start());
  LinkOptions opts;
  opts.pre = kPreDefault | kPreNoMonStatus;
  opts.handOff = true;
  opts.httVersionWaitMs = 25;
  h.firmware.answerVersion = false;
  h.begin(opts);
  h.firmware.sendReady();
  for (unsigned i = 0; i < 400 && !h.link.chanListSent; ++i) h.turn();
  CHECK(h.link.chanListSent && !h.link.httVersionSent);
  h.settle();
  linkPump(h.link, h.now);
  std::vector<unsigned> held;
  for (unsigned i = 0; i < kCeSendBuffers; ++i) {
    const int slot = ceClaim(h.ce);
    CHECK(slot >= 0);
    if (slot >= 0) held.push_back(unsigned(slot));
  }
  h.turn(100);
  CHECK(h.link.step == kLinkHttVersion && h.link.pending == kLinkSendHttVersion);
  uint8_t answer[4] = {};
  put32(answer, 0x00038600);
  h.firmware.toHost(h.firmware.httEndpoint, answer, 4, false, 1);
  h.turn(40);
  CHECK(!h.link.httVersionSent && !h.htt.versionSeen && !h.htt.announced);
  for (unsigned slot : held) ceRelease(h.ce, slot);
  h.turn();
  CHECK(h.link.step == kLinkHttVersion && h.link.httVersionSent && h.link.httDeadline == h.now + 25);
  // A PPDU format notification is independent of version negotiation and ring setup.
  uint8_t format[12] = {0x30};
  put32(format + 8, 0xf800ffffu | (1u << 16) | (5u << 17) | (19u << 22));
  h.firmware.toHost(h.firmware.httEndpoint, format, 12, false, 1);
  h.turn(24);
  CHECK(!h.htt.announced && h.firmware.versionCalls == 1 && h.firmware.versionBytes == 4);
  CHECK(!h.htt.versionSeen && h.htt.ppduFormats == 1 && h.htt.ppduValid == 1);
  CHECK(h.htt.ppduLinkBits == 5 && h.htt.ppduLinkOffset == 19);
  put32(answer, 0x00038100);  // Boot 51: 3.129
  h.firmware.toHost(h.firmware.httEndpoint, answer, 4, false, 1);
  h.turn(1);
  CHECK(h.link.step == kLinkRxRings && h.htt.announced == 1 && h.htt.versionSeen && h.htt.versionMinor == 129);
  put32(answer, 0x00038600);
  h.firmware.toHost(h.firmware.httEndpoint, answer, 4, false, 1);
  CHECK(h.run(1200) == kLinkHandOff && h.htt.announced == 5 && h.firmware.versionCalls == 1);
  CHECK(h.htt.versionMajor == 3 && h.htt.versionMinor == 129 && h.link.httMessages == 6);
  put32(format + 8, 0xfffeffffu);
  httReceive(h.htt, format, 12);
  httReceive(h.htt, format, 11);
  CHECK(h.htt.ppduFormats == 2 && h.htt.ppduShort == 1 && h.htt.ppduValid == 1);
  CHECK(h.htt.ppduLinkBits == 5 && h.htt.ppduLinkOffset == 19 && h.htt.peerEvents == 0);
  put32(format + 8, 0xffffffffu);
  httReceive(h.htt, format, 12);
  CHECK(h.htt.ppduValid == 2 && h.htt.ppduLinkBits == 31 && h.htt.ppduLinkOffset == 31);
}

static void testSrngLimitsAndRetry()
{
  Host h;
  CHECK(h.start());
  HttRing r = h.htt.ring[kHttRefill];
  uint8_t msg[56];
  auto rejected = [&](HttRing bad) {
    std::memset(msg, 0xa5, sizeof msg);
    CHECK(httBuildSrngSetup(msg, sizeof msg, bad) == 0);
    for (uint8_t byte : msg) CHECK(byte == 0xa5);
  };
  r.entryWords = 255;
  r.entries = 257;
  CHECK(httBuildSrngSetup(msg, sizeof msg, r) == 52 && get32(msg + 12) == 0x00ffffff);
  r.entries = 258;
  rejected(r);
  r.entries = 1;
  r.entryWords = 256;
  rejected(r);
  r.entryWords = 0;
  rejected(r);
  r.entryWords = 2;
  r.entries = 0;
  rejected(r);
  r.entries = 0x80000001u;   // a 32-bit product would wrap to two words
  rejected(r);
  r.entries = 32768;
  rejected(r);
  r.entries = 16;
  r.radio = 256;
  rejected(r);
  r.radio = 0;
  r.htt = 256;
  rejected(r);
  r.htt = 5;
  r.kind = 3;
  rejected(r);

  LinkOptions options;
  options.pre = kPreDefault | kPreNoMonStatus;
  options.handOff = true;
  h.begin(options);
  h.firmware.sendReady();
  for (unsigned turn = 0; turn < 1200 && !h.link.srngSent; ++turn) h.turn();
  CHECK(h.link.srngSent == 1 && h.link.step == kLinkRxRings);
  if (h.link.srngSent != 1) return;
  h.settle();
  linkPump(h.link, h.now);
  CHECK(h.firmware.srngSeen == 1);
  std::vector<unsigned> held;
  for (unsigned i = 0; i < kCeSendBuffers; ++i) {
    const int slot = ceClaim(h.ce);
    CHECK(slot >= 0);
    if (slot >= 0) held.push_back(unsigned(slot));
  }
  const uint32_t waits = h.link.creditWaits;
  for (unsigned i = 0; i < 3; ++i) {
    h.turn();
    CHECK(h.link.pending == kLinkSendSrng && h.link.srngSent == 1 && h.htt.announced == 1);
    CHECK(h.link.httMessages == 2 && !h.htt.ring[1].announced && !h.link.ringSettle);
  }
  CHECK(h.link.creditWaits == waits + 3 && h.firmware.srngSeen == 1);
  for (unsigned slot : held) ceRelease(h.ce, slot);
  CHECK(h.run(1200) == kLinkHandOff);
  CHECK(h.htt.announced == 5 && h.link.httMessages == 6 && h.firmware.rings.size() == 5);
  const unsigned ringIdx[] = {kHttRefill, kHttMacBuf0, kHttErrDst0, kHttMacBuf1, kHttErrDst1};
  const unsigned ids[] = {5, 0, 7, 0, 7}, radios[] = {0, 1, 1, 2, 2};
  for (unsigned i = 0; i < 5 && i < h.firmware.rings.size(); ++i) {
    const auto &seen = h.firmware.rings[i];
    CHECK(seen.htt == ids[i] && seen.radio == radios[i] && seen.base == h.htt.ring[ringIdx[i]].bus);
  }
}

// Replay the port's HTT target-attach sequence against stock dp_soc_attach_target_wifi3 order, sizes, and W11/W12:
// Case A (kPreNoMonStatus, requestTclV2=false): 1 version (4 B) + 5 SRNG setups (refill0, mac1 buf/err, mac2 buf/err) = 6 HTT out.
// Case B (full stock 7 rings, requestTclV2=true): 1 version (8 B) + 7 SRNG setups (refill0, mac1 buf/err/mon, mac2 buf/err/mon) = 8 HTT out.
// Case C (full 7 rings + kPreZeroSrngThresh): 1 version (4 B) + 7 SRNG setups with W11=0, W12=0.
static void testHttTargetAttachSequence()
{
  auto runCase = [](bool withMonStatus, bool requestTclV2, bool zeroThresholds) {
    Host h;
    CHECK(h.start());
    LinkOptions options;
    options.pre = (withMonStatus ? kPreDefault : (kPreDefault | kPreNoMonStatus)) |
                  (zeroThresholds ? kPreZeroSrngThresh : 0u);
    options.handOff = true;
    options.requestTclV2 = requestTclV2;
    h.begin(options);
    h.firmware.sendReady();
    CHECK(h.run(1600) == kLinkHandOff);
    const unsigned expectedRings = withMonStatus ? 7u : 5u;
    CHECK(h.htt.announced == expectedRings);
    CHECK(h.link.httMessages == 1u + expectedRings);
    CHECK(h.firmware.httTypes.size() == 1u + expectedRings);
    CHECK(h.firmware.httAtVdevCreate == 1u + expectedRings);
    CHECK(h.firmware.versionBytes == (requestTclV2 ? 8u : 4u));
    CHECK(h.firmware.httOption == (requestTclV2 ? 0x00020405u : 0u));
    CHECK(!h.firmware.httTypes.empty() && h.firmware.httTypes[0] == kHttMsgVersionReq);
    for (unsigned i = 1; i < h.firmware.httTypes.size(); ++i) {
      CHECK(h.firmware.httTypes[i] == kHttMsgSrngSetup);
      CHECK(h.firmware.httTypes[i] != kHttMsgRxRingSelectionCfg);
    }
    struct Expect {
      unsigned ringIndex;
      uint32_t htt, radio, kind, entries, words, flags, w11, w12;
    };
    const Expect wantAll[7] = {
      {kHttRefill, 5, 0, kHttSwToSw, kRxRefillEntries, kRxBufEntryWords, 0, kHttSrngW11RxdmaBuf, kHttSrngW12RxdmaBuf},
      {kHttMacBuf0, 0, 1, kHttSwToHw, kRxMacBufEntries, kRxBufEntryWords, kHttSrngLoopCountDisable, kHttSrngW11RxdmaBuf, kHttSrngW12RxdmaBuf},
      {kHttErrDst0, 7, 1, kHttHwToSw, kRxErrDstEntries, kRxDmaDstEntryWords, 0, kHttSrngW11RxdmaErr, kHttSrngW12RxdmaErr},
      {kHttStatus0, 1, 1, kHttSwToHw, kRxMonStatusEntries, kRxBufEntryWords, kHttSrngLoopCountDisable, kHttSrngW11MonStatus, kHttSrngW12MonStatus},
      {kHttMacBuf1, 0, 2, kHttSwToHw, kRxMacBufEntries, kRxBufEntryWords, kHttSrngLoopCountDisable, kHttSrngW11RxdmaBuf, kHttSrngW12RxdmaBuf},
      {kHttErrDst1, 7, 2, kHttHwToSw, kRxErrDstEntries, kRxDmaDstEntryWords, 0, kHttSrngW11RxdmaErr, kHttSrngW12RxdmaErr},
      {kHttStatus1, 1, 2, kHttSwToHw, kRxMonStatusEntries, kRxBufEntryWords, kHttSrngLoopCountDisable, kHttSrngW11MonStatus, kHttSrngW12MonStatus},
    };
    std::vector<Expect> want;
    for (const Expect &e : wantAll) {
      if (!withMonStatus && e.htt == kHttRingRxdmaMonitorStatus) continue;
      want.push_back(e);
    }
    CHECK(h.firmware.rings.size() == expectedRings && want.size() == expectedRings);
    for (unsigned i = 0; i < expectedRings && i < h.firmware.rings.size(); ++i) {
      const auto &r = h.firmware.rings[i];
      const Expect &e = want[i];
      CHECK(r.htt == e.htt && r.radio == e.radio && r.kind == e.kind);
      CHECK(r.entryWords == e.words && r.sizeWords == e.entries * e.words);
      CHECK(r.flags == e.flags);
      CHECK(r.w11 == (zeroThresholds ? 0u : e.w11) && r.w12 == (zeroThresholds ? 0u : e.w12));
      CHECK(r.base == h.htt.ring[e.ringIndex].bus && r.head == h.htt.ring[e.ringIndex].headBus &&
            r.tail == h.htt.ring[e.ringIndex].tailBus);
    }
  };
  runCase(false, false, false);
  runCase(true, true, false);
  runCase(true, false, true);
}

static void testStationDp(bool sw1)
{
  Host h;
  CHECK(h.start(true, sw1));
  Dp dp;
  CHECK(dpPlan(dp, h.arena, &h.htt));
  if (!dp.planned) return;
  dpProgram(dp, h.device.io());
  LinkOptions options;
  options.handOff = true;
  options.pre = (kPreDefault & ~kPreRbmSw1) | kPreNoMonStatus | (sw1 ? kPreRbmSw1 : 0u);
  h.begin(options);
  linkAttachStationDp(h.link, 7, &dp);
  CHECK(!h.link.stationDp);
  h.firmware.sendReady();
  CHECK(h.run(1200) == kLinkHandOff);
  HttRing &refill = h.htt.ring[kHttRefill];
  CHECK(refill.announced && h.htt.announced == 5 && dp.programmed);
  const uint32_t manager = sw1 ? 6u : 4u;
  CHECK(h.firmware.refillRbm == manager && h.htt.rbm == manager);
  CHECK((get32(refill.va + 4) & 0xf00u) == manager << 8);
  dp.programmed = false;
  linkAttachStationDp(h.link, 7, &dp);
  CHECK(!h.link.stationDp);
  dp.programmed = true;
  refill.announced = false;
  linkAttachStationDp(h.link, 7, &dp);
  CHECK(!h.link.stationDp);
  refill.announced = true;
  h.link.options.htt = nullptr;
  linkAttachStationDp(h.link, 7, &dp);
  CHECK(!h.link.stationDp);
  h.link.options.htt = &h.htt;

  auto buffer = [&](uint8_t *e, uint32_t cookie) {
    std::memset(e, 0, 32);
    put32(e, uint32_t(h.htt.refillBus[cookie]));
    put32(e + 4, (cookie << 12) | (manager << 8));
  };
  const uint32_t posted = h.htt.refillPosted;
  CHECK(refill.ours == kRxRefillEntries - 1);
  *refill.tail = 6;  // three slots in words
  buffer(dp.reo.va, 0);
  put32(dp.reo.va + 16, 3u | (64u << 3));
  put32(dp.reo.va + 28, kDpReoPushRoutingInstruction << kDpReoPushShift);
  uint8_t *frame = h.htt.refillVa[0];
  put32(frame + 132, 1u << 31);
  put32(frame + 80, 64);
  put32(frame + 84, 2u << 8);
  frame[412] = 8;
  frame[413] = 0;
  buffer(dp.reoExc.va, 1);
  buffer(dp.rel3.va, 2);
  put32(dp.rel3.va + 8, 1);
  *dp.reo.theirs = 8;
  *dp.reoExc.theirs = 8;
  *dp.rel3.theirs = 8;
  // Both rings report the same cookie before the host has reposted it.
  std::memcpy(dp.reoExtra[0].va, dp.reo.va, 32);
  *dp.reoExtra[0].theirs = 8;
  linkAttachStationDp(h.link, 8, &dp);
  h.turn();
  CHECK(!h.link.stationDp && !h.link.stationPolls && !dp.reo.ours && !dp.reoExtra[0].ours && h.htt.refillPosted == posted);

  linkAttachStationDp(h.link, 7, &dp);
  CHECK(h.link.stationDp == &dp);
  h.link.hook = &handOffHook;
  gHooked = 0;
  uint8_t resp[28] = {};
  put32(resp, 24u | uint32_t(kWmiTagVdevStartRespEvent) << 16);
  h.firmware.event(kWmiEvtVdevStartResp, resp, sizeof resp);
  h.turn();
  CHECK(gHooked == 1 && gHookedId == uint32_t(kWmiEvtVdevStartResp));
  CHECK(h.link.stationPolls == 1 && h.link.stationEntries == 4 && h.link.stationDiscarded == 1);
  CHECK(dp.st.rxRecycled == 1 && dp.st.excBufRecycled == 1 && dp.st.relRecycled == 1);
  CHECK(dp.st.rxRbm4 == (sw1 ? 0u : 3u) && dp.st.rxRbm6 == (sw1 ? 3u : 0u));
  CHECK(dp.reoExtra[0].ours == 1 && !dpdetail::pending(dp.reoExtra[0]) && dp.st.rxHeldDuplicates == 1);
  CHECK(dp.st.rxByRing[0] == 1 && dp.st.rxByRing[1] == 1 && !dp.st.rxByRing[2] && !dp.st.rxByRing[3]);
  CHECK(h.htt.refillPosted == posted + 3 && refill.ours == 2 && *refill.head == 4 && !h.htt.returnCount);
  CHECK(get32(refill.va + (kRxRefillEntries - 1) * 8) == h.htt.refillBus[0]);
  CHECK(get32(refill.va) == h.htt.refillBus[1] && get32(refill.va + 8) == h.htt.refillBus[2]);
  for (unsigned i = 0; i < 3; ++i)
    CHECK(get32(refill.va + ((kRxRefillEntries - 1 + i) % kRxRefillEntries) * 8 + 4) == ((i << 12) | (manager << 8)));
  h.turn();
  CHECK(h.link.stationEntries == 4 && h.htt.refillPosted == posted + 3);

  // The completion can arrive before the next refill tail update. Retry it on an idle turn.
  buffer(dp.rel3.va + 32, 3);
  put32(dp.rel3.va + 36, 0x3800);   // an SW3 return still goes back with the configured manager
  put32(dp.rel3.va + 40, 1);
  *dp.rel3.theirs = 16;
  h.turn();
  CHECK(h.htt.returnCount == 1 && h.htt.held[3] && h.htt.refillPosted == posted + 3);
  *refill.tail = 8;
  h.turn();
  CHECK(!h.htt.returnCount && !h.htt.held[3] && h.htt.refillPosted == posted + 4 && h.link.stationEntries == 5);
  CHECK(get32(refill.va + 16) == h.htt.refillBus[3]);
  CHECK(get32(refill.va + 20) == (0x3000u | (manager << 8)));
  CHECK(dp.st.rxRbm8 == 1 && !dp.st.rxRbmOther && dp.st.rxHeldDuplicates == 1);
  // Stop after one budget even if another entry is ready. Do not repost unknown addresses.
  *dp.reo.theirs = 66 * 8;
  h.turn();
  CHECK(dp.reo.ours == 65 && dp.st.rxBadCookie == 64 && h.link.stationEntries == 69);
  h.turn();
  CHECK(dp.reo.ours == 66 && dp.st.rxBadCookie == 65 && h.link.stationEntries == 70);
  CHECK(h.htt.refillPosted == posted + 4 && h.link.stationDiscarded == 1);
  const uint32_t polls = h.link.stationPolls;
  linkStopRequest(h.link, h.now);
  CHECK(!h.link.stationDp);
  h.turn();
  CHECK(h.link.stationPolls == polls);
  linkAttachStationDp(h.link, 7, &dp);
  CHECK(h.link.stationDp == &dp);
  linkDisable(h.link);
  CHECK(!h.link.stationDp);
  linkAttachStationDp(h.link, 7, &dp);
  linkReset(h.link);
  CHECK(!h.link.stationDp && !h.link.stationPolls && !h.link.stationEntries && !h.link.stationDiscarded);
}

static void testSyncMgmtRx()
{
  Host h;
  CHECK(h.start());
  LinkOptions options;
  options.handOff = true;
  h.begin(options);
  h.firmware.sendReady();
  CHECK(h.run(1200) == kLinkHandOff);
  struct Receiver {
    Sta station;
    StartEventTrace *trace = nullptr;
    bool consumeNext = false;
  } receiver;
  receiver.trace = &h.link.startTrace;
  Sta &s = receiver.station;
  s.ctx = receiver.trace;
  s.note = [](void *ctx, int step, const char *) {
    auto &trace = *static_cast<StartEventTrace *>(ctx);
    if (step != kStaJoinSync) trace.endSync(step == kStaAuth);
  };
  s.options.waitForJoinFrame = true;
  s.choice.found = true;
  s.choice.freq = 2437;
  s.choice.channel = 6;
  s.step = s.lastCommandStep = kStaVdevStart;
  s.vdevStartSent = true;
  s.sentAt = h.now;
  s.deadline = h.now + s.options.stepMs;
  s.rsn = true;
  s.pairwise = s.groupCipher = 4;
  s.akm = 2;
  const uint8_t ap[] = {2, 5, 4, 3, 2, 1};
  std::memcpy(s.bssid, ap, 6);
  std::memcpy(s.ssid, "test", 4);
  s.ssidLength = 4;
  h.link.hookCtx = &receiver;
  h.link.hook = [](void *ctx, uint32_t id, const uint8_t *p, uint32_t n, uint64_t now) {
    auto &r = *static_cast<Receiver *>(ctx);
    if (r.consumeNext && id == kWmiEvtMgmtRx) {
      r.consumeNext = false;
      return true;
    }
    const auto priorStep = r.station.step;
    const bool consumed = staOnEvent(r.station, id, p, n, now);
    if (priorStep != kStaJoinSync && r.station.step == kStaJoinSync) r.trace->begin(r.station.vdevStartedAt);
    return consumed;
  };

  // Synthetic WMI header and payload, including three alignment bytes after the frame.
  uint8_t event[76 + 68] = {};
  put32(event, 0x002c0044);
  put32(event + 4, 6);
  put32(event + 20, 65);
  put32(event + 68, 2437);
  put32(event + 72, 0x00110044);
  auto *frame = event + 76;
  frame[0] = 0x80;
  std::memset(frame + 4, 0xff, 6);
  std::memcpy(frame + 10, ap, 6);
  std::memcpy(frame + 16, ap, 6);
  frame[32] = 100;
  frame[34] = 0x11;
  const uint8_t elements[] = {0, 4, 't', 'e', 's', 't', 3, 1, 6, 48, 18, 1, 0, 0, 15, 172, 4,
                              1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 2};
  std::memcpy(frame + 36, elements, sizeof elements);
  uint8_t start[28] = {};
  put32(start, 0x00280018);
  const auto prior = h.link.mgmtEvents;
  h.firmware.event(0x7001, event, sizeof event);
  h.firmware.event(0x5001, start, sizeof start);
  uint8_t diag[8] = {};
  put32(diag, 0x00110004);
  h.firmware.event(0x1d011, diag, sizeof diag);
  h.turn();
  CHECK(h.link.mgmtEvents == prior + 1 && s.step == kStaJoinSync && !s.syncRx.events);
  auto &trace = h.link.startTrace;
  CHECK(trace.active && trace.total == 1 && trace.events[0].atMs == 0 && trace.events[0].id == 0x1d011);
  CHECK(trace.events[0].bytes == 8 && trace.events[0].firstTlv == 0x11);
  CHECK(trace.diag.count == 1 && trace.diag.arrays == 1 && !trace.diag.prefix && !trace.diag.afterSync);
  const auto baseline = h.link.mgmtEvents, scans = h.link.scan.beacons;
  receiver.consumeNext = true;
  h.firmware.event(0x7001, event, sizeof event);
  put32(event + 20, 69);
  h.firmware.event(0x7001, event, sizeof event);
  put32(event + 20, 65);
  put32(event + 24, 8);
  h.firmware.event(0x7001, event, sizeof event);
  h.turn();
  CHECK(h.link.mgmtEvents == baseline + 3 && s.syncRx.events == 2 && !s.syncRx.targets);
  CHECK(s.syncRx.result[kSyncMalformed] == 1 && s.syncRx.result[kSyncBadStatus] == 1);
  CHECK(s.step == kStaJoinSync && h.link.scan.beacons == scans);
  put32(event + 24, 0);
  put32(event + 68, 0);   // legacy channel fallback
  h.firmware.event(0x7001, event, sizeof event);
  h.turn();
  CHECK(s.step == kStaAuth && s.syncRx.result[kSyncMatched] == 1 && s.syncRx.targets == 1);
  CHECK(s.syncRx.firstEventMs == 5 && s.syncRx.firstTargetMs == 10);
  CHECK(h.link.mgmtEvents == baseline + 4 && s.syncRx.events == 3 && h.link.scan.beacons == scans + 1);
  CHECK(!s.txQueued && !s.descId);
  CHECK(!trace.active && trace.total == 5 && trace.events[1].atMs == 5 && trace.events[4].atMs == 10);
  for (unsigned i = 1; i < 5; ++i) CHECK(trace.events[i].id == 0x7001 && trace.events[i].firstTlv == 0x2c);
  h.firmware.event(0x1d011, diag, sizeof diag);
  h.turn();
  CHECK(trace.total == 5 && trace.diag.count == 2 && trace.diag.afterSync == 1);
  trace.begin(h.now);
  put32(diag, 0x00110008);   // truncated value, no valid first tag
  for (unsigned i = 0; i < 10; ++i) {
    h.firmware.event(0x1d011, diag, sizeof diag);
    h.turn(1);
  }
  CHECK(trace.total == 10 && trace.capacity == 8 && trace.diag.malformed == 10 && !trace.diag.arrays);
  for (unsigned i = 0; i < 8; ++i) CHECK(trace.events[i].atMs == i + 1 && !trace.events[i].firstTlv);
  linkReset(h.link);
  CHECK(h.link.mgmtEvents == 0 && !h.link.startTrace.total && !h.link.startTrace.active);
  CHECK(!h.link.startTrace.beforeAuth && !h.link.startTrace.diag.count);
}

static void testHandOff()
{
  Host h;
  CHECK(h.start());
  LinkOptions options;
  options.handOff = true;
  const uint8_t own[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x07};
  options.ownMacSet = true;
  std::memcpy(options.ownMac, own, 6);
  h.begin(options);
  h.firmware.sendReady();
  CHECK(h.run() == kLinkHandOff);
  CHECK(linkFinished(h.link) && h.link.error == kLinkErrNone);
  // the scan ran with rings active, nothing was deleted, and the device took the profile's address
  CHECK(h.firmware.scansSeen == 1 && !h.firmware.deleteSeen);
  CHECK(std::memcmp(h.firmware.vdevMac, own, 6) == 0 && std::string(h.link.vdevMacFrom) == "the join profile's address");
  CHECK(h.steps.back().first == kLinkHandOff);
  // the hook sees the events first; one it takes goes nowhere else, one it leaves is the ladder's
  h.link.hook = &handOffHook;
  gHooked = 0;
  const uint32_t unexpectedBefore = h.link.unexpected;
  uint8_t resp[4 + 6 * 4] = {};
  put32(resp, (6 * 4) | uint32_t(kWmiTagVdevStartRespEvent) << kWmiTlvTagShift);
  h.firmware.event(kWmiEvtVdevStartResp, resp, sizeof resp);
  for (unsigned i = 0; i < 4; ++i) h.turn();
  CHECK(gHooked == 1 && gHookedId == uint32_t(kWmiEvtVdevStartResp) && h.link.hooked == 1);
  CHECK(h.link.unexpected == unexpectedBefore);
  // level 7's own command through the ladder's endpoint, credits and all
  uint8_t msg[128] = {};
  WmiWriter w;
  const uint32_t length = assocBuildVdevSetParam(w, msg, sizeof msg, 0, kWmiVdevParamNss, 2);
  CHECK(length && linkSendWmi(h.link, msg, length) == 1);
  for (unsigned i = 0; i < 4; ++i) h.turn();
  CHECK(h.firmware.vdevParams.size() == 1 && h.firmware.vdevParams[0].first == kWmiVdevParamNss &&
        h.firmware.vdevParams[0].second == 2);
  CHECK(h.link.step == kLinkHandOff);
  // the owner's teardown after its join: the device deleted, the rings disabled
  bool idle = false;
  for (unsigned i = 0; i < 20 && !idle; ++i) {
    h.device.run();
    h.firmware.drain();
    h.device.run();
    h.now += 5;
    idle = linkStopRequest(h.link, h.now);
  }
  h.settle();
  CHECK(idle && h.firmware.deleteSeen);
  // without the hand-off the same ladder tears down as before
  Host plain;
  CHECK(plain.start());
  plain.begin(LinkOptions{});
  plain.firmware.sendReady();
  CHECK(plain.run() == kLinkDone && plain.firmware.deleteSeen);
}

// The country of piano-wifi-country before the channel list (the firmware's domain is "CN" until asked), and level 7's
// change on the hand-off. The channel list always follows the domain the firmware confirmed; a refusal or silence leaves it.
static bool chanListHas(const Firmware &f, uint32_t freq)
{
  for (const auto &entry : f.chanEntries)
    if (entry.first == freq) return true;
  return false;
}

static void testCountry()
{
  {   // asked and confirmed: the command after the regulatory wait, the list built from the new domain
    Host h;
    CHECK(h.start());
    LinkOptions options;
    std::memcpy(options.country, "US", 3);
    h.begin(options);
    h.firmware.sendReady();
    CHECK(h.run(800) == kLinkDone);
    CHECK(h.link.countryResult == kCountrySet && std::string(h.link.countryAsked) == "US");
    CHECK(h.firmware.countriesAsked.size() == 1 && h.firmware.countriesAsked[0] == "US");
    CHECK(std::string(h.link.reg.alpha2) == "US" && h.link.regAccepted == 2 && h.link.regApplied == 2);
    CHECK(chanListHas(h.firmware, 5500) && chanListHas(h.firmware, 5720) && h.firmware.chanLists == 1);
    const std::vector<uint32_t> &order = h.firmware.commandOrder;
    size_t country = 0, list = 0;
    for (size_t i = 0; i < order.size(); ++i) {
      if (order[i] == kWmiCmdSetCurrentCountry) country = i;
      if (order[i] == uint32_t(kWmiCmdScanChanList)) list = i;
    }
    CHECK(country && list == country + 1);
    bool scansUs = false;   // the scan visits the new domain's channels
    for (uint32_t freq : h.firmware.channelList) scansUs = scansUs || freq == 5500;
    CHECK(scansUs);
  }
  {   // refused: the firmware keeps "CN", and so do the list and Link::reg
    Host h;
    CHECK(h.start());
    LinkOptions options;
    std::memcpy(options.country, "US", 3);
    h.firmware.refuseCountry = 1;
    h.begin(options);
    h.firmware.sendReady();
    CHECK(h.run(800) == kLinkDone);
    CHECK(h.link.countryResult == kCountryRefused && h.link.countryStatus == 1 && h.link.regRefused == 1);
    CHECK(std::string(h.link.reg.alpha2) == "CN" && std::string(h.link.regEvent.alpha2) == "CN" && h.link.regEvent.status == 1);
    CHECK(h.firmware.chanListSeen && !chanListHas(h.firmware, 5500) && chanListHas(h.firmware, 5180));
  }
  {   // no answer: the wait runs out and the list is "CN"'s
    Host h;
    CHECK(h.start());
    LinkOptions options;
    std::memcpy(options.country, "US", 3);
    options.countryWaitMs = 200;
    h.firmware.answerCountry = false;
    h.begin(options);
    h.firmware.sendReady();
    CHECK(h.run(800) == kLinkDone);
    CHECK(h.link.countryResult == kCountryTimeout && std::string(h.link.reg.alpha2) == "CN");
    CHECK(h.firmware.chanListSeen && !chanListHas(h.firmware, 5500));
  }
  {   // already the firmware's domain, or none asked: no command
    Host h;
    CHECK(h.start());
    LinkOptions options;
    std::memcpy(options.country, "CN", 3);
    h.begin(options);
    h.firmware.sendReady();
    CHECK(h.run(800) == kLinkDone);
    CHECK(h.link.countryResult == kCountryAlready && h.firmware.countriesAsked.empty());
    Host none;
    CHECK(none.start());
    none.begin(LinkOptions{});
    none.firmware.sendReady();
    CHECK(none.run(800) == kLinkDone);
    CHECK(none.link.countryResult == kCountryNone && none.firmware.countriesAsked.empty());
  }
  {   // level 7: a change on the hand-off; done only once the new domain's list went out
    Host h;
    CHECK(h.start());
    LinkOptions options;
    options.handOff = true;
    h.begin(options);
    h.firmware.sendReady();
    CHECK(h.run() == kLinkHandOff && h.firmware.chanLists == 1);
    CHECK(!linkSetCountry(h.link, "us", h.now));   // not a country
    CHECK(linkSetCountry(h.link, "US", h.now) && h.link.countryState == kCountrySend);
    CHECK(!linkSetCountry(h.link, "DE", h.now));   // one change at a time
    for (unsigned i = 0; i < 20 && h.link.countryResult == kCountryNone; ++i) h.turn();
    h.settle();
    CHECK(h.link.countryResult == kCountrySet && h.link.countryState == kCountryIdle);
    CHECK(std::string(h.link.reg.alpha2) == "US" && h.firmware.chanLists == 2 && chanListHas(h.firmware, 5500));
    bool scansUs = false;   // a later scan of level 7 takes the request's channels
    for (uint32_t i = 0; i < h.link.request.channelCount; ++i) scansUs = scansUs || h.link.request.channels[i] == 5500;
    CHECK(scansUs && h.link.regApplied == h.link.regAccepted);
    CHECK(linkSetCountry(h.link, "US", h.now) && h.link.countryResult == kCountryAlready);
    // refused at level 7: "US" stays, no list
    h.firmware.refuseCountry = 3;
    CHECK(linkSetCountry(h.link, "CN", h.now));
    for (unsigned i = 0; i < 20 && h.link.countryResult == kCountryNone; ++i) h.turn();
    CHECK(h.link.countryResult == kCountryRefused && h.link.countryStatus == 3 && std::string(h.link.reg.alpha2) == "US");
    CHECK(h.firmware.chanLists == 2);
    // silent at level 7: the wait runs out; an answer after it still moves the radio (the list follows any domain set)
    h.firmware.refuseCountry = 0;
    h.firmware.answerCountry = false;
    CHECK(linkSetCountry(h.link, "CN", h.now));
    for (unsigned i = 0; i < 1000 && h.link.countryResult == kCountryNone; ++i) h.turn();
    CHECK(h.link.countryResult == kCountryTimeout && std::string(h.link.reg.alpha2) == "US");
    h.firmware.regCountry[0] = 'C';
    h.firmware.regCountry[1] = 'N';
    h.firmware.sendRegEvent();
    for (unsigned i = 0; i < 6; ++i) h.turn();
    h.settle();
    CHECK(std::string(h.link.reg.alpha2) == "CN" && h.firmware.chanLists == 3 && !chanListHas(h.firmware, 5500));
    CHECK(h.link.step == kLinkHandOff && h.link.error == kLinkErrNone);
  }
}

// The list at its size. More networks than places: the strongest stay; the network the station is on gets a place even
// as the weakest of them all and is never given up or forgotten; two rounds without a network forget it.
static void testScanCapacity()
{
  struct Beacon {
    uint8_t frame[kDot11HeaderBytes + kDot11BeaconFixedBytes + 2 + 4] = {};
    WmiMgmtRx rx;
    Beacon(uint32_t n, int32_t dbm)
    {
      frame[0] = uint8_t(kDot11SubtypeBeacon);
      const uint8_t mac[6] = {0x02, 0x40, 0x00, uint8_t(n >> 16), uint8_t(n >> 8), uint8_t(n)};
      std::memcpy(frame + 16, mac, 6);
      frame[kDot11HeaderBytes + kDot11BeaconFixedBytes] = kDot11ElementSsid;
      frame[kDot11HeaderBytes + kDot11BeaconFixedBytes + 1] = 4;
      std::memcpy(frame + kDot11HeaderBytes + kDot11BeaconFixedBytes + 2, "many", 4);
      rx.channel = 36;
      rx.bytes = uint32_t(sizeof frame);
      rx.signalDbm = rx.rssi = dbm;
      rx.frame = frame;
    }
  };
  auto has = [](const ScanList &list, uint32_t n) {
    for (uint32_t i = 0; i < list.count; ++i)
      if (list.entries[i].bssid[3] == uint8_t(n >> 16) && list.entries[i].bssid[4] == uint8_t(n >> 8) &&
          list.entries[i].bssid[5] == uint8_t(n))
        return true;
    return false;
  };
  CHECK(kScanEntriesMax == 128);
  static ScanListWith<> list;   // 33 KiB: not on the stack
  // 200 networks in one round, -30 to -229 dBm in a shuffled order: the 128 strongest are the list
  for (uint32_t i = 0; i < 200; ++i) {
    const uint32_t n = (i * 77) % 200;
    Beacon b(n, -30 - int32_t(n));
    scanAdd(list, b.rx);
  }
  CHECK(list.count == kScanEntriesMax && list.evicted + list.dropped == 200 - kScanEntriesMax);
  bool strongest = true;
  for (uint32_t n = 0; n < 200; ++n) strongest = strongest && has(list, n) == (n < kScanEntriesMax);
  CHECK(strongest);
  // the station's network, weaker than every one of them: it takes the weakest place, and keeps it
  Beacon joined(500, -240);
  std::memcpy(list.keepBssid, joined.frame + 16, 6);
  list.keepSet = true;
  CHECK(scanAdd(list, joined.rx) && has(list, 500) && !has(list, kScanEntriesMax - 1) && list.count == kScanEntriesMax);
  Beacon stronger(600, -20);
  CHECK(scanAdd(list, stronger.rx) && has(list, 600) && has(list, 500));
  // two full rounds hear only the first 100: everything else goes but the station's network
  for (unsigned round = 0; round < 2; ++round) {
    scanRoundBegin(list);
    for (uint32_t n = 0; n < 100; ++n) {
      Beacon b(n, -30 - int32_t(n));
      scanAdd(list, b.rx);
    }
    scanExpire(list, 2, nullptr, list.keepBssid);
  }
  CHECK(list.count == 101 && has(list, 500) && has(list, 0) && has(list, 99) && !has(list, 100) && !has(list, 600));
}

static void testFaults()
{
  {   // the firmware refuses the service
    Host h;
    CHECK(h.start());
    h.firmware.connectStatus = 1;
    h.begin(LinkOptions{});
    h.firmware.sendReady();
    CHECK(h.run() == kLinkStopped);
    CHECK(h.link.error == kLinkErrRefused && h.link.failedStep == kLinkConnect);
  }
  {   // a firmware that wants memory this level does not hand out
    Host h;
    CHECK(h.start());
    h.firmware.memRequests = 3;
    h.begin(LinkOptions{});
    h.firmware.sendReady();
    CHECK(h.run() == kLinkStopped);
    CHECK(h.link.error == kLinkErrMemory && h.link.failedStep == kLinkCapability);
    CHECK(!h.firmware.initSeen);
  }
  {   // a chip that never speaks: the first step times out and nothing was sent
    Host h;
    CHECK(h.start());
    LinkOptions options;
    options.timeoutMs = 50;
    h.begin(options);
    CHECK(h.run(40) == kLinkStopped);
    CHECK(h.link.error == kLinkErrTimeout && h.link.failedStep == kLinkTransport);
    CHECK(h.ce.sent == 0);
  }
  {   // a scan that is never started by the firmware: the step times out
    Host h;
    CHECK(h.start());
    h.firmware.answerScanStarted = false;
    h.firmware.sendBeacons = false;
    h.firmware.answerScanCompleted = false;
    LinkOptions options;
    options.scanWaitMs = 60;
    h.begin(options);
    h.firmware.sendReady();
    CHECK(h.run() == kLinkStopped);
    CHECK(h.link.error == kLinkErrTimeout && h.link.failedStep == kLinkScanning);
    CHECK(h.firmware.scanSeen && !h.link.scanStarted);
  }
  {   // a scan that starts, reports networks and then stops answering: what it found stands and the teardown runs
    Host h;
    CHECK(h.start());
    h.firmware.answerScanCompleted = false;
    h.firmware.rxNeedsRings = false;   // a radio that keeps frames without the host's buffers: the first round finds them
    LinkOptions options;
    options.scanWaitMs = 60;
    h.begin(options);
    h.firmware.sendReady();
    CHECK(h.run() == kLinkDone);
    CHECK(h.link.error == kLinkErrNone && h.link.scanTimedOut && h.link.scanCompleted);
    CHECK(h.link.scanReason == kWmiScanReasonCancelled);   // the firmware's own last word on it
    CHECK(h.link.scan.count == 3 && h.firmware.stopSeen && h.firmware.deleteSeen);
    CHECK(h.link.scanLogCount >= 2 && h.link.stopSentAt != 0);
  }
  {   // a management frame whose header lies about the frame's length: counted, never read past
    Host h;
    CHECK(h.start());
    h.firmware.badFrameLength = true;
    h.begin(LinkOptions{});
    h.firmware.sendReady();
    CHECK(h.run() == kLinkDone);
    CHECK(h.link.scan.count == 0 && h.link.unexpected >= 4);
  }
  {   // a frame that ends in the middle of its body: no entry, and the frame is counted as one this driver cannot read
    Host h;
    CHECK(h.start());
    h.firmware.shortBeacon = true;
    h.begin(LinkOptions{});
    h.firmware.sendReady();
    CHECK(h.run() == kLinkDone);
    CHECK(h.link.scan.ignored == 2 && h.link.scan.count == 2);
  }
  {   // more networks than the list holds: the rest are counted, nothing is overwritten
    Host h;
    CHECK(h.start());
    h.firmware.manyNetworks = true;
    h.begin(LinkOptions{});
    h.firmware.sendReady();
    CHECK(h.run() == kLinkDone);
    CHECK(h.link.scan.count == kScanEntriesMax && h.link.scan.dropped >= 4);
    CHECK(std::string(h.link.scan.entries[0].ssid) == "piano-test");
  }
  {   // an event in a step that does not wait for it: counted, never acted on
    Host h;
    CHECK(h.start());
    h.firmware.wrongStepEvent = true;
    h.begin(LinkOptions{});
    h.firmware.sendReady();
    CHECK(h.run() == kLinkDone);
    CHECK(h.link.unexpected == 1);   // during the scan round
  }
  {   // a firmware that sends no extended capability event: the initialisation goes out when the short wait is over
    Host h;
    CHECK(h.start());
    h.firmware.sendExtended = false;
    LinkOptions options;
    options.extWaitMs = 40;
    h.begin(options);
    h.firmware.sendReady();
    CHECK(h.run() == kLinkDone);
    CHECK(h.link.extEvents == 0 && h.firmware.initSeen && h.link.error == kLinkErrNone);
  }
  {   // frames the firmware's own checks failed on: counted, and no network of theirs is believed
    Host h;
    CHECK(h.start());
    h.firmware.badStatus = true;
    h.begin(LinkOptions{});
    h.firmware.sendReady();
    CHECK(h.run() == kLinkDone);
    CHECK(h.link.scan.count == 0 && h.link.scan.badFrames == 4 && h.link.scan.ignored == 0);
  }
  {   // a message the transport cannot read is dropped and counted, and the ladder goes on
    Host h;
    CHECK(h.start());
    h.begin(LinkOptions{});
    h.firmware.sendReady();
    for (unsigned i = 0; i < 400 && h.link.step != kLinkScanning; ++i) h.turn();
    std::vector<uint8_t> rubbish(kHtcHeaderBytes + 4, 0);
    put32(rubbish.data(), 2u | 4096u << kHtcHdrLengthShift);   // a header that does not fit its buffer
    h.device.toHost.push_back({2, rubbish});
    h.turn();
    CHECK(h.link.badMessages == 1 && h.link.error == kLinkErrNone);
    CHECK(h.run() == kLinkDone);   // and the ladder finishes all the same
  }
  {   // the owner gives up in the middle: the scan is stopped, the device deleted, the rings disabled
    Host h;
    CHECK(h.start());
    h.firmware.answerScanCompleted = false;
    h.firmware.sendBeacons = false;
    h.begin(LinkOptions{});
    h.firmware.sendReady();
    for (unsigned i = 0; i < 400 && !h.link.scanStarted; ++i) h.turn();
    CHECK(h.link.step == kLinkScanning && h.link.scanStarted);
    // The owner's bounded wait: the two commands out and taken by the chip, and only then the rings disabled.
    bool idle = false;
    for (unsigned i = 0; i < 20 && !idle; ++i) {
      idle = linkStopRequest(h.link, h.now);
      h.now += 5;
      h.device.run();
      h.firmware.drain();
    }
    CHECK(idle && h.link.stopped && h.link.deleted);
    CHECK(h.firmware.stopSeen && h.firmware.deleteSeen);
    linkDisable(h.link);
    CHECK(h.device.regs[kUnitCe0Src + 3 * kCeUnitStride + kRingMisc] == 0);
    CHECK(h.device.regs[kUnitCe0Dst + 2 * kCeUnitStride + kRingMisc] == 0);
  }
}

// ========================================================================================= the transport on its own
static void testTransport()
{
  Htc htc;
  htcBegin(htc);
  CHECK(htc.ep[0].used && htc.ep[0].ulPipe == 0 && htc.ep[0].dlPipe == 2 && !htc.ep[0].creditFlow);
  // A ready message, then its credit arithmetic.
  uint8_t ready[12] = {};
  put32(ready, uint32_t(kHtcMsgReady) | 4u << kHtcReadyCreditCountShift);
  put32(ready + 4, 1024u | 8u << kHtcReadyEndpointsShift);
  CHECK(htcParseReady(htc, ready, sizeof ready));
  CHECK(htc.credits == 4 && htc.creditSize == 1024 && htc.ready);
  CHECK(htcCreditsFor(htc, 100) == 1 && htcCreditsFor(htc, 1024) == 1 && htcCreditsFor(htc, 1025) == 2);
  // A ready message with no credits at all is a failure.
  Htc empty;
  htcBegin(empty);
  uint8_t none[8] = {};
  put32(none, uint32_t(kHtcMsgReady));
  CHECK(!htcParseReady(empty, none, sizeof none) && empty.error != nullptr);
  // A connect answer, the endpoint it gives, and its credits.
  uint8_t answer[12] = {};
  put32(answer, uint32_t(kHtcMsgConnectServiceResp) | uint32_t(kSvcWmiControl) << kHtcServiceShift);
  put32(answer + 4, 0u | 2u << kHtcRespEndpointShift | 2048u << kHtcRespMaxMessageShift);
  HtcConnect connect;
  CHECK(htcParseConnectResp(htc, answer, sizeof answer, connect));
  CHECK(connect.endpoint == 2 && connect.maxMessage == 2048 && !connect.refused);
  CHECK(htcEndpointOpen(htc, connect, 3, 2, true, htc.credits));
  CHECK(htcEndpointOf(htc, uint16_t(kSvcWmiControl)) == 2);
  CHECK(htc.ep[2].credits == 4);
  // A refused service, and an answer naming an endpoint this driver cannot use.
  uint8_t refused[12] = {};
  put32(refused, uint32_t(kHtcMsgConnectServiceResp) | uint32_t(kSvcWmiControl) << kHtcServiceShift);
  put32(refused + 4, 2u | 3u << kHtcRespEndpointShift | 2048u << kHtcRespMaxMessageShift);
  HtcConnect bad;
  CHECK(!htcParseConnectResp(htc, refused, sizeof refused, bad) && bad.refused);
  uint8_t zero[12] = {};
  put32(zero, uint32_t(kHtcMsgConnectServiceResp));
  put32(zero + 4, 0);
  HtcConnect none2;
  CHECK(!htcParseConnectResp(htc, zero, sizeof zero, none2) && !none2.refused);
  // Credits: four of them, then none until the firmware gives one back in a trailer.
  for (unsigned i = 0; i < 4; ++i) CHECK(htcTakeCredits(htc, 2, 1000));
  CHECK(!htcTakeCredits(htc, 2, 1000));
  uint8_t message[kHtcHeaderBytes + 8] = {};
  const uint32_t trailer = kHtcRecordHeaderBytes + kHtcCreditReportBytes;
  htcHeader(message, 2, trailer, kHtcFlagTrailerPresent, 0);
  message[4] = uint8_t(trailer);
  message[kHtcHeaderBytes] = kHtcRecordCredits;
  message[kHtcHeaderBytes + 1] = kHtcCreditReportBytes;
  message[kHtcHeaderBytes + kHtcRecordHeaderBytes] = 2;
  message[kHtcHeaderBytes + kHtcRecordHeaderBytes + 1] = 2;
  const HtcRx rx = htcReceive(htc, message, sizeof message);
  CHECK(rx.kind == kHtcNothing && htc.ep[2].credits == 2 && htc.creditsGiven == 2);
  CHECK(htcTakeCredits(htc, 2, 1000) && htcTakeCredits(htc, 2, 1000) && !htcTakeCredits(htc, 2, 1000));
  // A header that does not fit its buffer, and a trailer that does not fit its message.
  uint8_t lying[kHtcHeaderBytes + 4] = {};
  htcHeader(lying, 2, 4096, 0, 0);
  CHECK(htcReceive(htc, lying, sizeof lying).kind == kHtcBad);
  uint8_t badTrailer[kHtcHeaderBytes + 4] = {};
  htcHeader(badTrailer, 2, 4, kHtcFlagTrailerPresent, 0);
  badTrailer[4] = 200;
  CHECK(htcReceive(htc, badTrailer, sizeof badTrailer).kind == kHtcBad);
  CHECK(htcReceive(htc, nullptr, 0).kind == kHtcBad);
  // A payload on an endpoint nobody connected is counted, never delivered.
  uint8_t stray[kHtcHeaderBytes + 4] = {};
  htcHeader(stray, 5, 4, 0, 0);
  CHECK(htcReceive(htc, stray, sizeof stray).kind == kHtcNothing && htc.unexpected >= 1);
  // The credits a service may be given fit one byte: a firmware that reports more cannot hand all of them to one service.
  CHECK(htcAllocatable(4) == 4 && htcAllocatable(255) == 255 && htcAllocatable(4096) == 255);
}

// ============================================================================================ the codec on its own
static void testCodec()
{
  uint8_t buffer[256];
  WmiWriter w;
  wmiBegin(w, buffer, sizeof buffer, kWmiCmdStartScan);
  CHECK((get32(buffer) & kWmiCmdIdMask) == uint32_t(kWmiCmdStartScan));
  uint8_t *one = wmiTlv(w, kWmiTagChannel, 6);     // a value that is not a whole number of words is padded, and the
  CHECK(one && (w.length % 4) == 0);                // header carries the padded length, so a walk by it lands on the next
  CHECK((get32(one - 4) & kWmiTlvLenMask) == 8);
  CHECK((get32(one - 4) >> kWmiTlvTagShift) == uint32_t(kWmiTagChannel));
  uint8_t *two = wmiStruct(w, kWmiTagStopScanCmd, 3);
  CHECK(two && (get32(two - 4) & kWmiTlvLenMask) == 12);
  wmiPut(two, 2, 0xdeadbeef);
  CHECK(wmiGet(two, 2) == 0xdeadbeef);
  const uint32_t length = wmiEnd(w);
  CHECK(length == w.length);
  // The reader walks what the writer wrote, and stops at a header that lies.
  const uint8_t *at = buffer + kWmiCmdHeaderBytes;
  uint32_t left = length - kWmiCmdHeaderBytes;
  WmiTlvRef tlv;
  CHECK(wmiNext(at, left, tlv) && tlv.tag == uint32_t(kWmiTagChannel) && tlv.length == 8);
  CHECK(wmiNext(at, left, tlv) && tlv.tag == uint32_t(kWmiTagStopScanCmd) && tlv.length == 12);
  CHECK(!wmiNext(at, left, tlv));
  uint32_t size = 0;
  CHECK(wmiFind(buffer + kWmiCmdHeaderBytes, length - kWmiCmdHeaderBytes, kWmiTagStopScanCmd, &size) && size == 12);
  CHECK(!wmiFind(buffer + kWmiCmdHeaderBytes, length - kWmiCmdHeaderBytes, kWmiTagReadyEvent, &size));
  uint8_t liar[8] = {};
  put32(liar, 0xffu | uint32_t(kWmiTagChannel) << kWmiTlvTagShift);
  const uint8_t *p = liar;
  uint32_t rest = sizeof liar;
  CHECK(!wmiNext(p, rest, tlv));
  // A message that does not fit is refused whole.
  uint8_t small[16];
  WmiWriter tight;
  wmiBegin(tight, small, sizeof small, kWmiCmdInit);
  CHECK(wmiTlv(tight, kWmiTagInitCmd, 4) != nullptr);
  CHECK(wmiTlv(tight, kWmiTagResourceConfig, 64) == nullptr && tight.overflow && wmiEnd(tight) == 0);
  WmiWriter none;
  wmiBegin(none, buffer, 2, kWmiCmdInit);
  CHECK(none.overflow && wmiEnd(none) == 0);
  // The scan channel list of the two bands.
  WmiScanRequest request;
  wmiScanChannels(request, true);
  CHECK(request.channelCount == kScanChannelMax);
  wmiScanChannels(request, false);
  CHECK(request.channelCount == kScanChannelCount24);
  // The events' parsers refuse a message that is too short.
  WmiServiceReady caps;
  WmiReady ready;
  WmiScanEvent scan;
  WmiMgmtRx mgmt;
  uint8_t tooShort[12] = {};
  put32(tooShort, 4u | uint32_t(kWmiTagServiceReadyEvent) << kWmiTlvTagShift);
  CHECK(!wmiParseServiceReady(caps, tooShort, sizeof tooShort));
  put32(tooShort, 4u | uint32_t(kWmiTagReadyEvent) << kWmiTlvTagShift);
  CHECK(!wmiParseReady(ready, tooShort, sizeof tooShort));
  put32(tooShort, 4u | uint32_t(kWmiTagScanEvent) << kWmiTlvTagShift);
  CHECK(!wmiParseScanEvent(scan, tooShort, sizeof tooShort));
  put32(tooShort, 4u | uint32_t(kWmiTagMgmtRxHeader) << kWmiTlvTagShift);
  CHECK(!wmiParseMgmtRx(mgmt, tooShort, sizeof tooShort));

  // A firmware that sends the shorter management-frame header (no frequency): the header's channel is a channel number, and
  // the two are never mixed — the entry then carries the channel and no frequency.
  uint8_t frame[kDot11HeaderBytes + kDot11BeaconFixedBytes + 2 + 4] = {};
  frame[0] = uint8_t(kDot11SubtypeBeacon);
  const uint8_t bssid[6] = {0x02, 0x33, 0x44, 0x55, 0x66, 0x77};
  std::memcpy(frame + 16, bssid, 6);
  frame[kDot11HeaderBytes + kDot11BeaconFixedBytes] = kDot11ElementSsid;
  frame[kDot11HeaderBytes + kDot11BeaconFixedBytes + 1] = 4;
  std::memcpy(frame + kDot11HeaderBytes + kDot11BeaconFixedBytes + 2, "slow", 4);
  uint8_t event[4 + 12 * 4 + 4 + sizeof frame + 4] = {};
  put32(event, (12u * 4) | uint32_t(kWmiTagMgmtRxHeader) << kWmiTlvTagShift);
  put32(event + 4 + 4 * 0, 36);                        // the channel, as a channel number
  put32(event + 4 + 4 * 4, uint32_t(sizeof frame));
  put32(event + 4 + 4 * 1, uint32_t(-61 - kNoiseFloorDbm));   // the ratio: the strength is it plus the noise floor
  put32(event + 4 + 4 * 11, uint32_t(int32_t(-61)));
  uint32_t cursor = 4 + 12 * 4;
  put32(event + cursor, uint32_t(sizeof frame) | uint32_t(kWmiTagArrayByte) << kWmiTlvTagShift);
  std::memcpy(event + cursor + 4, frame, sizeof frame);
  cursor += 4 + ((uint32_t(sizeof frame) + 3u) & ~3u);
  CHECK(wmiParseMgmtRx(mgmt, event, cursor));
  CHECK(mgmt.freq == 0 && mgmt.channel == 36 && mgmt.rssi == -61 && mgmt.signalDbm == -61);
  ScanListWith<> list;
  const ScanEntry *entry = scanAdd(list, mgmt);
  CHECK(entry && list.count == 1);
  // the shorter header gives no frequency: the channel number names it (boot 10a: the frequency is always the channel's)
  CHECK(entry && std::string(entry->ssid) == "slow" && entry->channel == 36 && entry->freq == 5180 && entry->rssi == -61);

  // 2026-11-23 (20261123-wifi-rejoin): a frame stamps its round; a round that heard nothing forgets nothing; two rounds
  // without the network forget it; the same frame again brings it back
  CHECK(entry && entry->heardRound == 0 && list.roundFrames == 1);
  scanRoundBegin(list);
  CHECK(list.round == 1 && list.roundFrames == 0 && scanExpire(list, 2, nullptr, nullptr) == 0 && list.count == 1);
  scanRoundBegin(list);
  CHECK(scanAdd(list, mgmt) && list.entries[0].heardRound == 2 && list.roundFrames == 1);
  scanRoundBegin(list);
  list.roundFrames = 1;   // another network's frame: this round heard the sky
  CHECK(scanExpire(list, 2, nullptr, nullptr) == 0 && list.count == 1);   // missed one round: kept
  scanRoundBegin(list);
  list.roundFrames = 1;
  CHECK(scanExpire(list, 2, nullptr, nullptr) == 1 && list.count == 0);   // missed two: forgotten
  CHECK(scanAdd(list, mgmt) && list.count == 1 && list.entries[0].heardRound == 4);
}

// scanExpire on a list of its own: the suspect, the network the station is on, an entry of an earlier list, the order kept.
static void testExpire()
{
  ScanListWith<> list;
  auto put = [&](uint8_t last, uint32_t heard) {
    ScanEntry &e = list.entries[list.count++];
    e = ScanEntry{};
    const uint8_t mac[6] = {0x02, 0, 0, 0, 0, last};
    std::memcpy(e.bssid, mac, 6);
    e.heardRound = heard;
  };
  list.round = 5;
  list.roundFrames = 7;
  put(1, 5);    // heard this round
  put(2, 4);    // missed one round
  put(3, 3);    // missed two: gone
  put(4, 4);    // the suspect, missed one round: gone
  put(5, 1);    // the network the station is on, long unheard: kept
  put(6, 9);    // stamped by an earlier list's rounds: heard now
  const uint8_t suspect[6] = {0x02, 0, 0, 0, 0, 4}, onNet[6] = {0x02, 0, 0, 0, 0, 5};
  CHECK(scanExpire(list, 2, suspect, onNet) == 2 && list.count == 4);
  CHECK(list.entries[0].bssid[5] == 1 && list.entries[1].bssid[5] == 2 && list.entries[2].bssid[5] == 5 &&
        list.entries[3].bssid[5] == 6);
  // a suspect heard in this round stays
  const uint8_t heardSuspect[6] = {0x02, 0, 0, 0, 0, 1};
  CHECK(scanExpire(list, 2, heardSuspect, onNet) == 0 && list.count == 4);
  // a deaf round (no frame), a list before its first round, keep 0: nothing goes
  list.roundFrames = 0;
  CHECK(scanExpire(list, 1, suspect, onNet) == 0 && list.count == 4);
  list.roundFrames = 3;
  CHECK(scanExpire(list, 0, nullptr, onNet) == 0 && list.count == 4);
  ScanListWith<> fresh;
  fresh.count = 1;
  fresh.roundFrames = 1;
  CHECK(scanExpire(fresh, 1, nullptr, nullptr) == 0 && fresh.count == 1);
  // a full list with stale entries frees its places
  ScanListWith<> full;
  for (uint32_t i = 0; i < kScanEntriesMax; ++i) full.entries[full.count++].heardRound = 0;
  full.round = 2;
  full.roundFrames = 1;
  full.entries[3].heardRound = 2;
  CHECK(scanExpire(full, 2, nullptr, nullptr) == kScanEntriesMax - 1 && full.count == 1 && full.entries[0].heardRound == 2);
}

// T-18 (office, many access points of one network): the signal follows the round; a full list gives up its stalest entry
// for a network heard now, never the network the station is on, and still drops a newcomer weaker than a list all heard now.
static void testOffice()
{
  struct Beacon {
    uint8_t frame[kDot11HeaderBytes + kDot11BeaconFixedBytes + 2 + 6] = {};
    WmiMgmtRx rx;
    Beacon(uint8_t a, uint8_t b, int32_t dbm)
    {
      frame[0] = uint8_t(kDot11SubtypeBeacon);
      const uint8_t mac[6] = {0x02, 0x10, 0x20, 0x30, a, b};
      std::memcpy(frame + 16, mac, 6);
      frame[kDot11HeaderBytes + kDot11BeaconFixedBytes] = kDot11ElementSsid;
      frame[kDot11HeaderBytes + kDot11BeaconFixedBytes + 1] = 6;
      std::memcpy(frame + kDot11HeaderBytes + kDot11BeaconFixedBytes + 2, "office", 6);
      rx.channel = 36;
      rx.bytes = uint32_t(sizeof frame);
      rx.signalDbm = rx.rssi = dbm;
      rx.frame = frame;
    }
  };
  ScanListWith<> list;
  Beacon near(0, 1, -40), farNow(0, 1, -82), better(0, 1, -55);
  CHECK(scanAdd(list, near.rx) && list.entries[0].rssi == -40);
  scanRoundBegin(list);
  CHECK(scanAdd(list, farNow.rx) && list.entries[0].rssi == -82);   // a new round: the newest signal, not the best ever
  CHECK(scanAdd(list, better.rx) && list.entries[0].rssi == -55);   // the same round: its strongest
  CHECK(scanAdd(list, farNow.rx) && list.entries[0].rssi == -55);

  // a full list of entries from round 1 (the first is the network the station is on); round 2 hears a newcomer
  ScanListWith<> full;
  full.round = 1;
  for (uint32_t i = 0; i < kScanEntriesMax; ++i) {
    Beacon b(1, uint8_t(i), -60 - int32_t(i % 7));
    CHECK(scanAdd(full, b.rx) != nullptr);
  }
  CHECK(full.count == kScanEntriesMax && full.dropped == 0);
  std::memcpy(full.keepBssid, full.entries[0].bssid, 6);
  full.keepSet = true;
  full.entries[0].heardRound = 0;    // the station's network, stalest of all: still kept
  full.entries[0].rssi = -95;
  scanRoundBegin(full);
  Beacon fresh(2, 1, -45);
  const ScanEntry *got = scanAdd(full, fresh.rx);
  CHECK(got && full.count == kScanEntriesMax && full.evicted == 1 && got->rssi == -45 && got->heardRound == 2);
  CHECK(full.entries[0].bssid[4] == 1 && full.entries[0].bssid[5] == 0);   // the station's network still there
  // every other entry heard in this round and stronger: a weaker newcomer is dropped, not swapped in
  for (uint32_t i = 1; i < full.count; ++i) {
    full.entries[i].heardRound = full.round;
    full.entries[i].rssi = -50;
  }
  Beacon weak(3, 1, -88);
  CHECK(!scanAdd(full, weak.rx) && full.dropped == 1 && full.evicted == 1);
  // a stronger newcomer still takes the weakest place heard this round
  full.entries[7].rssi = -70;
  Beacon strong(3, 2, -48);
  CHECK(scanAdd(full, strong.rx) && full.evicted == 2 && full.entries[7].bssid[4] == 3);
}

static void testVdevStreams()
{
  const auto single = linkdetail::stationStreams({2, 2}, 1);
  CHECK(single.twoG == 1 && single.fiveG == 1);
  const auto capped = linkdetail::stationStreams({3, 0}, 4);
  CHECK(capped.twoG == 2 && capped.fiveG == 1);
  for (WmiVdevNss nss : {WmiVdevNss{1, 2}, WmiVdevNss{2, 1}}) {
    uint8_t msg[92] = {};
    WmiWriter writer;
    CHECK(wmiBuildVdevCreate(writer, msg, sizeof msg, 0, nullptr, 0, nss) == 92);
    CHECK(get32(msg) == 0x5001 && get32(msg + 4) == 0x0056002c && get32(msg + 52) == 0x00120020);
    CHECK(get32(msg + 56) == 0x019b000c && get32(msg + 60) == 0);
    CHECK(get32(msg + 64) == nss.twoG && get32(msg + 68) == nss.twoG);
    CHECK(get32(msg + 72) == 0x019b000c && get32(msg + 76) == 1);
    CHECK(get32(msg + 80) == nss.fiveG && get32(msg + 84) == nss.fiveG && get32(msg + 88) == 0x00120000);
  }
  Host h;
  CHECK(h.start());
  LinkOptions options;
  options.staNss = {1, 2};
  h.begin(options);
  h.firmware.sendReady();
  CHECK(h.run() == kLinkDone && h.link.vdevSent);
  CHECK(h.firmware.createNss[0] == 1 && h.firmware.createNss[1] == 2);
  CHECK(h.link.vdevNss.twoG == 1 && h.link.vdevNss.fiveG == 2);
}

static void testKiwiMacPhy()
{
  // Literal SERVICE_READY_EXT with one dual-band PHY. The stock MAC/PHY stride includes its TLV header.
  WmiServiceReady caps;
  for (uint32_t words : {59u, 22u, 21u, 20u, 14u, 13u, 12u, 5u}) {
    std::vector<uint8_t> event;
    auto add = [&](uint32_t word) {
      const size_t off = event.size();
      event.resize(off + 4);
      put32(event.data() + off, word);
    };
    for (uint32_t word : {0x01ac0008u, 0u, 0u, 0x02120008u, 1u, 0u, 0x02140004u, 1u,
                          0x00120010u, 0x0211000cu, 0u, 1u, 0u}) add(word);
    add(0x00120000u | (words + 1) * 4);
    add(0x02100000u | words * 4);
    // W9..11 from Boot 51's first diagnostic row. The remaining fields are synthetic.
    const uint32_t row[59] = {0, 0x1234ab01, 0, 0x20, 3, 0, 0, 0, 0, 0x103fffa, 0xc210010f,
                              0xfffa, 3, 2, 2, 0, 0, 0, 0, 0xfffa, 1, 5, 0, 0, 0, 4};
    for (uint32_t i = 0; i < words; ++i) add(row[i]);
    for (uint32_t word : {0x0012002cu, 0x02130028u, 0u, 0u, 0u, 0u, 0u, 0u, 2402u, 2482u, 4900u, 7125u}) add(word);
    const char *err = wmiParseServiceReadyExt(caps, event.data(), uint32_t(event.size()));
    CHECK(words == 59 ? !err : (err && std::string(err) == "short_he"));
    CHECK(caps.macPhyRowCount == 1 && caps.bandToMacCount == 1);
    const auto &m = caps.macPhyRows[0];
    CHECK(m.words == words);
    CHECK(m.pdevId == 1 && caps.bandToMac[0].pdevId == 1);
    CHECK(m.txChains2g == (words >= 13 ? 3u : 0u) && m.rxChains2g == (words >= 14 ? 2u : 0u));
    CHECK(m.txChains5g == (words >= 21 ? 1u : 0u) && m.rxChains5g == (words >= 22 ? 5u : 0u));
    if (words == 59) {
      CHECK(caps.heRadio.pdevId == 1);
      CHECK(caps.heRadio.caps.seen && caps.heRadio.txChains == m.txChains5g && caps.heRadio.rxChains == m.rxChains5g);
      CHECK(caps.heRadio.caps.tx[0] == 0xfffe && caps.heRadio.caps.rx[0] == 0xfffa);
    } else CHECK(!caps.heRadio.caps.seen);
  }
}

static void testCapabilityOrder()
{
  auto begin = [](Host &h, bool ext, bool ext2) {
    CHECK(h.start());
    h.firmware.sendPdevService = true;
    h.firmware.sendExtended = false;
    h.firmware.baseW19 = ext ? 2 : 5;  // neighbours set when 77 is clear
    h.firmware.serviceAvailExt1[2] = ext2 ? 1u << 28 : (1u << 27) | (1u << 29);
    LinkOptions o;
    o.extWaitMs = 25;
    o.timeoutMs = 300;
    h.link.beforeInit = [](void *) {};
    h.begin(o);
    h.firmware.sendReady();
    for (unsigned i = 0; i < 20 && !h.link.caps.seen; ++i) h.turn();
    CHECK(h.link.caps.seen);
    CHECK(h.link.caps.svcReadyExt == (ext ? WmiSupport::Present : WmiSupport::Absent));
    CHECK(h.link.caps.svcReadyExt2 == (ext2 ? WmiSupport::Present : WmiSupport::Absent));
  };
  auto first = Firmware::buildExtPayload(true, 0);
  uint8_t second[36] = {};
  put32(second, 0x03340020);
  put32(second + 32, 1);
  {
    WmiServiceReady caps;
    uint8_t duplicate[72] = {};
    std::memcpy(duplicate, second, 36);
    std::memcpy(duplicate + 36, second, 36);
    CHECK(!wmiParseServiceReadyExt2(caps, duplicate, 72));
    CHECK(!wmiParseServiceReadyExt2(caps, duplicate, 37));
    put32(duplicate, 0x03340021);
    CHECK(!wmiParseServiceReadyExt2(caps, duplicate, 37));
    CHECK(!caps.ext2Parsed && !caps.ext2Bytes && !caps.peerMetaVer);
  }
  {
    Host h;
    CHECK(h.start());
    h.firmware.sendServiceAvail = false;
    h.firmware.sendExtended = false;
    LinkOptions o;
    o.extWaitMs = 25;
    h.begin(o);
    h.firmware.sendReady();
    for (unsigned i = 0; i < 20 && !h.link.caps.seen; ++i) h.turn();
    CHECK(h.link.caps.svcReadyExt == WmiSupport::Unknown && h.link.caps.svcReadyExt2 == WmiSupport::Unknown);
    h.turn(24);
    CHECK(h.link.step == kLinkCapability);
    h.turn(1);
    CHECK(h.link.step == kLinkReadyWait);
  }
  {
    Host h;
    begin(h, false, false);
    CHECK(h.link.step == kLinkReadyWait && h.link.extEvents == 0);
  }
  {
    Host h;
    begin(h, true, false);
    h.turn(30);
    CHECK(h.link.step == kLinkCapability && !h.link.beforeInitDone);
    h.firmware.event(0x4009, first.data(), uint32_t(first.size()));
    h.turn();
    CHECK(h.link.step == kLinkReadyWait && h.link.extEvents == 1 && !h.link.caps.ext2Parsed);
    h.settle();
    CHECK(h.firmware.initSeen && h.firmware.initHwModeSeen);
  }
  {
    Host h;
    begin(h, true, true);
    h.firmware.event(0x4022, second, sizeof second);  // ahead of EXT
    h.turn();
    CHECK(h.link.step == kLinkCapability && !h.link.caps.ext2Parsed && !h.link.extEvents);
    h.firmware.event(0x4009, first.data(), uint32_t(first.size()));
    h.turn(35);
    CHECK(h.link.step == kLinkCapability && h.link.extEvents == 1);
    h.firmware.event(0x4022, second, sizeof second - 1);
    h.turn();
    CHECK(h.link.step == kLinkCapability && !h.link.caps.ext2Parsed && h.link.extEvents == 1);
    CHECK(h.link.badMessages == 1 && !h.link.beforeInitDone);
    h.firmware.event(0x4022, second, sizeof second);
    h.turn(uint32_t(h.link.deadline - h.now));
    CHECK(h.link.step == kLinkReadyWait && h.link.caps.peerMetaVer == 1 && h.link.extEvents == 2);
    put32(second + 32, 3);
    h.firmware.event(0x4022, second, sizeof second);
    h.turn();
    CHECK(h.link.caps.peerMetaVer == 1 && h.link.extEvents == 2);
    CHECK(h.firmware.initSeen && !h.firmware.initHwModeSeen && h.firmware.cfg[7] == 3 && h.firmware.cfg[8] == 3);
  }
  {
    Host h;
    begin(h, true, false);
    h.firmware.event(0x4009, first.data(), uint32_t(first.size() - 1));
    h.turn();
    CHECK(h.link.step == kLinkStopped && h.link.error == kLinkErrMessage && !h.link.beforeInitDone);
  }
  {
    Host h;
    unsigned callbacks = 0;
    begin(h, true, true);
    h.link.beforeInit = [](void *ctx) { ++*static_cast<unsigned *>(ctx); };
    h.link.beforeInitCtx = &callbacks;
    h.settle();
    linkPump(h.link, h.now);
    std::vector<unsigned> held;
    for (unsigned i = 0; i < kCeSendBuffers; ++i) {
      const int slot = ceClaim(h.ce);
      CHECK(slot >= 0);
      if (slot >= 0) held.push_back(unsigned(slot));
    }
    put32(second + 32, 1);
    h.firmware.event(0x4009, first.data(), uint32_t(first.size()));
    h.firmware.event(0x4022, second, sizeof second);
    h.turn();
    CHECK(h.link.step == kLinkInit && callbacks == 1 && !h.firmware.initSeen);
    // A delayed duplicate cannot change the capabilities between the hook and the wire command.
    put32(second + 32, 3);
    h.firmware.event(0x4022, second, sizeof second);
    h.firmware.event(0x4009, first.data(), 3);
    h.turn();
    CHECK(h.link.pending == kLinkSendInit && h.link.caps.peerMetaVer == 1 && h.link.extEvents == 2);
    for (unsigned slot : held) ceRelease(h.ce, slot);
    h.turn();
    h.settle();
    CHECK(h.link.step == kLinkReadyWait && callbacks == 1 && h.firmware.initSeen);
    CHECK(((h.firmware.cfg[67] >> 4) & 3u) == 1 && !h.firmware.initHwModeSeen);
  }
  {
    Host h;
    begin(h, true, true);
    h.firmware.event(0x4009, first.data(), uint32_t(first.size()));
    h.firmware.event(0x4022, second, sizeof second);
    h.turn(uint32_t(h.link.deadline - h.now) + 1);
    CHECK(h.link.step == kLinkStopped && h.link.error == kLinkErrTimeout && !h.link.beforeInitDone);
  }
  for (bool sendFirst : {false, true}) {
    Host h;
    begin(h, true, true);
    if (sendFirst) h.firmware.event(0x4009, first.data(), uint32_t(first.size()));
    h.turn();
    h.turn(301);
    h.settle();
    CHECK(h.link.step == kLinkStopped && h.link.failedStep == kLinkCapability && h.link.error == kLinkErrTimeout);
    CHECK(!h.firmware.initSeen && !h.link.beforeInitDone);
  }
  // The capability callback replaces both default masks before the later EXT2 event.
  for (uint32_t chains : {1u, 2u, 3u, 0u, 9u}) {
    Host h;
    h.firmware.radioChains = chains;
    begin(h, true, true);
    h.firmware.event(0x4009, first.data(), uint32_t(first.size()));
    h.firmware.event(0x4022, second, sizeof second);
    h.turn();
    h.settle();
    const uint32_t expected = chains == 1 ? 1 : chains == 3 ? 7 : 3;
    CHECK(h.firmware.initSeen && h.link.caps.ext2Parsed && !h.firmware.initHwModeSeen);
    CHECK(h.firmware.cfg[7] == expected && h.firmware.cfg[8] == expected);
  }
}

// Boot 51 retained the topology, ABI and two INIT slices. Unlogged HE fields, extension
// service bits and padding here are synthetic. No raw firmware traffic is needed.
static void sendKiwiExtensions(Host &h, const std::vector<uint8_t> &init)
{
  auto &fw = h.firmware;
  std::vector<uint8_t> ext(1576), ext2(1280);
  size_t pos = 0;
  auto add = [&](uint32_t v) { put32(ext.data() + pos, v); pos += 4; };
  for (uint32_t v : {0x01ac0008u, 0u, 0u, 0x02120008u, 3u, 0u, 0x02140004u, 2u,
                     0x00120030u, 0x0211000cu, 0u, 1u, 0u, 0x0211000cu, 5u, 3u, 5u,
                     0x0211000cu, 8u, 3u, 0x80000008u, 0x001204b0u}) add(v);
  for (uint32_t mode : {0u, 5u, 8u}) {
    for (uint32_t phy = 0; phy < (mode ? 2u : 1u); ++phy) {
      add(0x021000ec);
      uint32_t row[59] = {mode, phy + 1, phy, 0x20, (mode == 8 || phy) ? 2u : 3u};
      if (row[4] == 3) {
        row[9] = 0x103fffa; row[10] = 0xc210010f; row[11] = 0xfffa;
        row[12] = row[13] = 3;
      }
      row[14] = 2; row[19] = 0xfffa; row[20] = row[21] = 3; row[25] = 4;
      if (mode == 5) { row[56] = 4900; row[57] = 7125; }
      for (uint32_t v : row) add(v);
    }
  }
  add(0x00120058);
  for (uint32_t phy : {0u, 1u})
    for (uint32_t v : {0x02130028u, phy, 0u, 0u, 0u, 0u, 0u, 2312u, 2482u, 4900u, 7125u}) add(v);
  add(0x00110000u | uint32_t(ext.size() - pos - 4));
  put32(ext2.data(), 0x03340020);
  put32(ext2.data() + 32, 1);
  put32(ext2.data() + 36, 0x00110000u | uint32_t(ext2.size() - 40));
  fw.event(0x4009, ext.data(), uint32_t(ext.size()));
  h.turn(501);
  CHECK(h.link.step == kLinkCapability && init.empty());
  fw.event(0x4022, ext2.data(), uint32_t(ext2.size()));
  h.turn();
}

static void testKiwiInitReplay()
{
  Host h;
  CHECK(h.start());
  auto &fw = h.firmware;
  fw.credits = 2;
  fw.creditSize = 2176;
  fw.endpoints = 5;
  fw.sendExtended = false;
  fw.sendPdevService = true;
  fw.serviceAvailExt1[2] = 1u << 28;
  fw.serviceAvailExt2[0] = 1u << 25;
  fw.serviceAvailExt2[3] = 1u << 13;
  const uint32_t head[] = {1, 0x004a001c, 0x01000000, 0x58c, 0x5f414351, 0x4c4d, 0, 0,
                           0, 0x004b014c, 5, 16, 5, 5, 2, 32};
  const uint32_t tail[] = {0x32, 16, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 2, 0, 0x00120000};
  for (unsigned i = 0; i < 6; ++i) fw.fwAbi[i] = head[2 + i];
  std::vector<uint8_t> init;
  h.link.onInitBuiltCtx = &init;
  h.link.onInitBuilt = [](void *ctx, const uint8_t *msg, uint32_t bytes) {
    static_cast<std::vector<uint8_t> *>(ctx)->assign(msg, msg + bytes);
  };
  h.begin();
  fw.sendReady();
  for (unsigned i = 0; i < 20 && !h.link.caps.seen; ++i) h.turn();
  CHECK(h.link.step == kLinkCapability && h.link.caps.seen && init.empty());

  sendKiwiExtensions(h, init);
  CHECK(h.link.step == kLinkReadyWait && init.size() == 376);
  if (init.size() != 376) return;
  for (unsigned i = 0; i < 16; ++i) {
    CHECK(get32(init.data() + i * 4) == head[i]);
    CHECK(get32(init.data() + 0x138 + i * 4) == tail[i]);
  }
  const auto &c = h.link.caps;
  CHECK(!c.extParseErr && c.extBytes == 1576 && c.ext2Bytes == 1280 && c.peerMetaVer == 1);
  CHECK(c.hwModeRowCount == 3 && c.macPhyRowCount == 5 && c.hwMode == 5 && c.phyMap == 3);
  CHECK(c.bandToMacCount == 2 && c.bandToMac[0].pdevId == 1 && c.bandToMac[1].pdevId == 2);
  CHECK(c.bandToMac[0].startFreq == 2312 && c.bandToMac[1].startFreq == 4900);
  CHECK(c.bandToMac[0].endFreq == 7125 && c.bandToMac[1].endFreq == 7125);
  CHECK(h.run(800) == kLinkDone && fw.initSeen && fw.vdevSeen && !fw.initHwModeSeen && fw.initBands.empty());
  CHECK(fw.cfg[7] == 3 && fw.cfg[8] == 3 && fw.cfg[67] == 0x4020 && fw.cfg[68] == 0x32);
  CHECK(std::count(fw.commandOrder.begin(), fw.commandOrder.end(), 1u) == 1);
}

static void beginKiwiReplay(Host &h, LinkOptions opts, std::vector<uint8_t> &init)
{
  CHECK(h.start(true, true, opts.stockExtraHtt()));
  auto &fw = h.firmware;
  fw.sendExtended = false;
  fw.sendPdevService = true;
  fw.serviceAvailExt1[2] = 1u << 28;
  fw.serviceAvailExt2[0] = 1u << 25;
  h.link.onInitBuiltCtx = &init;
  h.link.onInitBuilt = [](void *ctx, const uint8_t *msg, uint32_t bytes) {
    static_cast<std::vector<uint8_t> *>(ctx)->assign(msg, msg + bytes);
  };
  opts.pre |= kPreRbmSw1;
  opts.initExt = 14;
  opts.rxSelection = HttRxSelMode::Kiwi112;
  opts.handOff = true;
  h.begin(opts);
  fw.sendReady();
  for (unsigned i = 0; i < 20 && !h.link.caps.seen; ++i) h.turn();
  sendKiwiExtensions(h, init);
  CHECK(h.link.step == kLinkReadyWait);
}

static void testKiwiRuntimeDbs()
{
  enum Case { Control, Success, NoArray, Refused, WrongId, WrongPdev, Short, WrongTag, Mapping, BadArray,
              Timeout, Late, Single, NoExt2, WrongMap, Offloaded, Unknown, Changed };
  std::vector<uint8_t> controlInit;
  std::vector<uint32_t> controlOrder;
  std::vector<std::vector<uint8_t>> controlHtt;
  for (Case tc : {Control, Success, NoArray, Refused, WrongId, WrongPdev, Short, WrongTag, Mapping, BadArray,
                  Timeout, Late, Single, NoExt2, WrongMap, Offloaded, Unknown, Changed}) {
    Host h;
    auto &fw = h.firmware;
    fw.answerHwMode = false;
    std::vector<uint8_t> init;
    LinkOptions opts;
    if (tc == Offloaded) fw.serviceAvailExt2[1] = 1u << 16;
    opts.kiwiDbs = tc != Control;
    opts.singleMacHtt = tc == Single;
    beginKiwiReplay(h, opts, init);
    if (tc == Control) {
      CHECK(h.run(1600) == kLinkHandOff && !fw.hwModeSeen && fw.httAtVdevCreate == 12);
      controlInit = init;
      controlOrder = fw.commandOrder;
      controlHtt = fw.httPackets;
      continue;
    }
    CHECK(init == controlInit && init.size() == 376);
    if (tc == NoExt2) h.link.caps.ext2Parsed = false;
    if (tc == WrongMap) h.link.caps.phyMap = 1;
    if (tc == Unknown) h.link.caps.svcHwModeOffload = WmiSupport::Unknown;
    if (tc == Changed) {
      // The command is pending without a CE buffer. A new service announcement must veto its retry.
      h.settle();
      linkPump(h.link, h.now);
      std::vector<unsigned> held;
      for (unsigned i = 0; i < kCeSendBuffers; ++i) {
        const int slot = ceClaim(h.ce);
        CHECK(slot >= 0);
        if (slot >= 0) held.push_back(unsigned(slot));
      }
      h.turn();
      CHECK(h.link.pending == kLinkSendHwMode && !h.link.hwModeSent);
      uint8_t avail[36] = {};
      put32(avail, 0x022f0014);
      put32(avail + 16, 1u << 28);
      put32(avail + 24, 0x00100008);
      put32(avail + 32, 1u << 16);
      fw.event(kWmiEvtServiceAvailable, avail, sizeof avail);
      for (unsigned slot : held) ceRelease(h.ce, slot);
      CHECK(h.run() == kLinkStopped && !fw.hwModeSeen && !fw.vdevSeen);
      CHECK(h.link.error == kLinkErrHwMode && h.link.failedStep == kLinkHwMode);
      CHECK(h.link.caps.svcHwModeOffload == WmiSupport::Absent);  // original INIT capabilities remain frozen
      continue;
    }
    if (tc == Single || tc == NoExt2 || tc == WrongMap || tc == Offloaded || tc == Unknown) {
      CHECK(h.run(1600) == kLinkStopped && !fw.hwModeSeen && !fw.macConfigSeen);
      CHECK(!fw.vdevSeen && !fw.scanSeen && fw.httPackets.empty());
      continue;
    }
    uint8_t response[24] = {};
    put32(response, 0x02060010);   // pdev, status, configured mode, number of VDEV mappings
    put32(response + 12, 5);
    put32(response + 20, 0x00120000);
    fw.event(0x4010, response, sizeof response);   // unsolicited before submission
    for (unsigned turn = 0; turn < 40 && !fw.hwModeSeen && h.link.step != kLinkStopped; ++turn) h.turn();
    CHECK(fw.hwModeSeen && fw.hwModePdev == 0 && fw.hwModeIndex == 5 && !fw.hwModeBands);
    h.turn(150);  // the normal pace delay alone must not release the scan
    CHECK(h.link.step == kLinkHwMode && !h.link.hwModeAnswered && !fw.chanListSeen && fw.httPackets.empty());
    CHECK(!fw.macConfigSeen && !fw.paramsSeen && !fw.initHwModeSeen);
    if (tc == Refused) put32(response + 8, 2);
    if (tc == WrongId) put32(response + 12, 1);
    if (tc == WrongTag) put32(response, 0x02090010);
    if (tc == WrongPdev) put32(response + 4, 1);
    if (tc == BadArray) put32(response + 20, 0x0012000c);
    if (tc == Mapping) put32(response + 16, 1);
    if (tc != Timeout) fw.event(0x4010, response, tc == Short ? 12 : tc == NoArray ? 20 : sizeof response);
    if (tc == Timeout || tc == Late) h.turn(opts.timeoutMs + 1);
    if (tc == Success || tc == NoArray) {
      put32(response + 8, 2);
      fw.event(0x4010, response, sizeof response);   // a duplicate must not overwrite the accepted event
      CHECK(h.run(1600) == kLinkHandOff && h.link.hwModeAnswered && h.link.hwModeStatus == 0);
      CHECK(fw.httPackets == controlHtt && fw.httAtVdevCreate == 12);
      CHECK(std::count(fw.commandOrder.begin(), fw.commandOrder.end(), 0x401eu) == 1);
      std::erase(fw.commandOrder, 0x401eu);
      CHECK(fw.commandOrder == controlOrder);
    } else {
      CHECK(h.run(1600) == kLinkStopped && h.link.failedStep == kLinkHwMode);
      CHECK(!fw.chanListSeen && !fw.vdevSeen && !fw.scanSeen && fw.httPackets.empty());
      if (tc == Timeout || tc == Late) CHECK(h.link.error == kLinkErrTimeout);
      if (tc == Refused) CHECK(h.link.hwModeAnswered && h.link.hwModeStatus == 2);
      if (tc == WrongId) CHECK(h.link.hwModeConfigured == 1 && h.link.error == kLinkErrHwMode);
      if (tc == Short || tc == WrongPdev || tc == WrongTag || tc == Mapping || tc == BadArray)
        CHECK(!h.link.hwModeAnswered && h.link.error == kLinkErrMessage);
    }
  }
}

// Boot 58C controls. Removing pdev 2 must leave every retained HTT byte (including DMA addresses) intact.
static void testKiwiSingleMacHtt()
{
  std::vector<std::vector<uint8_t>> retained;
  std::vector<uint8_t> baselineInit;
  std::vector<uint32_t> baselineCommands;
  for (bool single : {false, true}) {
    Host h;
    auto &fw = h.firmware;
    std::vector<uint8_t> init;
    LinkOptions opts;
    if (single) opts.singleMacHtt = true;
    beginKiwiReplay(h, opts, init);
    CHECK(h.run(1600) == kLinkHandOff && h.link.error == kLinkErrNone);
    const auto &caps = h.link.caps;
    CHECK(caps.ext2Parsed && caps.defaultHwMode == 0 && caps.hwModeRowCount == 3);
    CHECK(caps.hwModeRows[0].id == 0 && caps.hwModeRows[0].phyMap == 1 && caps.phyMap == 3);
    CHECK(!fw.initHwModeSeen && !fw.hwModeSeen && !fw.macConfigSeen && fw.paramsSeen == 0);
    CHECK(init.size() == 376 && fw.cfg[56] == 50 && fw.refillRbm == 6 && h.link.options.pre == 959);
    const unsigned rings = single ? 4 : 7, selections = single ? 1 : 2, totalSel = selections * 2u;
    CHECK(fw.srngSeen == rings && h.htt.announced == rings);
    CHECK(fw.rxSels.size() == totalSel && h.link.rxSelSent == selections && h.link.monRxSelSent == selections);
    CHECK(fw.httAtVdevCreate == 1 + rings + totalSel && fw.httPackets.size() == fw.httAtVdevCreate);
    for (unsigned i = 0; i < kHttRings; ++i) {
      CHECK(h.htt.ring[i].planned && h.htt.ring[i].announced == (i < rings));
    }
    if (!single) {
      baselineInit = init;
      baselineCommands = fw.commandOrder;
      for (const auto &packet : fw.httPackets)
        if (packet[1] != 2) retained.push_back(packet);  // W0[15:8] is pdev, zero for VERSION_REQ
      CHECK(retained.size() == 7);
    } else {
      CHECK(init == baselineInit && fw.commandOrder == baselineCommands);
      CHECK(fw.httPackets == retained);
    }
  }
}

static void testInitExtended()
{
  // SERVICE_READY W24 holds HE and PDEV ID in adjacent bits. Only a complete word can establish absence.
  {
    WmiServiceReady caps;
    uint8_t ready[88 + 128] = {};
    put32(ready, 0x00200050);
    put32(ready + 84, 0x00100080);
    put32(ready + 88 + 24 * 4, 8);
    CHECK(wmiParseServiceReady(caps, ready, sizeof ready));
    CHECK(!caps.he && caps.svcUsePdevId == WmiSupport::Present);
    put32(ready + 88 + 24 * 4, 4);
    CHECK(wmiParseServiceReady(caps, ready, sizeof ready));
    CHECK(caps.he && caps.svcUsePdevId == WmiSupport::Absent);
    put32(ready + 88 + 24 * 4, 0);
    CHECK(wmiParseServiceReady(caps, ready, sizeof ready));
    CHECK(!caps.he && caps.svcUsePdevId == WmiSupport::Absent);
    put32(ready + 88 + 24 * 4, 12);
    CHECK(wmiParseServiceReady(caps, ready, sizeof ready));
    CHECK(caps.he && caps.svcUsePdevId == WmiSupport::Present);
    put32(ready + 84, 0x00100064);
    CHECK(wmiParseServiceReady(caps, ready, 88 + 100));
    CHECK(!caps.heBitmapSeen && caps.svcUsePdevId == WmiSupport::Present);
    CHECK(wmiParseServiceReady(caps, ready, 88 + 99));
    CHECK(caps.svcUsePdevId == WmiSupport::Unknown);
    put32(ready + 84, 0x00100060);
    CHECK(wmiParseServiceReady(caps, ready, 88 + 96));
    CHECK(caps.bitmapSeen && caps.svcUsePdevId == WmiSupport::Unknown);
    CHECK(wmiParseServiceReady(caps, ready, 84));
    CHECK(!caps.bitmapSeen && caps.svcUsePdevId == WmiSupport::Unknown);
    put32(ready + 84, 0x00100080);
    CHECK(wmiParseServiceReady(caps, ready, sizeof ready) && caps.svcUsePdevId == WmiSupport::Present);
    CHECK(!wmiParseServiceReady(caps, ready, 83) && caps.svcUsePdevId == WmiSupport::Unknown);
  }
  // Kiwi 173 and 292 are in distinct bitmaps. Missing words do not establish lack of support.
  {
    WmiServiceReady caps;
    uint8_t avail[36] = {};
    put32(avail, 0x022f0014);
    put32(avail + 24, 0x00100008);
    put32(avail + 12, 1u << 13);
    put32(avail + 32, 1u << 4 | 1u << 16);
    CHECK(wmiParseServiceAvailable(caps, avail, sizeof avail));
    CHECK(caps.svcNssChain == WmiSupport::Present && caps.svcAggrFlag == WmiSupport::Present);
    CHECK(caps.svcHwModeOffload == WmiSupport::Present);
    put32(avail + 12, 1u << 12 | 1u << 14);
    put32(avail + 32, 1u << 3 | 1u << 5 | 1u << 15 | 1u << 17);
    CHECK(wmiParseServiceAvailable(caps, avail, sizeof avail));
    CHECK(caps.svcNssChain == WmiSupport::Absent && caps.svcAggrFlag == WmiSupport::Absent);
    CHECK(caps.svcHwModeOffload == WmiSupport::Absent);
    CHECK(wmiParseServiceAvailable(caps, avail, 35) && caps.svcHwModeOffload == WmiSupport::Unknown);
    put32(avail + 24, 0x00100004);
    CHECK(wmiParseServiceAvailable(caps, avail, 32));
    CHECK(caps.svcNssChain == WmiSupport::Absent && caps.svcAggrFlag == WmiSupport::Unknown);
    CHECK(caps.svcHwModeOffload == WmiSupport::Unknown);
    CHECK(!wmiParseServiceAvailable(caps, avail, 23));
    CHECK(caps.svcNssChain == WmiSupport::Unknown && caps.svcAggrFlag == WmiSupport::Unknown);
  }
  // 1. WMI_SERVICE_AVAILABLE_EVENT: bits 281 (REG_CC_EXT) and 365 (PEER_METADATA_V1A_V1B)
  {
    WmiServiceReady caps;
    uint8_t avail[4 + 20 + 4 + 16] = {};
    put32(avail, 20u | uint32_t(kWmiTagServiceAvailableEvent) << kWmiTlvTagShift);
    put32(avail + 4 + 20, 16u | uint32_t(kWmiTagArrayUint32) << kWmiTlvTagShift);
    put32(avail + 4 + 20 + 4 + 0 * 4, 1u << (kWmiSvcRegCcExt - kWmiSvcMaxExt));
    put32(avail + 4 + 20 + 4 + 3 * 4, 1u << (kWmiSvcPeerMetadataV1aV1b - kWmiSvcMaxExt - 96u));
    CHECK(wmiParseServiceAvailable(caps, avail, sizeof avail));
    CHECK(caps.svcAvailSeen && caps.svcRegCcExt && caps.svcPeerMetaV1);

    uint8_t zeroAvail[4 + 20 + 4 + 16] = {};
    put32(zeroAvail, 20u | uint32_t(kWmiTagServiceAvailableEvent) << kWmiTlvTagShift);
    put32(zeroAvail + 4 + 20, 16u | uint32_t(kWmiTagArrayUint32) << kWmiTlvTagShift);
    CHECK(wmiParseServiceAvailable(caps, zeroAvail, sizeof zeroAvail));
    CHECK(caps.svcAvailSeen && !caps.svcRegCcExt && !caps.svcPeerMetaV1 && !caps.db2dbm);

    // Wave z84: kWmiSvcDb2Dbm (bit 178 = ext word 1, bit 18) parsed from WMI_SERVICE_AVAILABLE_EVENT.
    const uint32_t db2dbmOff = kWmiSvcDb2Dbm - kWmiSvcMaxBase;
    put32(zeroAvail + 4 + (1u + db2dbmOff / 32u) * 4u, 1u << (db2dbmOff % 32u));
    CHECK(wmiParseServiceAvailable(caps, zeroAvail, sizeof zeroAvail) && caps.db2dbm);
  }

  // 2. SERVICE_READY_EXT still fills bandToMac on a 2G-only target.
  {
    WmiServiceReady caps;
    const std::vector<uint8_t> ext2g = Firmware::buildExtPayload(false, 0);
    const char *err = wmiParseServiceReadyExt(caps, ext2g.data(), uint32_t(ext2g.size()));
    CHECK(err && std::string(err) == "no_5g");
    CHECK(caps.hwMode == 1 && caps.bandToMacCount == 2);
    CHECK(caps.bandToMac[0].pdevId == 1 && caps.bandToMac[0].startFreq == 2402 && caps.bandToMac[0].endFreq == 2482);
    CHECK(caps.bandToMac[1].pdevId == 2 && caps.bandToMac[1].startFreq == 2402 && caps.bandToMac[1].endFreq == 2482);
    uint8_t init[512] = {};
    WmiWriter w;
    const uint32_t len = wmiBuildInit(w, init, sizeof init, caps, 3);
    CHECK(len == 428);
    if (len == 428) {
      CHECK(get32(init + 392) == 0x00120020);
      CHECK(get32(init + 396) == 0x024b000c && get32(init + 400) == 1);
      CHECK(get32(init + 412) == 0x024b000c && get32(init + 416) == 2);
    }
  }

  // 3. SERVICE_READY_EXT2 peerMetaVer and svcPeerMetaV1 override in wmiBuildInit
  {
    WmiServiceReady caps;
    uint8_t ext2[4 + 12 * 4] = {};
    put32(ext2, (12u * 4u) | uint32_t(kWmiTagServiceReadyExt2Event) << kWmiTlvTagShift);
    put32(ext2 + 4 + 4 * 7, 1u);
    CHECK(wmiParseServiceReadyExt2(caps, ext2, sizeof ext2));
    CHECK(caps.ext2Parsed && caps.peerMetaVer == 1);

    uint8_t buf[600] = {};
    WmiWriter w;
    uint32_t len = wmiBuildInit(w, buf, sizeof buf, caps, 3);
    CHECK(len > 0);
    uint32_t size = 0;
    const uint8_t *cfg = wmiFind(buf + kWmiCmdHeaderBytes, len - kWmiCmdHeaderBytes, kWmiTagResourceConfig, &size);
    CHECK(cfg && size == kWmiResourceConfigWords * 4);
    if (cfg) {
      CHECK(wmiGet(cfg, 67) == (kWmiCfgFlags2 | (1u << kWmiCfgFlags2PeerMetaShift)));
      CHECK(wmiGet(cfg, 7) == 3 && wmiGet(cfg, 8) == 3);
    }

    caps.svcPeerMetaV1 = true;
    len = wmiBuildInit(w, buf, sizeof buf, caps, 3);
    cfg = wmiFind(buf + kWmiCmdHeaderBytes, len - kWmiCmdHeaderBytes, kWmiTagResourceConfig, &size);
    if (cfg) {
      CHECK(wmiGet(cfg, 67) == (kWmiCfgFlags2 | (kWmiPeerMetaV1a << kWmiCfgFlags2PeerMetaShift)));
      CHECK(wmiGet(cfg, 7) == 3 && wmiGet(cfg, 8) == 3);
    }
  }

  // 4. End-to-end ladder matching WCN7850 HTC params (credits=2, size=2176), fwAbi, SERVICE_AVAILABLE, >2200B EXT, EXT2
  {
    Host h;
    CHECK(h.start());
    h.firmware.credits = 2;
    h.firmware.creditSize = 2176;
    static const uint32_t kAbi[6] = {0x01000000u, 0x000005d2u, 0x5f414351u, 0x00004c4du, 0u, 0u};
    for (unsigned i = 0; i < 6; ++i) h.firmware.fwAbi[i] = kAbi[i];
    h.firmware.sendServiceAvail = true;
    h.firmware.sendPdevService = true;
    h.firmware.serviceAvailExt1[1] = 1u << 13;
    h.firmware.serviceAvailExt1[2] = 1u << 28;
    h.firmware.serviceAvailExt2[1] = 1u << 4;
    h.firmware.serviceAvailExt2[0] = 1u << (kWmiSvcRegCcExt - kWmiSvcMaxExt);
    h.firmware.serviceAvailExt2[3] = 1u << (kWmiSvcPeerMetadataV1aV1b - kWmiSvcMaxExt - 96u);
    h.firmware.serviceAvailExt2[5] = 1u << (kWmiSvcWdsNullFrame - kWmiSvcMaxExt - 160u);
    h.firmware.sendFullExt = true;
    h.firmware.ext2TargetCapFlags = 1u;
    struct HookState {
      unsigned beforeInitCalls = 0;
      unsigned onInitBuiltCalls = 0;
      uint32_t initWireLen = 0;
    } hookState;
    h.link.beforeInit = [](void *ctx) { ++static_cast<HookState *>(ctx)->beforeInitCalls; };
    h.link.beforeInitCtx = &hookState;
    h.link.onInitBuilt = [](void *ctx, const uint8_t *, uint32_t len) {
      auto *s = static_cast<HookState *>(ctx);
      ++s->onInitBuiltCalls;
      s->initWireLen = len;
    };
    h.link.onInitBuiltCtx = &hookState;
    h.begin(LinkOptions{});
    h.firmware.sendReady();
    CHECK(h.run() == kLinkDone);
    CHECK(h.link.error == kLinkErrNone && h.firmware.wmiConnectAlloc == 1);
    CHECK(h.link.caps.svcNssChain == WmiSupport::Present && h.link.caps.svcAggrFlag == WmiSupport::Present);
    CHECK(h.link.caps.svcUsePdevId == WmiSupport::Present && !h.link.caps.he);
    CHECK(h.link.caps.heRadio.pdevId == 2 && h.link.caps.macPhyRows[1].pdevId == 2);
    CHECK(h.firmware.cfg[53] == 0 && h.firmware.cfg[54] == 0);
    CHECK(!h.firmware.hwModeSeen && !h.firmware.macConfigSeen && h.firmware.paramsSeen == 0);
    CHECK(hookState.beforeInitCalls == 1 && hookState.onInitBuiltCalls == 1 &&
          hookState.initWireLen == 4u + 4u + 28u + 4u + 4u * kWmiResourceConfigWords + 4u);
    for (unsigned i = 0; i < 6; ++i) CHECK(h.firmware.initAbi[i] == kAbi[i]);
    CHECK(kWmiResourceConfigWords == 83);
    CHECK(h.firmware.cfg[7] == 3 && h.firmware.cfg[8] == 3);
    CHECK(h.firmware.cfg[43] == kWmiCfgFlag1 && (h.firmware.cfg[43] & (1u << 30)) != 0);
    CHECK(h.firmware.cfg[62] == kWmiCfgNumMaxStaVdevs);
    CHECK(h.firmware.cfg[67] == (kWmiCfgFlags2 | (kWmiPeerMetaV1a << kWmiCfgFlags2PeerMetaShift)));
    CHECK(h.firmware.cfg[68] == (kWmiCfgHostSvcFlagsBase | kWmiCfgHostSvcRegCcExt));
    CHECK(h.firmware.cfg[69] == kWmiCfgMaxRnrNeighbours);
    CHECK(h.firmware.cfg[80] == kWmiCfgNumMaxActiveVdevs && h.firmware.cfg[81] == kWmiCfgNumMaxMloLinkPerBss);
    CHECK(!h.firmware.initHwModeSeen && h.firmware.initBands.empty());
    CHECK(h.link.caps.extBytes > 2200 && h.link.caps.extParseErr == nullptr);

    // Non-EXT2 path still emits 0x203/0x24b and preserves caller chainMask = 3.
    WmiServiceReady nonExt2;
    nonExt2.hwMode = 1;
    nonExt2.bandToMacCount = 2;
    nonExt2.bandToMac[0] = {1u, 2402u, 2482u};
    nonExt2.bandToMac[1] = {2u, 5170u, 5835u};
    uint8_t initBuf[600] = {};
    WmiWriter nw;
    const uint32_t nonExt2Len = wmiBuildInit(nw, initBuf, sizeof initBuf, nonExt2, 3);
    CHECK(nonExt2Len == 4u + 4u + 28u + 4u + 4u * kWmiResourceConfigWords + 4u + 4u + 12u + 4u + 2u * 16u);
    uint32_t sz = 0;
    const uint8_t *nCfg = wmiFind(initBuf + kWmiCmdHeaderBytes, nonExt2Len - kWmiCmdHeaderBytes,
                                  kWmiTagResourceConfig, &sz);
    CHECK(nCfg && sz == kWmiResourceConfigWords * 4);
    if (nCfg) CHECK(wmiGet(nCfg, 7) == 3u && wmiGet(nCfg, 8) == 3u);
    const uint8_t *nHwm = wmiFind(initBuf + kWmiCmdHeaderBytes, nonExt2Len - kWmiCmdHeaderBytes,
                                  kWmiTagPdevSetHwModeCmd, &sz);
    CHECK(nHwm && sz == 12 && wmiGet(nHwm, 0) == kWmiPdevIdSoc && wmiGet(nHwm, 1) == 1u && wmiGet(nHwm, 2) == 2u);
    const uint8_t *nBands = wmiFind(initBuf + kWmiCmdHeaderBytes, nonExt2Len - kWmiCmdHeaderBytes,
                                    kWmiTagPdevBandToMac, &sz);
    // Walk arrays for 0x24b entries indirectly by checking trailing 0x024b TLV presence:
    (void)nBands;
    uint32_t arrSz = 0;
    const uint8_t *arr = nullptr;
    {
      const uint8_t *p = initBuf + kWmiCmdHeaderBytes;
      uint32_t left = nonExt2Len - kWmiCmdHeaderBytes;
      WmiTlvRef t;
      while (wmiNext(p, left, t)) {
        if (t.tag == kWmiTagArrayStruct && t.length == 2u * 16u) {
          arr = t.value;
          arrSz = t.length;
        }
      }
    }
    CHECK(arr && arrSz == 32u);
    nonExt2.hwMode = 11;
    CHECK(!wmiInitIncludesMode(nonExt2) && wmiSkipLegacyPdevSetup(nonExt2));
    CHECK(wmiBuildInit(nw, initBuf, sizeof initBuf, nonExt2, 3) == 376);
  }

  // 5. CE shadow register binding routes post/send/poll pointer updates through BAR0 shadow slots
  {
    std::vector<uint8_t> mem(2u << 20, 0);
    Arena arena;
    arenaInit(arena, mem.data(), kBusBase, uint32_t(mem.size()));
    Ce ce;
    CHECK(cePlan(ce, arena, kCePipeMaskWithHtt));
    uint32_t shadow[kShadowRegisters] = {};
    const unsigned n = shadowList(shadow, kShadowRegisters, kShadowRingsPlanned, kShadowRingsPlannedCount);
    CHECK(n == kShadowRingsPlannedTotal);
    ceBindShadow(ce, shadow, n);
    CHECK(ce.pipes[0].src.shadowReg == kShadowBase + 4u * 27u);
    CHECK(ce.pipes[2].dst.shadowReg == kShadowBase + 4u * 30u);
    CHECK(ce.pipes[2].status.shadowReg == kShadowBase + 4u * 31u);
    CHECK(ce.pipes[3].src.shadowReg == kShadowBase + 4u * 32u);
    CHECK(ce.pipes[4].src.shadowReg == kShadowBase + 4u * 33u);
    CHECK(ce.pipes[kCePipeDiagIn].dst.shadowReg == kShadowBase + 4u * 34u);
    CHECK(ce.pipes[kCePipeDiagIn].status.shadowReg == kShadowBase + 4u * 35u);
    Device dev;
    ceProgram(ce, dev.io());
    dev.regs.clear();
    CHECK(cePostRx(ce, dev.io(), 2) == ce.pipes[2].rxCount);
    CHECK(dev.regs[ce.pipes[2].dst.shadowReg] == ce.pipes[2].rxCount * kCeDstDescWords);
    CHECK(dev.regs.count(ce.pipes[2].dst.r2) == 0);
    CHECK(cePostRx(ce, dev.io(), kCePipeDiagIn) == ce.pipes[kCePipeDiagIn].rxCount);
    CHECK(dev.regs[ce.pipes[kCePipeDiagIn].dst.shadowReg] == ce.pipes[kCePipeDiagIn].rxCount * kCeDstDescWords);
    CHECK(dev.regs.count(ce.pipes[kCePipeDiagIn].dst.r2) == 0);
    const int slot = ceClaim(ce);
    CHECK(slot >= 0 && ceSend(ce, dev.io(), kCePipeMsgOut, unsigned(slot), 32, 1));
    CHECK(dev.regs[ce.pipes[3].src.shadowReg] == kCeSrcDescWords);
    CHECK(dev.regs.count(ce.pipes[3].src.r2) == 0);
  }

  // 6. Stock 12-entry hw_mode priority selects hw_mode=7 over hw_mode=5 and records all topology rows
  {
    std::vector<uint8_t> buf(4096, 0);
    WmiWriter w;
    wmiBegin(w, buf.data(), uint32_t(buf.size()), kWmiEvtServiceReadyExt);
    uint8_t *fixed = wmiStruct(w, kWmiTagServiceReadyExtEvent, 4);
    if (fixed) {
      wmiPut(fixed, 0, 0x11u);
      wmiPut(fixed, 1, 0x22u);
    }
    uint8_t *modes = wmiStruct(w, kWmiTagSocMacPhyHwModeCaps, 2);
    if (modes) wmiPut(modes, 0, 2);
    uint8_t *regSoc = wmiStruct(w, kWmiTagSocHalRegCapabilities, 1);
    if (regSoc) wmiPut(regSoc, 0, 2);
    uint8_t *arr0 = wmiTlv(w, kWmiTagArrayStruct, 2u * 16u);
    if (arr0) {
      wmiPut(arr0, 0, (3u * 4u) | (uint32_t(kWmiTagHwModeCapabilities) << kWmiTlvTagShift));
      wmiPut(arr0 + 4, 0, 5);
      wmiPut(arr0 + 4, 1, 0x3);
      wmiPut(arr0 + 4, 2, 0xaa);
      wmiPut(arr0 + 16, 0, (3u * 4u) | (uint32_t(kWmiTagHwModeCapabilities) << kWmiTlvTagShift));
      wmiPut(arr0 + 20, 0, 7);
      wmiPut(arr0 + 20, 1, 0x3);
      wmiPut(arr0 + 20, 2, 0xbb);
    }
    const uint32_t macWords = 60, macStride = 4 + macWords * 4;
    uint8_t *arr1 = wmiTlv(w, kWmiTagArrayStruct, 4u * macStride);
    if (arr1) {
      for (uint32_t m = 0; m < 2; ++m) {
        const uint32_t modeId = m == 0 ? 5u : 7u;
        for (uint32_t i = 0; i < 2; ++i) {
          uint8_t *entry = arr1 + (m * 2u + i) * macStride;
          wmiPut(entry, 0, (macWords * 4u) | (uint32_t(kWmiTagMacPhyCapabilities) << kWmiTlvTagShift));
          uint8_t *f = entry + 4;
          wmiPut(f, 0, modeId);
          wmiPut(f, 1, ((i + 1u) << 16) | (i + 1u));
          wmiPut(f, 2, i);
          wmiPut(f, 3, 1u << 5);
          wmiPut(f, 4, i == 0 ? 1u : 2u);
          wmiPut(f, 12, 0x3u);
          wmiPut(f, 13, 0x3u);
          wmiPut(f, 14, 2u);
          wmiPut(f, 19, 0xfffau);
          wmiPut(f, 20, 0x3u);
          wmiPut(f, 21, 0x3u);
          wmiPut(f, 25, kHePhyCap0Bw80);
          wmiPut(f, 56, i == 1 ? 5170u : 0u);
          wmiPut(f, 57, i == 1 ? 5835u : 0u);
        }
      }
    }
    const uint32_t regWords = 10, regStride = 4 + regWords * 4;
    uint8_t *arr2 = wmiTlv(w, kWmiTagArrayStruct, 2u * regStride);
    if (arr2) {
      for (uint32_t i = 0; i < 2; ++i) {
        uint8_t *entry = arr2 + i * regStride;
        wmiPut(entry, 0, (regWords * 4u) | (uint32_t(kWmiTagHalRegCapabilitiesExt) << kWmiTlvTagShift));
        uint8_t *f = entry + 4;
        wmiPut(f, 0, i);
        wmiPut(f, 6, 2402);
        wmiPut(f, 7, 2482);
        wmiPut(f, 8, 5170);
        wmiPut(f, 9, 5835);
      }
    }
    const uint32_t total = wmiEnd(w);
    WmiServiceReady caps;
    const char *err = wmiParseServiceReadyExt(caps, buf.data() + kWmiCmdHeaderBytes, total - kWmiCmdHeaderBytes);
    CHECK(err == nullptr);
    CHECK(caps.hwMode == 7u && caps.phyMap == 0x3u && caps.hwModeConfig == 0xbbu);
    CHECK(caps.hwModeRowCount == 2u && caps.macPhyRowCount == 4u && caps.bandToMacCount == 2u);
    CHECK(caps.hwModeRows[0].id == 5u && caps.hwModeRows[1].id == 7u);
    CHECK(caps.macPhyRows[3].hwMode == 7u && caps.macPhyRows[3].low5 == 5170u && caps.macPhyRows[3].high5 == 5835u);
  }
  // Opt-in kWmiInitExtStockLive (16) reproduces all 83 words of stock Android Mission WMI_INIT (con_mode=0,
  // cfg[13]=2 ETHERNET) while leaving initExt=0 unchanged.
  {
    WmiServiceReady caps;
    caps.ext2Parsed = true;
    caps.svcPeerMetaV1 = true;
    caps.svcRegCcExt = true;
    uint8_t defBuf[512] = {}, stockBuf[512] = {};
    WmiWriter w0, w1;
    const uint32_t defBytes = wmiBuildInit(w0, defBuf, sizeof defBuf, caps, 3u, 0u, 0u, 0u);
    const uint32_t stockBytes = wmiBuildInit(w1, stockBuf, sizeof stockBuf, caps, 3u, 0u, 0u, kWmiInitExtStockLive);
    CHECK(defBytes == 376u && stockBytes == 376u);
    // Resource config payload starts at byte 40 (WMI header 4 + fixed TLV 32 + resource TLV header 4).
    CHECK(get32(defBuf + 40 + 4 * 43) == kWmiCfgFlag1);
    CHECK(get32(defBuf + 40 + 4 * 53) == 0u && get32(defBuf + 40 + 4 * 54) == 0u);
    static constexpr uint32_t kWantStock[kWmiResourceConfigWords] = {
        5,          0x11, 3,    3, 2,    0x22, 0x10, 3,          3,    100,
        100,        100,  40,   2, 8,    4,    3,    8,          0,    0,
        0,          0x400, 0,   0, 0,    0,    0,    3,          0x420, 2,
        2,          8,    3,    0x20, 6, 6,    0,    1,          1,    0,
        1,          2,    2,    0x80080600u, 0, 0, 0, 0,          0,    0,
        0,          0,    0,    1, 7,    0x10, 0x32, 0,          2,    0x20,
        0,          0xffffffffu, 4, 5, 0, 0,   0,    0x40e0,     0x407b, 0x10,
        0,          0,    8,    1, 0,    0,    0,    0,          0,    0,
        4,          2,    0,
    };
    for (uint32_t i = 0; i < kWmiResourceConfigWords; ++i)
      CHECK(get32(stockBuf + 40 + 4 * i) == kWantStock[i]);
  }
}

// Independent Kiwi INIT W54/preferred-mode and PDEV ID wire-route replay:
// - Multi-mode SERVICE_READY_EXT (0, 5, 8) + EXT2 keeps INIT at 376 B with mode/band TLVs omitted (matching stock
//   preferred_hw_mode == 11), W7/W8 == 3 (2 chains), W53 == 0, W54 == 0 (port delta vs stock unconditional 7), and
//   W67[5:4] == 2 when service 365 (peer metadata v1a/v1b) is set.
// - SET_CURRENT_COUNTRY (0x3a001) and PDEV_SET_PARAM (0x4003) both encode wire pdev_id == 0 (matching stock
//   reg_set_country 0xff -> +0xe28 -> 0 and WMA callers param+0x8 == 0 -> +0xe00 -> 0).
static void testKiwiInitW54AndPdevRoutes()
{
  WmiServiceReady caps;
  caps.seen = true;
  caps.fwAbi[0] = 0x01000000u;
  caps.fwAbi[1] = 0x0000058cu;
  caps.fwAbi[2] = 0x5f414351u;
  caps.fwAbi[3] = 0x00004c4du;
  caps.rfChains = 2u;
  caps.hwMode = 5u;
  caps.phyMap = 0x3u;
  caps.bandToMacCount = 2u;
  caps.bandToMac[0] = WmiBandToMac{1u, 2402u, 2482u};
  caps.bandToMac[1] = WmiBandToMac{2u, 5170u, 5835u};
  caps.ext2Parsed = true;
  caps.peerMetaVer = 1u;
  caps.svcPeerMetaV1 = true;
  caps.svcRegCcExt = true;

  CHECK(wmiSkipLegacyPdevSetup(caps));
  CHECK(!wmiInitIncludesMode(caps));

  uint8_t buf[512] = {};
  WmiWriter w;
  const uint32_t initLen = wmiBuildInit(w, buf, sizeof buf, caps, 3u);
  CHECK(initLen == 376u);
  CHECK(wmiGet(buf, 0) == kWmiCmdInit);

  const uint8_t *p = buf + kWmiCmdHeaderBytes;
  uint32_t left = initLen - kWmiCmdHeaderBytes;
  WmiTlvRef tlv;
  uint32_t tlvCount = 0;
  const uint8_t *res = nullptr;
  uint32_t resLen = 0;
  bool sawModeTlv = false, sawBandTlv = false;
  while (wmiNext(p, left, tlv)) {
    ++tlvCount;
    if (tlv.tag == kWmiTagResourceConfig) {
      res = tlv.value;
      resLen = tlv.length;
    } else if (tlv.tag == kWmiTagPdevSetHwModeCmd) {
      sawModeTlv = true;
    } else if (tlv.tag == kWmiTagPdevBandToMac) {
      sawBandTlv = true;
    }
  }
  CHECK(left == 0 && tlvCount == 3u && !sawModeTlv && !sawBandTlv);
  CHECK(res && resLen == kWmiResourceConfigWords * 4u);
  CHECK(wmiGet(res, 7) == 3u && wmiGet(res, 8) == 3u);
  CHECK(wmiGet(res, 53) == 0u && wmiGet(res, 54) == 0u);
  CHECK(((wmiGet(res, 67) >> kWmiCfgFlags2PeerMetaShift) & 3u) == kWmiPeerMetaV1a);
  CHECK((wmiGet(res, 68) & kWmiCfgHostSvcRegCcExt) == kWmiCfgHostSvcRegCcExt);

  // Opt-in W53/W54 overrides (piano-wifi-w53, piano-wifi-w54) set W53/W54 independently without altering wire length.
  struct W53W54Case {
    uint32_t w53, w54;
  };
  for (W53W54Case tc : {W53W54Case{0u, 7u}, W53W54Case{1u, 0u}, W53W54Case{1u, 7u}}) {
    const uint32_t lenCase = wmiBuildInit(w, buf, sizeof buf, caps, 3u, tc.w53, tc.w54);
    CHECK(lenCase == 376u);
    uint32_t resLenCase = 0;
    const uint8_t *resCase =
        wmiFind(buf + kWmiCmdHeaderBytes, lenCase - kWmiCmdHeaderBytes, kWmiTagResourceConfig, &resLenCase);
    CHECK(resCase && resLenCase == kWmiResourceConfigWords * 4u && wmiGet(resCase, 53) == tc.w53 &&
          wmiGet(resCase, 54) == tc.w54 && wmiGet(resCase, 7) == 3u && wmiGet(resCase, 8) == 3u);
  }

  // End-to-end ladder replay with service 99=yes: default keeps W53=0/W54=0; stock pair sets W53=1/W54=7
  // while keeping VDEV_CREATE and SCAN_CHAN_LIST wire PDEV ID at 0.
  for (W53W54Case tc : {W53W54Case{0u, 0u}, W53W54Case{1u, 0u}, W53W54Case{0u, 7u}, W53W54Case{1u, 7u}}) {
    Host h;
    CHECK(h.start());
    h.firmware.sendPdevService = true;
    h.firmware.sendFullExt = true;
    h.firmware.serviceAvailExt1[2] = 1u << 28;
    LinkOptions opts;
    opts.pre = kPreDefault | kPreNoMonStatus;
    opts.handOff = true;
    opts.initW53 = tc.w53;
    opts.initW54 = tc.w54;
    h.begin(opts);
    h.firmware.sendReady();
    CHECK(h.run(1600) == kLinkHandOff);
    CHECK(h.link.caps.svcUsePdevId == WmiSupport::Present);
    CHECK(h.firmware.initSeen && h.firmware.initWords == kWmiResourceConfigWords);
    CHECK(h.firmware.cfg[53] == tc.w53 && h.firmware.cfg[54] == tc.w54);
    CHECK(h.firmware.cfg[7] == 3u && h.firmware.cfg[8] == 3u);
    CHECK(h.firmware.chanListSeen && h.firmware.chanListPdev == kWmiPdevIdSoc);
    CHECK(h.firmware.vdevSeen);
  }

  // Opt-in WMI_INIT stock extra bits (piano-wifi-wmiinit-ext): W43, W56=50, W68 independently gated, default 0 unchanged.
  struct InitExtCase {
    uint32_t ext, w43, w56, w68;
  };
  const uint32_t baseW68 = kWmiCfgHostSvcFlagsBase | kWmiCfgHostSvcRegCcExt;
  const InitExtCase extCases[] = {
      {0u, kWmiCfgFlag1, 0u, baseW68},
      {kWmiInitExtFlag1PeerMap, kWmiCfgFlag1 | kWmiCfgFlag1PeerMapV2 | kWmiCfgFlag1PeerUnmapResp, 0u, baseW68},
      {kWmiInitExtFlag1Full, kWmiCfgFlag1 | kWmiCfgFlag1KiwiExt, 0u, baseW68},
      {kWmiInitExtW56, kWmiCfgFlag1, kWmiCfgW56KiwiStock, baseW68},
      {kWmiInitExtHostSvc, kWmiCfgFlag1, 0u, baseW68 | kWmiCfgHostSvcKiwiExt},
      {kWmiInitExtFlag1Full | kWmiInitExtW56 | kWmiInitExtHostSvc, kWmiCfgFlag1 | kWmiCfgFlag1KiwiExt,
       kWmiCfgW56KiwiStock, baseW68 | kWmiCfgHostSvcKiwiExt},
  };
  for (const InitExtCase &ec : extCases) {
    const uint32_t lenExt = wmiBuildInit(w, buf, sizeof buf, caps, 3u, 0u, 0u, ec.ext);
    CHECK(lenExt == 376u);
    uint32_t resLenExt = 0;
    const uint8_t *resExt =
        wmiFind(buf + kWmiCmdHeaderBytes, lenExt - kWmiCmdHeaderBytes, kWmiTagResourceConfig, &resLenExt);
    CHECK(resExt && resLenExt == kWmiResourceConfigWords * 4u);
    if (resExt)
      CHECK(wmiGet(resExt, 43) == ec.w43 && wmiGet(resExt, 56) == ec.w56 && wmiGet(resExt, 68) == ec.w68);
  }
  {
    Host h;
    CHECK(h.start());
    h.firmware.sendServiceAvail = true;
    h.firmware.serviceAvailExt2[0] = 1u << (kWmiSvcRegCcExt - kWmiSvcMaxExt);
    h.firmware.sendFullExt = true;
    LinkOptions opts;
    opts.pre = kPreDefault | kPreNoMonStatus;
    opts.handOff = true;
    opts.initExt = kWmiInitExtFlag1Full | kWmiInitExtW56 | kWmiInitExtHostSvc;
    h.begin(opts);
    h.firmware.sendReady();
    CHECK(h.run(1600) == kLinkHandOff);
    CHECK(h.firmware.cfg[43] == (kWmiCfgFlag1 | kWmiCfgFlag1KiwiExt));
    CHECK(h.firmware.cfg[56] == kWmiCfgW56KiwiStock);
    CHECK(h.firmware.cfg[68] == (baseW68 | kWmiCfgHostSvcKiwiExt));
  }

  // SET_CURRENT_COUNTRY: wire W0 == 0 (kWmiPdevIdSoc), matching stock 0xff -> +0xe28 -> 0.
  const uint32_t ccLen = assocBuildSetCountry(w, buf, sizeof buf, "CN");
  CHECK(ccLen == 16u && wmiGet(buf, 0) == kWmiCmdSetCurrentCountry);
  uint32_t ccTlvLen = 0;
  const uint8_t *cc = wmiFind(buf + kWmiCmdHeaderBytes, ccLen - kWmiCmdHeaderBytes, kWmiTagSetCurrentCountryCmd, &ccTlvLen);
  CHECK(cc && ccTlvLen == 8u && wmiGet(cc, 0) == 0u && wmiGet(cc, 1) == (uint32_t('C') | (uint32_t('N') << 8)));

  // PDEV_SET_PARAM (e.g. WMA PMF_QOS 0x22 = 1): wire W0 == 0, matching stock WMA callers flag=0 -> +0xe00 -> 0.
  const uint32_t pdevLen = assocBuildPdevSetParam(w, buf, sizeof buf, 0x22u, 1u);
  CHECK(pdevLen == 20u && wmiGet(buf, 0) == kWmiCmdPdevSetParam);
  uint32_t pdevTlvLen = 0;
  const uint8_t *pp = wmiFind(buf + kWmiCmdHeaderBytes, pdevLen - kWmiCmdHeaderBytes, kWmiTagPdevSetParamCmd, &pdevTlvLen);
  CHECK(pp && pdevTlvLen == 12u && wmiGet(pp, 0) == 0u && wmiGet(pp, 1) == 0x22u && wmiGet(pp, 2) == 1u);
}

// Replay opt-in Level 6/7 HTT 0x0c (RX_RING_SELECTION_CFG) before VDEV_CREATE across all modes and CE backpressure.
static void testLevel6RxSelectionReplay()
{
  auto runMode = [](HttRxSelMode mode, bool withMonStatus, bool single) {
    Host h;
    CHECK(h.start());
    LinkOptions opts;
    opts.pre = withMonStatus ? kPreDefault : (kPreDefault | kPreNoMonStatus);
    opts.handOff = true;
    opts.singleMacHtt = single;
    opts.rxSelection = mode;
    h.begin(opts);
    h.firmware.sendReady();
    CHECK(h.run(1600) == kLinkHandOff);
    const unsigned radios = single ? 1u : 2u;
    const unsigned expectedRings = 1u + radios * (withMonStatus ? 3u : 2u);
    const unsigned expectedSels = mode == HttRxSelMode::Off ? 0u : radios;
    const unsigned expectedMonSels =
        (withMonStatus && (mode == HttRxSelMode::Kiwi112 || mode == HttRxSelMode::KiwiMode4)) ? radios : 0u;
    const unsigned totalSels = expectedSels + expectedMonSels;
    CHECK(opts.srngCount() == expectedRings && h.link.srngSent == opts.srngEnd());
    for (const auto &ring : h.firmware.rings) CHECK(ring.radio <= radios);
    const unsigned expectedTotal = 1u + expectedRings + totalSels;
    CHECK(h.htt.announced == expectedRings);
    CHECK(h.link.rxSelSent == expectedSels && h.link.monRxSelSent == expectedMonSels);
    CHECK(h.link.httMessages == expectedTotal);
    CHECK(h.firmware.httTypes.size() == expectedTotal);
    CHECK(h.firmware.httAtVdevCreate == expectedTotal);
    CHECK(h.firmware.rxSels.size() == totalSels);
    if (h.firmware.httTypes.size() != expectedTotal || h.firmware.rxSels.size() != totalSels) return;
    CHECK(!h.firmware.httTypes.empty() && h.firmware.httTypes[0] == kHttMsgVersionReq);
    for (unsigned i = 0; i < expectedRings; ++i) CHECK(h.firmware.httTypes[1u + i] == kHttMsgSrngSetup);
    for (unsigned i = 0; i < expectedSels; ++i) {
      CHECK(h.firmware.httTypes[1u + expectedRings + i] == kHttMsgRxRingSelectionCfg);
      const auto &s = h.firmware.rxSels[i];
      CHECK(s.radio == i + 1u);
      if (mode == HttRxSelMode::Port72) {
        CHECK(s.length == 72u && s.words.size() == 18u);
        CHECK(s.words[0] == (0x1400000cu | ((i + 1u) << 8)));
        CHECK(s.words[1] == kRxBufferBytes && s.words[4] == 0x01000000u && s.words[5] == 0x01240000u);
        CHECK(s.words[6] == 0x0000000du && s.words[7] == 0x01100190u && s.words[8] == 0x00900000u);
        for (unsigned w = 9; w < 18; ++w) CHECK(s.words[w] == 0u);
      } else {
        const bool mode4 = mode == HttRxSelMode::KiwiMode4;
        CHECK(s.length == 112u && s.words.size() == 28u);
        CHECK(s.words[0] == (0x0c00000cu | ((i + 1u) << 8)));
        CHECK(s.words[1] == kRxBufferBytes && s.words[2] == 0u && s.words[3] == 0u);
        CHECK(s.words[4] == 0x01000000u && s.words[5] == 0x00200000u && s.words[6] == 0x0000000du);
        CHECK(s.words[7] == (mode4 ? 0x00000190u : 0x00000110u) && s.words[8] == 0x00900000u);
        CHECK(s.words[9] == 0u && s.words[10] == 0u && s.words[11] == 0x00000020u);
        for (unsigned w = 12; w < 28; ++w) CHECK(s.words[w] == 0u);
      }
    }
    for (unsigned i = 0; i < expectedMonSels; ++i) {
      CHECK(h.firmware.httTypes[1u + expectedRings + expectedSels + i] == kHttMsgRxRingSelectionCfg);
      const auto &s = h.firmware.rxSels[expectedSels + i];
      CHECK(s.radio == i + 1u && s.length == 112u && s.words.size() == 28u);
      CHECK(s.words[0] == (kHttMsgRxRingSelectionCfg | ((i + 1u) << 8) | (kHttRingRxdmaMonitorStatus << 16) |
                           kHttRxSelDropThreshValid));
      CHECK(s.words[1] == kRxMonStatusBufferBytes);
      CHECK(s.words[11] == kHttRxSelKiwiDropThresh);
      for (unsigned w = 2; w < 28; ++w)
        if (w != 11) CHECK(s.words[w] == 0u);
    }
  };
  for (bool single : {false, true})
    for (bool status : {false, true})
      for (auto mode : {HttRxSelMode::Off, HttRxSelMode::Port72, HttRxSelMode::Kiwi112, HttRxSelMode::KiwiMode4})
        runMode(mode, status, single);

  // CE TX buffer starvation during kLinkRxSelection: retry, then send each announced radio exactly once.
  for (bool single : {false, true}) {
    Host h;
    CHECK(h.start());
    LinkOptions opts;
    opts.pre = kPreDefault | kPreNoMonStatus;
    opts.handOff = true;
    opts.singleMacHtt = single;
    opts.rxSelection = HttRxSelMode::Kiwi112;
    h.begin(opts);
    h.firmware.sendReady();
    for (unsigned turn = 0; turn < 1600 && h.link.step != kLinkRxSelection; ++turn) h.turn();
    CHECK(h.link.step == kLinkRxSelection && h.link.rxSelSent == 0 && h.link.pending == kLinkSendRxSel);
    h.settle();
    linkPump(h.link, h.now);
    std::vector<unsigned> held;
    for (unsigned i = 0; i < kCeSendBuffers; ++i) {
      const int slot = ceClaim(h.ce);
      CHECK(slot >= 0);
      if (slot >= 0) held.push_back(unsigned(slot));
    }
    const uint32_t waits = h.link.creditWaits;
    for (unsigned i = 0; i < 3; ++i) {
      h.turn();
      CHECK(h.link.step == kLinkRxSelection && h.link.pending == kLinkSendRxSel && h.link.rxSelSent == 0);
      CHECK(!h.link.ringSettle && h.link.error == kLinkErrNone);
    }
    CHECK(h.link.creditWaits == waits + 3 && h.firmware.rxSels.empty());
    for (unsigned slot : held) ceRelease(h.ce, slot);
    CHECK(h.run(1600) == kLinkHandOff);
    const unsigned radios = single ? 1u : 2u;
    CHECK(h.link.rxSelSent == radios && h.firmware.rxSels.size() == radios);
    CHECK(h.firmware.httAtVdevCreate == (single ? 5u : 8u));
    for (unsigned i = 0; i < h.firmware.rxSels.size(); ++i) CHECK(h.firmware.rxSels[i].radio == i + 1);
  }
}

// Offline WMI 0x1d010 (WMI_LRO_CONFIG_CMDID): exact 80 B TLV / 84 B WMI encoding, HashOnly vs KiwiGro,
// Link ordering right before VDEV_CREATE, CE backpressure retry, and Off invariance.
static void testLroRxHashConfig()
{
  uint8_t buf[128];
  WmiWriter w;
  const uint32_t v4[kWmiLroIpv4SeedWords] = {0x11223344u, 0x55667788u, 0x99aabbcdu, 0xdeadbeefu, 0xcafebabeu};
  const uint32_t v6[kWmiLroIpv6SeedWords] = {0x01020304u, 0x05060708u, 0x090a0b0cu, 0x0d0e0f10u,
                                               0x11121314u, 0x15161718u, 0x191a1b1cu, 0x1d1e1f20u,
                                               0x21222324u, 0x25262728u, 0x292a2b2cu};
  CHECK(assocBuildLroConfig(w, buf, sizeof buf, 0u, nullptr, v6) == 0);
  CHECK(assocBuildLroConfig(w, buf, sizeof buf, 0u, v4, nullptr) == 0);
  CHECK(assocBuildLroConfig(w, buf, 83u, 0u, v4, v6) == 0);

  for (bool gro : {false, true}) {
    for (uint32_t pdev : {0u, 1u}) {
      const uint32_t n = assocBuildLroConfig(w, buf, sizeof buf, pdev, v4, v6, gro, gro ? kWmiLroKiwiTcpFlags : 0u);
      CHECK(n == 84u);
      CHECK(wmiGet(buf, 0) == kWmiCmdLroConfig);
      CHECK(wmiGet(buf + 4, 0) == (76u | (kWmiTagLroInfoCmd << 16)));
      CHECK(wmiGet(buf + 4, 1) == (gro ? 1u : 0u));
      CHECK(wmiGet(buf + 4, 2) == (gro ? kWmiLroKiwiTcpFlags : 0u));
      for (unsigned i = 0; i < kWmiLroIpv4SeedWords; ++i) CHECK(wmiGet(buf + 4 + 12u, i) == v4[i]);
      for (unsigned i = 0; i < kWmiLroIpv6SeedWords; ++i) CHECK(wmiGet(buf + 4 + 32u, i) == v6[i]);
      CHECK(wmiGet(buf + 4 + 76u, 0) == pdev);
    }
  }

  // Default Off invariance + opt-in HashOnly & KiwiGro Link ordering (with and without HTT RX rings).
  for (auto mode : {WmiRxHashMode::Off, WmiRxHashMode::HashOnly, WmiRxHashMode::KiwiGro}) {
    for (bool withRx : {true, false}) {
      Host h;
      CHECK(h.start());
      LinkOptions opts;
      opts.pre = withRx ? (kPreDefault | kPreNoMonStatus) : (kPreDefault & ~kPreRxRings);
      opts.handOff = withRx;
      if (!withRx) opts.pre |= kPreNoScan;
      opts.rxHashMode = mode;
      opts.rxHashPdevId = mode == WmiRxHashMode::KiwiGro ? 1u : 0u;
      for (unsigned i = 0; i < kWmiLroIpv4SeedWords; ++i) opts.rxHashIpv4[i] = v4[i];
      for (unsigned i = 0; i < kWmiLroIpv6SeedWords; ++i) opts.rxHashIpv6[i] = v6[i];
      h.begin(opts);
      h.firmware.sendReady();
      CHECK(h.run(1600) == (withRx ? kLinkHandOff : kLinkHold));
      const auto &order = h.firmware.commandOrder;
      auto itVdev = std::find(order.begin(), order.end(), uint32_t(kWmiCmdVdevCreate));
      CHECK(itVdev != order.end());
      if (mode == WmiRxHashMode::Off) {
        CHECK(!h.firmware.lroSeen && !h.link.rxHashSent);
        CHECK(std::find(order.begin(), order.end(), uint32_t(kWmiCmdLroConfig)) == order.end());
      } else {
        CHECK(h.firmware.lroSeen && h.firmware.lroCount == 1 && h.link.rxHashSent);
        CHECK(h.firmware.lroTlvLen == 80u);
        CHECK(h.firmware.lroEnable == (mode == WmiRxHashMode::KiwiGro ? 1u : 0u));
        CHECK(h.firmware.lroTcpFlags == (mode == WmiRxHashMode::KiwiGro ? kWmiLroKiwiTcpFlags : 0u));
        CHECK(h.firmware.lroPdev == opts.rxHashPdevId);
        for (unsigned i = 0; i < kWmiLroIpv4SeedWords; ++i) CHECK(h.firmware.lroIpv4[i] == v4[i]);
        for (unsigned i = 0; i < kWmiLroIpv6SeedWords; ++i) CHECK(h.firmware.lroIpv6[i] == v6[i]);
        auto itLro = std::find(order.begin(), order.end(), uint32_t(kWmiCmdLroConfig));
        CHECK(itLro != order.end() && itLro + 1 == itVdev);
      }
    }
  }

  // CE buffer starvation during kLinkRxHash retries cleanly then proceeds to VDEV_CREATE.
  {
    Host h;
    CHECK(h.start());
    LinkOptions opts;
    opts.pre = kPreDefault | kPreNoMonStatus;
    opts.handOff = true;
    opts.rxHashMode = WmiRxHashMode::HashOnly;
    h.begin(opts);
    h.firmware.sendReady();
    for (unsigned turn = 0; turn < 1600 && !(h.link.ringSettle && h.link.pending == kLinkSendNothing); ++turn) h.turn();
    CHECK(h.link.ringSettle != 0 && h.link.pending == kLinkSendNothing);
    h.turn();   // reap the final SRNG send completion while still inside the 300 ms ringSettle window
    std::vector<unsigned> held;
    for (unsigned i = 0; i < kCeSendBuffers; ++i) {
      const int slot = ceClaim(h.ce);
      if (slot >= 0) held.push_back(unsigned(slot));
    }
    h.now = h.link.ringSettle;
    const uint32_t waits = h.link.creditWaits;
    for (unsigned i = 0; i < 2; ++i) {
      h.turn();
      CHECK(h.link.step == kLinkRxHash && h.link.pending == kLinkSendRxHash && !h.link.rxHashSent);
      CHECK(h.link.error == kLinkErrNone);
    }
    CHECK(h.link.creditWaits == waits + 2 && !h.firmware.lroSeen);
    for (unsigned slot : held) ceRelease(h.ce, slot);
    CHECK(h.run(1600) == kLinkHandOff);
    CHECK(h.link.rxHashSent && h.firmware.lroCount == 1 && h.firmware.vdevSeen);
  }
}

// Standalone OpenBSD qwz 68 B HTT 0x0c Link replay (no MON_STATUS 0x0c) + offline PPDU stats 0x11 builder.
static void testQwz68SelectionReplay()
{
  Host h;
  CHECK(h.start());
  LinkOptions opts;
  opts.pre = kPreDefault | kPreNoMonStatus;
  opts.handOff = true;
  opts.rxSelection = HttRxSelMode::Qwz68;
  h.begin(opts);
  h.firmware.sendReady();
  CHECK(h.run(1600) == kLinkHandOff);
  CHECK(h.link.rxSelSent == 2u && h.link.monRxSelSent == 0u);
  CHECK(h.firmware.rxSels.size() == 2u && h.firmware.httAtVdevCreate == 8u);
  for (unsigned i = 0; i < 2u; ++i) {
    const auto &s = h.firmware.rxSels[i];
    CHECK(s.radio == i + 1u && s.length == 68u && s.words.size() == 17u);
    CHECK(s.words[0] == (0x0400000cu | ((i + 1u) << 8)));
    CHECK(s.words[1] == kRxBufferBytes && s.words[4] == 0x01000000u && s.words[5] == 0x01240000u);
    CHECK(s.words[6] == 0x0000000du && s.words[7] == 0x01100190u && s.words[8] == 0x00900000u);
    for (unsigned w = 9; w < 17; ++w) CHECK(s.words[w] == 0u);
  }

  uint8_t ppdu[8] = {};
  CHECK(httBuildPpduStatsCfg(ppdu, 3, 1, 0x0e67u) == 0);
  CHECK(httBuildPpduStatsCfg(ppdu, sizeof ppdu, 0, 0x0e67u) == 0);
  CHECK(httBuildPpduStatsCfg(ppdu, sizeof ppdu, 1, 0x0e67u) == 4 && get32(ppdu) == 0x0e670211u);
  CHECK(httBuildPpduStatsCfg(ppdu, sizeof ppdu, 2, 0x0e67u) == 4 && get32(ppdu) == 0x0e670411u);
}

// Stock Android cold-init baseline controls:
// 1. WMI 0xa005 (assocBuildDfsPhyerrOffloadEn + kPreDfsPhyerrOffload after WMI_READY)
// 2. Stock 10-ring HTT 0x0b order (refill0 rid=5, refill1 rid=6, TX_MON_BUF rid=9, per-MAC buf/err/mon_status/tx_mon_dst with
//    kPreSingleErrDst omitting err_dst1) + 2-message HTT 0x0c (kPreNoMonStatusRxSel omitting MON_STATUS 0x0c)
// 3. Post-VDEV WMI 0x1d010 (rxHashAfterVdev=true sending VDEV_CREATE then LRO/GRO hash config before scan)
static void testStockAndroidBaselineControls()
{
  // Wire encoding of WMI 0xa005 (send_dfs_phyerr_offload_en_cmd_tlv): 12 B WMI / 8 B TLV (0x02500004).
  {
    uint8_t buf[16] = {};
    WmiWriter w;
    const uint32_t len = assocBuildDfsPhyerrOffloadEn(w, buf, sizeof buf, kWmiPdevIdSoc);
    CHECK(len == 12u && get32(buf) == kWmiCmdDfsPhyerrOffloadEn);
    CHECK(get32(buf + 4) == 0x02500004u && get32(buf + 8) == 0u);
  }

  Host h;
  auto &fw = h.firmware;
  std::vector<uint8_t> init;
  LinkOptions opts;
  opts.pre = kPreDefault | kPreSingleErrDst | kPreNoMonStatusRxSel | kPreStockExtraHtt | kPreDfsPhyerrOffload;
  opts.rxSelection = HttRxSelMode::Kiwi112;
  opts.rxHashMode = WmiRxHashMode::KiwiGro;
  opts.rxHashAfterVdev = true;
  opts.rxHashPdevId = kWmiPdevIdSoc;
  for (unsigned i = 0; i < kWmiLroIpv4SeedWords; ++i) opts.rxHashIpv4[i] = 0x10000000u + i;
  for (unsigned i = 0; i < kWmiLroIpv6SeedWords; ++i) opts.rxHashIpv6[i] = 0x20000000u + i;
  opts.handOff = true;

  beginKiwiReplay(h, opts, init);
  h.link.concurrentScanConfig = 0xf8000000u;
  h.link.firmwareModeConfig = 0xbc000000u;
  CHECK(h.run(1600) == kLinkHandOff && h.link.error == kLinkErrNone);

  // Verify WMI order: 0x0001 -> 0xa005 -> ... -> 0x5001 (VDEV_CREATE) -> 0x1d010 (KiwiGro post-VDEV).
  CHECK(fw.dfsPhyerrSeen && fw.dfsPhyerrPdev == 0u && h.link.dfsPhyerrSent);
  CHECK(fw.lroSeen && fw.lroCount == 1 && h.link.rxHashSent);
  CHECK(fw.lroEnable == 1u && fw.lroTcpFlags == kWmiLroKiwiTcpFlags && fw.lroPdev == 0u);
  const auto &order = fw.commandOrder;
  auto itInit = std::find(order.begin(), order.end(), uint32_t(kWmiCmdInit));
  auto itDfs = std::find(order.begin(), order.end(), uint32_t(kWmiCmdDfsPhyerrOffloadEn));
  auto itVdev = std::find(order.begin(), order.end(), uint32_t(kWmiCmdVdevCreate));
  auto itLro = std::find(order.begin(), order.end(), uint32_t(kWmiCmdLroConfig));
  CHECK(itInit != order.end() && itDfs == itInit + 1);
  CHECK(itVdev != order.end() && itLro == itVdev + 1);

  // Verify exact 10 stock HTT 0x0b messages + exact 2 HTT 0x0c messages (13 HTT messages total).
  CHECK(opts.srngCount() == 10u && h.htt.announced == 10u && fw.srngSeen == 10u);
  CHECK(fw.rxSels.size() == 2u && h.link.rxSelSent == 2u && h.link.monRxSelSent == 0u);
  CHECK(fw.httAtVdevCreate == 13u && fw.httTypes.size() == 13u);
  struct ExpectRing {
    uint32_t htt, radio, kind, entries, words, w11, w12;
  };
  const ExpectRing want[10] = {
      {kHttRingHost1ToFwRxbuf, 0, kHttSwToSw, kRxRefillEntries, kRxBufEntryWords, kHttSrngW11RxdmaBuf, kHttSrngW12RxdmaBuf},
      {kHttRingHost2ToFwRxbuf, 0, kHttSwToSw, kRxRefillEntries, kRxBufEntryWords, kHttSrngW11RxdmaBuf, kHttSrngW12RxdmaBuf},
      {kHttRingTxMonBuf, 1, kHttSwToHw, kTxMonBufEntries, kTxMonEntryWords, kHttSrngW11TxMonBuf, kHttSrngW12TxMonBuf},
      {kHttRingRxdmaHostBuf, 1, kHttSwToHw, kRxMacBufEntries, kRxBufEntryWords, kHttSrngW11RxdmaBuf, kHttSrngW12RxdmaBuf},
      {kHttRingRxdmaNonMonitorDest, 1, kHttHwToSw, kRxErrDstEntries, kRxDmaDstEntryWords, kHttSrngW11RxdmaErr, kHttSrngW12RxdmaErr},
      {kHttRingRxdmaMonitorStatus, 1, kHttSwToHw, kRxMonStatusEntries, kRxBufEntryWords, kHttSrngW11MonStatus, kHttSrngW12MonStatus},
      {kHttRingTxMonDst, 1, kHttHwToSw, kTxMonDstEntries, kTxMonEntryWords, kHttSrngW11TxMonDst, kHttSrngW12TxMonDst},
      {kHttRingRxdmaHostBuf, 2, kHttSwToHw, kRxMacBufEntries, kRxBufEntryWords, kHttSrngW11RxdmaBuf, kHttSrngW12RxdmaBuf},
      {kHttRingRxdmaMonitorStatus, 2, kHttSwToHw, kRxMonStatusEntries, kRxBufEntryWords, kHttSrngW11MonStatus, kHttSrngW12MonStatus},
      {kHttRingTxMonDst, 2, kHttHwToSw, kTxMonDstEntries, kTxMonEntryWords, kHttSrngW11TxMonDst, kHttSrngW12TxMonDst},
  };
  CHECK(fw.rings.size() == 10u);
  if (fw.rings.size() == 10u) {
    for (unsigned i = 0; i < 10u; ++i) {
      const auto &r = fw.rings[i];
      CHECK(r.htt == want[i].htt && r.radio == want[i].radio && r.kind == want[i].kind);
      CHECK(r.entryWords == want[i].words && r.sizeWords == want[i].entries * want[i].words);
      CHECK(r.w11 == want[i].w11 && r.w12 == want[i].w12);
    }
  }
  for (unsigned i = 0; i < 2u; ++i) {
    CHECK(fw.rxSels[i].length == 112u && fw.rxSels[i].words[0] == (0x0c00000cu | ((i + 1u) << 8)));
    CHECK(fw.rxSels[i].words[7] == 0x110u && fw.rxSels[i].words[11] == 0x20u);
  }
  // Verify default baseline does NOT emit stock pre-scan commands.
  CHECK(fw.multiParamCalls.empty() && !fw.fstSeen && !fw.fisaSeen && !fw.macConfigSeen);
}

// Opt-in kPreStockPreScan / kPreStockFstFisa / kPreStockDualMacCfg: split Boot 70 order and post-VDEV 0x401f.
static void testStockPreScanControls()
{
  {
    uint8_t fst[64] = {};
    CHECK(httBuildRxFlowFstSetup(fst, 55, 0, kHttFstCmemOffset, kHttFstBaseAddrHi, kHttDefaultFstKey) == 0);
    CHECK(httBuildRxFlowFstSetup(fst, sizeof fst, 0, kHttFstCmemOffset, kHttFstBaseAddrHi, kHttDefaultFstKey) ==
          kHttRxFlowFstBytes);
    CHECK(get32(fst + 0) == 0x00000012u && get32(fst + 4) == 0x21000100u);
    CHECK(get32(fst + 8) == 0x00114000u && get32(fst + 12) == 0x00000010u);
    CHECK(get32(fst + 16) == 0xda565a6du && get32(fst + 20) == 0xc20e5b25u && get32(fst + 24) == 0x3d256741u &&
          get32(fst + 28) == 0xb08fa343u);
    CHECK(get32(fst + 52) == 0x041e2805u);

    uint8_t fisa[16] = {};
    CHECK(httBuildRxFisaConfig(fisa, 11) == 0);
    CHECK(httBuildRxFisaConfig(fisa, sizeof fisa) == kHttRxFisaBytes);
    CHECK(get32(fisa + 0) == 0x15u && get32(fisa + 4) == 0x1fu && get32(fisa + 8) == 0xffffffffu);

    uint8_t buf[160] = {};
    WmiWriter w;
    const WmiParamPair p3[3] = {{0x94u, 1u}, {0x8bu, 1u}, {0x96u, 0u}};
    const WmiParamPair p7[7] = {{1, 1}, {2, 2}, {3, 3}, {4, 4}, {5, 5}, {6, 6}, {7, 7}};
    const WmiParamPair p4[4] = {{1, 1}, {2, 2}, {3, 3}, {4, 4}};
    const WmiParamPair p2[2] = {{1, 1}, {2, 2}};
    CHECK(wmiBuildMultiSetParam(w, buf, sizeof buf, 0, 0, p3, 3) == 56u);
    CHECK(get32(buf + 0) == kWmiCmdPdevVdevMultiSetParam && get32(buf + 4) == 0x042f0008u);
    CHECK(get32(buf + 16) == 0x00120024u && get32(buf + 20) == 0x04300008u && get32(buf + 24) == 0x94u &&
          get32(buf + 28) == 1u);
    CHECK(wmiBuildMultiSetParam(w, buf, sizeof buf, 0, 0, p7, 7) == 104u);
    CHECK(wmiBuildMultiSetParam(w, buf, sizeof buf, 0, 0, p4, 4) == 68u);
    CHECK(wmiBuildMultiSetParam(w, buf, sizeof buf, 0, 0, p2, 2) == 44u);
    CHECK(wmiBuildDualMacConfig(w, buf, sizeof buf, 0, 0xf8000000u, 0xb8000000u) == 20u);
    CHECK(get32(buf + 0) == kWmiCmdPdevSetDualMacConfig && get32(buf + 4) == 0x0204000cu &&
          get32(buf + 8) == 0u && get32(buf + 12) == 0xf8000000u && get32(buf + 16) == 0xb8000000u);
  }

  // Case A: Split stock Android order: kPreStockPreScan (4 pre-HTT) + FST/FISA + kPreStockPostHttParams (6 post-HTT +
  // deferred WMI_SCAN_CHAN_LIST between post-HTT idx 2 and idx 3).
  {
    Host h;
    auto &fw = h.firmware;
    std::vector<uint8_t> init;
    LinkOptions opts;
    opts.pre = kPreDefault | kPreSingleErrDst | kPreNoMonStatusRxSel | kPreStockExtraHtt | kPreDfsPhyerrOffload |
               kPreStockPreScan | kPreStockFstFisa | kPreStockPostHttParams;
    opts.rxSelection = HttRxSelMode::Kiwi112;
    opts.rxHashMode = WmiRxHashMode::KiwiGro;
    opts.rxHashAfterVdev = true;
    opts.rxHashPdevId = kWmiPdevIdSoc;
    for (unsigned i = 0; i < kWmiLroIpv4SeedWords; ++i) opts.rxHashIpv4[i] = 0x10000000u + i;
    for (unsigned i = 0; i < kWmiLroIpv6SeedWords; ++i) opts.rxHashIpv6[i] = 0x20000000u + i;
    opts.handOff = true;

    beginKiwiReplay(h, opts, init);
    h.link.concurrentScanConfig = 0xf8000000u;
    h.link.firmwareModeConfig = 0xbc000000u;
    CHECK(h.run(1600) == kLinkHandOff && h.link.error == kLinkErrNone);

    CHECK(h.link.stockPdevSent == 4u && h.link.stockPostHttSent == 6u && h.link.stockHttSent == 2u &&
          !h.link.httVdev25Sent && !h.link.macConfigSent);
    CHECK(fw.dfsPhyerrSeen && fw.multiParamCalls.size() == 5u && fw.params.size() == 5u && !fw.macConfigSeen);
    CHECK(fw.multiParamCalls[0].length == 52u && fw.multiParamCalls[1].length == 100u &&
          fw.multiParamCalls[2].length == 64u && fw.multiParamCalls[3].length == 40u &&
          fw.multiParamCalls[4].length == 40u);
    CHECK(fw.params[0].first == 0xcau && fw.params[0].second == 1u);
    CHECK(fw.params[1].first == 0xcfu && fw.params[1].second == 0u);
    CHECK(fw.params[2].first == 0x2cu && fw.params[2].second == 1u);
    CHECK(fw.params[3].first == 0x9au && fw.params[3].second == 5u);
    CHECK(fw.params[4].first == 0x9bu && fw.params[4].second == 1u);

    const auto &order = fw.commandOrder;
    auto itDfs = std::find(order.begin(), order.end(), uint32_t(kWmiCmdDfsPhyerrOffloadEn));
    auto itVdev = std::find(order.begin(), order.end(), uint32_t(kWmiCmdVdevCreate));
    CHECK(itDfs != order.end() && itVdev != order.end() && (itDfs + 12) <= itVdev);
    // 4 pre-HTT params immediately follow 0xa005, then post-HTT 0..2, then WMI_SCAN_CHAN_LIST, then post-HTT 3..5, then VDEV_CREATE.
    const uint32_t expectedWmi[11] = {
        kWmiCmdPdevVdevMultiSetParam, kWmiCmdPdevVdevMultiSetParam, kWmiCmdPdevSetParam, kWmiCmdPdevSetParam,
        kWmiCmdPdevVdevMultiSetParam, kWmiCmdPdevSetParam,          kWmiCmdPdevSetParam, kWmiCmdScanChanList,
        kWmiCmdPdevSetParam,          kWmiCmdPdevVdevMultiSetParam, kWmiCmdPdevVdevMultiSetParam,
    };
    for (unsigned i = 0; i < 11u; ++i) CHECK(*(itDfs + 1 + i) == expectedWmi[i]);
    CHECK(*(itDfs + 12) == uint32_t(kWmiCmdVdevCreate));

    CHECK(fw.fstSeen && fw.fisaSeen && !fw.httVdev25Seen && fw.fstWords.size() == 14u);
    CHECK(fw.fstWords[0] == 0x12u && fw.fstWords[1] == 0x21000100u && fw.fstWords[2] == 0x00114000u &&
          fw.fstWords[3] == 0x10u);
    CHECK(fw.fstWords[4] == 0xda565a6du && fw.fstWords[5] == 0xc20e5b25u && fw.fstWords[13] == 0x041e2805u);
    CHECK(fw.fisaWord1 == 0x1fu && fw.fisaWord2 == 0xffffffffu);
    CHECK(fw.httAtVdevCreate == 15u && fw.httTypes.size() == 15u);
    CHECK(fw.httTypes[13] == kHttH2tRxFlowFstSetup && fw.httTypes[14] == kHttH2tRxFisaConfig);
    for (const auto &r : fw.rings) CHECK(r.msgBytes == kHttSrngSetupWords * 4u && r.msiAddr == 0 && r.msiData == 0);
  }

  // Case B: kPreStockDualMacCfg + kPreStockHtt56Msi (56-byte HTT 0x0b with MSI addr/data + post-VDEV 0x25 after 0x401f).
  {
    Host h;
    auto &fw = h.firmware;
    std::vector<uint8_t> init;
    LinkOptions opts;
    opts.pre = kPreDefault | kPreSingleErrDst | kPreNoMonStatusRxSel | kPreStockExtraHtt | kPreDfsPhyerrOffload |
               kPreStockPreScan | kPreStockFstFisa | kPreStockDualMacCfg | kPreStockPostHttParams | kPreStockHtt56Msi;
    opts.rxSelection = HttRxSelMode::Kiwi112;
    opts.rxHashMode = WmiRxHashMode::KiwiGro;
    opts.rxHashAfterVdev = true;
    opts.rxHashPdevId = kWmiPdevIdSoc;
    opts.msiBus = 0x98000000ULL;
    opts.msiDataBase = 0x4d40u;
    for (unsigned i = 0; i < kWmiLroIpv4SeedWords; ++i) opts.rxHashIpv4[i] = 0x10000000u + i;
    for (unsigned i = 0; i < kWmiLroIpv6SeedWords; ++i) opts.rxHashIpv6[i] = 0x20000000u + i;
    opts.handOff = true;

    beginKiwiReplay(h, opts, init);
    h.link.concurrentScanConfig = 0xf8000000u;
    h.link.firmwareModeConfig = 0xbc000000u;
    CHECK(h.run(1600) == kLinkHandOff && h.link.error == kLinkErrNone);

    CHECK(h.link.stockPdevSent == 4u && h.link.stockPostHttSent == 6u && h.link.stockHttSent == 3u &&
          h.link.httVdev25Sent && h.link.dualMacCfgSent && h.link.macConfigSent);
    CHECK(fw.macConfigSeen && fw.dualMacScanCfg == 0xf8000000u && fw.dualMacFwModeCfg == 0xb8000000u);
    CHECK(fw.httVdev25Seen && fw.httVdev25Word == kHttH2tVdevStatsCfg && fw.httTypes.size() == 16u &&
          fw.httTypes[15] == kHttH2tVdevStatsCfg && fw.httAtVdevCreate == 15u);
    for (const auto &r : fw.rings) {
      CHECK(r.msgBytes == kHttSrngSetupWords56 * 4u && r.w13 == 0u);
      if (r.htt == kHttRingRxdmaNonMonitorDest || r.htt == kHttRingTxMonDst)
        CHECK(r.msiAddr == opts.msiBus && r.msiData == (0x4d40u | kHttMsiVecErrDst));
      else if (r.htt == kHttRingRxdmaMonitorStatus)
        CHECK(r.msiAddr == opts.msiBus && r.msiData == (0x4d40u | kHttMsiVecMonStatus));
      else
        CHECK(r.msiAddr == 0 && r.msiData == 0);
    }
    const auto &order = fw.commandOrder;
    auto itVdev = std::find(order.begin(), order.end(), uint32_t(kWmiCmdVdevCreate));
    auto itLro = std::find(order.begin(), order.end(), uint32_t(kWmiCmdLroConfig));
    auto itDual = std::find(order.begin(), order.end(), uint32_t(kWmiCmdPdevSetDualMacConfig));
    CHECK(itVdev != order.end() && itLro != order.end() && itDual != order.end());
    CHECK(itVdev < itLro && itLro < itDual);
  }
}

static void testLongRsnScanEntry()
{
  uint8_t frame[160] = {};
  frame[0] = 0x80;   // beacon
  frame[4] = 0xff;
  frame[10] = 0x02;
  frame[15] = 0x11;
  frame[16] = 0x02;
  frame[21] = 0x11;
  uint32_t at = kDot11HeaderBytes + kDot11BeaconFixedBytes;
  frame[at++] = 0;
  frame[at++] = 4;
  std::memcpy(frame + at, "test", 4);
  at += 4;
  frame[at++] = 48;
  frame[at++] = 70;
  frame[at] = 1;
  frame[at + 1] = 0;
  at += 70;
  ScanEntry entry;
  bool isProbe = true;
  CHECK(wmiParseBeacon(entry, frame, at, isProbe) && !isProbe);
  CHECK(entry.rsnElementLength == 72 && entry.rsnElement[0] == 48 && entry.rsnElement[1] == 70);
}

static void testHe2gCaps()
{
  uint8_t row[60 * 4] = {};
  wmiPut(row, 0, 1);         // hwMode
  wmiPut(row, 2, 0);         // phyId
  wmiPut(row, 3, 1u << 5);   // 11ax
  wmiPut(row, 4, 1u);        // 2G
  wmiPut(row, 6, 1u);        // 40 MHz max width 2G
  wmiPut(row, 10, 0xffffffffu);
  wmiPut(row, 11, 0xfffau);
  wmiPut(row, 12, 0x3u);
  wmiPut(row, 13, 0x3u);
  wmiPut(row, 22, kHePhyCap0Bw40_2g);
  wmiPut(row, 50, 0x0040u);   // mac[4] bit 0x40 (A-MSDU-in-AMPDU) in bits [7:0] of word 50
  HeRadio r2;
  CHECK(wmiHeRadioCaps2g(r2, row, sizeof row) == nullptr);
  CHECK(r2.caps.seen && (r2.caps.phy[0] & kHePhyCap0Bw40_2g) && (r2.caps.mac[4] & 0x40u));
  CHECK(r2.caps.rx[0] == 0xfffau && r2.caps.tx[0] == 0xfffau);
  // 6 GHz channel frequency mapping
  CHECK(dot11ChannelFreq(2, 5935) == 5935u);
  CHECK(dot11ChannelFreq(1, 5955) == 5955u);
  CHECK(dot11ChannelFreq(37, 6135) == 6135u);
}

static void testBgScanEventOutcome()
{
  // Non-background scan ID is not matched and never wakes.
  {
    WmiScanEvent ev;
    ev.scanId = kBgScanId - 1u;
    ev.type = kWmiScanEvCompleted;
    const BgScanEventOutcome o = wmiClassifyBgScanEvent(ev, true, kBgScanId);
    CHECK(!o.matched && !o.refused && !o.done && !o.shouldWake);
  }
  // Stale background scan ID or not-in-flight is consumed without ending or waking.
  {
    WmiScanEvent ev;
    ev.scanId = kBgScanId + 1u;
    ev.type = kWmiScanEvCompleted | kWmiScanEvStartFailed;
    const BgScanEventOutcome stale = wmiClassifyBgScanEvent(ev, true, kBgScanId);
    CHECK(stale.matched && !stale.refused && !stale.done && !stale.shouldWake);
    const BgScanEventOutcome idle = wmiClassifyBgScanEvent(ev, false, kBgScanId + 1u);
    CHECK(idle.matched && !idle.refused && !idle.done && !idle.shouldWake);
  }
  // Progress events (started, foreign channel, bss channel) do not finish or wake.
  {
    WmiScanEvent ev;
    ev.scanId = kBgScanId;
    ev.type = kWmiScanEvStarted | kWmiScanEvBssChannel | kWmiScanEvForeignChannel;
    const BgScanEventOutcome o = wmiClassifyBgScanEvent(ev, true, kBgScanId);
    CHECK(o.matched && !o.refused && !o.done && !o.shouldWake);
  }
  // Completed, dequeued, and start-failed events end the active scan and request immediate wake.
  for (uint32_t evType : {uint32_t(kWmiScanEvCompleted), uint32_t(kWmiScanEvDequeued), uint32_t(kWmiScanEvStartFailed)}) {
    WmiScanEvent ev;
    ev.scanId = kBgScanId + 1u;
    ev.type = evType;
    ev.reason = kWmiScanReasonCompleted;
    const BgScanEventOutcome o = wmiClassifyBgScanEvent(ev, true, kBgScanId + 1u);
    CHECK(o.matched && o.done && o.shouldWake);
    CHECK(o.refused == !scanCompleted(ev));
  }
  // Cancelled completion reason is not a completed scan (erhai 8e42b0e).
  {
    WmiScanEvent ev;
    ev.scanId = kBgScanId;
    ev.type = kWmiScanEvCompleted;
    ev.reason = kWmiScanReasonCancelled;
    CHECK(!scanCompleted(ev));
    const BgScanEventOutcome o = wmiClassifyBgScanEvent(ev, true, kBgScanId);
    CHECK(o.matched && o.done && o.refused);
  }
  // Passive 802.11d country learning + 11d offload disabled (UniXNU/Ath12kWifi 24e29df).
  {
    CHECK(!kWmiUse11dOffload);
    ScanListWith<> list;
    list.count = 3;
    list.entries[0].rssi = -40;
    list.entries[0].country[0] = 'X';
    list.entries[0].country[1] = 'X';   // world sentinel ignored
    list.entries[1].rssi = -70;
    list.entries[1].country[0] = 'U';
    list.entries[1].country[1] = 'S';
    list.entries[2].rssi = -50;
    list.entries[2].country[0] = 'C';
    list.entries[2].country[1] = 'N';
    char learned[3] = {};
    CHECK(wmiLearnCountryFromScan(list, learned) && learned[0] == 'C' && learned[1] == 'N' && learned[2] == 0);
    // scanRoundAbort rolls back cancelled round cleanly.
    list.round = 4;
    list.roundFrames = 7;
    scanRoundAbort(list);
    CHECK(list.round == 3 && list.roundFrames == 0);

    // Passive 11D fast-scan dwell clamping + linkLearnPassiveCountry.
    WmiScanRequest req;
    req.dwellActiveMs = 500;
    req.dwellPassiveMs = 800;
    wmiEnsureFastScanDwell(req);
    CHECK(req.dwellActiveMs == kWmiScanDwellActiveMs && req.dwellPassiveMs == kWmiScanDwellPassiveMs);

    Link link;
    link.scan = list;
    CHECK(linkLearnPassiveCountry(link));
    CHECK(link.learnedCountry[0] == 'C' && link.learnedCountry[1] == 'N' && link.learnedCountry[2] == 0);
    // Already learned -> no overwrite.
    CHECK(!linkLearnPassiveCountry(link));

    // Explicit country configured -> passive learning skipped.
    Link linkExplicit;
    linkExplicit.scan = list;
    linkExplicit.options.country[0] = 'U';
    linkExplicit.options.country[1] = 'S';
    CHECK(!linkLearnPassiveCountry(linkExplicit));

    // 2.4 GHz BT coexistence predicate.
    CHECK(wmiFreqIs24Ghz(2412u) && wmiFreqIs24Ghz(2484u) && !wmiFreqIs24Ghz(5180u) && !wmiFreqIs24Ghz(5955u));
    req.channelCount = 1;
    req.channels[0] = 5180u;
    CHECK(!wmiScanHas24Ghz(req));
    CHECK(!wmiNeedsBt24GhzCoex(true, req, false, 0u));
    CHECK(!wmiNeedsBt24GhzCoex(false, req, true, 5180u));
    CHECK(wmiNeedsBt24GhzCoex(false, req, true, 2437u));
    req.channels[0] = 2412u;
    CHECK(wmiScanHas24Ghz(req));
    CHECK(wmiNeedsBt24GhzCoex(true, req, false, 0u));
    CHECK(!wmiNeedsBt24GhzCoex(false, req, false, 0u));
  }
  // ---- z83 regression: kWmiRxStatusErrMic in kWmiRxStatusBad, scanAdd HE merge, BSSID SSID swap, RSNXE validation
  {
    CHECK((kWmiRxStatusBad & kWmiRxStatusErrMic) == kWmiRxStatusErrMic);
    ScanListWith<4> list;
    const uint8_t ap[6] = {0x02, 0x77, 0x88, 0x99, 0xaa, 0xbb};
    auto makeBeacon = [&](const char *ssid, bool addHe, uint8_t rsnxeLen, uint8_t rsnxeByte0) {
      std::vector<uint8_t> f(kDot11HeaderBytes + kDot11BeaconFixedBytes, 0);
      f[0] = kDot11SubtypeBeacon;
      std::memset(f.data() + 4, 0xff, 6);
      std::memcpy(f.data() + 10, ap, 6);
      std::memcpy(f.data() + 16, ap, 6);
      const size_t slen = std::strlen(ssid);
      f.push_back(0); f.push_back(uint8_t(slen)); f.insert(f.end(), ssid, ssid + slen);
      if (addHe) {
        // Extension IE 35 (HE Caps, 22 bytes: 1 extId + 6 mac + 11 phy + 4 mcs; no 160 MHz / PPE)
        f.push_back(kHeExtensionId); f.push_back(22); f.push_back(kHeExtCapId);
        for (int i = 0; i < 6; ++i) f.push_back(0);
        f.push_back(kHePhyCap0Bw80);
        for (int i = 1; i < 11; ++i) f.push_back(0);
        f.push_back(0xfa); f.push_back(0xff); f.push_back(0xfa); f.push_back(0xff);
        // Extension IE 36 (HE Operation, 7 bytes: 1 extId + 3 params + 1 bssColor + 2 mcs)
        f.push_back(kHeExtensionId); f.push_back(7); f.push_back(kHeExtOpId);
        f.push_back(0x00); f.push_back(0x00); f.push_back(0x00); f.push_back(0x05); f.push_back(0xfc); f.push_back(0xff);
      }
      if (rsnxeLen) {
        f.push_back(uint8_t(kDot11ElementRsnxe)); f.push_back(rsnxeLen);
        f.push_back(rsnxeByte0);
        for (uint8_t i = 1; i < rsnxeLen; ++i) f.push_back(0);
      }
      return f;
    };
    auto addRx = [&](const std::vector<uint8_t> &frame, uint32_t status) {
      WmiMgmtRx rx;
      rx.freq = 5180; rx.channel = 36; rx.signalDbm = -50; rx.status = status;
      rx.frame = frame.data(); rx.bytes = uint32_t(frame.size());
      return scanAdd(list, rx);
    };
    // MIC error rejected
    auto b0 = makeBeacon("Alpha", false, 0, 0);
    CHECK(addRx(b0, kWmiRxStatusErrMic) == nullptr && list.badFrames == 1 && list.count == 0);
    // Initial beacon without HE, then probe/beacon with HE -> merged!
    CHECK(addRx(b0, 0) != nullptr && list.count == 1 && !list.entries[0].he.seen && !list.entries[0].heOp.seen);
    auto bHe = makeBeacon("Alpha", true, 1, kRsnxeCapSaeH2e);  // length nibble 0 -> 1 byte: valid
    CHECK(addRx(bHe, 0) != nullptr && list.count == 1 && list.entries[0].he.seen && list.entries[0].heOp.seen &&
          !list.entries[0].rsnxeMalformed && list.entries[0].rsnxeLength == 3);
    // Malformed RSNXE (length nibble claims 2 bytes, IE only has 1 byte) rejected
    auto bBadRsnxe = makeBeacon("Alpha", false, 1, uint8_t(kRsnxeCapSaeH2e | 0x01u));
    CHECK(addRx(bBadRsnxe, 0) != nullptr && list.entries[0].rsnxeMalformed && list.entries[0].rsnxeLength == 0 &&
          list.entries[0].security.rsnxeCap == 0);
    // Same BSSID switching to a different non-hidden SSID replaces entry wholesale (drops stale HE/rsnxe)
    auto bNew = makeBeacon("Beta", false, 0, 0);
    CHECK(addRx(bNew, 0) != nullptr && list.count == 1 && std::strcmp(list.entries[0].ssid, "Beta") == 0 &&
          !list.entries[0].he.seen && !list.entries[0].rsnxeMalformed);
  }
}

int main()
{
  testCodec();
  testTransport();
  testRings();
  testLadder();
  testKiwiMacPhy();
  testCapabilityOrder();
  testKiwiInitReplay();
  testKiwiSingleMacHtt();
  testKiwiRuntimeDbs();
  testKiwiInitW54AndPdevRoutes();
  testVdevStreams();
  testInitExtended();
  testRadioSetup();
  testReceiveBuffers();
  testOneBand(false);
  testOneBand(true);
  testScanBatches(false);
  testScanBatches(true);
  testSingleChannel();
  testChannelComparison();
  testScanDiag();
  testFwlogCapture();
  testStartDiag();
  testHandOff();
  testSyncMgmtRx();
  testSrngLimitsAndRetry();
  testHttTargetAttachSequence();
  testLevel6RxSelectionReplay();
  testLroRxHashConfig();
  testQwz68SelectionReplay();
  testStockAndroidBaselineControls();
  testStockPreScanControls();
  testVersionWait();
  testStationDp(false);
  testStationDp(true);
  testFaults();
  testExpire();
  testOffice();
  testCountry();
  testScanCapacity();
  testLongRsnScanEntry();
  testHe2gCaps();
  testBgScanEventOutcome();
  std::printf(failures ? "wmi_host: %d check(s) failed\n" : "wmi_host: all passed\n", failures);
  return failures ? 1 : 0;
}
