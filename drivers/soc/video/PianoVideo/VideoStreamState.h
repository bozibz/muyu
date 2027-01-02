// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Single-writer ownership model shared by the firmware pump and host tests.
#pragma once
#include <stdint.h>
namespace pianovideo { namespace stream {
constexpr unsigned Credits = 8, Inputs = 4, Raws = 64, ZcSlots = 16;
// Reply to at most four async dfrm requests ahead of their Demt ACKs (ref: erhai
// VideoStreamState.h:12, BSD-2-Clause-Patent). Extra frames stay Admitting until
// their reply so selector3 returns without -12903 and Dbuf/Demt remain routable.
constexpr unsigned PublishedWindow = 4;
constexpr uint32_t kFlagNoShow = 0x80000000u; // internal ledger bit: standalone hidden VP9/AV1 AU (show_frame=0)
constexpr int kVtBadState = -12903, kVtDecodeError = -12911;
inline int externalDecodeError(int err) {
  // Never leak raw negative native/HFI errors (e.g. -20 kErrHfiTimeout) or
  // misreport internal worker stops as kBadState (-12903) to VideoToolbox.
  if (err == 0 || err == kVtBadState) return kVtDecodeError;
  if (err <= -12900 && err >= -12999) return err;
  return kVtDecodeError;
}
inline bool shouldPrefetchZc(bool zcEnabled, unsigned zcQueued, unsigned wantPrefetch,
                             bool hasChosen, bool hasInFlight, bool finishWanted,
                             bool hasCurrent, bool hasGuest, bool pendingPrefetch,
                             unsigned inFlightCount = 0u, bool drainStarted = false) {
  if (!zcEnabled || hasCurrent || hasGuest || pendingPrefetch) return false;
  if (zcQueued >= wantPrefetch) return false;
  if (finishWanted) {
    // Join-only dfin barrier (no destructive HFI_CMD_DRAIN, no extra EOS LAST round-trip):
    // only prefetch enough ZC surfaces for the actual output frames still pending delivery.
    (void)drainStarted;
    const unsigned need = inFlightCount ? inFlightCount : (hasInFlight ? 1u : 0u);
    if (!need) return false;
    const unsigned cap = (need < wantPrefetch) ? need : wantPrefetch;
    return zcQueued < cap;
  }
  return hasChosen || hasInFlight;
}
inline bool joinFinishReady(unsigned pending, bool hasCurrent, bool pendingPrefetch,
                            bool waitingGuest, bool hasFrame, bool rejectedPending) {
  return pending == 0u && !hasCurrent && !pendingPrefetch && !waitingGuest && !hasFrame && !rejectedPending;
}
// Bounded timeout for join-only dfin/dtfi barrier so an abnormal or wedged B-frame
// cannot hang VTDecompressionSessionFinishDelayedFrames indefinitely (at most 8 credits
// in flight; 3000 ms covers 4K/8K drain while cleanly aborting real firmware wedges).
constexpr uint64_t kJoinFinishTimeoutMs = 3000u;
// Deferred async dfrm admission reply ceiling (raised from 900 ms to 3000 ms to match
// slow seek / 4K HDR first-frame + Dbuf setup latency while still recovering real hangs).
constexpr uint64_t kDeferredAdmissionTimeoutMs = 3000u;
inline bool joinFinishExpired(bool finishWanted, uint64_t finishDeadlineMs, uint64_t nowMs) {
  return finishWanted && finishDeadlineMs != 0u && nowMs >= finishDeadlineMs;
}
inline bool deferredAdmissionExpired(uint64_t replyId, uint64_t deadlineMs, uint64_t nowMs) {
  return replyId != 0u && deadlineMs != 0u && nowMs >= deadlineMs;
}
inline bool canDestroyEncoderForSleep(bool hasActiveBsLoans, bool sleeping = true,
                                      bool poisoned = false, uint32_t initialSid = 1u,
                                      uint32_t currentSid = 1u) {
  return sleeping && !hasActiveBsLoans && !poisoned && initialSid != 0u && initialSid == currentSid;
}
inline bool canPowerOffDecoderForSleep(bool anyDecoderBusy, bool hasQuarantine, unsigned activeLeft, bool encIdle) {
  return !anyDecoderBusy && !hasQuarantine && activeLeft == 0u && encIdle;
}
enum class FinishDecision { Schedule, Failed, BadState };
inline FinishDecision finishDecision(bool started, bool invalidating, bool failed, bool running, bool stopping, bool pending) {
  // A decoder error ends native work, but the PV session still owns its error
  // until explicit invalidation. Repeated finish must report that same error.
  if(!started||invalidating)return FinishDecision::BadState;
  if(failed)return FinishDecision::Failed;
  return running&&!stopping&&!pending?FinishDecision::Schedule:FinishDecision::BadState;
}
struct HeldReplyPlan {
  bool admit = false;
  int32_t error = 0;
  uint32_t info = 0;
};
// Ref: erhai VideoStreamState.h:27-35 (BSD-2-Clause-Patent). On invalidation,
// release blocked dfrm with (,err + ,inf=0). On decoder failure, an error dfrm
// reply alone does not retire an async VT frame on macOS 27.3: publish (,err=0,
// ,inf=1) so cleanup Demt(,err=-12911, ,inf=3) retires the token cleanly.
inline HeldReplyPlan heldCleanupPlan(bool invalidated, int32_t decodeError) {
  if (invalidated) return {false, decodeError, 0u};
  return {true, 0, 1u};
}
// An admitted session whose native decoder has not yet been lazily prepared
// (e.g. dsta -> dcop -> dfin with 0 frames queued) has no HFI session or
// in-flight frames; draining it completes immediately instead of returning -22.
inline bool shouldSkipNativeDrain(uint32_t nativeSid, bool nativePrepared, bool nativeStarted) {
  return !nativeSid || (!nativePrepared && !nativeStarted);
}
inline int unpreparedDrainResult(bool hasDecoder, bool schedulerOwns, bool statusQuery) {
  if (hasDecoder || schedulerOwns) return statusQuery ? 1 : 0;
  return -22;
}
enum class Phase : uint8_t { Free, Admitting, Queued, Submitted, Picture, Delivering, Emitted };
struct Record {
  uint64_t token = 0, serial = 0;
  uint32_t flags = 0;
  Phase phase = Phase::Free;
  bool sync = false;
  uint64_t syncRequest = 0, syncDeadline = 0;
};
// Whether a stopping or invalidated session still owes an accepted frame a completion.
// Ref: erhai b9aef621 (BSD-2-Clause-Patent). Synchronous frames complete with their original reply;
// asynchronous frames (and tiles) must receive exactly one Demt/TDem even on invalidation so
// VTDecompressionSessionInvalidate never hangs waiting for an uncompleted async frame.
inline bool exitEmit(const Record &f, bool tiles) {
  if (f.phase == Phase::Free || f.phase == Phase::Emitted) return false;
  return tiles || !f.sync;
}
inline void completeHeldReply(Record &f, const HeldReplyPlan &plan, bool sent) {
  if (!plan.admit || !sent) f.phase = Phase::Emitted;
}
// Tracks outstanding host->guest requests by exact (request, type) so dinv is answered only after
// the worker exits and every owed guest reply has arrived, without letting stray/duplicate replies
// steal slots or hang teardown (ref: erhai b9aef621).
struct InvalidateGate {
  static constexpr unsigned Capacity = 32u; // Credits(8)+Rejected(8)+Dropped(8)+Dbuf/current+headroom
  struct Pending { uint64_t id = 0; uint32_t type = 0; };
  Pending pending[Capacity] = {};
  uint64_t request = 0;
  unsigned unanswered = 0;
  bool workerRunning = false;
  bool answered = false;

