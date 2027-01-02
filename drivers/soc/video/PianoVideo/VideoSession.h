// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// V4/V5: one bounded AVC transaction over the verified V3 owner.
// V4 supplies the fixture; V5 supplies caller bytes/session/token and retains RAW until the consumer finishes.
// Protocol facts: Linux iris gen2/VPU35 at the pin in UPSTREAM; UniXNU-sheng used as a read-only sequence reference.
#pragma once
#include "VideoOps.h"
#include "VideoIrq.h"
#include "VideoSmmu.h"
#include "VideoHfi.h"
#include "VideoBuffers.h"
#include "VideoFixture.h"
#include "VideoStreamState.h"
#include "VideoDiagnostics.h"
namespace pianovideo
{
namespace session
{
constexpr uint32_t Open = 0x01000003, Close = 0x01000004, Start = 0x01000005, Stop = 0x01000006, Drain = 0x01000007, Resume = 0x01000008,
                   Buffers = 0x01000009, Subscribe = 0x0100000b, Settings = 0x0100000c;
constexpr uint32_t kSessionId = 0x56340001, kTimestamp = 1000000;
constexpr uint32_t kPscIds[10] = {0x0300015b, 0x03000103, 0x03000105, 0x0300010f, 0x03000120,
                                  0x03000124, 0x03000128, 0x03000107, 0x03000108, 0x03000155};
constexpr uint32_t kPscHevc[9] = {0x03000103, 0x03000105, 0x0300010f, 0x03000124, 0x03000107,
                                  0x03000108, 0x03000109, 0x03000155, 0x03000127};
constexpr uint32_t kPscAv1[10] = {0x03000103, 0x03000105, 0x0300010f, 0x03000124, 0x03000180,
                                  0x03000181, 0x03000107, 0x03000108, 0x03000109, 0x03000155};
constexpr uint32_t kPscVp9[6] = {0x03000103, 0x03000105, 0x0300010f, 0x03000124, 0x03000107, 0x03000108};
// HFI_GEN2_PICTURE_NOSHOW (hidden reference frame in VP9/AV1; clean-room mechanism studied from QcomIris PR #3 / d037ff9).
constexpr uint32_t kPictureNoshow = 0x40u;
struct Psc {
  uint32_t resolution = 0x014000f0, crop[2] = {0, 0}, depth = 0x00080008, coded = 1, n = 4, poc = 0, profile = 4, level = 18,
           color = 0x14000003, tier = 0, filmGrain = 0, superBlock = 0, maxReorder = 0;
  uint32_t returned = 0;
  uint32_t codedW() const { return resolution >> 16; }
  uint32_t codedH() const { return resolution & 0xffffu; }
  uint32_t cropLeft() const { return crop[0] >> 16; }
  uint32_t cropTop() const { return crop[0] & 0xffffu; }
  uint32_t cropRight() const { return crop[1] >> 16; }
  uint32_t cropBottom() const { return crop[1] & 0xffffu; }
  uint32_t dispW() const { return (cropLeft() + cropRight() < codedW()) ? (codedW() - cropLeft() - cropRight()) : 0; }
  uint32_t dispH() const { return (cropTop() + cropBottom() < codedH()) ? (codedH() - cropTop() - cropBottom()) : 0; }
  uint32_t value(unsigned i) const
  {
    return i == 1   ? resolution
           : i == 2 ? crop[0]
           : i == 3 ? depth
           : i == 4 ? coded
           : i == 5 ? n
           : i == 6 ? poc
           : i == 7 ? profile
           : i == 8 ? level
           : i == 9 ? color
           : i == 10 ? tier
           : i == 11 ? filmGrain
           : i == 12 ? superBlock
           : i == 13 ? maxReorder
                     : 0;
  }
  bool supported() const
  {
    // Returned values must agree with the fixture. Seeded optional fields remain explicitly identified in the log.
    return resolution == 0x014000f0 && !crop[0] && !crop[1] && depth == 0x00080008 && coded == 1 && n && n <= kMaxN &&
           (!(returned & (1u << 6)) || poc == 2) && (!(returned & (1u << 7)) || profile <= 1) && (!(returned & (1u << 8)) || level == 4);
  }
};
enum Stage : unsigned {
  Prepared = 0,
  Opening = 1,
  Config = 2,
  Input = 3,
  FirstPsc = 4,
  Reconfigure = 5,
  Output = 6,
  Draining = 7,
  StopRaw = 8,
  StopInput = 9,
  Closing = 10,
  Finished = 11
};
struct Result {
  int error = 0, close = 0;
  unsigned stage = 0, failedStage = 0, psc = 0, etb = 0, ebd = 0, decoded = 0, releases = 0, rawReturns = 0;
  uint32_t rawIndex = ~0u, rawBytes = 0;
  uint32_t errorType = 0, errorFlags = 0, errorPort = 0, errorId = 0, errorHeader = 0;
  bool checksum = false, drainAck = false, last = false, stopRaw = false, stopInput = false, closed = false;
};
struct Observation {
  Result r;
  Psc psc;
  stream::Ledger ledger;
  uint32_t sid=0,flags=0,outputCount=0,queued=0,releasing=0,readonly=0;
  uint64_t token=0,deadline=0;
  int closeRc=0,teardownRc=0;
  bool dmaHeld=false;
  template<class Log> void print(Log &l,const char *which) const {
    l.note("V6f session %s sid %08x phase %u failed %u error %d flags %08x token %llu deadline %llu ETB %u EBD %u PSC %u decoded %u",
      which,sid,r.stage,r.failedStage,r.error,flags,(unsigned long long)token,(unsigned long long)deadline,r.etb,r.ebd,r.psc,r.decoded);
    l.note("V6f state %s close-rc %d teardown %d dma-held %u STOP %u/%u CLOSE %u ACK %u LAST %u queued %u releasing %u readonly %u outputs %u",
      which,closeRc,teardownRc,unsigned(dmaHeld),unsigned(r.stopRaw),unsigned(r.stopInput),unsigned(r.closed),unsigned(r.drainAck),unsigned(r.last),queued,releasing,readonly,outputCount);
    l.note("V6f PSC %s returned %08x res %08x crop %08x/%08x depth %08x coded %u N %u POC %u profile %u level %u color %08x",
      which,psc.returned,psc.resolution,psc.crop[0],psc.crop[1],psc.depth,psc.coded,psc.n,psc.poc,psc.profile,psc.level,psc.color);
    l.note("V6f ledger %s pending %u accepted %llu retired %u cancelled %u high-water %u draining %u paused %u stopped %u",
      which,ledger.pending,(unsigned long long)ledger.accepted,ledger.retired,ledger.cancelled,ledger.highWater,unsigned(ledger.draining),unsigned(ledger.paused),unsigned(ledger.stopped));
    for(unsigned i=0;i<ledger.inputSlots&&i<stream::Inputs;++i)l.note("V6f input %s index %u owned %u token %llu uses %u",which,i,unsigned(ledger.inputOwned[i]),(unsigned long long)ledger.inputToken[i],ledger.inputUses[i]);
    for(unsigned i=0;i<stream::Credits;++i) {
      const auto &f=ledger.frames[i];
      l.note("V6f frame %s index %u phase %u token %llu serial %llu flags %08x",which,i,unsigned(f.phase),(unsigned long long)f.token,(unsigned long long)f.serial,f.flags);
    }
    unsigned held=0;for(unsigned i=0;i<stream::Raws;++i)if(ledger.rawHeld[i]) {
      ++held;l.note("V6f RAW %s index %u token %llu uses %u",which,i,(unsigned long long)ledger.rawToken[i],ledger.rawUses[i]);
    }
    l.note("V6f RAW %s held %u",which,held);
  }
};
template<class Log> void printTimeoutObservation(Log &log,const diagnostic::Hardware &hardware,
    const Observation &previous,const Observation &current,const diagnostic::History &history) {
  log.note("V6f snapshot begin version 1 error %d sid %08x before-cleanup 1",current.r.error,current.sid);
  hardware.print(log);previous.print(log,"previous");current.print(log,"current");
  history.commands.print(log,"TX");history.messages.print(log,"RX");
  log.note("V6f snapshot end sid %08x before-cleanup 1",current.sid);
}
// Session has no resource destructor: only the V3 PAS/detach/TLB owner can free the arena.
// Every RX is validated before a four-pass error/info/property/command dispatch. Single worker, no callback re-entry.
namespace detail {
template <class T, class = void> struct HasOwnerReclaim { static constexpr bool value = false; };
template <class T> struct HasOwnerReclaim<T, decltype(void(static_cast<T *>(nullptr)->reclaimScratch0()))> {
  static constexpr bool value = true;
};
template <class T, bool Has = HasOwnerReclaim<T>::value> struct ReclaimDispatch {
  static bool run(T &) { return false; }
};
template <class T> struct ReclaimDispatch<T, true> {
  static bool run(T &o) { return o.reclaimScratch0(); }
};
template <class T, class = void> struct HasDmaCoherent { static constexpr bool value = false; };
template <class T>
struct HasDmaCoherent<T, decltype(void(static_cast<const T *>(nullptr)->dmaCoherent()))> {
  static constexpr bool value = true;
};
template <class T, class = void> struct HasCleanToPoc { static constexpr bool value = false; };
template <class T>
struct HasCleanToPoc<T, decltype(void(static_cast<T *>(nullptr)->cleanToPoc(static_cast<const void *>(nullptr), uint64_t(0))))> {
  static constexpr bool value = true;
};
template <class Hw, bool Has = HasDmaCoherent<Hw>::value> struct CoherenceQuery {
  static bool isCoherent(const Hw &) { return true; }
};
template <class Hw> struct CoherenceQuery<Hw, true> {
  static bool isCoherent(const Hw &hw) { return hw.dmaCoherent(); }
};
template <class Hw, bool Has = HasCleanToPoc<Hw>::value> struct CacheMaint {
  static void clean(Hw &, const void *, uint64_t) {}
};
template <class Hw> struct CacheMaint<Hw, true> {
  static void clean(Hw &hw, const void *ptr, uint64_t bytes) {
    if (ptr && bytes) hw.cleanToPoc(ptr, bytes);
  }
};
template <class Hw> inline void cleanDmaIfNonCoherent(Hw &hw, const void *ptr, uint64_t bytes) {
  if (!CoherenceQuery<Hw>::isCoherent(hw)) CacheMaint<Hw>::clean(hw, ptr, bytes);
}
} // namespace detail
template <class Owner> class ResponseDispatcher;
template <class Owner> class SelfTest
{
public:
  Owner &o;
  Layout &layout;
  ResponseDispatcher<Owner> *dispatcher = nullptr;
  volatile uint8_t *dmaArena = nullptr;
  volatile uint8_t *dmaFallback = nullptr;
  uint32_t dmaFallbackBytes = 0;
  bool (*scratch0ReclaimFn)(void *) = nullptr;
  void *scratch0ReclaimCtx = nullptr;
  volatile uint8_t *arenaCpu() const { return dmaArena ? dmaArena : o.dma.arena; }
  // HFI offsets are relative to the whole IOVA slice. CPU cache operations and
  // subdescriptors must instead be relative to the allocation that owns RAW.
  volatile uint8_t *rawCpu(const Buffer &b, uint32_t *subOffset = nullptr) const
  {
    const uint32_t start = layout.fallbackStart;
    volatile uint8_t *base = start ? dmaFallback : arenaCpu();
    const uint32_t length = start ? dmaFallbackBytes : layout.mainBytes;
    if (!base || layout.rawOmitted || b.type != Raw || b.index >= layout.rawCount ||
        b.baseIova != layout.baseIova || !b.size || b.size > b.capacity || b.off < start)
      return nullptr;
    const uint32_t off = b.off - start;
    if (off > length || b.capacity > length - off) return nullptr;
    if (subOffset) *subOffset = off;
    return base + off;
  }
  Result r;
  Psc psc;
  bool openSent = false, inputStarted = false, rawStarted = false, drainSent = false, closeSent = false, cleanup = false;
  bool scratch0Reclaimed = false;
  uint32_t stopPending = 0, picture = 0, errorSerial = 0;
  bool frameError = false, batchNoOutput = false, initialShown = true;
  int routedError = 0;
  bool coreFatal = false;
  bool recoverCleanup = false;
  int cleanupError = 0;
  uint64_t deadline = 0;
  uint32_t sessionId = kSessionId;
  uint64_t token = kTimestamp;
  const uint8_t *accessUnit = kAccessUnit;
  uint32_t accessUnitBytes = sizeof kAccessUnit;
  bool checkGolden = true;
  bool streaming = false;
  bool quietTrace = false;
  Codec codec = Codec::Avc;
  uint32_t expectedWidth = 320, expectedHeight = 240, expectedCodedW = 320, expectedCodedH = 240;
  uint32_t expectedPoc = 2, expectedProfile = 0, expectedLevel = 4, expectedTier = 0, expectedBitDepth = 8;
  const char *goldenSha = kGolden;
  uint32_t cancelTimeoutMs = 250u;
  uint64_t lastEbdToken = 0;
  uint64_t lastEbdUs = 0;
  unsigned expectedScratchReleases = 5;
  stream::Ledger ledger;
  struct ZcSlot { uint32_t iova = 0, capacity = 0, size = 0; bool mapped = false, queued = false, held = false, deferred = false; };
  static constexpr unsigned kZcSlots = stream::ZcSlots;
  static constexpr uint32_t kZcIndexBase = 1000u;
  ZcSlot zcSlots[kZcSlots] = {};
  bool zcMode = false;
  uint32_t activeRawSz = 0;
  struct OutputFrame { uint64_t token = 0; unsigned index = 0; uint32_t bytes = 0; bool zc = false; };
  OutputFrame outputs[stream::Credits] = {};
  unsigned outputHead = 0, outputCount = 0;
  unsigned hiddenRawRequeues = 0;
  diagnostic::History *history = nullptr; // storage belongs to the native owner, never the kernel stack
  void (*timeoutObserver)(void *, const SelfTest &) = nullptr;
  void *observerContext = nullptr;
  explicit SelfTest(Owner &owner, Layout &l) : o(owner), layout(l) {}
  Observation observation() const {
    Observation s; s.r=r;s.psc=psc;s.ledger=ledger;s.sid=sessionId;s.token=token;s.deadline=deadline;s.outputCount=outputCount;
    s.flags=unsigned(openSent)|(unsigned(inputStarted)<<1)|(unsigned(rawStarted)<<2)|(unsigned(drainSent)<<3)|
      (unsigned(closeSent)<<4)|(unsigned(cleanup)<<5);
    for(unsigned i=0;i<layout.used;++i){const auto &b=layout.buf[i];s.queued+=b.queued;s.releasing+=b.pendingRelease;s.readonly+=b.readonly;}
    return s;
  }
  bool pscSupported() const {
    if (!streaming && codec == Codec::Avc && expectedWidth == 320 && expectedHeight == 240)
      return psc.supported();
    const uint32_t cw = psc.codedW(), ch = psc.codedH(), dw = psc.dispW(), dh = psc.dispH();
    if (!cw || !ch || cw > layout.maxWidth || ch > layout.maxHeight || !dw || !dh || dw > cw || dh > ch)
      return false;
    if (dw != expectedWidth || dh != expectedHeight)
      return false;
    if (!streaming && (cw != expectedCodedW || ch != expectedCodedH))
      return false;
    const uint32_t wantDepth = (expectedBitDepth == 10u) ? 0x000a000au : 0x00080008u;
    if (psc.depth != wantDepth || !psc.n || psc.n > layout.maxN)
      return false;
    if (codec == Codec::Avc) {
      if (psc.coded != 1) return false;
      if (returnedMask(6) && psc.poc != expectedPoc) return false;
      if (returnedMask(7) && (expectedProfile == 0 ? psc.profile > 1 : psc.profile != expectedProfile)) return false;
      if (returnedMask(8) && psc.level != expectedLevel) return false;
    } else if (codec == Codec::Hevc) {
      if (returnedMask(7) && (expectedProfile == 0 ? (psc.profile != 0 && psc.profile != 2) : (psc.profile != expectedProfile && psc.profile != 2)))
        return false;
      if (returnedMask(10) && psc.tier != expectedTier) return false;
    } else if (codec == Codec::Av1 || codec == Codec::Vp9) {
      if (returnedMask(7) && psc.profile != expectedProfile) return false;
      if (codec == Codec::Av1 && returnedMask(10) && psc.tier != expectedTier) return false;
    }
    return true;
  }
  bool returnedMask(unsigned bit) const { return (psc.returned & (1u << bit)) != 0; }
  // Called only by the exclusive worker, before OPEN. Input validation is also
  // enforced at the native API boundary before the V3 DMA/power preparation.
  bool nativeInput(uint32_t sid, const uint8_t *bytes, uint32_t size, uint64_t callerToken, bool shown = true)
  {
    const Buffer *in0 = layout.find(Bitstream, 0);
    if (openSent || !sid || !bytes || !size || !in0 || size > in0->capacity) return false;
    sessionId = sid; token = callerToken; accessUnit = bytes; accessUnitBytes = size; checkGolden = false;
    initialShown = shown;
    return true;
  }
  void stage(Stage s, bool preserveHwOnError = false)
  {
    r.stage = s;
    if (!(preserveHwOnError && r.error != 0))
      o.hw.stage(60 + int(s), "V4 single-frame transaction");
    o.hw.note("V4 phase %u", unsigned(s));
  }
  // Session-scoped errors leave the shared video core healthy so STOP/CLOSE suffice.
  // Ref: erhai aad0393f (BSD-2-Clause-Patent).
  bool sessionRecoverable() const
  {
    return !coreFatal && !o.watchdogSeen && !(o.rep.fsr & vsmmu::kFsrFaults);
  }
  int fail(int code, uint32_t type = 0, uint32_t flags = 0, uint32_t port = 0, uint32_t id = 0, uint32_t header = 0)
  {
    ++errorSerial;
    if (code == kErrSysError || code == kErrWatchdog || code == kErrFault || code == kErrHfiTimeout)
      coreFatal = true;
    if (recoverCleanup && !cleanupError)
      cleanupError = code;
    if (!r.error) {
      r.error = code;
      r.failedStage = r.stage;
      r.errorType = type;
      r.errorFlags = flags;
      r.errorPort = port;
      r.errorId = id;
      r.errorHeader = header;
      if(code==kErrHfiTimeout && streaming && !cleanup && timeoutObserver)
        timeoutObserver(observerContext,*this);
      o.hw.note("V4 first-error %d stage %u session %08x header %u type %08x flags %08x port %u packet %u", code, r.stage, sessionId,
                header, type, flags, port, id);
    }
    return code;
  }
  int tx(uint32_t type, uint32_t flags, uint32_t port, uint32_t payload, const uint32_t *data = nullptr, unsigned words = 0,
         bool systemOpen = false)
  {
    if (words > hfi::kBufferWords - 16 || o.ids.header == 0xffffffffu || o.ids.packet == 0xffffffffu)
      return fail(kErrHfi);
    hfi::begin(o.tx, systemOpen ? 0 : sessionId, o.ids);
    hfi::add(o.tx, type, flags, payload, data, words, o.ids, port);
    if (!quietTrace)
      o.hw.note("V4 TX stage %u session %08x header %u packet %u type %08x port %u flags %08x payload %u words %u", r.stage, o.tx[1], o.tx[2],
                o.tx[13], type, port, flags, payload, words);
    if(streaming&&history)history->commands.add(o.tx,o.tx[0],o.hw.nowUs());
    const int rc = o.send(o.tx[0], "V4-session");
    return rc ? fail(rc, type, flags, port) : 0;
  }
  int property(uint32_t id, uint32_t value, uint32_t port, uint32_t payload = 1)
  {
    o.hw.note("V4 property %08x port %u payload %u value %08x", id, port, payload, value);
    return tx(id, 0, port, payload, &value, 1);
  }
  int pair(uint32_t id, uint32_t a, uint32_t b, uint32_t port)
  {
    const uint32_t v[2] = {a, b};
    o.hw.note("V4 property %08x port %u payload 13 values %08x/%08x", id, port, a, b);
    return tx(id, 0, port, 13, v, 2);
  }
  int quad(uint32_t id, const uint32_t v[4], uint32_t port)
  {
    o.hw.note("V4 property %08x port %u payload 11 values %08x/%08x/%08x/%08x", id, port, v[0], v[1], v[2], v[3]);
    return tx(id, 0, port, 11, v, 4);
  }
  int subscribe(unsigned port, bool properties)
  {
    uint32_t v[11] = {properties ? 2u : 1u};
    unsigned count = 1;
    if (properties) {
      v[count++] = port == 1 ? 0x0300016a : 0x03000162;
      if (port == 2 && codec == Codec::Avc)
        v[count++] = 0x03000121;
    } else if (codec == Codec::Hevc) {
      for (unsigned i = 0; i < 9; ++i)
        v[count++] = kPscHevc[i];
    } else if (codec == Codec::Av1) {
      for (unsigned i = 0; i < 10; ++i)
        v[count++] = kPscAv1[i];
    } else if (codec == Codec::Vp9) {
      for (unsigned i = 0; i < 6; ++i)
        v[count++] = kPscVp9[i];
    } else {
      for (unsigned i = 0; i < 10; ++i)
        v[count++] = kPscIds[i];
    }
    return tx(Subscribe, 3, port, 11, v, count);
  }
  int buffer(Buffer &b, bool release = false, uint32_t dataSize = 0)
  {
    if (!b.size || b.size > b.capacity || b.capacity > layout.arenaBytes || b.off > layout.arenaBytes - b.capacity || dataSize > b.size ||
        (release ? (!b.queued || b.pendingRelease || b.readonly) : (b.queued || b.pendingRelease || b.readonly)))
      return fail(kErrHfi);
    uint32_t v[16] = {b.type, b.index, b.iova(), 0, 0, b.size, 0, dataSize, dataSize ? uint32_t(token) : 0, dataSize ? uint32_t(token >> 32) : 0, release ? 0x201u : 0x200u,
                      0,      0,       0,        0, 0};
    // Update ownership before ringing: RX can only be processed by this worker, after this call returns.
    if (release)
      b.pendingRelease = true;
    else {
      if (b.type == Raw) {
        auto *cpu = rawCpu(b);
        if (!cpu) return fail(kErrHfi);
        detail::cleanDmaIfNonCoherent(o.hw, const_cast<const uint8_t *>(cpu), b.size);
      }
      b.queued = true;
      b.released = false;
    }
    if (!quietTrace)
      o.hw.note("V4 buffer %s type %u index %u port %u size %u capacity %u iova %08x data %u timestamp %u", release ? "RELEASE" : "QUEUE",
                b.type, b.index, b.port, b.size, b.capacity, b.iova(), dataSize, v[8]);
    const int rc = tx(Buffers, release ? 3u : 1u, b.port, 5, v, 16);
    if (rc) {
      if (release)
        b.pendingRelease = false;
      else
        b.queued = false;
    }
    return rc;
  }
  int sendZcBuffer(unsigned slot)
  {
    if (slot >= kZcSlots) return fail(kErrHfi);
    ZcSlot &z = zcSlots[slot];
    if (!z.mapped || z.queued || z.held || !z.size || z.size > z.capacity) return fail(kErrHfi);
    uint32_t v[16] = {Raw, kZcIndexBase + slot, z.iova, 0, 0, z.size, 0, 0, 0, 0, 0x200u, 0, 0, 0, 0, 0};
    z.queued = true;
    const int rc = tx(Buffers, 1u, 2u, 5, v, 16);
    if (rc) z.queued = false;
    return rc;
  }
  int queueZcRaw(unsigned slot, uint32_t bytes)
  {
    if (slot >= kZcSlots) return -22;
    ZcSlot &z = zcSlots[slot];
    if (!z.mapped || z.queued || z.held || !bytes || bytes > z.capacity || cleanup) return -22;
    // Never flip zcMode=true mid-stream on a session already started in arena-RAW mode;
    // doing so stops releaseOutput()/resume() from requeueing arena RAW buffers and starves VPU30.
    if (rawStarted && !zcMode) return -16;
    z.size = bytes;
    zcMode = true;
    if (!rawStarted || ledger.paused || (r.drainAck && r.last)) {
      z.queued = true; // will be transmitted in Reconfigure/Output or resume
      z.deferred = true;
      return 0;
    }
    return sendZcBuffer(slot);
  }
  bool zcDrainNeedsBuffer() const
  {
    if (!streaming || !zcMode || !drainSent || r.last || cleanup || r.error) return false;
    for (unsigned i = 0; i < kZcSlots; ++i)
      if (zcSlots[i].queued) return false;
    return true;
  }
  int fallbackToArenaRaw()
  {
    if (layout.rawOmitted || !layout.rawCount) return fail(kErrHfi);
    for (unsigned i = 0; i < layout.rawCount; ++i) {
      const Buffer *rb = layout.find(Raw, i);
      if (!rb || !rawCpu(*rb)) return fail(kErrHfi);
    }
    zcMode = false;
    if (!rawStarted || cleanup || ledger.paused || (r.drainAck && r.last)) return 0;
    unsigned count = psc.n < 2 ? 2 : psc.n;
    if (layout.rawCount && count > layout.rawCount) count = layout.rawCount;
    const uint32_t rawSz = activeRawSz ? activeRawSz : layout.rawCap;
    for (unsigned i = 0; i < count; ++i) {
      Buffer *rb = layout.find(Raw, i);
      if (!rb || rb->queued || rb->readonly || rb->pendingRelease || ledger.rawHeld[i]) continue;
      if (rawSz > rb->capacity) return fail(kErrHfi);
      rb->size = rawSz;
      if (buffer(*rb)) return r.error;
    }
    return 0;
  }
  bool validate(const uint32_t *b, uint32_t bytes)
  {
    if (bytes < 64 || bytes > kHfiCorePacketBytes || (bytes & 3) || b[0] != bytes || !b[7] || b[7] > (bytes - 32) / 32)
      return false;
    uint32_t at = 32;
    for (unsigned i = 0; i < b[7]; ++i) {
      if (at > bytes || bytes - at < 32)
        return false;
      const uint32_t *p = b + at / 4;
      if (p[0] < 32 || (p[0] & 3) || p[0] > bytes - at || p[4] > 2)
        return false;
      // Minimum payload sizes from HFI's common payload enum; array/blob/string lengths remain bounded by this packet.
      unsigned need = 0;
      switch (p[3]) {
      case 0:
        break;
      case 1:
      case 2:
      case 8:
      case 9:
      case 10:
      case 11:
      case 12:
        need = 4;
        break;
      case 3:
      case 4:
      case 13:
        need = 8;
        break;
      case 5:
        need = p[1] == Buffers ? 64 : 4;
        break;
      case 6:
      case 7:
        need = 1;
        break;
      default:
        return false;
      }
      if (p[0] - 32 < need)
        return false;
      if (p[1] == Buffers && (p[3] != 5 || p[0] < 96))
        return false;
      at += p[0];
    }
    return at == bytes;
  }
  int receive(const uint32_t *b, uint32_t bytes)
  {
    if(streaming&&history)history->messages.add(b,bytes,o.hw.nowUs());
    const uint32_t before = errorSerial;
    if (!validate(b, bytes))
      return fail(kErrHfi);
    // System failures remain actionable even when the header is for a session we do not own.
    for (unsigned at = 32; at < bytes; at += b[at / 4]) {
      const uint32_t *p = b + at / 4;
      if ((p[2] & 8) || (p[1] > 0x05000000 && p[1] < 0x05ffffff))
        return fail(kErrSysError, p[1], p[2], p[4], p[5], b[2]);
    }
    if (!b[1]) {
      for (unsigned at = 32; at < bytes; at += b[at / 4]) {
        const uint32_t *p = b + at / 4;
        if (p[2] & 4)
          return fail(kErrHfi, p[1], p[2], p[4], p[5], b[2]);
      }
      // No new system transaction is outstanding; errors were handled above. Do not reinterpret session SUCCESS as INIT.
      return 0;
    }
    if (b[1] != sessionId || r.closed)
      return fail(kErrHfi, 0, b[1], 0, 0, b[2]);
    bool hasPsc = false;
    for (unsigned at = 32; at < bytes; at += b[at / 4])
      if (b[at / 4 + 1] == Settings && b[at / 4 + 4] == 1)
        hasPsc = true;
    if (hasPsc) {
      if (r.psc || r.stage != FirstPsc)
        return fail(kErrHfi, Settings);
      psc = Psc{};
      if (streaming || codec != Codec::Avc || expectedWidth != 320 || expectedHeight != 240) {
        psc.resolution = (expectedCodedW << 16) | expectedCodedH;
        psc.depth = (expectedBitDepth == 10u) ? 0x000a000au : 0x00080008u;
        psc.poc = expectedPoc;
        psc.profile = expectedProfile;
        psc.level = expectedLevel;
        psc.tier = expectedTier;
      }
    }
    picture = 0;
    frameError = false;
    batchNoOutput = false;
    // Prefer the firmware's specific error code to the generic command carrying SESSION_ERROR.
    for (unsigned at = 32; at < bytes; at += b[at / 4]) {
      const uint32_t *p = b + at / 4;
      if (p[1] > 0x04000000 && p[1] < 0x04ffffff)
        fail(kErrHfi, p[1], p[2], p[4], p[5], b[2]);
    }
    for (unsigned pass = 0; pass < 4; ++pass)
      for (unsigned at = 32; at < bytes; at += b[at / 4]) {
        const uint32_t *p = b + at / 4;
        const uint32_t type = p[1], flags = p[2], port = p[4];
        if (pass == 0) {
          if (flags & 4)
            fail(kErrHfi, type, flags, port, p[5], b[2]);
          continue;
        }
        const bool kind = pass == 1   ? (type > 0x06000000 && type < 0x06ffffff)
                          : pass == 2 ? (type > 0x03000000 && type < 0x03ffffff)
                                      : (type > 0x01000000 && type < 0x01ffffff);
        if (!kind)
          continue;
        if (!quietTrace)
          o.hw.note("V4 RX pass %u stage %u session %08x header %u packet %u type %08x port %u flags %08x bytes %u", pass, r.stage, b[1],
                    b[2], p[5], type, port, flags, p[0]);
        if (pass == 1) {
          if (type == 0x06000001 || type == 0x06000002 || type == 0x06000004) {
            frameError = true;
            // Corrupt data (0x06000002) and overflow (0x06000004) affect only one picture in streaming mode
            // (e.g. open-GOP post-seek frames): keep the session alive; 0x06000001 remains fatal.
            if (type == 0x06000001 || !streaming)
              fail(kErrHfi, type, flags, port, p[5], b[2]);
          }
          if (type == 0x06000006) {
            if (!drainSent)
              fail(kErrHfi, type);
            else {
              r.last = true;
              o.hw.note("V4 drain LAST info");
            }
          }
          if (type == 0x06000007)
            fail(kErrHfi, type); // FIRST_IPSC must not enter running DRC
        } else if (pass == 2) {
          if (flags & 2)
            continue;
          if (type == 0x0300016au && port == 1u) {
            batchNoOutput = true;
            continue;
          }
          if (p[0] < 36) {
            fail(kErrHfi, type);
            continue;
          }
          if (hasPsc && port == 1) {
            switch (type) {
            case 0x03000103: psc.returned |= 1u << 1; psc.resolution = p[8]; break;
            case 0x03000105:
              if (p[0] < 40) { fail(kErrHfi, type); break; }
              psc.returned |= 1u << 2; psc.crop[0] = p[8]; psc.crop[1] = p[9]; break;
            case 0x0300010f: psc.returned |= 1u << 3; psc.depth = p[8]; break;
            case 0x03000120: psc.returned |= 1u << 4; psc.coded = p[8]; break;
            case 0x03000124: psc.returned |= 1u << 5; psc.n = p[8]; break;
            case 0x03000128: psc.returned |= 1u << 6; psc.poc = p[8]; break;
            case 0x03000107: psc.returned |= 1u << 7; psc.profile = p[8]; break;
            case 0x03000108: psc.returned |= 1u << 8; psc.level = p[8]; break;
            case 0x03000155: psc.returned |= 1u << 9; psc.color = p[8]; break;
            case 0x03000109: psc.returned |= 1u << 10; psc.tier = p[8]; break;
            case 0x03000180: psc.returned |= 1u << 11; psc.filmGrain = p[8]; break;
            case 0x03000181: psc.returned |= 1u << 12; psc.superBlock = p[8]; break;
            case 0x03000127: psc.returned |= 1u << 13; psc.maxReorder = p[8]; break;
            default: break;
            }
          }
          if (type == 0x03000162 && port == 2)
            picture = p[8];
        } else {
          if (r.error && !cleanup)
            continue;
          if (type == Settings) {
            if (port == 2 && r.psc == 1 && rawStarted) {
              o.hw.note("V4 PSC port 2 echoed header %u", b[2]);
              continue;
            }
            if (port != 1 || r.psc || !pscSupported()) {
              // Capture the rejected format before destroying the session. Only
              // format metadata is logged. A rejected PSC cannot reach the DPB.
              if (!r.error && port == 1 && !r.psc) {
                o.hw.note("V4 PSC reject codec %u mask %08x coded %ux%u display %ux%u limit %ux%u wanted %ux%u",
                          unsigned(codec), psc.returned, psc.codedW(), psc.codedH(), psc.dispW(), psc.dispH(),
                          layout.maxWidth, layout.maxHeight, expectedWidth, expectedHeight);
                o.hw.note("V4 PSC reject depth %08x want %u profile %u want %u level %u tier %u N %u reserved %u",
                          psc.depth, expectedBitDepth, psc.profile, expectedProfile, psc.level, psc.tier, psc.n, layout.maxN);
              }
              fail(kErrHfi, type, flags, port, p[5], b[2]);
              continue;
            }
            ++r.psc;
            o.hw.note("V4 PSC FIRST_IPSC 1 input-pause 1 returned %08x N %u", psc.returned, psc.n);
            for (unsigned i = 1; i <= 13; ++i)
              if ((i <= 9) || (psc.returned & (1u << i)))
                o.hw.note("V4 PSC property %08x value %08x source %s",
                          i <= 9 ? kPscIds[i] : (i == 10 ? 0x03000109u : i == 11 ? 0x03000180u : i == 12 ? 0x03000181u : 0x03000127u),
                          psc.value(i), (psc.returned & (1u << i)) ? "returned" : "seeded");
            o.hw.note("V4 PSC crop %08x/%08x disp %ux%u coded %ux%u supported 1", psc.crop[0], psc.crop[1],
                      psc.dispW(), psc.dispH(), psc.codedW(), psc.codedH());
          } else if (type == Buffers)
            completion(p, b[2]);
          else if (type == Drain) {
            if (!drainSent || port != 1 || !(flags & 1))
              fail(kErrHfi, type, flags, port, p[5], b[2]);
            else {
              r.drainAck = true;
              o.hw.note("V4 drain ACK success 1");
            }
          } else if (type == Stop) {
            if (stopPending != port || !port || !(flags & 1))
              fail(kErrHfi, type, flags, port, p[5], b[2]);
            else {
              if (port == 2)
                r.stopRaw = true;
              else
                r.stopInput = true;
              stopPending = 0;
              o.hw.note("V4 STOP port %u success 1", port);
            }
          } else if (type == Close) {
            if (!closeSent || port || !(flags & 1))
              fail(kErrHfi, type, flags, port, p[5], b[2]);
            else {
              r.closed = true;
              o.hw.note("V4 CLOSE success 1 session %08x", sessionId);
            }
          }
          // OPEN/START/RESUME and subscriptions have no mandatory standalone ACK in the reference protocol.
        }
      }
    return errorSerial != before ? r.error : 0;
  }
  void completion(const uint32_t *p, uint32_t header)
  {
    const uint32_t *v = p + 8;
    if (!quietTrace)
      o.hw.note("V4 completion type %u index %u iova %08x size %u addr-offset %u data-offset %u data-size %u timestamp %08x%08x flags %08x "
                "picture %08x error %u",
                v[0], v[1], v[2], v[5], v[4], v[6], v[7], v[9], v[8], v[10], picture, unsigned(frameError));
    if (v[0] == Raw && v[1] >= kZcIndexBase && v[1] < kZcIndexBase + kZcSlots) {
      const unsigned slot = v[1] - kZcIndexBase;
      ZcSlot &z = zcSlots[slot];
      if (!z.mapped || !z.queued || p[4] != 2u || v[2] != z.iova || v[3] || v[4] || v[5] > z.size || v[6] > z.size ||
          v[7] > z.size - v[6] || (v[10] & 1u)) {
        o.hw.note("V4 buffer-fail why=zc-bounds idx=%u iova=%08x/%08x v7=%u sz=%u v10=%08x", slot, v[2], z.iova, v[7], z.size, v[10]);
        fail(kErrHfi, Buffers, p[2], p[4], p[5], header);
        return;
      }
      z.queued = false;
      ++r.rawReturns;
      const bool ro = (v[10] & 0x10u) != 0;
      if (v[10] & 0x20000000u) { fail(kErrHfi, Buffers); return; }
      if (v[10] & 0x10000000u) {
        if (!drainSent) { fail(kErrHfi, Buffers); return; }
        r.last = true;
      }
      if (streaming && !cleanup && frameError && !(v[10] & 0x10000000u)) {
        // Corrupt/overflow picture on a ZC slot: complete this one picture without an image (bytes=0).
        const uint64_t returnedToken = uint64_t(v[8]) | (uint64_t(v[9]) << 32);
        if (!rawStarted || v[6] || ro || outputCount == stream::Credits || !ledger.pictureZc(returnedToken, slot)) {
          fail(kErrHfi, Buffers, p[2], p[4], p[5], header);
          return;
        }
        z.held = true;
        outputs[(outputHead + outputCount) % stream::Credits] = {returnedToken, slot, 0u, true};
        ++outputCount;
        ++r.decoded;
        deadline = o.hw.nowUs() + 5000000;
        return;
      }
      if (!v[7]) {
        if (v[10] & 0x10000000u) {
          o.hw.note("V4 drain LAST zc slot %u empty 1", slot);
        } else if (!cleanup) {
          if (streaming && (codec == Codec::Av1 || codec == Codec::Vp9) && !frameError) {
            const uint64_t returnedToken = uint64_t(v[8]) | (uint64_t(v[9]) << 32);
            const auto *rec = ledger.find(returnedToken);
            if (rec && (rec->flags & stream::kFlagNoShow)) {
              if (!rawStarted || v[6] || ro || outputCount == stream::Credits || !ledger.pictureZc(returnedToken, slot)) {
                fail(kErrHfi, Buffers, p[2], p[4], p[5], header);
                return;
              }
              z.held = true;
              outputs[(outputHead + outputCount) % stream::Credits] = {returnedToken, slot, 0u, true};
              ++outputCount;
              ++r.decoded;
              deadline = o.hw.nowUs() + 5000000;
              return;
            }
            ++hiddenRawRequeues;
            deadline = o.hw.nowUs() + 5000000;
            if (!ro && !(r.drainAck && r.last) && sendZcBuffer(slot) && !r.error)
              fail(kErrHfi, Buffers);
            return;
          }
          o.hw.note("V4 buffer-fail why=zc-empty idx=%u v10=%08x pic=%x err=%u ro=%u", slot, v[10], picture, unsigned(frameError), unsigned(ro));
          fail(kErrHfi, Buffers);
        }
        return;
      }
      if (cleanup) return;
      const uint64_t returnedToken = uint64_t(v[8]) | (uint64_t(v[9]) << 32);
      const bool isVp9OrAv1 = (codec == Codec::Av1 || codec == Codec::Vp9);
      // HFI_GEN2_PICTURE_NOSHOW: complete standalone hidden VP9/AV1 AUs with bytes=0,
      // or recycle hidden constituent frames inside compound superframes/TUs.
      if (isVp9OrAv1 && (picture & kPictureNoshow) && !frameError) {
        const auto *rec = ledger.find(returnedToken);
        if (rec && (rec->flags & stream::kFlagNoShow)) {
          if (!rawStarted || v[6] || ro || outputCount == stream::Credits || !ledger.pictureZc(returnedToken, slot)) {
            fail(kErrHfi, Buffers, p[2], p[4], p[5], header);
            return;
          }
          z.held = true;
          outputs[(outputHead + outputCount) % stream::Credits] = {returnedToken, slot, 0u, true};
          ++outputCount;
          ++r.decoded;
          deadline = o.hw.nowUs() + 5000000;
          return;
        }
        ++hiddenRawRequeues;
        deadline = o.hw.nowUs() + 5000000;
        if (!ro && !(v[10] & 0x10000000u) && !(r.drainAck && r.last) && sendZcBuffer(slot) && !r.error)
          fail(kErrHfi, Buffers);
        return;
      }
      const bool tenBit = (psc.depth == 0x000a000au) || (expectedBitDepth == 10u);
      const uint32_t rawNeed = tenBit ? p010Bytes(psc.codedW(), psc.codedH()) : nv12Bytes(psc.codedW(), psc.codedH());
      const bool showExisting = isVp9OrAv1 && !picture && v[7] >= rawNeed;
      const bool validPic = (picture & (codec != Codec::Avc ? 0x3fu : 15u)) != 0u || showExisting;
      if (!rawStarted || v[6] || v[7] < rawNeed || ro || frameError || !validPic || (picture & kPictureNoshow) ||
          outputCount == stream::Credits || !ledger.pictureZc(returnedToken, slot)) {
        o.hw.note("V4 buffer-fail why=zc-fbd idx=%u v6=%u v7=%u need=%u ts=%llu v10=%08x pic=%x err=%u ro=%u out=%u",
                  slot, v[6], v[7], rawNeed, (unsigned long long)returnedToken, v[10], picture, unsigned(frameError), unsigned(ro), outputCount);
        fail(kErrHfi, Buffers, p[2], p[4], p[5], header);
        return;
      }
      z.held = true;
      outputs[(outputHead + outputCount) % stream::Credits] = {returnedToken, slot, v[7], true};
      ++outputCount;
      ++r.decoded;
      deadline = o.hw.nowUs() + 5000000;
      return;
    }
    Buffer *b = layout.find(v[0], v[1]);
    if (!b || !b->queued || b->port != p[4] || v[2] != b->iova() || v[3] || v[4] || v[5] > b->size || v[6] > b->size ||
        v[7] > b->size - v[6]) {
      fail(kErrHfi, Buffers, p[2], p[4], p[5], header);
      return;
    }

    if (b->pendingRelease) {
      if (!(v[10] & 1) || (v[10] & 0x10)) {
        o.hw.note("V4 buffer-fail why=pending-release type=%u idx=%u v10=%08x ro=%u", v[0], b->index, v[10], unsigned(b->readonly));
        fail(kErrHfi, Buffers);
        return;
      }
      b->pendingRelease = false;
      b->queued = false;
      b->released = true;
      b->readonly = false;
      ++r.releases;
      o.hw.note("V4 RELEASE_DONE type %u index %u iova %08x matched-pending 1", b->type, b->index, b->iova());
      if (streaming && !scratch0Reclaimed && b->index == 0 && r.releases == expectedScratchReleases) {
        scratch0Reclaimed = true;
        const bool reclaimed = scratch0ReclaimFn
            ? scratch0ReclaimFn(scratch0ReclaimCtx)
            : detail::ReclaimDispatch<Owner>::run(o);
        if (reclaimed)
          o.hw.note("V6 mixed-arena reclaimed Scratch0 tier after First-PSC RELEASE_DONE");
      }
      return;
    }
    if (v[10] & 1) {
      o.hw.note("V4 buffer-fail why=unsolicited-release type=%u idx=%u v10=%08x ro=%u", v[0], b->index, v[10], unsigned(b->readonly));
      fail(kErrHfi, Buffers);
      return;
    }
    b->readonly = (v[10] & 0x10) != 0;
    if (b->type == Bitstream) {
      if (streaming) {
        if (b->readonly || !ledger.ebd(b->index)) {
          o.hw.note("V4 buffer-fail why=ebd type=%u idx=%u v10=%08x ro=%u", v[0], b->index, v[10], unsigned(b->readonly));
          fail(kErrHfi, Buffers);
          return;
        }
        lastEbdToken = ledger.inputToken[b->index];
        lastEbdUs = o.hw.nowUs();
        b->queued = false; ++r.ebd;
        if (batchNoOutput) {
          batchNoOutput = false;
          if (!cleanup && outputCount < stream::Credits && ledger.pictureNoOutput(lastEbdToken)) {
            outputs[(outputHead + outputCount) % stream::Credits] = {lastEbdToken, ~0u, 0u, false};
            ++outputCount;
            ++r.decoded;
          }
        }
        deadline = o.hw.nowUs() + 5000000;
        if (!quietTrace)
          o.hw.note("V6 EBD session %08x index %u token %llu count %u", sessionId,b->index,
                    (unsigned long long)ledger.inputToken[b->index],r.ebd);
        return;
      }
      if (++r.ebd != 1) {
        fail(kErrHfi, Buffers);
        return;
      }
      b->queued = false;
      o.hw.note("V4 EBD count %u", r.ebd);
      if (!checkGolden) o.hw.note("V5 native EBD session %08x token %llu owned-input 1 count %u", sessionId,
                                 (unsigned long long)token, r.ebd);
      return;
    }
    if (b->type != Raw) {
      // Running firmware must keep split DPB/internal allocations. A return is
      // not permission to overwrite a reference; unsupported return fails closed.
      if (streaming && !cleanup) fail(kErrHfi, Buffers, p[2], p[4], p[5], header);
      return;
    }
    b->queued = false;
    ++r.rawReturns;
    if (v[10] & 0x20000000) {
      o.hw.note("V4 buffer-fail why=psc-last type=%u idx=%u v10=%08x pic=%x err=%u", v[0], b->index, v[10], picture, unsigned(frameError));
      fail(kErrHfi, Buffers);
      return;
    }
    if (v[10] & 0x10000000) {
      if (!drainSent) {
        o.hw.note("V4 buffer-fail why=unsolicited-last type=%u idx=%u v10=%08x pic=%x", v[0], b->index, v[10], picture);
        fail(kErrHfi, Buffers);
        return;
      }
      r.last = true;
      o.hw.note("V4 drain LAST raw index %u empty %u", b->index, unsigned(!v[7]));
    }
    if (streaming && !cleanup && frameError && !(v[10] & 0x10000000u)) {
      // Corrupt/overflow picture: complete this one picture without an image (bytes=0) and keep streaming.
      const uint64_t returnedToken = uint64_t(v[8]) | (uint64_t(v[9]) << 32);
      if (!rawStarted || v[6] || b->readonly || outputCount == stream::Credits || !ledger.picture(returnedToken, b->index)) {
        fail(kErrHfi, Buffers, p[2], p[4], p[5], header);
        return;
      }
      outputs[(outputHead + outputCount) % stream::Credits] = {returnedToken, b->index, 0u, false};
      ++outputCount;
      ++r.decoded;
      deadline = o.hw.nowUs() + 5000000;
      return;
    }
    if (!v[7]) {
      if (!(v[10] & 0x10000000) && !cleanup) {
        if (streaming && (codec == Codec::Av1 || codec == Codec::Vp9) && !frameError) {
          const uint64_t returnedToken = uint64_t(v[8]) | (uint64_t(v[9]) << 32);
          const auto *rec = ledger.find(returnedToken);
          if (rec && (rec->flags & stream::kFlagNoShow)) {
            if (!rawStarted || v[6] || b->readonly || outputCount == stream::Credits || !ledger.picture(returnedToken, b->index)) {
              fail(kErrHfi, Buffers, p[2], p[4], p[5], header);
              return;
            }
            outputs[(outputHead + outputCount) % stream::Credits] = {returnedToken, b->index, 0u, false};
            ++outputCount;
            ++r.decoded;
            deadline = o.hw.nowUs() + 5000000;
            return;
          }
          if (hiddenRawRequeues < 4)
            o.hw.note("V6 hidden-frame RAW empty index %u flags %08x pic %x token %llu -> requeue",
                      b->index, v[10], picture, (unsigned long long)returnedToken);
          ++hiddenRawRequeues;
          deadline = o.hw.nowUs() + 5000000;
          if (!b->readonly && !(r.drainAck && r.last) && buffer(*b) && !r.error)
            fail(kErrHfi, Buffers);
          return;
        }
        o.hw.note("V4 buffer-fail why=empty-raw type=%u idx=%u v6=%u v7=%u ts=%llu v10=%08x pic=%x err=%u ro=%u",
                  v[0], b->index, v[6], v[7], (unsigned long long)(uint64_t(v[8]) | (uint64_t(v[9]) << 32)),
                  v[10], picture, unsigned(frameError), unsigned(b->readonly));
        fail(kErrHfi, Buffers);
      }
      return;
    }
    if (streaming) {
      if (cleanup) return; // cancellation never delivers a late success
      const uint64_t returnedToken = uint64_t(v[8]) | (uint64_t(v[9]) << 32);
      const bool isVp9OrAv1 = (codec == Codec::Av1 || codec == Codec::Vp9);
      // HFI_GEN2_PICTURE_NOSHOW: complete standalone hidden VP9/AV1 AUs with bytes=0,
      // or recycle hidden constituent frames inside compound superframes/TUs.
      if (isVp9OrAv1 && (picture & kPictureNoshow) && !frameError) {
        const auto *rec = ledger.find(returnedToken);
        if (rec && (rec->flags & stream::kFlagNoShow)) {
          if (!rawStarted || v[6] || b->readonly || outputCount == stream::Credits || !ledger.picture(returnedToken, b->index)) {
            fail(kErrHfi, Buffers, p[2], p[4], p[5], header);
            return;
          }
          outputs[(outputHead + outputCount) % stream::Credits] = {returnedToken, b->index, 0u, false};
          ++outputCount;
          ++r.decoded;
          deadline = o.hw.nowUs() + 5000000;
          return;
        }
        if (hiddenRawRequeues < 4)
          o.hw.note("V6 hidden-frame RAW noshow index %u bytes %u flags %08x pic %x token %llu -> requeue",
                    b->index, v[7], v[10], picture, (unsigned long long)returnedToken);
        ++hiddenRawRequeues;
        deadline = o.hw.nowUs() + 5000000;
        if (!b->readonly && !(v[10] & 0x10000000u) && !(r.drainAck && r.last) && buffer(*b) && !r.error)
          fail(kErrHfi, Buffers);
        return;
      }
      // Gen2 picture is a bitmask. Like the pinned Iris/sheng references,
      // classify known kinds and test NOSHOW explicitly; ancillary bits such
      // as the firmware's 0x80 do not invalidate an otherwise owned frame.
      // VP9/AV1 show_existing_frame returns a full RAW frame with picture == 0 (ref: erhai VideoSession.h:828).
      const bool tenBit = (psc.depth == 0x000a000au) || (expectedBitDepth == 10u);
      const uint32_t rawNeed = tenBit ? p010Bytes(psc.codedW(), psc.codedH()) : nv12Bytes(psc.codedW(), psc.codedH());
      const bool showExisting = isVp9OrAv1 && !picture && v[7] >= rawNeed;
      const bool validPic = (picture & (codec != Codec::Avc ? 0x3fu : 15u)) != 0u || showExisting;
      if (!rawStarted || v[6] || v[7] < rawNeed || b->readonly || frameError || !validPic || (picture & kPictureNoshow) ||
          outputCount == stream::Credits || !ledger.picture(returnedToken,b->index)) {
        o.hw.note("V4 buffer-fail why=raw-fbd type=%u idx=%u v6=%u v7=%u need=%u ts=%llu v10=%08x pic=%x err=%u ro=%u out=%u",
                  v[0], b->index, v[6], v[7], rawNeed, (unsigned long long)returnedToken,
                  v[10], picture, unsigned(frameError), unsigned(b->readonly), outputCount);
        fail(kErrHfi, Buffers, p[2], p[4], p[5], header); return;
      }
      outputs[(outputHead+outputCount)%stream::Credits]={returnedToken,b->index,v[7]};++outputCount;++r.decoded;
      deadline = o.hw.nowUs()+5000000;
      if (!quietTrace)
        o.hw.note("V6 FBD session %08x token %llu index %u picture %u count %u",sessionId,
                  (unsigned long long)returnedToken,b->index,picture,r.decoded);
      return;
    }
    if (cleanup || !rawStarted || v[6] || v[8] != uint32_t(token) || v[9] != uint32_t(token >> 32) || frameError || !(picture & 1) || (picture & 0x40) ||
        ++r.decoded != 1) {
      fail(kErrHfi, Buffers, p[2], p[4], p[5], header);
      return;
    }
    auto *cpu = rawCpu(*b);
    if (!cpu) {
      fail(kErrHfi, Buffers, p[2], p[4], p[5], header);
      return;
    }
    detail::cleanDmaIfNonCoherent(o.hw, const_cast<const uint8_t *>(cpu), b->size);
    o.hw.barrier();
    char hash[65];
    o.hw.hashActive(cpu, psc.codedW(), psc.codedH(), psc.cropLeft(), psc.cropTop(), psc.dispW(), psc.dispH(), hash);
    o.hw.note("V4 active SHA256 %s", hash);
    r.checksum = sameText(hash, goldenSha);
    o.hw.note("V4 RAW FBD decoded %u active %u checksum %s readonly %u", r.decoded,
              psc.dispW() * psc.dispH() * 3u / 2u, r.checksum ? "PASS" : "FAIL", unsigned(b->readonly));
    r.rawIndex = b->index;
    r.rawBytes = v[7];
    if (!checkGolden)
      o.hw.note("V5 native FBD session %08x token %llu index %u iova %08x bytes %u active 115200 SHA256 %s", sessionId,
                (unsigned long long)token, b->index, b->iova(), v[7], hash);
    if (checkGolden && !r.checksum)
      fail(kErrHfi, Buffers);
  }
  int pump();
  template <class Done> int wait(Done done, unsigned ms = 1000)
  {
    virq::DeadlineWatchdog wdog;
    const uint64_t t0 = o.hw.nowUs();
    wdog.begin(t0, ms, virq::hwGen(o.hw));
    for (;;) {
      const uint64_t seen = virq::hwGen(o.hw);
      const int rc = pump();
      if (rc && !cleanup)
        return rc;
      if (done())
        return 0;
      const uint64_t now = o.hw.nowUs();
      if (wdog.expired(now))
        return fail(kErrHfiTimeout);
      if (virq::hwActive(o.hw)) virq::hwWait(o.hw, seen, wdog.sliceMs(now, true));
      else o.hw.sleepMs(1);
    }
  }
  int consumed()
  {
    const uint32_t target = o.mem.ld(hfi::qhdr(hfi::kCmdq) + hfi::kQWrite);
    return wait([this, target] { return o.mem.ld(hfi::qhdr(hfi::kCmdq) + hfi::kQRead) == target; });
  }
  int scratch(unsigned set, unsigned n)
  {
    if (!n || n > layout.maxN)
      return r.error ? r.error : fail(kErrHfi);
    unsigned queued = 0;
    const uint32_t cw = psc.codedW(), ch = psc.codedH();
    const uint32_t comv = comvBytesFor(codec, cw, ch, n);
    if (comv && property(0x03000193, n, 1))
      return r.error ? r.error : fail(kErrHfi);
    for (unsigned i = 0; i < 5; ++i) {
      const uint32_t sc = scratchBytesFor(codec, i, cw, ch, n, false);
      if (!sc) continue;
      Buffer *bp = layout.find(scratchType[i], set);
      if (!bp || sc > bp->capacity) return fail(kErrHfi);
      bp->size = sc;
      if (buffer(*bp))
        return r.error;
      ++queued;
    }
    if (set == 0) expectedScratchReleases = queued;
    o.hw.note("V4 scratch set %u N %u %ux%u COMV %u count %u", set, n, cw, ch, comv, queued);
    return 0;
  }
  int transaction()
  {
    unsigned bsCount = 0u;
    for (unsigned i = 0; i < stream::Inputs; ++i)
      if (layout.find(Bitstream, i)) ++bsCount;
    ledger.inputSlots = bsCount ? bsCount : 1u;
    deadline = o.hw.nowUs() + 5000000;
    for (unsigned i = 0; i < layout.used; ++i) {
      layout.buf[i].queued = false;
      layout.buf[i].pendingRelease = false;
      layout.buf[i].readonly = false;
      layout.buf[i].released = false;
      layout.buf[i].size = layout.buf[i].capacity;
    }
    if (checkGolden && codec == Codec::Avc && expectedWidth == 320 && expectedHeight == 240)
      o.hw.note("V4 evidence contract vid-v4a: bounded one-AU kernel AVC no-consumer");
    if (checkGolden) o.hw.note("V4 fixture codec %u %ux%u bytes %u", unsigned(codec), expectedWidth, expectedHeight, accessUnitBytes);
    else o.hw.note("V5 transaction caller-input codec %u session %08x token %llu bytes %u embedded-fixture 0", unsigned(codec), sessionId,
                   (unsigned long long)token, accessUnitBytes);
    if (streaming || codec != Codec::Avc || expectedWidth != 320 || expectedHeight != 240) {
      psc = Psc{};
      psc.resolution = (expectedCodedW << 16) | expectedCodedH;
      psc.depth = (expectedBitDepth == 10u) ? 0x000a000au : 0x00080008u;
      psc.n = (codec == Codec::Av1) ? (layout.maxN < 11u ? layout.maxN : 11u)
            : (codec == Codec::Vp9) ? (layout.maxN < 9u ? layout.maxN : 9u)
                                    : 4u;
      psc.profile = expectedProfile;
      psc.level = expectedLevel;
      psc.tier = expectedTier;
      psc.poc = expectedPoc;
    }
    stage(Opening);
    const uint32_t sid = sessionId;
    if (tx(Open, 3, 0, 1, &sid, 1, true))
      return r.error;
    openSent = true;
    if (consumed())
      return r.error;
    stage(Config);
    if (property(0x03000100, uint32_t(codec), 0, 9) || property(0x03000168, 0, 1) ||
        (streaming && property(0x0300015b, 1, 1)))
      return r.error;
    const uint32_t initRes = (codec == Codec::Av1 || codec == Codec::Vp9)
        ? ((expectedCodedW == 128u && expectedCodedH == 128u) ? ((256u << 16) | 256u) : ((128u << 16) | 128u))
        : psc.resolution;
    if (property(0x03000103, initRes, 1) || pair(0x03000105, psc.crop[0], psc.crop[1], 1) ||
        property(0x0300010f, psc.depth, 1))
      return r.error;
    if (codec == Codec::Avc && property(0x03000120, psc.coded, 1))
      return r.error;
    if (property(0x03000124, psc.n, 1))
      return r.error;
    if (codec == Codec::Avc && property(0x03000128, psc.poc, 1))
      return r.error;
    if (property(0x03000107, psc.profile, 1, 9) || property(0x03000108, psc.level, 1, 9))
      return r.error;
    if ((codec == Codec::Hevc || codec == Codec::Av1) && property(0x03000109, psc.tier, 1, 9))
      return r.error;
    if (codec == Codec::Av1 &&
        (property(0x03000180, psc.filmGrain, 1, 9) || property(0x03000181, psc.superBlock, 1, 9) || pair(0x03000189, 0, 0, 1)))
      return r.error;
    if (codec != Codec::Vp9 && property(0x03000155, psc.color, 1, 10))
      return r.error;
    Buffer *persist = layout.find(Persist, 0);
    const uint32_t pNeed = persistBytes(codec, expectedCodedW, expectedCodedH);
    if (!persist || pNeed > persist->capacity)
      return fail(kErrHfi);
    persist->size = pNeed;
    const uint32_t initStage = decoderStage(expectedCodedW, expectedCodedH);
    const unsigned initialScratchN = (codec == Codec::Av1) ? psc.n : 4u;
    if (property(0x03000107, (streaming || codec != Codec::Avc || expectedWidth != 320) ? expectedProfile : 4, 2, 9) ||
        property(0x03000108, (streaming || codec != Codec::Avc || expectedWidth != 320) ? expectedLevel : 18, 2, 9) ||
        ((codec == Codec::Hevc || codec == Codec::Av1) && property(0x03000109, expectedTier, 2, 9)) ||
        property(0x03000169, 1, 1) || property(0x03000123, 64, 1) ||
        property(0x0300010a, initStage, 0) || property(0x0300010b, kVppPipes, 0) || buffer(*persist) || scratch(0, initialScratchN) ||
        subscribe(1, false) || subscribe(1, true))
      return r.error;
    deadline = o.hw.nowUs() + 5000000;
    stage(Input);
    inputStarted = true;
    if (tx(Start, 3, 1, 0) || consumed())
      return r.error;
    Buffer &input = *layout.find(Bitstream, 0);
    if (accessUnitBytes > input.capacity)
      return fail(kErrHfi);
    __builtin_memcpy(const_cast<uint8_t *>(arenaCpu()) + input.off, accessUnit, accessUnitBytes);
    detail::cleanDmaIfNonCoherent(o.hw, const_cast<const uint8_t *>(arenaCpu()) + input.off, accessUnitBytes);
    o.hw.barrier();
    const uint32_t initFlags = initialShown ? 1u : (1u | stream::kFlagNoShow);
    if (streaming && (!ledger.accept(token, initFlags) || !ledger.submit(token,0))) return fail(kErrHfi);
    ++r.etb;
    deadline = o.hw.nowUs() + 5000000;
    stage(FirstPsc); // RX may arrive immediately after ETB; the next pump sees this phase
    if (buffer(input, false, accessUnitBytes) || wait([this] { return r.psc == 1; }))
      return r.error;
    o.hw.note("V4 acceptance OPEN CONFIG START BITSTREAM downstream-PSC 1");
    deadline = o.hw.nowUs() + 5000000;
    stage(Reconfigure);
    const uint32_t cw = psc.codedW(), ch = psc.codedH();
    const bool tenBitPsc = (psc.depth == 0x000a000au) || (expectedBitDepth == 10u);
    const uint32_t reconfigColor = tenBitPsc ? 3u : 1u; // HFI_COLOR_FMT_P010=3, HFI_COLOR_FMT_NV12=1
    const uint32_t yStrideBytes = tenBitPsc ? p010Stride(cw) : nv12Stride(cw);
    const uint32_t pixelStride = tenBitPsc ? (yStrideBytes / 2u) : yStrideBytes;
    const uint32_t yScan = tenBitPsc ? p010Scanlines(ch) : nv12Scanlines(ch);
    const uint32_t uvScan = tenBitPsc ? p010UvScanlines(ch) : nv12UvScanlines(ch);
    const uint32_t dpbSz = tenBitPsc ? dpbTp10UbwcBytes(cw, ch) : dpbUbwcBytes(cw, ch);
    const uint32_t rawSz = tenBitPsc ? p010Bytes(cw, ch) : nv12Bytes(cw, ch);
    if (property(0x03000184, 1, 2) || property(0x03000101, reconfigColor, 2, 9) ||
        pair(0x03000104, (pixelStride << 16) | yScan, (pixelStride << 16) | uvScan, 2))
      return r.error;
    // Port 2 output is linear NV12 (reconfigColor=1) or linear P010 (reconfigColor=3),
    // NOT UBWC; never send HFI_PROP_UBWC_STRIDE_SCANLINE (0x03000190) for linear AV1 output.
    for (unsigned i = 0; i < 5; ++i) {
      Buffer *sb = layout.find(scratchType[i], 0);
      if (sb && sb->queued && buffer(*sb, true))
        return r.error;
    }
    if (scratch(1, psc.n) || property(0x0300010a, decoderStage(cw, ch), 0) || property(0x0300010b, kVppPipes, 0))
      return r.error;
    const uint32_t cause = Settings;
    if (tx(Resume, 3, 1, 1, &cause, 1) || subscribe(2, false))
      return r.error;
    for (unsigned i = 1; i <= ((codec == Codec::Av1 || codec == Codec::Hevc) ? 10u : 9u); ++i) {
      if (i == 4 || i == 6) { if (codec != Codec::Avc) continue; }
      if (i == 9 && codec == Codec::Vp9) continue;
      if (i == 10 && codec != Codec::Hevc && codec != Codec::Av1) continue;
      if (i == 2) { if (pair(0x03000105, psc.crop[0], psc.crop[1], 2)) return r.error; continue; }
      if (i == 1) { if (property(0x03000103, psc.resolution, 2)) return r.error; continue; }
      if (i == 3) { if (property(0x0300010f, psc.depth, 2)) return r.error; continue; }
      if (i == 4) { if (property(0x03000120, psc.coded, 2)) return r.error; continue; }
      if (i == 5) { if (property(0x03000124, psc.n, 2)) return r.error; continue; }
      if (i == 6) { if (property(0x03000128, psc.poc, 2)) return r.error; continue; }
      if (i == 7) { if (property(0x03000107, psc.profile, 2, 9)) return r.error; continue; }
      if (i == 8) { if (property(0x03000108, psc.level, 2, 9)) return r.error; continue; }
      if (i == 9) { if (property(0x03000155, psc.color, 2, 10)) return r.error; continue; }
      if (i == 10) { if (property(0x03000109, psc.tier, 2, 9)) return r.error; continue; }
    }
    if (codec == Codec::Hevc && property(0x03000127, psc.maxReorder, 2))
      return r.error;
    if (codec == Codec::Av1 && (property(0x03000180, psc.filmGrain, 2, 9) || property(0x03000181, psc.superBlock, 2, 9)))
      return r.error;
    if (subscribe(2, true))
      return r.error;
    deadline = o.hw.nowUs() + 5000000;
    stage(Output);
    rawStarted = true;
    if (tx(Start, 3, 2, 0) || consumed())
      return r.error;
    activeRawSz = rawSz;
    for (unsigned i = 0; i < psc.n; ++i) {
      Buffer *db = layout.find(Dpb, i);
      if (!db || dpbSz > db->capacity) return fail(kErrHfi);
      db->size = dpbSz;
      if (buffer(*db))
        return r.error;
    }
    unsigned zcQueuedNow = 0;
    if (streaming && zcMode) {
      for (unsigned i = 0; i < kZcSlots; ++i) {
        if (zcSlots[i].mapped && zcSlots[i].queued) {
          zcSlots[i].queued = false;
          zcSlots[i].deferred = false;
          if (zcSlots[i].size < rawSz || sendZcBuffer(i)) return r.error ? r.error : fail(kErrHfi);
          ++zcQueuedNow;
        }
      }
      if (!zcQueuedNow) zcMode = false;
    }
    if (!zcQueuedNow) {
      unsigned count = psc.n < 2 ? 2 : psc.n;
      if (layout.rawCount && count > layout.rawCount) count = layout.rawCount;
      for (unsigned i = 0; i < count; ++i) {
        Buffer *rb = layout.find(Raw, i);
        if (!rb || rawSz > rb->capacity) return fail(kErrHfi);
        rb->size = rawSz;
        if (!streaming) {
          auto *cpu = rawCpu(*rb);
          if (!cpu) return fail(kErrHfi);
          for (unsigned j = 0; j < rawSz; ++j)
            cpu[j] = 0xa5;
          char hash[65];
          o.hw.hashActive(cpu, cw, ch, psc.cropLeft(), psc.cropTop(), psc.dispW(), psc.dispH(), hash);
          if (sameText(hash, goldenSha))
            return fail(kErrHfi);
          o.hw.note("V4 sentinel RAW index %u active SHA256 %s differs-golden 1", i, hash);
        }
        o.hw.barrier();
        if (buffer(*rb))
          return r.error;
      }
    }
    deadline = o.hw.nowUs() + 5000000;
    if (streaming) {
      accessUnit = nullptr; accessUnitBytes = 0;
      o.hw.note("V6 persistent OPEN ready session %08x codec %u %ux%u PSC %u N %u decode-order 1 aperture %u entries %u",
                sessionId, unsigned(codec), psc.dispW(), psc.dispH(), r.psc, psc.n, layout.bytes, layout.used);
      return 0;
    }
    stage(Draining);
    drainSent = true;
    if (tx(Drain, 7, 1, 0) ||
        wait([this] { return r.decoded == 1 && (!checkGolden || r.checksum) && r.ebd == 1 && r.drainAck && r.last && r.releases == expectedScratchReleases; }, 5000))
      return r.error;
    o.hw.note("V4 frame gate PASS ETB %u EBD %u PSC %u decoded %u drain-ack %u LAST %u N %u", r.etb, r.ebd, r.psc, r.decoded,
              unsigned(r.drainAck), unsigned(r.last), psc.n);
    return 0;
  }
  int streamSubmit(const uint8_t *bytes, uint32_t size, uint64_t t, bool shown = true) {
    Buffer *in0 = layout.find(Bitstream, 0);
    if (!streaming || !rawStarted || cleanup || r.error || !bytes || !size || !in0 || size > in0->capacity) return -22;
    if (ledger.paused) {
      const uint32_t cause=Drain;
      if(tx(Resume,3,1,1,&cause,1)||tx(Resume,3,2,1,&cause,1)||!ledger.resume())return fail(kErrHfi);
      drainSent=r.drainAck=r.last=false;stage(Output);
      if (zcMode) {
        for (unsigned i = 0; i < kZcSlots; ++i) {
          if (zcSlots[i].mapped && zcSlots[i].deferred) {
            zcSlots[i].queued = false;
            zcSlots[i].deferred = false;
            if (sendZcBuffer(i)) return r.error;
          }
        }
      } else {
        unsigned rcount = psc.n < 2 ? 2 : psc.n;
        if (layout.rawCount && rcount > layout.rawCount) rcount = layout.rawCount;
        for(unsigned i=0;i<rcount;++i){auto &b=*layout.find(Raw,i);if(!b.queued&&!ledger.rawHeld[i]&&buffer(b))return r.error;}
      }
      o.hw.note("V6 resume session %08x BITSTREAM RAW cause DRAIN",sessionId);
    }
    const int index=ledger.freeInput();
    if(index<0 || ledger.pending==stream::Credits)return 1; // back-pressure, no mutation
    const uint32_t recFlags = shown ? 1u : (1u | stream::kFlagNoShow);
    if(!ledger.accept(t, recFlags)||!ledger.submit(t,unsigned(index)))return fail(kErrHfi);
    Buffer &b=*layout.find(Bitstream,unsigned(index));
    if(b.queued||b.readonly||b.pendingRelease)return fail(kErrHfi);
    __builtin_memcpy(const_cast<uint8_t *>(arenaCpu()) + b.off, bytes, size);
    detail::cleanDmaIfNonCoherent(o.hw, const_cast<const uint8_t *>(arenaCpu()) + b.off, size);
    o.hw.barrier();token=t;++r.etb;deadline=o.hw.nowUs()+5000000;
    if (!quietTrace)
      o.hw.note("V6 ETB session %08x token %llu index %u bytes %u count %u input-reuse %u",sessionId,
                (unsigned long long)t,b.index,size,r.etb,ledger.inputReuse);
    return buffer(b,false,size);
  }
  bool popOutput(OutputFrame &f) {
    if(!outputCount)return false;f=outputs[outputHead];outputHead=(outputHead+1)%stream::Credits;--outputCount;return true;
  }
  int releaseNoOutput(uint64_t t) {
    if (!streaming || !ledger.retire(t)) return fail(kErrHfi);
    return 0;
  }
  int releaseOutput(unsigned index,uint64_t t,bool zc=false) {
    if (zc) {
      if (!streaming || index >= kZcSlots || !zcSlots[index].held || !ledger.releaseZc(index, t) || !ledger.retire(t))
        return fail(kErrHfi);
      zcSlots[index].held = false;
      return 0;
    }
    if(!streaming||!ledger.release(index,t)||!ledger.retire(t))return fail(kErrHfi);
    Buffer *b=layout.find(Raw,index);
    if(!b||b->queued||b->readonly||b->pendingRelease)return fail(kErrHfi);
    if (!quietTrace)
      o.hw.note("V6 RAW recycle session %08x token %llu index %u raw-reuse %u",sessionId,(unsigned long long)t,index,ledger.rawReuse);
    if(!cleanup && !zcMode && !(r.drainAck&&r.last))return buffer(*b);
    return 0;
  }
  int beginDrain() {
    if(!streaming||r.error||cleanup)return -22;
    if(ledger.paused||ledger.draining)return 0;
    if(!ledger.beginDrain())return fail(kErrHfi);
    stage(Draining);drainSent=true;r.drainAck=r.last=false;deadline=o.hw.nowUs()+5000000;
    return tx(Drain,7,1,0);
  }
  int drainStatus() {
    if(r.error)return r.error;
    if(ledger.paused)return 1;
    if(!ledger.drainReady())return 0;
    // ACK+LAST fences all prior RAW events. Any accepted picture with no FBD
    // remains explicit no-output; caller retires it via the same completion path.
    return ledger.pending ? 2 : (ledger.drained()?1:0);
  }
  int retireNoOutput(uint64_t t) {
    auto *f=ledger.find(t);
    if(!ledger.drainReady()||!f||f->phase!=stream::Phase::Submitted)return -22;
    return ledger.retire(t)?0:-22;
  }
  int shutdown(bool recover = false, bool failClosed = false)
  {
    cleanup = true;
    recoverCleanup = recover;
    if (recoverCleanup) {
      if (!sessionRecoverable()) {
        const int err = r.error ? r.error : kErrHfi;
        r.close = err;
        return err;
      }
      // Clear stale routedError from another session's pump so recovery STOP/CLOSE can run cleanly.
      // Ref: erhai aad0393f (BSD-2-Clause-Patent).
      routedError = 0;
    } else if (failClosed && r.error) {
      r.close = r.error;
      return r.error;
    }
    int rc = 0;
    if (rawStarted) {
      stage(StopRaw, true);
      stopPending = 2;
      int got = tx(Stop, 7, 2, 0);
      if (!got)
        got = wait([this] { return r.stopRaw; }, cancelTimeoutMs);
      if (got && !rc)
        rc = got;
    }
    if (inputStarted) {
      stage(StopInput, true);
      stopPending = 1;
      int got = tx(Stop, 7, 1, 0);
      if (!got)
        got = wait([this] { return r.stopInput; }, cancelTimeoutMs);
      if (got && !rc)
        rc = got;
    }
    if (openSent) {
      stage(Closing, true);
      closeSent = true;
      int got = tx(Close, 7, 0, 0);
      if (!got)
        got = wait([this] { return r.closed; }, cancelTimeoutMs);
      if (got && !rc)
        rc = got;
    }
    // A bounded extra pump detects already queued late replies; all backing still belongs to V3 until PAS/detach/TLB.
    const int late = pump();
    if (late && !rc)
      rc = late;
    r.close = rc;
    unsigned queued = 0, refs = 0, pending = 0;
    for (unsigned i = 0; i < layout.used; ++i) {
      Buffer &b = layout.buf[i];
      queued += b.queued;
      refs += b.readonly;
      pending += b.pendingRelease;
      if (b.queued || b.readonly || b.pendingRelease)
        o.hw.note("V4 ledger type %u index %u iova %08x queued %u readonly %u pending-release %u retained-until-PAS 1", b.type, b.index,
                  b.iova(), unsigned(b.queued), unsigned(b.readonly), unsigned(b.pendingRelease));
    }
    o.hw.note("V4 session end closed %u close-error %d queued %u readonly %u pending %u arena-retained 1", unsigned(r.closed), r.close,
              queued, refs, pending);
    stage(Finished, true);
    return rc;
  }
  int run()
  {
    const int rc = transaction();
    // Preserve all fields even when validation rejected PSC or an earlier stage failed (returned=0 means defaults).
    o.hw.note("V4 PSC-raw resolution %08x crop %08x/%08x depth %08x coded %08x N %u POC %u profile %u level %u color %08x returned %08x",
              psc.resolution, psc.crop[0], psc.crop[1], psc.depth, psc.coded, psc.n, psc.poc, psc.profile, psc.level, psc.color,
              psc.returned);
    shutdown();
    return rc ? rc : r.error ? r.error : r.close;
  }
};

template <class Owner> class ResponseDispatcher {
public:
  SelfTest<Owner> *slots[stream::kMaxDecoderSlots] = {};
  void (*wakeFn)(void *) = nullptr;
  void *wakeCtx = nullptr;

  bool attach(unsigned slot, SelfTest<Owner> &tx) {
    if (slot >= stream::kMaxDecoderSlots || slots[slot]) return false;
    slots[slot] = &tx;
    tx.dispatcher = this;
    return true;
  }
  void detach(SelfTest<Owner> &tx) {
    for (unsigned i = 0; i < stream::kMaxDecoderSlots; ++i)
      if (slots[i] == &tx) slots[i] = nullptr;
    if (tx.dispatcher == this) tx.dispatcher = nullptr;
  }
  int dispatch(SelfTest<Owner> &from, const uint32_t *b, uint32_t bytes) {
    if (!from.validate(b, bytes)) return from.receive(b, bytes);
    if (!b[1]) return from.receive(b, bytes);
    for (unsigned i = 0; i < stream::kMaxDecoderSlots; ++i) {
      SelfTest<Owner> *tx = slots[i];
      if (tx && tx->sessionId == b[1] && !tx->r.closed) {
        if (tx != &from && tx->streaming && tx->history)
          tx->history->messages.add(b, bytes, tx->o.hw.nowUs());
        const int errBefore = tx->r.error;
        const int rc = tx->receive(b, bytes);
        if (tx != &from && rc && rc != kErrSysError && !errBefore) tx->routedError = rc;
        if (tx != &from && wakeFn) wakeFn(wakeCtx);
        // Session-local errors stay with the target session; only core-global system errors propagate.
        return rc == kErrSysError ? rc : 0;
      }
    }
    // Stale packet for a closed/evicted session: check for core-global system errors, else drop silently.
    for (unsigned at = 32; at < bytes; at += b[at / 4]) {
      const uint32_t *p = b + at / 4;
      if ((p[2] & 8u) || (p[1] > 0x05000000u && p[1] < 0x05ffffffu))
        return from.fail(kErrSysError, p[1], p[2], p[4], p[5], b[2]);
    }
    return 0;
  }
};

template <class Owner> inline int SelfTest<Owner>::pump()
{
  int rc = 0;
  bool progressed = false;
  for (unsigned n = 0; n < 64; ++n) {
    uint32_t bytes = 0;
    const int read = hfi::read(o.mem, hfi::kMsgq, o.rx, sizeof o.rx, &bytes, [this] { o.hw.barrier(); });
    if (read == 1)
      break;
    if (read) {
      fail(kErrHfi);
      rc = kErrHfi;
      break;
    }
    o.packetTrace("RX", ++o.rxEvents, o.rx, bytes);
    const int got = dispatcher ? dispatcher->dispatch(*this, o.rx, bytes) : receive(o.rx, bytes);
    if (got)
      rc = got;
    else
      progressed = true;
  }
  if (!rc && r.error && !cleanup) rc = r.error;
  if (!rc && !recoverCleanup && routedError && !cleanup) rc = routedError;
  if (!rc && recoverCleanup && cleanupError) rc = cleanupError;
  o.drainDebug();
  const uint32_t irq = o.ops.rd(kIris + kWrapperIntrStatus);
  ++o.watchdogSamples;
  o.watchdogSeen |= (irq & kIntrWdBit) | virq::hwWatchdog(o.hw);
  if (o.watchdogSeen)
    rc = fail(kErrWatchdog);
  const vsmmu::Fault fault = vsmmu::fault(o.plan, o.ops);
  o.rep.fsr |= fault.fsr & vsmmu::kFsrFaults;
  if (fault.fsr & vsmmu::kFsrFaults)
    rc = fail(kErrFault);
  if (progressed && !cleanup && deadline != UINT64_MAX)
    deadline = o.hw.nowUs() + 5000000;
  if (streaming) {
    ledger.ack = r.drainAck; ledger.last = r.last;
    // In streaming mode, only enforce the 5s VPU watchdog while input buffers
    // are in flight or a drain is still awaiting ACK+LAST; suspend it while
    // paused/drained or buffering with an empty input queue (e.g. reordered
    // H.264 B-frames held in DPB, or idle post-drain sessions).
    if (((r.stage == Output && !ledger.draining) || ledger.paused || ledger.drainReady()) && ledger.inputsEmpty())
      deadline = UINT64_MAX;
  }
  if (o.hw.nowUs() >= deadline && !cleanup)
    rc = fail(kErrHfiTimeout);
  return rc;
}
} // namespace session
} // namespace pianovideo
