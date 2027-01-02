/* SPDX-License-Identifier: MIT */
/* Pure suspend/resume gate policy for AGXDeviceUserClient calls and the GPU mailbox poller.
 * Kept kernel-header-free for host unit testing.
 *
 * Wake-race contract:
 *   MuyuGpu and NativeGopDisplay register as independent siblings in IOPM; on wake,
 *   powerd -> WindowServer can enter SLCADisplay::render_update() while MuyuGpu's async
 *   muyuGpuPmWork() is still resuming (gSuspendPaused == 1, gSuspendFailed == 0).
 *   Direct user-client calls (BoMap/Submit/WaitFence/GetTimestamp/BoFree/CloseQueue)
 *   MUST wait boundedly for gSuspendPaused to clear instead of immediately returning
 *   kIOReturnNotReady, while immediately failing on permanent gSuspendFailed == 1.
 *   Mailbox poller calls that have already entered tickGuard MUST NOT wait (so
 *   pmStopTimers() can never time out waiting for gMailboxInTick == 0). */
#pragma once

#include <stdint.h>

#include "NativeAdrenoABI.h"

namespace native_adreno_suspend_gate {

constexpr uint32_t kResumeWaitBudgetMs = 5000u;  // Matches MuyuGpu::kMuyuGpuPmBudgetUs (5 s)

inline constexpr bool isSubmitMethod(uint32_t method)
{
    return method == NativeAdrenoMethodSubmit ||
           method == NativeAdrenoMethodSubmitManifest ||
           method == NativeAdrenoMethodSubmitManifestFlex;
}

inline constexpr bool isSuspendBlockedMethod(uint32_t method)
{
    return isSubmitMethod(method) ||
           method == NativeAdrenoMethodBoMap ||
           method == NativeAdrenoMethodBoFree ||
           method == NativeAdrenoMethodCloseQueue ||
           method == NativeAdrenoMethodWaitFence ||
           method == NativeAdrenoMethodGetTimestamp;
}

inline constexpr bool allowBackgroundHwTouch(bool suspendPaused, bool suspendFailed)
{
    return !suspendPaused && !suspendFailed;
}

template <typename RetireFn, typename KickFn>
inline bool runFenceTimeoutLocked(bool suspendPaused,
                                  bool suspendFailed,
                                  bool retireInFlight,
                                  RetireFn &&retireFn,
                                  KickFn &&kickFn)
{
    if (!allowBackgroundHwTouch(suspendPaused, suspendFailed)) return false;
    if (!retireInFlight) retireFn();
    kickFn();
    return true;
}

enum class Action : uint8_t {
    Proceed = 0,
    Wait = 1,
    FailNotReady = 2,
};

inline constexpr Action decide(bool paused, bool failed, bool allowWait)
{
    if (failed) return Action::FailNotReady;
    if (!paused) return Action::Proceed;
    return allowWait ? Action::Wait : Action::FailNotReady;
}

enum class MailboxWait : uint8_t {
    None = 0,
    WaitMailbox = 1,
    WaitSuspend = 2,
};

// Pre-tick wait decision for nativeAdrenoMailboxPoller (called with gMailboxInTick == 0).
// Covers both explicit mailbox pause (gMailboxPaused) and the brief wake gap between
// startTimers() clearing gMailboxPaused and setPaused(false) clearing gSuspendPaused.
inline constexpr MailboxWait mailboxPreTickWait(bool mailboxPaused, bool suspendPaused, bool suspendFailed)
{
    if (mailboxPaused) return MailboxWait::WaitMailbox;
    if (suspendPaused && !suspendFailed) return MailboxWait::WaitSuspend;
    return MailboxWait::None;
}

}  // namespace native_adreno_suspend_gate