  bool onRequestSent(uint64_t id, uint32_t type) {
    if (!id || !type) return false;
    int freeIdx = -1;
    for (unsigned i = 0; i < Capacity; ++i) {
      if (pending[i].id == id && pending[i].type == type) return false;
      if (freeIdx < 0 && !pending[i].id) freeIdx = int(i);
    }
    if (freeIdx < 0) return false;
    pending[freeIdx] = {id, type};
    ++unanswered;
    return true;
  }
  bool onGuestReply(uint64_t id, uint32_t type) {
    if (!id || !type || !unanswered) return false;
    for (unsigned i = 0; i < Capacity; ++i) {
      if (pending[i].id == id && pending[i].type == type) {
        pending[i] = {};
        --unanswered;
        return true;
      }
    }
    return false;
  }
  void cancelRequest(uint64_t id, uint32_t type) { (void)onGuestReply(id, type); }
  void onInvalidate(uint64_t req) { request = req; }
  void onWorkerExit() { workerRunning = false; }
  bool takeAnswer(uint64_t &outReq) {
    if (!request || answered || workerRunning || unanswered != 0u) return false;
    answered = true;
    outReq = request;
    return true;
  }
};
struct Ledger {
  Record frames[Credits] = {};
  bool inputOwned[Inputs] = {}, rawHeld[Raws] = {}, zcHeld[ZcSlots] = {};
  uint64_t inputToken[Inputs] = {}, rawToken[Raws] = {}, zcToken[ZcSlots] = {};
  unsigned inputUses[Inputs] = {}, rawUses[Raws] = {};
  unsigned inputSlots = Inputs;
  unsigned pending = 0, highWater = 0, inputReuse = 0, rawReuse = 0, retired = 0, cancelled = 0;
  uint64_t accepted = 0, barrier = 0;
  bool draining = false, ack = false, last = false, paused = false, stopped = false;
  Record *find(uint64_t t) { for(auto &f:frames) if(f.phase!=Phase::Free && f.token==t)return &f; return nullptr; }
  unsigned published() const {
    unsigned n=0;
    for(const auto &f:frames)
      if((f.flags&1u)&&f.phase!=Phase::Free&&f.phase!=Phase::Admitting)++n;
    return n;
  }
  Record *nextAdmission() {
    Record *next=nullptr;
    for(auto &f:frames)
      if(f.phase==Phase::Admitting&&(!next||f.serial<next->serial))next=&f;
    return next;
  }
  bool replyReady() const { return !stopped && published() < PublishedWindow; }
  Record *accept(uint64_t t, uint32_t flags = 1, bool published = true, bool sync = false, uint64_t syncRequest = 0, uint64_t syncDeadline = 0) {
    if(stopped || draining || pending==Credits || find(t))return nullptr;
    for(auto &f:frames)if(f.phase==Phase::Free){f={t,++accepted,flags,published?Phase::Queued:Phase::Admitting,sync,syncRequest,syncDeadline};++pending;if(pending>highWater)highWater=pending;return &f;}
    return nullptr;
  }
  bool publish(uint64_t t) {auto *f=find(t);if(!f||f->phase!=Phase::Admitting||stopped)return false;f->phase=Phase::Queued;return true;}
  int freeInput() const {
    const unsigned cap = (inputSlots && inputSlots <= Inputs) ? inputSlots : Inputs;
    int chosen=-1;
    for(unsigned i=0;i<cap;++i)if(!inputOwned[i]&&(chosen<0||inputUses[i]<inputUses[chosen]))chosen=int(i);
    return chosen;
  }
  bool submit(uint64_t t,unsigned i) {
    const unsigned cap = (inputSlots && inputSlots <= Inputs) ? inputSlots : Inputs;
    Record *f=find(t);if(stopped||!f||f->phase!=Phase::Queued||i>=cap||inputOwned[i])return false;
    inputOwned[i]=true;inputToken[i]=t;if(inputUses[i]++)++inputReuse;f->phase=Phase::Submitted;return true;
  }
  bool ebd(unsigned i) {
    const unsigned cap = (inputSlots && inputSlots <= Inputs) ? inputSlots : Inputs;
    if(i>=cap||!inputOwned[i])return false;inputOwned[i]=false;return true;
  }
  bool hasEarlierPending(uint64_t serial) const {
    for (const auto &f : frames)
      if (f.phase != Phase::Free && f.serial < serial) return true;
    return false;
  }
  bool pictureNoOutput(uint64_t t) {
    Record *f = find(t);
    if (!f || f->phase != Phase::Submitted) return false;
    f->phase = Phase::Picture;
    return true;
  }
  bool picture(uint64_t t,unsigned i) {
    Record *f=find(t);if(!f||f->phase!=Phase::Submitted||i>=Raws||rawHeld[i])return false;
    f->phase=Phase::Picture;rawHeld[i]=true;rawToken[i]=t;if(rawUses[i]++)++rawReuse;return true;
  }
  bool release(unsigned i,uint64_t t) {
    if(i>=Raws||!rawHeld[i]||rawToken[i]!=t)return false;
    rawHeld[i]=false;return true;
  }
  bool pictureZc(uint64_t t,unsigned slot) {
    Record *f=find(t);if(!f||f->phase!=Phase::Submitted||slot>=ZcSlots||zcHeld[slot])return false;
    f->phase=Phase::Picture;zcHeld[slot]=true;zcToken[slot]=t;return true;
  }
  bool releaseZc(unsigned slot,uint64_t t) {
    if(slot>=ZcSlots||!zcHeld[slot]||zcToken[slot]!=t)return false;
    zcHeld[slot]=false;return true;
  }
  bool retire(uint64_t t) {
    Record *f=find(t);if(!f)return false;f->phase=Phase::Free;--pending;++retired;return true;
  }
  bool inputsEmpty() const {
    const unsigned cap = (inputSlots && inputSlots <= Inputs) ? inputSlots : Inputs;
    for(unsigned i=0;i<cap;++i)if(inputOwned[i])return false;
    return true;
  }
  bool loansEmpty() const {for(bool x:rawHeld)if(x)return false;for(bool x:zcHeld)if(x)return false;return true;}
  bool beginDrain() {if(stopped)return false;if(draining||paused)return true;draining=true;barrier=accepted;ack=last=false;return true;}
  bool drainReady() const {return draining&&ack&&last&&inputsEmpty();}
  bool drained() {if(!drainReady()||pending||!loansEmpty())return false;draining=false;paused=true;return true;}
  bool resume() {if(stopped||draining||pending||!paused)return false;paused=ack=last=false;return true;}
  void cancel() {stopped=true;for(auto &f:frames)if(f.phase!=Phase::Free){f.phase=Phase::Free;++cancelled;}pending=0;}
};

// FBD has already charged these ZC loans, but the worker has not taken
// them out of the native output ring. A popped loan must be released by
// its caller, never inferred from the list of held slots.
template <class Tx>
inline unsigned cancelQueuedZc(Tx &tx) {
  if (!tx.cleanup || tx.outputHead >= Credits || tx.outputCount > Credits) return 0;
  unsigned kept = 0;
  for (unsigned i = 0; i < tx.outputCount; ++i) {
    const auto f = tx.outputs[(tx.outputHead + i) % Credits];
    if (f.zc && f.index < ZcSlots) {
      auto &slot = tx.zcSlots[f.index];
      auto *picture = tx.ledger.find(f.token);
      if (slot.mapped && slot.held && !slot.queued && !slot.deferred && tx.ledger.pending &&
          tx.ledger.zcHeld[f.index] && tx.ledger.zcToken[f.index] == f.token &&
          picture && picture->phase == Phase::Picture && !tx.releaseOutput(f.index, f.token, true)) continue;
    }
    tx.outputs[(tx.outputHead + kept++) % Credits] = f;
  }
  const unsigned removed = tx.outputCount - kept;
  tx.outputCount = kept;
  return removed;
}
// One guest request at a time. An epoch belongs to one session UUID; IDs never
// reset within it. No blocking wait is required to keep pumping firmware.
struct Guest {
  uint64_t request=0, deadline=0;
  uint32_t type=0;
  bool replied=false, stopped=false;
  bool begin(uint64_t id,uint32_t t,uint64_t now) {
    if(stopped||!id||!t||(type&&!replied))return false;
    request=id;type=t;deadline=now+2000;replied=false;return true;
  }
  bool matches(uint64_t id,uint32_t t) const {return !stopped&&type&&id==request&&t==type&&!replied;}
  bool reply(uint64_t id,uint32_t t) {if(!matches(id,t))return false;replied=true;return true;}
  bool expired(uint64_t now) const {return type&&!replied&&now>=deadline;}
  void clear(){request=deadline=0;type=0;replied=false;}
  void cancel(){clear();stopped=true;}
};
// Exclusivity is independent of per-picture credits. Quiesce failure is sticky.
struct Owner {
  enum Phase { Idle, Reserved, Running, Closing, Poisoned } phase = Idle;
  uint32_t id=0, serial=0;
  bool owns(uint32_t s) const {return s&&s==id&&(phase==Reserved||phase==Running);}
  int acquire(uint32_t *s) {if(!s)return -22;if(phase!=Idle||serial==0xffff)return -16;*s=id=0x56360000u|++serial;phase=Reserved;return 0;}
  bool start(uint32_t s) {if(!owns(s)||phase!=Reserved)return false;phase=Running;return true;}
  int closing(uint32_t s,bool loans) {if(!owns(s))return -22;if(loans)return -16;phase=Closing;return 0;}
  void closed(bool held) {if(phase!=Closing)return;phase=held?Poisoned:Idle;id=0;}
};

// Multi-session budget scheduler (dynamic Soft=5 / Hard=6 slot quota for lightweight
// 8-bit sessions <= 12 Mpx such as 4-way AirPlay tiles, Soft=2 / Hard=3 for heavy or
// 10-bit sessions; ref: UniXNU/QcomIris/kernel/VtHost.cpp:164-175 @ 3944d59, BSD-2-Clause-Patent).
constexpr unsigned kSoftHeavyDecoderSlots = 2u;
constexpr unsigned kHardHeavyDecoderSlots = 3u;
constexpr unsigned kSoftLightDecoderSlots = 5u;
constexpr unsigned kHardLightDecoderSlots = 6u;
constexpr uint64_t kLightSessionPixelBudget = 12000000ull; // 12 Mpx
constexpr unsigned kMaxDecoderSlots = kHardLightDecoderSlots;
constexpr uint64_t kEvictIdleUs = 500000ull; // 500 ms idle-drained threshold (matches QcomIris EvictIdleMs)

inline void sessionLimits(uint64_t activePixels, bool anyTenBit, unsigned &softCap, unsigned &hardCap) {
  const bool light = !anyTenBit && activePixels <= kLightSessionPixelBudget;
  softCap = light ? kSoftLightDecoderSlots : kSoftHeavyDecoderSlots;
  hardCap = light ? kHardLightDecoderSlots : kHardHeavyDecoderSlots;
}

struct SessionBudgetReq {
  uint32_t width = 0, height = 0, codedW = 0, codedH = 0;
  uint32_t wiredBytes = 0, arenaBytes = 0, zcSlotStride = 0;
  bool tenBit = false, is4K = false, is8K = false, directOutput = true;
};

enum class AdmitError : int {
  Ok = 0,
  OverBudget = -12910,
  Busy = -16,
  Quarantined = -12910,
  InvalidArg = -22,
};

// A session outlives its native slot. The VT session owns this storage, so
// recycling a slot or wrapping the 16-bit wire serial cannot lose the result.
// The native operation lock serializes eviction with poll/cancel/close. Both
// transitions also take the scheduler lock, the only lock needed by admission.
struct DecoderLease {
  enum Phase : uint8_t { Live, Evicting, Retired, Consumed };
  uint32_t sid = 0;
  Phase phase = Live;
  int closeResult = 0;
  // A consumed wire ID does not prove that its DMA mappings can be released.
  bool pinned = false;
  void *joined = nullptr;
  void (*dispose)(void *) = nullptr;
  DecoderLease *next = nullptr;

