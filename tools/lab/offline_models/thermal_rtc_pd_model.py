# SPDX-License-Identifier: BSD-2-Clause-Patent
"""host-only policy replay. Candidate thresholds and sources 待对照 muyu 实时 FDT/厂商模块核实。"""
from dataclasses import dataclass
from math import isfinite


@dataclass(frozen=True)
class Sample:
    celsius: float
    valid: bool = True
    fresh: bool = True  # supplied by sample provenance, never inferred from temperature

    def status(self):
        value = self.celsius
        if type(value) not in (float, int) or not -50 <= value <= 180 or not isfinite(value):
            return "offline"
        if not self.fresh:
            return "suspect"
        return "trusted" if self.valid else "estimated"


class ThermalModel:
    verification_level = "host-only"

    def __init__(self, channels):
        self.status = dict.fromkeys(channels, "offline")
        if not self.status:
            raise ValueError("no channels")
        self.hot_since = {}
        self.last = None
        self.tripped = False
        self.degraded = True
        self.cool_count = 0
        self.all_offline = True

    def sample(self, now, readings):
        """One complete snapshot. Absent channels have dropped out."""
        if self.last is not None and not 0 < now - self.last <= 250:
            self.hot_since.clear()
            self.cool_count = 0
        self.last = now
        cool = True
        for channel in self.status:
            item = readings.get(channel)
            state = item.status() if item is not None else "offline"
            self.status[channel] = state
            if state != "trusted" or item.celsius >= 100:
                cool = False
            if state == "trusted" and item.celsius >= 107:
                self.hot_since.setdefault(channel, now)
            else:
                self.hot_since.pop(channel, None)
        self.all_offline = all(s == "offline" for s in self.status.values())
        self.cool_count = min(self.cool_count + 1, 3) if cool else 0
        if not cool:
            self.degraded = True
        elif self.cool_count == 3:
            self.degraded = self.tripped = False
        if not self.tripped and any(now - t >= 1000 for t in self.hot_since.values()):
            self.tripped = True
            return True
        return False


class RtcModel:
    verification_level = "host-only"
    sdam_writes = 0

    def __init__(self):
        self.epoch = self.mono_ms = self.offset_us = 0
        self.logs = []
        self.pending = None
        self.next_sync = 0

    def correct(self, now, source, offset_us, *, trusted=False):
        """Slew small corrections. Rebase only after agreement from distinct sources."""
        if type(now) is not int or now < self.mono_ms or type(offset_us) is not int:
            raise ValueError("invalid time")
        before = self.offset_us
        delta = offset_us - before
        # 500 ppm = 0.5 microseconds per millisecond. Never bank unused time.
        budget = (now - self.mono_ms) // 2
        self.mono_ms = now
        applied = 0
        reason = "untrusted"
        if not trusted or not source or source == "placeholder":
            self.pending = None
        elif abs(delta) <= 2_000_000:
            self.pending = None
            applied = max(-budget, min(budget, delta))
            reason = "slew"
        elif self.pending and self.pending[0] != source and self.pending[1] == offset_us:
            self.epoch += 1
            self.pending = None
            applied = delta
            reason = "rebase"
        else:
            self.pending = (source, offset_us)
            reason = "confirm"
        self.offset_us += applied
        self.logs.append(dict(epoch=self.epoch, mono_ms=now, source=source,
                              trust=reason != "untrusted", offset_before=before,
                              delta=delta, applied=applied, budget_left=max(0, budget-abs(applied)),
                              reason=reason))
        return reason

    def request_sync(self):
        if self.mono_ms < self.next_sync:
            return False
        self.next_sync = self.mono_ms + 1000
        return True

    def fresh(self, observed_ms, ttl_ms, *, elapsed_known=True):
        return elapsed_known and 0 <= self.mono_ms - observed_ms < ttl_ms

    def can_arm(self, epoch, due_ms, *, pending=False):
        return epoch == self.epoch and due_ms > self.mono_ms and not pending


class PdModel:
    verification_level = "host-only"

    def __init__(self):
        self.epoch = 0
        self.state = "Detached"
        self.hold = False

    def reset(self, *, connected=False):
        """Detach, sleep or service loss invalidates every outstanding completion."""
        self.epoch += 1
        self.state = "Baseline" if connected else "Detached"
        self.hold = False
        return self.epoch

    def charge(self, epoch, percent):
        if (epoch != self.epoch or self.state == "Detached"
                or type(percent) is not int or not 0 <= percent <= 100):
            return None
        if percent >= 80:
            self.hold = True
        elif percent <= 75:
            self.hold = False
        return self.hold

    def swap(self, epoch):
        if epoch != self.epoch or self.state != "Baseline":
            return False
        self.state = "Swap"
        return True

    def reply(self, epoch, step, *, accepted, role_confirmed=False, millivolts=None, pdo=False):
        if epoch != self.epoch or step != self.state or step not in ("Swap", "VDM"):
            return False
        success = accepted and (role_confirmed if step == "Swap" else millivolts == 9000 and pdo)
        if success:
            self.state = "VDM" if step == "Swap" else "Stable"
        else:
            self.state = "Fallback"
        return bool(success)
