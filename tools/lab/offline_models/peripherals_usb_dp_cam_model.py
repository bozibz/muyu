# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline E01-E13. SM8635 DP lanes, camera and USB DMA 待对照 muyu 实时 FDT/厂商模块核实。"""

verification_level = "host-only"
RAM = 12 << 30


def positive(*values):
    return all(type(n) is int and n > 0 for n in values)


def valid_edid(data):
    return (isinstance(data, bytes) and 128 <= len(data) <= 512
            and data[:8] == bytes([0] + [255] * 6 + [0])
            and len(data) == (1 + data[126]) * 128
            and all(sum(data[i:i + 128]) % 256 == 0 for i in range(0, len(data), 128)))


class Display:
    """piano-dp-real=0. Buffered primary output survives external rollback."""
    verification_level = "host-only"

    def __init__(self, *, fake=False, real=False):
        if fake and real:
            raise ValueError("conflicting outputs")
        self.fake, self.real = fake, real
        self.epoch = 0
        self.lanes = None
        self.quarantined = self.online = False
        self.primary = True
        self.attempts = 0

    def simulate(self, width, height, period):
        self.online = self.fake and positive(width, height, period) and width * height * 4 <= RAM
        return self.online

    def connect(self, epoch, *, alt, orientation, usb3_busy, aux_ms, edid,
                mixers, bandwidth, used, extra, train, first_frame):
        if (not self.real or epoch != self.epoch or self.lanes is not None
                or not alt or orientation not in ("normal", "reverse") or usb3_busy):
            return False
        self.lanes = (epoch, orientation)
        self.attempts = 0
        # Candidate time and attempt limits, all inputs are synthetic.
        if (positive(aux_ms, mixers, extra) and aux_ms <= 50 and valid_edid(edid)
                and bandwidth and type(used) is int and 0 <= used <= RAM - extra):
            for attempt in range(1, 4):
                self.attempts = attempt
                locked = train(attempt)
                if epoch != self.epoch:  # HPD dropped during training
                    return False
                if locked:
                    if first_frame:
                        self.online = True
                        return True
                    break
        self.disconnect(epoch, fence_done=True)
        return False

    def disconnect(self, epoch, *, fence_done):
        if epoch != self.epoch or self.quarantined:
            return False
        self.epoch += 1
        self.online = False
        self.quarantined = self.lanes is not None and not fence_done
        if not self.quarantined:
            self.lanes = None
        return not self.quarantined

    def retire(self, lease):
        if not self.quarantined or lease != self.lanes:
            return False
        self.lanes = None
        self.quarantined = False
        return True


class Camera:
    """Synthetic single-plane grayscale frames. No frame payloads are retained."""
    verification_level = "host-only"

    def __init__(self):
        self.active = self.indicator = False
        self.epoch = self.sequence = self.delivered = self.dropped = 0
        self.queue = {}

    def start(self, *, consent, indicator, unlocked, awake):
        if self.active or self.queue or not (consent and indicator and unlocked and awake):
            return False
        self.active = self.indicator = True
        return True

    def submit(self, width, height, stride, capacity):
        if (not self.active or not positive(width, height, stride, capacity)
                or width > stride or not stride * height <= capacity <= RAM):
            return None
        if len(self.queue) >= 2:
            self.dropped += 1
            return None
        self.sequence += 1
        ticket = self.epoch, self.sequence
        self.queue[ticket] = stride * height, capacity
        return ticket

    def complete(self, ticket, size, fmt="gray8"):
        bounds = self.queue.pop(ticket, None)
        if not self.active and not self.queue:
            self.indicator = False
        if (not bounds or not self.active or ticket[0] != self.epoch or fmt != "gray8"
                or not positive(size) or not bounds[0] <= size <= bounds[1]):
            return False
        self.delivered += 1
        return True

    def stop(self, reason):
        if reason not in ("revoke", "lock", "sleep"):
            raise ValueError(reason)
        self.active = False
        self.epoch += 1
        self.indicator = bool(self.queue)
        return not self.queue


class Gadget:
    verification_level = "host-only"

    def __init__(self, *, ncm=False, endpoints=False):
        self.functions = ("ACM", "NCM") if ncm and endpoints else ("ACM",)
        self.pending = 0
        self.link = False

    def set_alt(self, alt):
        if alt == 0:
            self.pending = 0
            self.link = False
            return True
        if alt != 1 or "NCM" not in self.functions:
            return False
        self.link = True
        return True

    def submit_ntb(self, length, received, offset, payload):
        if (not self.link or self.pending >= 2 or not positive(length, received, offset, payload)
                or length != received or not 12 <= offset <= length - payload
                or length > (1 << 16) - 1):
            return False
        self.pending += 1
        return True

    def complete(self):
        if not self.pending:
            return False
        self.pending -= 1
        return True


class Usb:
    """A draining owner retains its controller until IRQ and DMA halt is proven."""
    verification_level = "host-only"

    def __init__(self, *, host=True, device=True):
        self.allowed = {"Host": host, "Device": device}
        self.connector_epoch = self.glink_generation = self.sleep_epoch = self.lease_id = 0
        self.owner = self.target = None
        self.state = "Detached"
        self.sdam_writes = 0
        self.ram_log = []
        self.sleeping = False

    @property
    def token(self):
        return self.connector_epoch, self.glink_generation, self.sleep_epoch, self.lease_id

    def _move(self, state):
        self.state = state
        self.ram_log.append((state, self.token))

    def snapshot(self, role):
        if self.sleeping or self.state != "Detached" or not self.allowed.get(role):
            return False
        self.connector_epoch += 1
        self.target = role
        self._move("Snapshot")
        return True

    def grant(self, token):
        if (token != self.token or self.owner or self.sleeping or
                self.state not in ("Snapshot", "RoleConfirmed")):
            return False
        self.owner, self.target = self.target, None
        self.lease_id += 1
        self._move(self.owner + "Owned")
        return True

    def request(self, target):
        if (not self.owner or self.state != self.owner + "Owned"
                or not self.allowed.get(target) or target == self.owner):
            return False
        self.target = target
        self._move("Draining")
        return True

    def halt(self, token, *, irq, dma, halted):
        if token != self.token or self.state != "Draining" or not (irq and dma and halted):
            return False
        self.owner = None
        self._move("Unowned")
        return True

    def dr_swap(self, token, *, ack, observed):
        if (token != self.token or self.state != "Unowned" or not ack
                or observed != self.target):
            return False
        self._move("RoleConfirmed")
        return True

    def invalidate(self, event, *, stopped):
        if event == "sleep":
            self.sleep_epoch += 1
        elif event == "glink":
            self.glink_generation += 1
        elif event == "detach":
            self.connector_epoch += 1
        else:
            raise ValueError(event)
        self.target = None
        if self.owner and not stopped:
            self._move("Quarantined")
            return False
        self.owner = None
        self.sleeping = event == "sleep"
        self._move("Detached")
        return True