  bool owns(uint32_t id) const { return id && sid == id && phase == Live; }
  bool retired(uint32_t id) const { return id && sid == id && phase == Retired; }
  int consume(uint32_t id) {
    if (!retired(id)) return -22;
    phase = Consumed;
    return closeResult;
  }
};

// Intrusive, allocation-free handoff. A lease is linked only after the
// worker has joined AND hardware detach is confirmed. Save next before the
// callback, which destroys the session containing this lease.
struct DetachedDecoders {
  DecoderLease *head = nullptr;
  void afterDetach(DecoderLease *owner) {
    if (!owner || !owner->dispose) return;
    owner->next = head;
    head = owner;
  }
  DecoderLease *take() { auto *list = head; head = nullptr; return list; }
  static void release(DecoderLease *list) {
    while (list) {
      auto *next = list->next;
      list->dispose(list->joined);
      list = next;
    }
  }
};

struct SlotState {
  DecoderLease *idleOwner = nullptr; // borrowed only until activity, close or the eviction claim
  Owner::Phase phase = Owner::Idle;
  uint32_t sid = 0, width = 0, height = 0;
  uint64_t pixels = 0;
  uint32_t wiredBytes = 0, arenaBase = 0, arenaBytes = 0;
  uint32_t zcBase = 0, zcStride = 0, zcBytes = 0;
  bool tenBit = false, is4K = false, is8K = false, idleDrained = false, directOutput = false;
  uint64_t lastActivityUs = 0;
};

struct SessionScheduler {
  SlotState slots[kMaxDecoderSlots] = {};
  Owner encoder;
  uint32_t sessionSerial = 0;
  bool quarantined = false;

