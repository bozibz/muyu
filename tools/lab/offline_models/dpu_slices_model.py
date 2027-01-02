# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Synthetic DPU safety contracts. 寄存器语义、物理地址范围与真实 MM0 带宽授权待对照 muyu 实时 FDT/厂商模块核实。"""

from dataclasses import dataclass

verification_level = "host-only"
PAGE = 4096
LIMIT = 1 << 64


def fits(offset, length, capacity):
    """Non-empty byte range, exclusive upper bound."""
    return (all(type(x) is int for x in (offset, length, capacity))
            and 0 <= offset < capacity <= LIMIT and 0 < length <= capacity - offset)


def mapping_ok(page_size, pa, length, offset, slot_bytes, *, pa_limit=LIMIT):
    """Offsets are relative to one slot including its trailing guard page."""
    return (type(page_size) is int and page_size == PAGE
            and fits(pa, length, pa_limit) and pa > 0
            and fits(offset, length, slot_bytes)
            and all(x % PAGE == 0 for x in (pa, length, offset, slot_bytes))
            and length <= slot_bytes - PAGE - offset)


def ubwc_ok(meta, data, size):
    """Metadata and pixels each have a byte offset and length in one backing."""
    a, n = meta
    b, m = data
    return (fits(a, n, size) and fits(b, m, size)
            and (a + n <= b or b + m <= a))


def split_cursor(x, width, half):
    """Return (half index, local x, source x, width) for each visible slice."""
    if type(half) is not int or not fits(x, width, 2 * half):
        return ()
    pieces = []
    for side in (0, 1):
        start = max(x, side * half)
        end = min(x + width, (side + 1) * half)
        if start < end:
            pieces.append((side, start - side * half, start - x, end - start))
    return tuple(pieces)


@dataclass(frozen=True)
class Snapshot:
    # Abstract left/right masks. A new capture invalidates previous tokens.
    mixers: int
    dspp: int
    left: tuple
    right: tuple

    def valid(self):
        return (type(self.mixers) is int and self.mixers == 3
                and type(self.dspp) is int and self.dspp == 3
                and self.left == self.right and len(self.left) == 2
                and all(type(n) is int and n > 0 for n in self.left))


@dataclass(frozen=True)
class Admission:
    clocks_ready: bool
    required: int
    budget: int
    mm0_granted: bool = False

    def permits(self, hz):
        return (type(hz) is int and hz > 0 and self.clocks_ready is True
                and type(self.required) is int and type(self.budget) is int
                and 0 < self.required <= self.budget
                and (hz <= 120 or self.mm0_granted is True))


class Display:
    verification_level = "host-only"

    def __init__(self):
        self.current = None
        self.rate = 120
        self.pcc = None
        self.writes = self.rollbacks = 0

    def capture(self, mixers, dspp, left, right):
        self.current = Snapshot(mixers, dspp, tuple(left), tuple(right))
        return self.current

    def _consume(self, snap):
        if snap is None or snap is not self.current:
            return False
        self.current = None
        return snap.valid()

    def switch(self, snap, hz, admission, *, shadow, latched):
        if not self._consume(snap) or not admission.permits(hz):
            return False
        previous = self.rate
        self.writes += 1
        self.rate = hz
        if (shadow != (hz, hz) or len(latched) != 2
                or not all(value is True for value in latched)):
            self.rate = previous
            self.rollbacks += 1
            return False
        return True

    def color(self, snap, left, right):
        if not self._consume(snap) or not left or left != right:
            return False
        self.pcc = tuple(left)
        self.writes += 1
        return True


class Panel:
    """A timed out wake still owns its command until one terminal callback."""

    verification_level = "host-only"

    def __init__(self):
        self.state = "active"
        self.commands = self.finalized = 0
        self.backlight = True
        self.last_frame = None

    def sleep(self):
        if self.state != "active":
            return False
        self.state = "sleeping"
        self.backlight = False
        return True

    def wake(self, now, timeout):
        if self.state != "sleeping" or timeout <= 0:
            return None
        self.commands += 1
        self.deadline = now + timeout
        self.state = "pending"
        return self.commands

    def poll(self, now):
        if self.state == "pending" and now >= self.deadline:
            self.state = "timed_out"

    def complete(self, token, now, frame, *, ok=True):
        if token != self.commands or self.state not in ("pending", "timed_out"):
            return False
        self.poll(now)
        self.finalized += 1
        if self.state == "timed_out" or not ok:
            self.state = "degraded"
        else:
            self.state = "await_frame"
            self.last_frame = frame
        return True

    def frame(self, count):
        # Compare successive virtual (unwrapped) counters over a sampling window.
        if self.state not in ("await_frame", "active") or self.last_frame is None:
            return False
        if count <= self.last_frame:
            self.state = "degraded"
            return False
        self.last_frame = count
        self.backlight = True
        self.state = "active"
        return True
