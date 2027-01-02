# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Synthetic Wi-Fi and Bluetooth policy. Ring sizing, radio timing, identity,
firmware capabilities and shared power on SM8635 待对照 muyu 实时 FDT/厂商模块核实。
"""
from dataclasses import dataclass

verification_level = "host-only"


class TxRing:
    """Counters never wrap. Only physical slot addresses wrap."""
    verification_level = "host-only"

    def __init__(self, size=8, high=7, low=3, timeout_ms=100):
        if not (0 <= low < high < size and timeout_ms > 0):
            raise ValueError("invalid thresholds")
        self.size, self.high, self.low = size, high, low
        self.timeout_ms = timeout_ms
        self.head = self.tail = self.wakes = self.now = 0
        self.paused = self.stalled = False
        self.last_progress = 0

    @property
    def used(self):
        return self.head - self.tail

    def poll(self, now):
        if now < self.now:
            raise ValueError("clock reversed")
        self.now = now
        if self.used and now - self.last_progress >= self.timeout_ms:
            self.paused = self.stalled = True
        return self.stalled

    def post(self, now, *, control=False):
        if self.poll(now) or self.used == self.size or (self.paused and not control):
            return None
        if not self.used:
            self.last_progress = now
        ticket = self.head
        self.head += 1
        self.paused |= self.used >= self.high
        return ticket, ticket % self.size

    def complete(self, now, ticket):
        self.poll(now)
        if not self.used or ticket != self.tail:
            return False
        self.tail += 1
        self.last_progress = now
        if self.paused and not self.stalled and self.used <= self.low:
            self.paused = False
            self.wakes += 1
        return True


class BssCache:
    """A complete scan replaces a snapshot. Reads cannot extend its lifetime."""
    verification_level = "host-only"

    def __init__(self, ttl_ms):
        if ttl_ms <= 0:
            raise ValueError("nonpositive lifetime")
        self.ttl = ttl_ms
        self.now = self.observed = 0
        self.entries = ()

    def scan(self, now, entries, *, complete=True):
        self.entries = tuple(entries) if complete and now >= self.now else ()
        self.now = max(self.now, now)
        if self.entries:
            self.observed = now

    def read(self, now, *, elapsed_known=True):
        if not elapsed_known or now < self.now or now - self.observed >= self.ttl:
            self.entries = ()
        self.now = max(now, self.now)
        return self.entries


def valid_vht(primary_mhz, center_mhz, width, streams, mcs):
    """Geometry only. No regulatory channel authorization."""
    offsets = {20: (0,), 40: (10,), 80: (10, 30)}
    return (primary_mhz > 0 and center_mhz > 0
            and abs(primary_mhz - center_mhz) in offsets.get(width, ())
            and streams in (1, 2) and mcs in range(10)
            and not (width == 20 and mcs == 9))


@dataclass(frozen=True)
class Capabilities:
    verification_level = "host-only"
    firmware: bool = False
    verified_identity: bool = False
    cb_free: bool = False
    concurrent: bool = False

    def eligible(self):
        return all((self.firmware, self.verified_identity, self.cb_free, self.concurrent))


class Radio:
    """Default piano-wifi-awdl=0. A lease binds asynchronous replies to one trial."""
    verification_level = "host-only"

    def __init__(self, *, awdl_enabled=False):
        self.awdl_enabled = awdl_enabled
        self.en0 = True
        self.awdl0 = False
        self.pending = None
        self.epoch = 0
        self.phase = "running"
        self.owners = {"wifi", "bt_uart"}
        self.rf = None

    @property
    def power_refs(self):
        return len(self.owners)

    def acquire(self, client):
        if self.phase != "running" or self.rf is not None:
            return False
        if client not in self.owners and not (client == "awdl" and self.awdl0):
            return False
        self.rf = client
        return True

    def release(self, client):
        if client != self.rf:
            return False
        self.rf = None
        return True

    def start_trial(self, caps):
        if (not self.awdl_enabled or self.phase != "running" or not caps.eligible()
                or self.pending is not None or self.awdl0 or self.rf is not None):
            return None
        self.epoch += 1
        self.pending = self.epoch
        self.rf = "awdl"
        return self.pending

    def finish_trial(self, token, caps):
        if token is None or token != self.pending:
            return False
        self.pending = None
        self.awdl0 = self.awdl_enabled and self.rf == "awdl" and caps.eligible()
        self.release("awdl")
        return self.awdl0

    def cancel_trial(self):
        self.pending = None
        self.awdl0 = False
        self.release("awdl")

    def prepare_sleep(self, now):
        if self.phase != "running":
            return None
        self.cancel_trial()
        self.epoch += 1
        self.started = now
        self.phase = "freezing"
        return self.epoch

    def freeze_ack(self, token, now):
        if self.phase != "freezing" or token != self.epoch:
            return False
        if not 0 <= now - self.started < 50:
            self.phase = "running"
            return False
        self.release("wifi")
        self.phase = "frozen"
        return True

    def stop_wifi(self, token, *, drained):
        if self.phase != "frozen" or token != self.epoch or not drained:
            return False
        self.owners.remove("wifi")
        self.en0 = False
        self.phase = "stopped"
        return True

    def close_uart(self):
        self.release("bt_uart")
        self.owners.discard("bt_uart")


class Association:
    """Boot 87/88 event replay with booleans only. No key material."""
    verification_level = "host-only"

    def __init__(self):
        self.phase = "idle"
        self.igtk = False

    def fail(self):
        self.phase = "failed"
        self.igtk = False
        return False

    def negotiate(self, *, pmf, sae_required=False, akm=None, group=None, method=None):
        if self.phase != "idle" or not pmf:
            return self.fail()
        if sae_required:
            if akm != "SAE" or group != 19 or method not in ("H&P", "H2E"):
                return self.fail()
            self.phase = "sae_pending"
        else:
            self.phase = "pmf_pending"
        return True

    def confirm_sae(self, accepted):
        if self.phase != "sae_pending" or not accepted:
            return self.fail()
        self.phase = "pmf_pending"
        return True

    def install_igtk(self, accepted):
        if self.phase != "pmf_pending" or not accepted:
            return self.fail()
        self.igtk = True
        self.phase = "associated"
        return True