  uint32_t arenaPoolBase = 0x80400000u;
  uint32_t arenaPoolBytes = 1280u * 1024u * 1024u;
  uint32_t zcLowBase = 0x28000000u;
  uint32_t zcLowEnd = 0x7f800000u;
  uint32_t maxWiredBytes = 896u * 1024u * 1024u;
  uint64_t maxPixels = 13500000ull;

  bool isQuarantined() const { return quarantined; }
  void quarantine() { quarantined = true; }
  unsigned poisonedDecoderCount() const {
    unsigned n = 0;
    for (const auto &s : slots)
      if (s.phase == Owner::Poisoned) ++n;
    return n;
  }
  unsigned liveDecoderCount() const {
    unsigned n = 0;
    for (const auto &s : slots)
      if (s.phase == Owner::Reserved || s.phase == Owner::Running || s.phase == Owner::Closing) ++n;
    return n;
  }
  bool canRecoverQuarantine() const {
    return quarantined && liveDecoderCount() == 0u &&
           (encoder.phase == Owner::Idle || encoder.phase == Owner::Poisoned);
  }
  // Clear quarantine and poisoned slots ONLY after hardware quiesce, SMMU detach, and power-off are confirmed.
  bool recoverFromQuarantine(bool hwQuiescedAndDetached) {
    if (!hwQuiescedAndDetached || !canRecoverQuarantine()) return false;
    for (auto &s : slots)
      if (s.phase == Owner::Poisoned) s = SlotState{};
    if (encoder.phase == Owner::Poisoned) {
      encoder.phase = Owner::Idle;
      encoder.id = 0;
    }
    quarantined = false;
    return true;
  }

