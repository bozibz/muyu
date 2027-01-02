# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host-only V3 and Metal contracts. SM8635 DMA, clocks and fences 待对照 muyu 实时 FDT/厂商模块核实。"""
from dataclasses import dataclass, field
from hashlib import sha256
from pathlib import Path
import tomllib

verification_level = "host-only"
PAGE = 4096
RAM = 12 * 1024**3
COMPRESSION_LIMIT = 655360 * PAGE
U64_MAX = 2**64 - 1


def p010_valid(width, height, depth, y_stride, uv_stride, uv_offset, size):
    """Two contiguous planes with optional padding between them."""
    if not all(type(n) is int and 0 < n <= U64_MAX and n % 2 == 0
               for n in (width, height, y_stride, uv_stride, uv_offset, size)):
        return False
    return (depth == 10 and min(y_stride, uv_stride) >= 2 * width
            and y_stride * height <= uv_offset
            and uv_offset + uv_stride * (height // 2) <= size)


def vp9_valid(profile, depth, *, enabled=False):
    return enabled is True and (profile, depth) in ((0, 8), (2, 10))


@dataclass
class Session:
    token: tuple
    surface: int
    cost: tuple
    drained_at: int | None = None
    phase: str = "Running"
    history: list = field(default_factory=lambda: ["Running"])

    def move(self, phase):
        self.phase = phase
        self.history.append(phase)


class VideoCore:
    """Each token carries a nonwrapping generation alongside its 16-bit SID."""
    verification_level = "host-only"

    def __init__(self, limits=(13_500_000, RAM, RAM)):
        self.limits = limits  # pixels, wired bytes, arena bytes
        self.sessions = {}
        self.encoder = False
        self.serial = 0

    def acquire_encoder(self):
        if self.encoder or self.sessions:
            return False
        self.encoder = True
        return True

    def open(self, surface, *, pixels=1, wired=PAGE, arena=PAGE):
        cost = (pixels, wired, arena)
        if self.encoder or len(self.sessions) >= 4:
            return None
        if any(s.phase != "Running" or s.surface == surface for s in self.sessions.values()):
            return None
        for i, value in enumerate(cost):
            if type(value) is not int or value <= 0:
                return None
            if value + sum(s.cost[i] for s in self.sessions.values()) > self.limits[i]:
                return None
        while True:
            self.serial += 1
            sid = self.serial & 0xffff
            if sid and sid not in self.sessions:
                break
        token = (sid, self.serial)
        self.sessions[sid] = Session(token, surface, cost)
        return token

    def current(self, token):
        session = self.sessions.get(token[0])
        if session and session.token == token and session.phase == "Running":
            return session

    def activity(self, token, now, *, drained):
        s = self.current(token)
        if not s:
            return False
        s.drained_at = now if drained else None
        return True

    def evictable(self, token, now):
        s = self.current(token)
        return bool(s and s.drained_at is not None and now - s.drained_at >= 500)

    def close(self, token, *, drained=False, stopped=False, unmapped=False, returned=False):
        """Only confirmed transitions may give up the surface and SID."""
        s = self.current(token)
        if not s:
            return False
        s.move("Closing")
        for phase, proof in (("Drain", drained), ("DMAStopped", stopped),
                             ("Unmap", unmapped), ("Released", returned)):
            if proof is not True:
                s.move("Quarantined")
                return False
            s.move(phase)
        del self.sessions[token[0]]
        return True

    def can_sleep(self):
        return not self.sessions and not self.encoder


class PageBudget:
    """A backing maps to an immutable set of synthetic physical page IDs."""
    verification_level = "host-only"

    def __init__(self, capacity=RAM):
        self.capacity = capacity
        self.allocations = {}

    @property
    def used(self):
        return PAGE * len(set().union(*(pages for pages, _ in self.allocations.values())))

    def retain(self, backing, owner, pages):
        pages = frozenset(pages)
        if not pages or any(type(p) is not int or p < 0 for p in pages):
            return False
        if backing in self.allocations:
            known, refs = self.allocations[backing]
            if pages != known:
                return False
        else:
            refs = {}
            self.allocations[backing] = (pages, refs)
            if self.used > self.capacity:
                del self.allocations[backing]
                return False
        refs[owner] = refs.get(owner, 0) + 1
        return True

    def release(self, backing, owner):
        if backing not in self.allocations:
            return False
        _, refs = self.allocations[backing]
        if owner not in refs:
            return False
        refs[owner] -= 1
        if not refs[owner]:
            del refs[owner]
        if not refs:
            del self.allocations[backing]
        return True


class ShaderCache:
    verification_level = "host-only"

    def __init__(self):
        self.entry = None

    def store(self, payload, written, *, sync_requested=False, sync_ok=False):
        if not payload or written != len(payload) or (sync_requested and not sync_ok):
            self.entry = None
            return False
        self.entry = (payload, sha256(payload).digest())
        return True

    def load(self, rebuild):
        if self.entry and sha256(self.entry[0]).digest() == self.entry[1]:
            return self.entry[0]
        self.entry = None
        return rebuild()


class BufferObject:
    """Poll-only reclaim. Each submitted fence requires an exact completion."""
    verification_level = "host-only"

    def __init__(self, now=0):
        self.pending = set()
        self.last = [0, 0]
        self.idle_since = now
        self.last_notify = None

    def submit(self, ring, serial):
        if ring not in (0, 1) or serial <= self.last[ring]:
            return False
        self.last[ring] = serial
        self.pending.add((ring, serial))
        return True

    def complete(self, ring, serial, now):
        if (ring, serial) not in self.pending:
            return False
        self.pending.remove((ring, serial))
        if not self.pending:
            self.idle_since = now
        return True

    def notify_oom(self, now):
        if self.last_notify is not None and now - self.last_notify < 250:
            return False
        self.last_notify = now
        return True

    def reclaimable(self, now, *, held, oom=False):
        return not held and not self.pending and (oom or now - self.idle_since >= 2000)

    def sleep_ready(self, elapsed_ms):
        return 0 <= elapsed_ms <= 500 and not self.pending


PREFIX = "userland/native-metal-v2/patches/"


def validate_chain(lock, contents):
    """Compare a snapshot of the directory with series, lock order and digest keys."""
    series = contents.get(PREFIX + "series", b"").decode("utf-8").splitlines()
    paths = [PREFIX + name for name in series]
    nums = []
    for n in series:
        if len(n) < 11 or not n[:4].isdigit() or n[4] != "-" or not n.endswith(".patch"):
            return False
        nums.append(int(n[:4]))
    if not paths or any(b <= a for a, b in zip(nums, nums[1:])):
        return False
    hashes = lock["local_sha256"]
    expected = set(paths) | {PREFIX + "series"}
    return (lock["nativemetal"]["patches"] == paths and set(contents) == expected
            and {p for p in hashes if p.startswith(PREFIX)} == expected
            and all(sha256(data).hexdigest() == hashes[p] for p, data in contents.items()))


def verify_native_metal():
    root = Path(__file__).resolve().parents[3]
    try:
        lock = tomllib.loads((root / "pins/native-metal-v2.lock.toml").read_text("utf-8"))
        contents = {}
        for path in (root / PREFIX).iterdir():
            if path.name.endswith(".patch.license"):
                continue
            if path.is_symlink() or not path.is_file() or (
                    path.name != "series" and path.suffix != ".patch"):
                return False
            contents[PREFIX + path.name] = path.read_bytes()
        return validate_chain(lock, contents)
    except (OSError, ValueError, KeyError, TypeError):
        return False
