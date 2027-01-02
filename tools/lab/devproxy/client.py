# SPDX-License-Identifier: BSD-2-Clause-Patent
"""High-level DevProxyClient, SSH stdio transport, and offline MockTransport."""
from __future__ import annotations

from abc import ABC, abstractmethod
import subprocess
from typing import Any, Sequence

from .protocol import (
    ABI_VERSION,
    FLAG_READ_ONLY,
    FLAG_RESERVED_MEM,
    FLAG_RPMH_CMD_DB,
    FLAG_RPMH_TCS,
    FLAG_SPMI_CNFG,
    FLAG_SPMI_CORE,
    FLAG_SPMI_OBSV,
    FLAG_SYSTEM_DRAM,
    GATE_BOOT_ARG,
    RANGE_ALLOW_MMIO,
    RANGE_DENY_DRAM,
    RANGE_RPMH,
    RANGE_SPMI,
    SM8635_DPU_READ_ONLY_RANGES,
    SM8635_LLCC_BANK0_COMMON_BASE,
    SM8635_LLCC_BANK0_COMMON_SIZE,
    SM8635_LLCC_BROADCAST_BASE,
    SM8635_LLCC_BROADCAST_SIZE,
    SM8635_PM_READ_ONLY_RANGES,
    SM8635_S2IDLE_READ_ONLY_RANGES,
    SM8635_SMEM_CARVEOUT_BASE,
    SM8635_SMEM_CARVEOUT_SIZE,
    DevProxyError,
    PolicyConfig,
    RangeEntry,
    Status,
    decode_message,
    encode_message,
)


class Transport(ABC):
    """Abstract bidirectional request/response transport."""

    @abstractmethod
    def request(self, payload: dict[str, Any]) -> dict[str, Any]:
        """Send one request dict and return the decoded response dict."""

    def close(self) -> None:
        """Close any underlying resources."""