  unsigned activeDecoderCount() const {
    unsigned n = 0;
    for (const auto &s : slots)
      if (s.phase != Owner::Idle) ++n;
    return n;
  }
  unsigned active4KCount() const {
    unsigned n = 0;
    for (const auto &s : slots)
      if (s.phase != Owner::Idle && s.is4K) ++n;
    return n;
  }
  bool has8K() const {
    for (const auto &s : slots)
      if (s.phase != Owner::Idle && s.is8K) return true;
    return false;
  }
  uint64_t activePixels() const {
    uint64_t px = 0;
    for (const auto &s : slots)
      if (s.phase != Owner::Idle) px += s.pixels;
    return px;
  }
  uint64_t activeWiredBytes() const {
    uint64_t w = 0;
    for (const auto &s : slots)
      if (s.phase != Owner::Idle) w += s.wiredBytes;
    return w;
  }
  int findSlot(uint32_t sid) const {
    if (!sid) return -1;
    for (unsigned i = 0; i < kMaxDecoderSlots; ++i)
      if (slots[i].sid == sid && (slots[i].phase == Owner::Reserved || slots[i].phase == Owner::Running))
        return int(i);
    return -1;
  }
  bool owns(uint32_t sid) const { return findSlot(sid) >= 0; }

  bool allocArenaSlice(uint32_t bytes, uint32_t &outBase, uint32_t ignoreMask) const {
    if (!bytes || (bytes & 0x1fffffu) != 0 || bytes > arenaPoolBytes) return false;
    uint64_t cursor = arenaPoolBase;
    const uint64_t poolEnd = uint64_t(arenaPoolBase) + uint64_t(arenaPoolBytes);
    for (;;) {
      if (cursor + bytes > poolEnd) return false;
      bool overlap = false;
      uint64_t nextCursor = cursor;
      for (unsigned i = 0; i < kMaxDecoderSlots; ++i) {
        if ((ignoreMask & (1u << i)) || slots[i].phase == Owner::Idle || !slots[i].arenaBytes) continue;
        const uint64_t sStart = slots[i].arenaBase;
        const uint64_t sEnd = sStart + slots[i].arenaBytes;
        if (cursor < sEnd && cursor + bytes > sStart) {
          overlap = true;
          const uint64_t alignedEnd = (sEnd + 0x1fffffull) & ~0x1fffffull;
          if (alignedEnd > nextCursor) nextCursor = alignedEnd;
        }
      }
      if (!overlap) {
        outBase = uint32_t(cursor);
        return true;
      }
      if (nextCursor <= cursor) return false;
      cursor = nextCursor;
    }
  }
  bool allocArenaSlice(uint32_t bytes, uint32_t &outBase, int ignoreSlot = -1) const {
    return allocArenaSlice(bytes, outBase, (ignoreSlot >= 0 && ignoreSlot < int(kMaxDecoderSlots)) ? (1u << ignoreSlot) : 0u);
  }

