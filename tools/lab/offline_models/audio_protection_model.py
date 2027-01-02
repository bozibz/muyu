# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Synthetic audio transactions. IV limits and timing 待对照 muyu 实时 FDT/厂商模块核实。"""

from collections import deque
from dataclasses import dataclass

verification_level = "host-only"
CHANNELS = frozenset(range(4))


@dataclass(frozen=True)
class IV:
    """Values normalized to a synthetic full scale. Stuck means no new sample."""
    current: float
    voltage: float
    at_ms: int
    stuck: bool = False

    def trusted(self, now):
        return (not self.stuck and 0 <= now - self.at_ms <= 20
                and abs(self.current) <= 1 and abs(self.voltage) <= 1)


class Audio:
    verification_level = "host-only"

    def __init__(self):
        self.epoch = 0
        self.holders = set()
        self.mapped = False
        self.releases = 0
        self.state = "Idle"
        self.bus = None
        self.muted = set(CHANNELS)
        self.faults = set()
        self.pcm = deque(maxlen=2)
        self.timestamp = None

    def open(self, stream):
        if self.state not in ("Idle", "Running") or stream not in ("play", "capture"):
            return None
        if stream not in self.holders:
            self.epoch += 1
            self.holders.add(stream)
        self.state = "Running"
        self.mapped = True
        return self.epoch

    def stop(self, stream, now):
        if stream not in self.holders:
            return None
        if len(self.holders) == 1:
            return self.quiesce(now)
        self.holders.remove(stream)
        self.epoch += 1
        if stream == "play":
            self.muted = set(CHANNELS)
        self.pcm.clear()
        self.timestamp = None
        return self.epoch

    def quiesce(self, now):
        if self.state != "Running":
            return None
        self.epoch += 1
        self.holders.clear()
        self.state = "Stopping"
        self.deadline = now + 60
        self.now = now
        self.pending = set(CHANNELS)
        self.draining = {"DMA", "GPR"}
        self.muted = set(CHANNELS)  # Software silence, hardware ACKs still pending.
        self.pcm.clear()
        self.timestamp = None
        return self.epoch

    def backlight(self):
        if self.bus is not None or self.state != "Running":
            return False
        self.bus = "backlight"
        return True

    def end_backlight(self):
        if self.bus == "backlight":
            self.bus = None

    def tick(self, now):
        if self.state == "Stopping" and now > self.deadline:
            self.state = "Timeout"

    def ack(self, epoch, part, now, *, ok=True):
        """Each mute completion models one serialized I2C transaction."""
        if epoch != self.epoch or self.state not in ("Stopping", "Timeout"):
            return False
        if now < self.now:
            return False
        self.now = now
        self.tick(now)
        if part in self.pending and self.bus is None:
            remaining = self.pending
        elif part in self.draining:
            remaining = self.draining
        else:
            return False
        if not ok:
            self.state = "Timeout"
            return False
        remaining.remove(part)
        if not self.pending and not self.draining:
            self.mapped = False
            self.releases += 1
            self.state = "Parked" if self.state == "Stopping" else "Aborted"
        return True

    def wake(self, epoch):
        if epoch != self.epoch or self.state not in ("Parked", "Aborted"):
            return False
        self.epoch += 1
        self.state = "Idle"
        return True

    def protect(self, epoch, samples, now, *, isolated=False, rearm=False):
        if epoch != self.epoch or "play" not in self.holders:
            return False
        bad = {ch for ch in CHANNELS if not isinstance(samples.get(ch), IV)
               or not samples[ch].trusted(now)}
        if bad:
            self.faults.update(bad)
        elif rearm:
            self.faults.clear()
        self.muted = set(self.faults)
        if self.faults and (not isolated or len(self.faults) > 1):
            self.muted = set(CHANNELS)
        return not self.faults

    def enqueue(self, epoch, timestamp, frame):
        if epoch != self.epoch or self.state != "Running":
            return False
        if self.timestamp is not None and timestamp <= self.timestamp:
            return False
        if len(self.pcm) == self.pcm.maxlen:
            self.pcm.clear()
            return False
        self.timestamp = timestamp
        self.pcm.append(frame)
        return True

    def render(self, epoch):
        if epoch != self.epoch or "play" not in self.holders or not self.pcm:
            return (0,) * 4
        sample = self.pcm.popleft()
        return tuple(0 if ch in self.muted else sample for ch in range(4))

    def capture(self, epoch, raw, *, mic_ns=False, processed=None):
        if epoch != self.epoch or "capture" not in self.holders:
            return 0
        if not mic_ns:
            return raw
        return processed if processed is not None else 0