class SshTransport(Transport):
    """Connects over an SSH stdio tunnel to a root-side helper calling MuyuDevProxy."""

    def __init__(
        self,
        host: str,
        *,
        remote_cmd: str = "sudo muyu-devproxy-helper",
        ssh_args: Sequence[str] = (),
        ssh_bin: str = "ssh",
    ) -> None:
        self.host = host
        self.remote_cmd = remote_cmd
        self.ssh_args = tuple(ssh_args)
        self.ssh_bin = ssh_bin
        self._proc: subprocess.Popen[bytes] | None = None

    def build_command(self) -> list[str]:
        return [
            self.ssh_bin,
            "-o", "BatchMode=yes",
            *self.ssh_args,
            "--",
            self.host,
            self.remote_cmd,
        ]

    def _ensure_started(self) -> subprocess.Popen[bytes]:
        if self._proc is None:
            cmd = self.build_command()
            self._proc = subprocess.Popen(
                cmd,
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
        return self._proc

    def request(self, payload: dict[str, Any]) -> dict[str, Any]:
        proc = self._ensure_started()
        assert proc.stdin is not None and proc.stdout is not None
        frame = encode_message(payload)
        proc.stdin.write(frame)
        proc.stdin.flush()
        line = proc.stdout.readline()
        if not line:
            stderr = proc.stderr.read().decode("utf-8", "replace").strip() if proc.stderr else ""
            raise DevProxyError(Status.IO_ERROR, f"remote helper closed stream: {stderr}".strip())
        return decode_message(line)

    def close(self) -> None:
        proc = self._proc
        if proc is None:
            return
        self._proc = None
        try:
            if proc.stdin and not proc.stdin.closed:
                proc.stdin.close()
            proc.wait(timeout=2.0)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        finally:
            for stream in (proc.stdin, proc.stdout, proc.stderr):
                if stream is not None and not stream.closed:
                    stream.close()


def default_mock_policy() -> PolicyConfig:
    """Default simulated SM8635-like policy layout for offline tests and dry-run."""
    return PolicyConfig(
        allow=[
            RangeEntry(RANGE_ALLOW_MMIO, 0x0C400000, 0x00010000, 0, "spmi-mmio"),
            RangeEntry(RANGE_ALLOW_MMIO, 0x01F40000, 0x00010000, 0, "tcsr-mutex"),
            RangeEntry(RANGE_ALLOW_MMIO, 0x00400000, 0x00010000, FLAG_READ_ONLY, "ipcc-ro"),
            RangeEntry(RANGE_ALLOW_MMIO, SM8635_LLCC_BANK0_COMMON_BASE, SM8635_LLCC_BANK0_COMMON_SIZE, FLAG_READ_ONLY, "llcc-bank0-common"),
            RangeEntry(RANGE_ALLOW_MMIO, SM8635_LLCC_BROADCAST_BASE, SM8635_LLCC_BROADCAST_SIZE, FLAG_READ_ONLY, "llcc-broadcast"),
            *[RangeEntry(RANGE_ALLOW_MMIO, base, size, FLAG_READ_ONLY, name) for base, size, name in SM8635_PM_READ_ONLY_RANGES],
            *[RangeEntry(RANGE_ALLOW_MMIO, base, size, FLAG_READ_ONLY, name) for base, size, name in SM8635_DPU_READ_ONLY_RANGES],
            *[RangeEntry(RANGE_ALLOW_MMIO, base, size, FLAG_READ_ONLY, name) for base, size, name in SM8635_S2IDLE_READ_ONLY_RANGES],
        ],
        deny=[
            RangeEntry(RANGE_DENY_DRAM, 0x80000000, 0x40000000, FLAG_SYSTEM_DRAM, "memory"),
            RangeEntry(RANGE_DENY_DRAM, 0x81C60000, 0x00020000, FLAG_RESERVED_MEM, "aop-cmd-db"),
            RangeEntry(RANGE_DENY_DRAM, SM8635_SMEM_CARVEOUT_BASE, SM8635_SMEM_CARVEOUT_SIZE, FLAG_RESERVED_MEM, "smem"),
            RangeEntry(RANGE_DENY_DRAM, 0xFF800000, 0x00380000, FLAG_RESERVED_MEM, "llcc-lpi"),
        ],
        rpmh=[
            RangeEntry(RANGE_RPMH, 0x17A20000, 0x00010000, FLAG_RPMH_TCS | FLAG_READ_ONLY, "apps-rsc"),
            RangeEntry(RANGE_RPMH, 0x81C60000, 0x00020000, FLAG_RPMH_CMD_DB | FLAG_READ_ONLY, "aop-cmd-db"),
        ],
        spmi=[
            RangeEntry(RANGE_SPMI, 0x0C400000, 0x00003000, FLAG_SPMI_CORE | FLAG_READ_ONLY, "spmi-core"),
            RangeEntry(RANGE_SPMI, 0x0C42D000, 0x00001000, FLAG_SPMI_CNFG | FLAG_READ_ONLY, "spmi-cnfg"),
            RangeEntry(RANGE_SPMI, 0x0C440000, 0x00008000, FLAG_SPMI_OBSV | FLAG_READ_ONLY, "spmi-obsv"),
        ],
        spmi_ready=True,
        enabled=True,
    )


class MockTransport(Transport):
    """In-memory mock backend enforcing the exact same policy rules as MuyuDevProxy."""

    def __init__(self, policy: PolicyConfig | None = None, *, is_admin: bool = True) -> None:
        self.policy = policy if policy is not None else default_mock_policy()
        self.is_admin = is_admin
        self.mmio_mem: dict[int, int] = {}
        self.rpmh_mem: dict[int, int] = {}
        self.spmi_regs: dict[tuple[int, int, int], int] = {}
        self.audit_log: list[dict[str, Any]] = []
        self.stats = {
            "mmio_reads": 0,
            "mmio_writes": 0,
            "spmi_reads": 0,
            "rpmh_reads": 0,
            "denied_count": 0,
        }

    def _read_bytes(self, mem: dict[int, int], addr: int, width: int) -> int:
        val = 0
        for i in range(width):
            val |= (mem.get(addr + i, 0) & 0xFF) << (8 * i)
        return val

    def _write_bytes(self, mem: dict[int, int], addr: int, width: int, value: int) -> None:
        for i in range(width):
            mem[addr + i] = (value >> (8 * i)) & 0xFF

    def _range_list(self, kind: int) -> list[RangeEntry]:
        if kind == RANGE_ALLOW_MMIO:
            return self.policy.allow
        if kind == RANGE_DENY_DRAM:
            return self.policy.deny
        if kind == RANGE_RPMH:
            return self.policy.rpmh
        if kind == RANGE_SPMI:
            return self.policy.spmi
        return []

    def request(self, payload: dict[str, Any]) -> dict[str, Any]:
        # Validate wire round-trip
        msg = decode_message(encode_message(payload))
        op = msg.get("op")
        if not self.policy.enabled:
            self.stats["denied_count"] += 1
            return {"status": int(Status.DISABLED), "error": "devproxy disabled"}
        if not self.is_admin:
            self.stats["denied_count"] += 1
            return {"status": int(Status.PERMISSION_DENIED), "error": "root privilege required"}

        if op == "info":
            return {
                "status": int(Status.OK),
                "abi_version": ABI_VERSION,
                "gate_sources": GATE_BOOT_ARG,
                "allow_count": len(self.policy.allow),
                "deny_count": len(self.policy.deny),
                "rpmh_count": len(self.policy.rpmh),
                "spmi_count": len(self.policy.spmi),
                "spmi_ready": self.policy.spmi_ready,
            }
        if op == "ranges":
            kind = msg.get("kind")
            if kind is None:
                all_entries = (
                    self.policy.allow + self.policy.deny + self.policy.rpmh + self.policy.spmi
                )
            else:
                all_entries = self._range_list(int(kind))
            return {
                "status": int(Status.OK),
                "ranges": [r.to_dict() for r in all_entries],
            }
        if op == "mmio_read":
            addr = int(msg["addr"])
            width = int(msg["width"])
            st = self.policy.validate_mmio(addr, width, is_write=False)
            if st != Status.OK:
                self.stats["denied_count"] += 1
                return {"status": int(st)}
            self.stats["mmio_reads"] += 1
            return {"status": int(Status.OK), "value": self._read_bytes(self.mmio_mem, addr, width)}
        if op == "mmio_write":
            addr = int(msg["addr"])
            width = int(msg["width"])
            value = int(msg["value"]) & ((1 << (width * 8)) - 1)
            st = self.policy.validate_mmio(addr, width, is_write=True)
            self.audit_log.append({
                "op": "mmio-write",
                "addr": addr,
                "width": width,
                "value": value,
                "status": int(st),
            })
            if st != Status.OK:
                self.stats["denied_count"] += 1
                return {"status": int(st)}
            self._write_bytes(self.mmio_mem, addr, width, value)
            self.stats["mmio_writes"] += 1
            return {"status": int(Status.OK), "value": value}
        if op == "spmi_read":
            sid = int(msg["sid"])
            periph = int(msg["periph"])
            reg = int(msg["reg"])
            count = int(msg["count"])
            st = self.policy.validate_spmi_read(sid, periph, reg, count)
            if st != Status.OK:
                self.stats["denied_count"] += 1
                return {"status": int(st)}
            data = [self.spmi_regs.get((sid, periph, reg + i), 0) & 0xFF for i in range(count)]
            self.stats["spmi_reads"] += 1
            return {"status": int(Status.OK), "spmi_status": 1, "data": data}
        if op == "rpmh_read":
            addr = int(msg["addr"])
            width = int(msg["width"])
            is_write = bool(msg.get("is_write", False))
            st = self.policy.validate_rpmh_read(addr, width, is_write=is_write)
            if st != Status.OK:
                self.stats["denied_count"] += 1
                return {"status": int(st)}
            self.stats["rpmh_reads"] += 1
            return {"status": int(Status.OK), "value": self._read_bytes(self.rpmh_mem, addr, width)}
        if op == "audit_stats":
            return {"status": int(Status.OK), **self.stats}
        return {"status": int(Status.INVALID_ARG), "error": f"unknown op: {op!r}"}


class DevProxyClient:
    """High-level client for MuyuDevProxy with optional dry-run mode."""

    def __init__(
        self,
        transport: Transport,
        *,
        dry_run: bool = False,
        local_policy: PolicyConfig | None = None,
    ) -> None:
        self.transport = transport
        self.dry_run = dry_run
        self.local_policy = local_policy
        self.dry_run_log: list[dict[str, Any]] = []

    def close(self) -> None:
        self.transport.close()

    def __enter__(self) -> DevProxyClient:
        return self

    def __exit__(self, *_: object) -> None:
        self.close()

    def _call(self, payload: dict[str, Any]) -> dict[str, Any]:
        resp = self.transport.request(payload)
        raw_status = int(resp.get("status", int(Status.IO_ERROR)))
        try:
            st = Status(raw_status)
        except ValueError:
            st = Status.IO_ERROR
        if st != Status.OK:
            raise DevProxyError(st, str(resp.get("error", "")))
        return resp

    def info(self) -> dict[str, Any]:
        return self._call({"op": "info"})

    def ranges(self, kind: int | None = None) -> list[RangeEntry]:
        req: dict[str, Any] = {"op": "ranges"}
        if kind is not None:
            req["kind"] = int(kind)
        resp = self._call(req)
        return [RangeEntry.from_dict(item) for item in resp.get("ranges", [])]

    def mmio_read(self, addr: int, width: int = 4) -> int:
        if self.local_policy is not None:
            st = self.local_policy.validate_mmio(addr, width, is_write=False)
            if st != Status.OK:
                raise DevProxyError(st, f"local validation failed for read {hex(addr)}")
        if self.dry_run:
            entry = {"op": "mmio_read", "addr": addr, "width": width}
            self.dry_run_log.append(entry)
            return 0
        resp = self._call({"op": "mmio_read", "addr": addr, "width": width})
        return int(resp["value"])

    def mmio_write(self, addr: int, value: int, width: int = 4) -> None:
        if self.local_policy is not None:
            st = self.local_policy.validate_mmio(addr, width, is_write=True)
            if st != Status.OK:
                raise DevProxyError(st, f"local validation failed for write {hex(addr)}")
        masked = value & ((1 << (width * 8)) - 1) if width in (1, 2, 4, 8) else value
        if self.dry_run:
            self.dry_run_log.append({
                "op": "mmio_write",
                "addr": addr,
                "width": width,
                "value": masked,
            })
            return
        self._call({"op": "mmio_write", "addr": addr, "width": width, "value": masked})

    def spmi_read(self, sid: int, periph: int, reg: int, count: int = 1) -> bytes:
        if self.local_policy is not None:
            st = self.local_policy.validate_spmi_read(sid, periph, reg, count)
            if st != Status.OK:
                raise DevProxyError(st, "local validation failed for spmi_read")
        if self.dry_run:
            self.dry_run_log.append({
                "op": "spmi_read",
                "sid": sid,
                "periph": periph,
                "reg": reg,
                "count": count,
            })
            return bytes(count)
        resp = self._call({
            "op": "spmi_read",
            "sid": sid,
            "periph": periph,
            "reg": reg,
            "count": count,
        })
        return bytes(int(b) & 0xFF for b in resp.get("data", []))

    def rpmh_read(self, addr: int, width: int = 4) -> int:
        if self.local_policy is not None:
            st = self.local_policy.validate_rpmh_read(addr, width, is_write=False)
            if st != Status.OK:
                raise DevProxyError(st, f"local validation failed for rpmh_read {hex(addr)}")
        if self.dry_run:
            self.dry_run_log.append({"op": "rpmh_read", "addr": addr, "width": width})
            return 0
        resp = self._call({"op": "rpmh_read", "addr": addr, "width": width})
        return int(resp["value"])

    def audit_stats(self) -> dict[str, int]:
        resp = self._call({"op": "audit_stats"})
        return {
            "mmio_reads": int(resp.get("mmio_reads", 0)),
            "mmio_writes": int(resp.get("mmio_writes", 0)),
            "spmi_reads": int(resp.get("spmi_reads", 0)),
            "rpmh_reads": int(resp.get("rpmh_reads", 0)),
            "denied_count": int(resp.get("denied_count", 0)),
        }

    def dump_mmio(self, base: int, count: int, width: int = 4) -> list[tuple[int, int]]:
        if count < 0:
            raise ValueError("count must be non-negative")
        return [(base + i * width, self.mmio_read(base + i * width, width)) for i in range(count)]