  bool allocZcWindow(uint32_t bytes, uint32_t &outBase, uint32_t ignoreMask) const {
    if (!bytes) return false;
    uint64_t cursor = zcLowBase;
    const uint64_t poolEnd = zcLowEnd;
    for (;;) {
      if (cursor + bytes > poolEnd) return false;
      bool overlap = false;
      uint64_t nextCursor = cursor;
      for (unsigned i = 0; i < kMaxDecoderSlots; ++i) {
        if ((ignoreMask & (1u << i)) || slots[i].phase == Owner::Idle || !slots[i].zcBytes) continue;
        const uint64_t sStart = slots[i].zcBase;
        const uint64_t sEnd = sStart + slots[i].zcBytes;
        if (cursor < sEnd && cursor + bytes > sStart) {
          overlap = true;
          const uint64_t alignedEnd = (sEnd + 0x1fffffull) & ~0x1fffffull;
          if (alignedEnd > nextCursor) nextCursor = alignedEnd;
        }
      }
      if (!overlap) {
        outBase = uint32_t(cursor);
        return true;
      }
      if (nextCursor <= cursor) return false;
      cursor = nextCursor;
    }
  }
  bool allocZcWindow(uint32_t bytes, uint32_t &outBase, int ignoreSlot = -1) const {
    return allocZcWindow(bytes, outBase, (ignoreSlot >= 0 && ignoreSlot < int(kMaxDecoderSlots)) ? (1u << ignoreSlot) : 0u);
  }

  AdmitError canAdmitIgnoringMask(const SessionBudgetReq &req, uint32_t ignoreMask,
                                  unsigned *outSlot, uint32_t *outArenaBase, uint32_t *outZcBase) const {
    if (quarantined) return AdmitError::Quarantined;
    if (!req.width || !req.height || !req.arenaBytes || !req.wiredBytes) return AdmitError::InvalidArg;
    if (encoder.phase != Owner::Idle) return AdmitError::OverBudget;

    unsigned activeCount = 0, active4K = 0;
    bool active8K = false, activeTenBit = false;
    uint64_t usedPixels = 0, usedWired = 0;
    int freeIdx = -1;
    for (unsigned i = 0; i < kMaxDecoderSlots; ++i) {
      if ((ignoreMask & (1u << i)) || slots[i].phase == Owner::Idle) {
        if (freeIdx < 0) freeIdx = int(i);
        continue;
      }
      ++activeCount;
      if (slots[i].is4K) ++active4K;
      if (slots[i].is8K) active8K = true;
      if (slots[i].tenBit) activeTenBit = true;
      usedPixels += slots[i].pixels;
      usedWired += slots[i].wiredBytes;
    }
    if (freeIdx < 0) return AdmitError::OverBudget;
    if (active8K || (req.is8K && activeCount > 0u)) return AdmitError::OverBudget;
    if (!req.is8K) {
      if (req.is4K && active4K >= 1u) return AdmitError::OverBudget;
      const uint64_t reqPixels = uint64_t(req.width) * uint64_t(req.height);
      const uint64_t nextPixels = usedPixels + reqPixels;
      unsigned softCap = 0u, hardCap = 0u;
      sessionLimits(nextPixels, activeTenBit || req.tenBit, softCap, hardCap);
      (void)softCap;
      if (activeCount >= hardCap) return AdmitError::OverBudget;
      if (nextPixels > maxPixels) return AdmitError::OverBudget;
      if (usedWired + req.wiredBytes > maxWiredBytes) return AdmitError::OverBudget;
    } else {
      if (req.wiredBytes > 1280u * 1024u * 1024u) return AdmitError::OverBudget;
    }

    uint32_t aBase = 0, zBase = 0;
    if (!allocArenaSlice(req.arenaBytes, aBase, ignoreMask)) return AdmitError::OverBudget;
    if (req.directOutput) {
      if (req.is8K) {
        zBase = zcLowBase; // 8K uses exclusive dual-window [0x28000000, ...) + [0xd2000000, ...)
      } else {
        if (zcLowEnd < zcLowBase) return AdmitError::OverBudget;
        const uint64_t zBytes64 = uint64_t(ZcSlots) * uint64_t(req.zcSlotStride);
        if (zBytes64 > uint64_t(zcLowEnd - zcLowBase)) return AdmitError::OverBudget;
        if (!allocZcWindow(uint32_t(zBytes64), zBase, ignoreMask)) return AdmitError::OverBudget;
      }
    }
    if (outSlot) *outSlot = unsigned(freeIdx);
    if (outArenaBase) *outArenaBase = aBase;
    if (outZcBase) *outZcBase = zBase;
    return AdmitError::Ok;
  }

  AdmitError canAdmitIgnoring(const SessionBudgetReq &req, int ignoreSlot,
                              unsigned *outSlot, uint32_t *outArenaBase, uint32_t *outZcBase) const {
    const uint32_t mask = (ignoreSlot >= 0 && ignoreSlot < int(kMaxDecoderSlots)) ? (1u << ignoreSlot) : 0u;
    return canAdmitIgnoringMask(req, mask, outSlot, outArenaBase, outZcBase);
  }

  AdmitError canAdmit(const SessionBudgetReq &req, unsigned *outSlot, uint32_t *outArenaBase, uint32_t *outZcBase) const {
    return canAdmitIgnoring(req, -1, outSlot, outArenaBase, outZcBase);
  }

