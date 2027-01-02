// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-Copy Direct Output policy, state transitions, and fallback accounting.
#pragma once
#include <stdint.h>

namespace pianovideo {
namespace direct {

enum class Policy : uint8_t { Off = 0, Auto = 1, DirectOnly = 2 };
enum class Mode : uint8_t { Disabled = 0, Probing = 1, Direct = 2, FallbackCopy = 3 };

enum class RejectReason : uint8_t {
  None = 0,
  PolicyOff,
  CropNonZero,
  BadFormat,
  BadPlanes,
  BadAddrFormat,
  OffsetNotAligned4K,
  StrideMismatch,
  UvOffsetMismatch,
  SizeTooSmall,
  DeviceLockFailed,
  SmmuMapFailed,
  SlotBusy,
  BudgetExceeded
};

inline const char *rejectName(RejectReason r)
{
  switch (r) {
  case RejectReason::None: return "none";
  case RejectReason::PolicyOff: return "policy-off";
  case RejectReason::CropNonZero: return "crop-nonzero";
  case RejectReason::BadFormat: return "bad-format";
  case RejectReason::BadPlanes: return "bad-planes";
  case RejectReason::BadAddrFormat: return "nonlinear-plane";
  case RejectReason::OffsetNotAligned4K: return "offset-unaligned-4k";
  case RejectReason::StrideMismatch: return "stride-mismatch";
  case RejectReason::UvOffsetMismatch: return "uv-offset-mismatch";
  case RejectReason::SizeTooSmall: return "size-too-small";
  case RejectReason::DeviceLockFailed: return "lock";
  case RejectReason::SmmuMapFailed: return "smmu-map-failed";
  case RejectReason::SlotBusy: return "slot-busy";
  case RejectReason::BudgetExceeded: return "budget-exceeded";
  }
  return "unknown";
}

struct ModeController {
  Policy policy = Policy::Auto;
  Mode mode = Mode::Disabled;
  uint32_t directFrames = 0;
  uint32_t fallbackFrames = 0;
  uint32_t maps = 0;
  uint32_t unmaps = 0;
  uint32_t cacheMaintOps = 0;
  uint32_t rejectCount = 0, consecutiveRejects = 0;
  RejectReason lastReject = RejectReason::None;

  void init(Policy p)
  {
    *this = ModeController{};
    policy = p;
    mode = (p == Policy::Off) ? Mode::Disabled : Mode::Probing;
  }

  bool allowsDirect() const { return policy != Policy::Off && mode != Mode::FallbackCopy && mode != Mode::Disabled; }

  void onDirectQueued()
  {
    consecutiveRejects = 0;
    if (policy != Policy::Off) mode = Mode::Direct;
  }

  void onDirectDelivered() { ++directFrames; }

  void onFallbackDelivered() { ++fallbackFrames; }

  void onReject(RejectReason reason)
  {
    lastReject = reason;
    ++rejectCount;
    if (policy != Policy::Off && ++consecutiveRejects >= 3u) mode = Mode::FallbackCopy;
  }
};

}  // namespace direct
}  // namespace pianovideo
