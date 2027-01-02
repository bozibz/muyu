# SPDX-License-Identifier: BSD-2-Clause-Patent
"""One-shot suspend transactions on a virtual millisecond clock, host-only.

All budgets and wake sources are candidates. 待对照 muyu 实时 FDT/厂商模块核实。
"""
from enum import IntFlag, auto


class Part(IntFlag):
    WIFI_FREEZE = auto()
    WIFI_STOP = auto()
    BT = auto()
    AUDIO = auto()
    TOUCH = auto()
    VIDEO = auto()
    USB = auto()
    DPU = auto()
    UFS = auto()


class SleepModel:
    verification_level = "host-only"

    def __init__(self, uart_refs=1):
        if type(uart_refs) is not int or uart_refs < 1:
            raise ValueError("BT must hold one UART reference")
        self.uart_refs = uart_refs
        self.state = "Awake"
        self.epoch = 0
        self.now = 0
        self.deadline = None
        self.required_mask = Part(0)
        for part in Part:
            self.required_mask |= part
        self.completed_mask = Part(0)
        self.wake_reason = None
        self.history = []
        self.restored = []

    def begin(self, now, *, pending=False, alarm=None):
        if self.state != "Awake" or now < self.now or pending:
            return None
        if alarm is not None and alarm <= now:
            return None
        self.now = self.start = now
        self.alarm = alarm
        self.deadline = now + 500
        self.epoch += 1
        self.completed_mask = Part(0)
        self.history.clear()
        self.restored.clear()
        self.wake_reason = None
        self.state = "Freezing"
        return self.epoch

    def _restore(self, failed=Part(0)):
        self.state = "Resuming"
        for part in reversed(self.history):
            if failed & part:
                continue
            if part == Part.BT:
                self.uart_refs += 1
            self.restored.append(part)
        self.state = "Degraded" if failed else "Awake"

    def abort(self, epoch, failed_restore=Part(0)):
        if epoch != self.epoch or self.state != "Freezing":
            return False
        self._restore(failed_restore)
        return True

    def tick(self, epoch, now):
        """Every client shares the same start time. Wi-Fi freeze is strictly <50."""
        if epoch != self.epoch or self.state != "Freezing" or now < self.now:
            return False
        self.now = now
        if (now > self.deadline
                or (self.alarm is not None and now >= self.alarm)
                or (now - self.start >= 50 and not self.completed_mask & Part.WIFI_FREEZE)
                or (now - self.start > 60 and not self.completed_mask & Part.AUDIO)):
            self.abort(epoch)
            return False
        return True

    def ack(self, epoch, part, now, *, ok=True):
        if not self.tick(epoch, now):
            return False
        if not isinstance(part, Part) or part not in tuple(Part) or self.completed_mask & part:
            return False
        if not ok:
            self.abort(epoch)
            return False
        if part == Part.WIFI_STOP and not self.completed_mask & Part.WIFI_FREEZE:
            return False
        if part == Part.DPU and not self.completed_mask & Part.VIDEO:
            return False
        if part == Part.UFS and self.completed_mask != self.required_mask ^ Part.UFS:
            return False
        if part == Part.BT:
            self.uart_refs -= 1
        self.completed_mask |= part
        self.history.append(part)
        return True

    def commit(self, epoch, now, *, pending=False):
        if not self.tick(epoch, now):
            return False
        if pending:
            self.abort(epoch)
            return False
        if self.completed_mask != self.required_mask:
            return False
        self.state = "Sleeping"
        return True

    def wake(self, epoch, now, reason, *, hall_verified=False, first_frame=True):
        if self.state != "Sleeping" or epoch != self.epoch or now < self.now:
            return False
        if reason == "rtc":
            if self.alarm is None or now < self.alarm:
                return False
        elif reason != "power" and not (reason == "hall" and hall_verified):
            return False
        self.wake_reason = reason
        self.now = now
        self._restore(Part(0) if first_frame else Part.DPU)
        return True