  AdmitError admit(const SessionBudgetReq &req, uint64_t nowUs, uint32_t *outSid, unsigned *outSlot = nullptr) {
    if (!outSid) return AdmitError::InvalidArg;
    unsigned slot = 0;
    uint32_t aBase = 0, zBase = 0;
    const AdmitError err = canAdmit(req, &slot, &aBase, &zBase);
    if (err != AdmitError::Ok) return err;
    uint32_t nextSerial = sessionSerial;
    // A long-lived decoder may still be active when the wire serial wraps.
    // At most kMaxDecoderSlots IDs can be occupied.
    for (unsigned n = 0; n <= kMaxDecoderSlots; ++n) {
      nextSerial = (nextSerial + 1u) & 0xffffu;
      if (!nextSerial) nextSerial = 1u;
      bool taken = false;
      for (const auto &live : slots) taken |= live.sid == (0x56360000u | nextSerial);
      if (!taken) break;
    }
    sessionSerial = nextSerial;
    const uint32_t sid = 0x56360000u | nextSerial;
    SlotState &s = slots[slot];
    s = SlotState{};
    s.phase = Owner::Reserved;
    s.sid = sid;
    s.width = req.width;
    s.height = req.height;
    s.pixels = uint64_t(req.width) * uint64_t(req.height);
    s.wiredBytes = req.wiredBytes;
    s.arenaBase = aBase;
    s.arenaBytes = req.arenaBytes;
    s.zcBase = zBase;
    s.zcStride = req.zcSlotStride;
    s.zcBytes = (req.directOutput && !req.is8K) ? (ZcSlots * req.zcSlotStride) : 0u;
    s.directOutput = req.directOutput;
    s.tenBit = req.tenBit;
    s.is4K = req.is4K;
    s.is8K = req.is8K;
    s.idleDrained = false;
    s.lastActivityUs = nowUs;
    *outSid = sid;
    if (outSlot) *outSlot = slot;
    return AdmitError::Ok;
  }

  bool findEvictPlan(const SessionBudgetReq &req, uint64_t nowUs,
                     uint32_t outSids[kMaxDecoderSlots], unsigned outSlots[kMaxDecoderSlots],
                     unsigned *outCount, uint32_t skipMask = 0u) const {
    if (outCount) *outCount = 0;
    if (quarantined) return false;
    unsigned order[kMaxDecoderSlots] = {};
    unsigned n = 0;
    for (unsigned i = 0; i < kMaxDecoderSlots; ++i) {
      if (skipMask & (1u << i)) continue;
      const SlotState &s = slots[i];
      if (s.phase != Owner::Running || !s.idleDrained) continue;
      if (nowUs < s.lastActivityUs || (nowUs - s.lastActivityUs) < kEvictIdleUs) continue;
      order[n++] = i;
    }
    // Sort oldest idle-drained first (insertion sort, at most kMaxDecoderSlots elements).
    for (unsigned i = 1; i < n; ++i) {
      const unsigned key = order[i];
      unsigned j = i;
      while (j > 0 && slots[order[j - 1]].lastActivityUs > slots[key].lastActivityUs) {
        order[j] = order[j - 1];
        --j;
      }
      order[j] = key;
    }
    uint32_t ignoreMask = 0;
    unsigned chosen = 0;
    for (unsigned i = 0; i < n; ++i) {
      const unsigned slot = order[i];
      ignoreMask |= (1u << slot);
      if (outSids) outSids[chosen] = slots[slot].sid;
      if (outSlots) outSlots[chosen] = slot;
      ++chosen;
      if (canAdmitIgnoringMask(req, ignoreMask, nullptr, nullptr, nullptr) == AdmitError::Ok) {
        if (outCount) *outCount = chosen;
        return true;
      }
    }
    return false;
  }

  bool needsSoftEviction(const SessionBudgetReq &req) const {
    if (quarantined || req.is8K) return false;
    unsigned activeCount = 0;
    bool anyTenBit = req.tenBit;
    uint64_t totalPixels = uint64_t(req.width) * uint64_t(req.height);
    for (unsigned i = 0; i < kMaxDecoderSlots; ++i) {
      if (slots[i].phase == Owner::Idle) continue;
      ++activeCount;
      if (slots[i].tenBit) anyTenBit = true;
      totalPixels += slots[i].pixels;
    }
    unsigned softCap = 0u, hardCap = 0u;
    sessionLimits(totalPixels, anyTenBit, softCap, hardCap);
    (void)hardCap;
    return activeCount >= softCap;
  }

  bool findSoftEvictVictim(const SessionBudgetReq &req, uint64_t nowUs,
                           uint32_t *outVictimSid, unsigned *outVictimSlot,
                           uint32_t skipMask = 0u) const {
    if (!needsSoftEviction(req)) return false;
    return findEvictVictim(req, nowUs, outVictimSid, outVictimSlot, skipMask);
  }

