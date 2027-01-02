// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang. A loan's budget starts BEFORE changing roles.
#pragma once
#include <stdint.h>
#include "UsbHostHw.h"
namespace pianousbhost {
enum class LoanPhase:uint8_t { idle, starting, host, returning, device, held };
enum class LoanEnd:uint8_t { none, timeout, unplug, role, relay, failure, overcurrent, smmuFault, suspend, release, retrain };
inline LoanEnd loanFault(uint32_t status, uint32_t ports, bool readable, uint32_t faults)
{
  if (!readable || faults) return LoanEnd::smmuFault;
  if (ports & (kPortOcc | kPortOca)) return LoanEnd::overcurrent;
  return status & (kUsbStsHse | kUsbStsHce | kUsbStsHalted | kUsbStsCnr) ? LoanEnd::failure : LoanEnd::none;
}
inline bool loanMustDefer(LoanEnd reason, bool media)
{
  return media && (reason == LoanEnd::timeout || reason == LoanEnd::release ||
                   reason == LoanEnd::suspend || reason == LoanEnd::retrain);
}
struct ControllerLoan {
  LoanPhase phase=LoanPhase::idle;
  uint64_t deadline=0;
  LoanEnd endReason=LoanEnd::none;
  bool diagnostic=false,sawDevice=false,latched=false;
  bool begin(uint64_t now,uint32_t budgetMs,bool test) {
    if((test && (!budgetMs || budgetMs>3600000)) || latched || (phase!=LoanPhase::idle && phase!=LoanPhase::device))return false;
    diagnostic=test;deadline=test ? now+budgetMs : 0;endReason=LoanEnd::none;sawDevice=false;latched=true;phase=LoanPhase::starting;return true;
  }
  void started() {if(phase==LoanPhase::starting)phase=LoanPhase::host;}
  LoanEnd end(uint64_t now,bool relay,bool connected,bool hostRole,bool devicePresent) {
    if(phase!=LoanPhase::starting && phase!=LoanPhase::host)return LoanEnd::none;
    LoanEnd e=LoanEnd::none;
    if(deadline && now>=deadline)e=LoanEnd::timeout;
    else if(!relay && !diagnostic)e=LoanEnd::relay;
    else if(diagnostic) {if(devicePresent)sawDevice=true;e=sawDevice&&!devicePresent?LoanEnd::unplug:LoanEnd::none;}
    else if(!connected)e=LoanEnd::unplug;
    else if(!hostRole)e=LoanEnd::role;
    if(e!=LoanEnd::none)endReason=e;
    return e;
  }
  bool returning() {
    if(phase!=LoanPhase::starting && phase!=LoanPhase::host)return false;
    phase=LoanPhase::returning;return true;
  }
  void returned(bool stopped,bool deviceRole,bool reclaimed) {
    phase=stopped&&deviceRole&&reclaimed?LoanPhase::device:LoanPhase::held;deadline=0;
    if(phase==LoanPhase::device && endReason==LoanEnd::role)latched=false;
  }
  void disconnected() {if(phase==LoanPhase::device || phase==LoanPhase::idle)latched=false;}
};
inline const char *loanEndName(LoanEnd e) {
  switch(e) {
    case LoanEnd::overcurrent:return "overcurrent";
    case LoanEnd::smmuFault:return "smmu";
    case LoanEnd::release:return "release";
    case LoanEnd::suspend:return "suspend";
    case LoanEnd::retrain:return "retrain";
    case LoanEnd::timeout:return "deadline";case LoanEnd::unplug:return "unplug";
    case LoanEnd::role:return "role";case LoanEnd::relay:return "relay";case LoanEnd::failure:return "failure";default:return "none";}
}
// Whether a loan's end bars its connection from another loan until the partner goes away (RoleSwitch::failedThisConnection):
// an unplug is the partner gone, and a data-role swap may swap back on the same connection (ucsi.c ucsi_partner_change).
inline bool loanEndBars(LoanEnd e) { return e != LoanEnd::unplug && e != LoanEnd::role; }

// Lifecycle state for asynchronous AppleUSBXHCI nub termination (XNU bounds synchronous terminate at 15 s).
// Distinguishes in-flight thread execution from failed terminate() or failed kernel_thread_start() so appleGone()
// can perform bounded retries and safe fallback detach instead of permanently wedging host mode.
enum class AppleTermState : uint32_t {
  idle = 0,
  running = 1,
  doneOk = 2,
  doneFail = 3,
  spawnFailed = 4,
};

enum class AppleGoneAction : uint8_t {
  alreadyGone,
  wait,
  releaseClean,
  retrySpawn,
  forceDetach,
};

struct AppleTeardown {
  static constexpr uint32_t kMaxRetries = 3u;
  volatile uint32_t state = static_cast<uint32_t>(AppleTermState::idle);
  uint32_t retries = 0u;

  AppleTermState load() const
  {
    return static_cast<AppleTermState>(__atomic_load_n(&state, __ATOMIC_ACQUIRE));
  }
  void store(AppleTermState s)
  {
    __atomic_store_n(&state, static_cast<uint32_t>(s), __ATOMIC_RELEASE);
  }
  void reset()
  {
    retries = 0u;
    store(AppleTermState::idle);
  }
  void beginSpawn(bool isRetry)
  {
    if (!isRetry) retries = 0u;
    else ++retries;
    store(AppleTermState::running);
  }
  void onSpawnFailed() { store(AppleTermState::spawnFailed); }
  void onThreadDone(bool ok)
  {
    store(ok ? AppleTermState::doneOk : AppleTermState::doneFail);
  }

  AppleGoneAction evaluate(bool hasNub, bool nubAlreadyDetached, bool allowRetry) const
  {
    if (!hasNub) return AppleGoneAction::alreadyGone;
    const AppleTermState st = load();
    if (st == AppleTermState::doneOk) return AppleGoneAction::releaseClean;
    if (st == AppleTermState::running) return AppleGoneAction::wait;
    // st is idle, doneFail, or spawnFailed: no terminate thread is currently running.
    if (nubAlreadyDetached) return AppleGoneAction::releaseClean;
    if (!allowRetry) return AppleGoneAction::wait;
    if (retries < kMaxRetries) return AppleGoneAction::retrySpawn;
    return AppleGoneAction::forceDetach;
  }
};

// appleDown() safety invariant: xhciStop() MUST succeed even when allowSlowTeardown=true so hostEnd()
// never touches an unstopped controller or hands it back to PianoDwc3.
inline bool appleDownSafe(bool nubClosed, bool terminated, bool allowSlowTeardown, bool xhciStopped)
{
  if (!nubClosed) return false;
  if (!allowSlowTeardown && !terminated) return false;
  return xhciStopped;
}

// Unplug reclaim guard: never issue dwc3Ask(kAskReclaim) unless gReturnSafe confirmed the core is stopped.
inline bool canRetryUnplugReclaim(bool reclaimPending, bool liveActive, bool returnSafe)
{
  return reclaimPending && !liveActive && returnSafe;
}
} // namespace pianousbhost
