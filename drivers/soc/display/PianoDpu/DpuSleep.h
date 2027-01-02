// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

namespace pianodpu::dpusleep {
enum class Request : int { blank, show, suspend, resume };
enum class Action { hold, light, cold, wake, defer, fault };
enum class Phase { active, blanked, panelAsleep, domainOff, awaitingFrames, fault };

// Only a fatal display veto warrants a recovery wake. A transient Busy
// response, a different driver's cancellation and a normal dark wake do not.
struct FaultWake {
  bool pending = false;

  void begin(bool displayFault, bool vetoAccepted) { pending = displayFault && vetoAccepted; }
  bool take(bool stillFaulted, bool lidOpen)
  {
    const bool recover = pending && stillFaulted && lidOpen;
    pending = false;
    return recover;
  }
};

// Only the slice worker advances this state. A GOP blank certifies that
// backlight and touch are parked. A PM callback alone never certifies that.
struct Gate {
  bool blanked = false;
  bool systemOff = false;
  bool lightDisabled = false;

  Action next(Request request, bool staged, bool coldReady, bool asleep, bool unsafe)
  {
    if (request == Request::resume) systemOff = false;
    if (request == Request::suspend) systemOff = true;
    if (unsafe) return Action::fault;
    if (request == Request::resume) return Action::hold; // dark wake, no permission to light
    if (request == Request::show) return systemOff ? Action::defer : Action::wake;
    if (request == Request::blank) blanked = true;
    if (!blanked || asleep) return Action::hold;
    if (staged != (request == Request::suspend)) return Action::hold;
    if (staged && coldReady) return Action::cold;
    return lightDisabled ? Action::hold : Action::light;
  }

  Phase phase(bool unsafe, bool waiting, bool cold, bool asleep) const
  {
    if (unsafe) return Phase::fault;
    if (waiting) return Phase::awaitingFrames;
    if (cold) return Phase::domainOff;
    if (asleep) return Phase::panelAsleep;
    return blanked ? Phase::blanked : Phase::active;
  }
};

inline const char *name(Phase p)
{
  switch (p) {
    case Phase::active: return "active";
    case Phase::blanked: return "blanked";
    case Phase::panelAsleep: return "panel-asleep";
    case Phase::domainOff: return "domain-off";
    case Phase::awaitingFrames: return "awaiting-frames";
    case Phase::fault: return "fault";
  }
  return "unknown";
}
} // namespace pianodpu::dpusleep