  bool findEvictVictim(const SessionBudgetReq &req, uint64_t nowUs,
                       uint32_t *outVictimSid, unsigned *outVictimSlot,
                       uint32_t skipMask = 0u) const {
    if (quarantined) return false;
    int best = -1;
    uint64_t oldest = UINT64_MAX;
    for (unsigned i = 0; i < kMaxDecoderSlots; ++i) {
      if (skipMask & (1u << i)) continue;
      const SlotState &s = slots[i];
      if (s.phase != Owner::Running || !s.idleDrained) continue;
      if (nowUs < s.lastActivityUs || (nowUs - s.lastActivityUs) < kEvictIdleUs) continue;
      if (canAdmitIgnoring(req, int(i), nullptr, nullptr, nullptr) != AdmitError::Ok) continue;
      if (s.lastActivityUs < oldest) {
        oldest = s.lastActivityUs;
        best = int(i);
      }
    }
    if (best < 0) return false;
    if (outVictimSid) *outVictimSid = slots[best].sid;
    if (outVictimSlot) *outVictimSlot = unsigned(best);
    return true;
  }

  bool start(uint32_t sid) {
    const int idx = findSlot(sid);
    if (idx < 0 || slots[idx].phase != Owner::Reserved) return false;
    slots[idx].phase = Owner::Running;
    return true;
  }
  void touch(uint32_t sid, uint64_t nowUs, bool idleDrained) {
    const int idx = findSlot(sid);
    if (idx < 0) return;
    // The VT worker reports an idle-drained state on every polling pass. Keep
    // the start of that idle interval so repeated probes do not starve LRU.
    // Real activity resets the age, and the next idle transition starts a new one.
    if (!idleDrained || !slots[idx].idleDrained) slots[idx].lastActivityUs = nowUs;
    slots[idx].idleDrained = idleDrained;
    if (!idleDrained) slots[idx].idleOwner = nullptr;
  }
  bool workerActivity(uint32_t sid, DecoderLease &owner, uint64_t nowUs, bool idle) {
    if (!owner.owns(sid)) return false;
    const int i = findSlot(sid);
    if (i < 0) return false;
    SlotState &slot = slots[i];
    if (slot.idleOwner && slot.idleOwner != &owner) return false;
    touch(sid, nowUs, idle);
    if (idle) slot.idleOwner = &owner;
    return true;
  }
  DecoderLease *claimEviction(unsigned index, uint32_t sid, uint64_t nowUs, bool busy) {
    if (index >= kMaxDecoderSlots || busy || quarantined) return nullptr;
    SlotState &slot = slots[index];
    auto *lease = slot.idleOwner;
    if (slot.phase != Owner::Running || slot.sid != sid || !slot.idleDrained ||
        !lease || !lease->owns(sid) || nowUs < slot.lastActivityUs ||
        nowUs - slot.lastActivityUs < kEvictIdleUs) return nullptr;
    // Leave the native slot running until closing() can inspect its loans.
    // No new VT work may be accepted between this check and STOP/CLOSE.
    lease->phase = DecoderLease::Evicting;
    slot.idleOwner = nullptr;
    slot.idleDrained = false;
    return lease;
  }
  void finishEviction(DecoderLease &lease, int status) {
    if (lease.phase != DecoderLease::Evicting) return;
    // A busy close left ownership intact. The worker may resume, but
    // must report a new drained interval before another eviction.
    const int idx = findSlot(lease.sid);
    if (status && idx >= 0 && slots[idx].phase == Owner::Running) {
      lease.phase = DecoderLease::Live;
      return;
    }
    lease.closeResult = status;
    lease.phase = DecoderLease::Retired;
  }
  void updateWired(uint32_t sid, uint32_t wiredBytes) {
    const int idx = findSlot(sid);
    if (idx < 0) return;
    slots[idx].wiredBytes = wiredBytes;
  }
  int closing(uint32_t sid, bool loans, unsigned *outSlot = nullptr) {
    const int idx = findSlot(sid);
    if (idx < 0) return -22;
    slots[idx].idleOwner = nullptr;
    slots[idx].idleDrained = false;
    if (loans) return -16;
    slots[idx].phase = Owner::Closing;
    if (outSlot) *outSlot = unsigned(idx);
    return 0;
  }
  void closed(unsigned slot, bool held) {
    if (slot >= kMaxDecoderSlots || slots[slot].phase != Owner::Closing) return;
    if (held) {
      slots[slot].phase = Owner::Poisoned;
      slots[slot].sid = 0;
      quarantined = true;
    } else {
      slots[slot] = SlotState{};
    }
  }

  // The caller joined the last worker and matched its pinned native
  // owner. No loan is being acknowledged here. Keep the entire backing
  // until quarantine recovery proves that no DMA can reach the mappings.
  bool quarantineJoined(unsigned slot, DecoderLease &owner) {
    if (slot >= kMaxDecoderSlots || !owner.pinned || !owner.owns(slots[slot].sid) ||
        slots[slot].phase != Owner::Running) return false;
    slots[slot].idleOwner = nullptr;
    slots[slot].idleDrained = false;
    slots[slot].phase = Owner::Closing;
    closed(slot, true);
    owner.phase = DecoderLease::Consumed;
    return true;
  }

  int acquireEncoder(uint32_t *sid) {
    if (!sid) return -22;
    if (quarantined || activeDecoderCount() > 0u) return int(AdmitError::OverBudget);
    return encoder.acquire(sid);
  }
  bool startEncoder(uint32_t sid) { return encoder.start(sid); }
  int closingEncoder(uint32_t sid, bool loans) { return encoder.closing(sid, loans); }
  void closedEncoder(bool held) {
    encoder.closed(held);
    if (held) quarantined = true;
  }
};
} }
