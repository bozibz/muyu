# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Tablet UX policy replay. SM8635 Hall, SSC and cover signals 待对照 muyu 实时 FDT/厂商模块核实。"""
from dataclasses import dataclass

verification_level = "host-only"


@dataclass
class Capability:
    verification_level = "host-only"
    state: str = "Disabled"
    connection_epoch: int = 0
    sleep_epoch: int = 0
    lease_id: int = 0

    @property
    def token(self):
        return self.connection_epoch, self.sleep_epoch, self.lease_id

    def begin(self):
        if self.state != "Disabled":
            raise RuntimeError("must roll back before probing")
        self.connection_epoch += 1
        self.lease_id += 1
        self.state = "Probing"
        return self.token

    def probe_result(self, token, available):
        if self.state != "Probing" or token != self.token:
            return False
        self.state = "Ready" if available else "Unavailable"
        return self.state == "Ready"

    def activate(self, token):
        if self.state != "Ready" or token != self.token:
            return False
        self.state = "Active"
        return True

    def accepts(self, token):
        return self.state == "Active" and token == self.token

    def degrade(self, token):
        if self.accepts(token):
            self.state = "Degraded"

    def quiesce(self, *, sleep=False):
        if sleep:
            self.sleep_epoch += 1
        if self.state not in ("Disabled", "Quarantined", "Quiescing"):
            self.state = "Quiescing"
        return self.token

    def finish(self, token, drained):
        if token != self.token or self.state not in ("Quiescing", "Quarantined"):
            return False
        self.state = "Disabled" if drained else "Quarantined"
        return drained

    def rollback(self, *, drained):
        return self.finish(self.quiesce(), drained)


class Cover:
    verification_level = "host-only"

    def __init__(self):
        self.keyboard, self.pad, self.lid = Capability(), Capability(), Capability()
        self.keys, self.contacts = set(), set()
        self.sleep_requests = 0
        self.closed = False

    def attach(self, *, bound=False, authenticated=False, keyboard=False, pad=False, lid=False):
        for cap, valid in ((self.keyboard, keyboard), (self.pad, pad), (self.lid, lid)):
            token = cap.begin()
            if cap.probe_result(token, bound and authenticated and valid):
                cap.activate(token)

    def detach(self, *, sleep=False):
        self.keys.clear()
        self.contacts.clear()
        self.closed = False
        for cap in (self.keyboard, self.pad, self.lid):
            cap.finish(cap.quiesce(sleep=sleep), drained=True)

    def report(self, token, *, pad=False, values=()):
        cap, held = (self.pad, self.contacts) if pad else (self.keyboard, self.keys)
        if not cap.accepts(token):
            return False
        held.clear()
        held.update(values)
        return True

    def lid_event(self, token, closed, *, stable, hall_verified, policy_allowed):
        if not (self.lid.accepts(token) and stable and hall_verified and policy_allowed):
            return False
        if closed == self.closed:
            return False
        self.closed = closed
        self.sleep_requests += int(closed)
        return closed


class KeyboardSession:
    verification_level = "host-only"

    def __init__(self, cover):
        self.cover = cover
        self.external = set()
        self.queue, self.words = [], set()
        self.locked = False
        self.ended = False

    def device(self, name, *, kind, connected, usable):
        self.external.discard(name)
        if not self.ended and kind == "bt-keyboard" and connected and usable:
            self.external.add(name)

    def visible(self, *, touch=True, focus=True, service=True, recall=False, secure=False):
        if self.ended or not (touch and focus and service):
            return False
        if self.locked:
            return secure
        return recall or not (self.external or self.cover.keyboard.state == "Active")

    def inject(self, event):
        if self.locked or self.ended:
            return False
        self.queue.append(event)
        return True

    def lock(self):
        self.locked = True
        self.queue.clear()

    def end(self):
        self.lock()
        self.words.clear()
        self.external.clear()
        self.ended = True


@dataclass(frozen=True)
class Calibration:
    source: str
    version: int
    unit: str
    readonly: bool = True


class Sensors:
    verification_level = "host-only"
    units = {"orientation": "degrees", "light": "lux"}

    def __init__(self):
        self.values = {}
        self.display = self.touch = 0
        self.manual = None
        self.auto = 50
        self.sleep_epoch = 0
        self.frozen = False

    def sample(self, name, calibration, value, *, age_ms, epoch):
        if self.frozen or epoch != self.sleep_epoch or name not in self.units:
            return False
        valid = (calibration == Calibration("ssc", 1, self.units[name])
                 and 0 <= age_ms < 1000 and type(value) is int
                 and (value in (0, 90, 180, 270) if name == "orientation"
                      else 0 <= value <= 1 << 20))
        if not valid:
            self.values.pop(name, None)
            return False
        self.values[name] = value
        return True

    def rotate(self, *, stable, locked, display_ok, touch_ok):
        if locked or not (stable and display_ok and touch_ok) or "orientation" not in self.values:
            return False
        self.display = self.touch = self.values["orientation"]
        return True

    def brightness(self, thermal_limit):
        if self.manual is None and "light" in self.values:
            target = min(100, self.values["light"] // 10)
            self.auto += max(-5, min(5, target - self.auto))
        return max(0, min(100, thermal_limit, self.auto if self.manual is None else self.manual))

    def sleep(self):
        self.sleep_epoch += 1
        self.frozen = True
        self.values.clear()

    def first_frame(self):
        self.frozen = False


class Startup:
    verification_level = "host-only"

    def __init__(self):
        self.quiet = False
        self.reason = None
        self.preview = ()
        self.persistent_writes = 0

    def update(self, *, requested, receiver, rollback, debug=False, fault=None):
        self.reason = fault
        self.quiet = bool(requested and receiver and rollback and not debug and not fault)

    def audit(self, items, dependencies):
        """Return optional candidates, preserving transitive dependencies of all other items."""
        keep = {k for k, category in items.items() if category != "optional"}
        todo = list(keep)
        while todo:
            for requirement in dependencies.get(todo.pop(), ()):
                if requirement not in keep:
                    keep.add(requirement)
                    todo.append(requirement)
        self.preview = tuple(sorted(items.keys() - keep))
        return self.preview

    def end(self):
        self.quiet = False
        self.preview = ()
