// SPDX-License-Identifier: BSD-2-Clause-Patent
// MuyuThermal input boost. Called on the HID reporting thread with no spin lock held.
// Service lookup and callbacks run on a preallocated thread call, never on the IRQ thread.
#ifndef PIANO_PERF_INPUT_H
#define PIANO_PERF_INPUT_H
#include <IOKit/IOService.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>

namespace pianoperf {

enum Source : uint32_t { kTouch = 1, kKeyboard = 2, kPointer = 3, kButtons = 4 };

// A/B boots can start with the policy off and enable it through the sysctl.
// Do not add another service lookup to ordinary boots.
inline bool idleRefreshRequested()
{
  uint32_t mode = 0, dynamicIdle = 0;
  PE_parse_boot_argn("piano-dpu-idle-refresh", &mode, sizeof(mode));
  PE_parse_boot_argn("piano-dpu-dyn-idle", &dynamicIdle, sizeof(dynamicIdle));
  return mode || dynamicIdle;
}

class InputNotifier {
 public:
  static constexpr uint64_t kMinGapNs = 8000000ull;    // 8 ms: one event per frame at 120 Hz is plenty
  static constexpr uint64_t kRetryNs = 1000000000ull;  // a missing MuyuThermal is looked up again after 1 s

  // Prepare before enabling producers. Quiesce all producers before finish().
  bool prepare(bool displayInput = true)
  {
    notifyDisplay_ = displayInput && idleRefreshRequested();
    if (!call_) call_ = thread_call_allocate_with_options(dispatch, this, THREAD_CALL_PRIORITY_KERNEL,
                                                          THREAD_CALL_OPTIONS_ONCE);
    return call_ != nullptr;
  }
  void finish()
  {
    if (call_) {
      thread_call_cancel_wait(call_);
      thread_call_free(call_);
      call_ = nullptr;
    }
    OSSafeReleaseNULL(svc_);
    OSSafeReleaseNULL(sym_);
    OSSafeReleaseNULL(dpu_);
    OSSafeReleaseNULL(touch_);
  }
  void notify(uint32_t source)
  {
    if (!call_ || source < kTouch || source > kButtons) return;
    const uint64_t now = nowNs();
    uint64_t last = __atomic_load_n(&lastNs_, __ATOMIC_RELAXED);
    if (last && (now <= last || now - last < kMinGapNs)) return;
    if (!__atomic_compare_exchange_n(&lastNs_, &last, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    __atomic_store_n(&pending_, source, __ATOMIC_RELEASE);
    thread_call_enter(call_);
  }
  uint32_t sent() const { return __atomic_load_n(&sent_, __ATOMIC_RELAXED); }

 private:
  static void dispatch(thread_call_param_t arg, thread_call_param_t)
  {
    auto *self = static_cast<InputNotifier *>(arg);
    self->deliver(__atomic_load_n(&self->pending_, __ATOMIC_ACQUIRE));
  }
  void deliver(uint32_t source)
  {
    const uint64_t now = nowNs();
    // Restore refresh even if thermal boost is unavailable. This runs on
    // the preallocated thread call, never on the HID / IRQ producer.
    if (notifyDisplay_) {
      if (dpu_ && dpu_->isInactive()) OSSafeReleaseNULL(dpu_);
      if (!dpu_ && (!dpuLookupNs_ || now - dpuLookupNs_ >= kRetryNs)) {
        dpuLookupNs_ = now;
        dpu_ = lookup("PianoDpu");
      }
      if (dpu_ && !touch_) touch_ = OSSymbol::withCStringNoCopy("PianoDpuTouch");
      if (dpu_ && touch_) dpu_->callPlatformFunction(touch_, false, nullptr, nullptr, nullptr, nullptr);
    }
    if (!svc_ || svc_->isInactive()) {
      if (lookupNs_ && now - lookupNs_ < kRetryNs) return;
      lookupNs_ = now;
      OSSafeReleaseNULL(svc_);
      svc_ = lookup("MuyuThermal");
      if (!svc_) return;
    }
    if (!sym_) sym_ = OSSymbol::withCStringNoCopy("piano-perf-input");
    if (sym_ && svc_->callPlatformFunction(sym_, false, reinterpret_cast<void *>(uintptr_t(source)),
                                          nullptr, nullptr, nullptr) == kIOReturnSuccess)
      __atomic_add_fetch(&sent_, 1u, __ATOMIC_RELAXED);
  }
  thread_call_t call_ = nullptr;
  uint32_t pending_ = 0;
  static uint64_t nowNs()
  {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
  }
  static IOService *lookup(const char *name)
  {
    OSDictionary *match = IOService::serviceMatching(name);
    IOService *s = match ? IOService::copyMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    return s;   // retained until inactive or finish()
  }
  bool notifyDisplay_ = false;
  IOService *dpu_ = nullptr;
  const OSSymbol *touch_ = nullptr;
  uint64_t dpuLookupNs_ = 0;
  IOService *svc_ = nullptr;
  const OSSymbol *sym_ = nullptr;
  uint64_t lastNs_ = 0, lookupNs_ = 0;
  uint32_t sent_ = 0;
};

}  // namespace pianoperf

#endif
