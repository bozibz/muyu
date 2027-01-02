# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline unit tests for tools/devproxy protocol, client, mock, dry-run, and CLI."""
from __future__ import annotations

import contextlib
import io
from pathlib import Path
import sys
import unittest
from unittest import mock

REPO_ROOT = Path(__file__).resolve().parents[4]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools.lab.devproxy import (  # noqa: E402
    ABI_VERSION,
    DevProxyClient,
    DevProxyError,
    MockTransport,
    RANGE_ALLOW_MMIO,
    RANGE_DENY_DRAM,
    SshTransport,
    Status,
)
from tools.lab.devproxy.cli import main as cli_main  # noqa: E402
from tools.lab.devproxy.client import default_mock_policy  # noqa: E402
from tools.lab.devproxy.protocol import (  # noqa: E402
    FLAG_SYSTEM_DRAM,
    SM8635_APPS_RSC_DRV2_BASE,
    SM8635_DISP_RSC_DRV0_BASE,
    SM8635_DPU_READ_ONLY_RANGES,
    SM8635_PCIE0_ELBI_BASE,
    SM8635_PCIE0_PARF_BASE,
    SM8635_PM_READ_ONLY_RANGES,
    SM8635_RPMH_STATS_SRAM_BASE,
    SM8635_S2IDLE_READ_ONLY_RANGES,
    SM8635_SMEM_CARVEOUT_BASE,
    SM8635_TLMM_BASE,
    SM8635_TLMM_PIN_SIZE,
    UINT64_MAX,
    PolicyConfig,
    RangeEntry,
    decode_message,
    encode_message,
    range_fits_u64,
    ranges_overlap,
)


class DevProxyProtocolTests(unittest.TestCase):
    def test_framing_round_trip(self) -> None:
        raw = encode_message({"op": "mmio_read", "addr": 0x0C400000, "width": 4})
        self.assertTrue(raw.endswith(b"\n"))
        self.assertEqual(decode_message(raw), {"op": "mmio_read", "addr": 0x0C400000, "width": 4})
        with self.assertRaises(ValueError):
            decode_message(b"   \n")
        with self.assertRaises(ValueError):
            decode_message(b"[1, 2, 3]\n")

    def test_overflow_and_overlap_helpers(self) -> None:
        self.assertFalse(range_fits_u64(UINT64_MAX, 1))
        self.assertFalse(range_fits_u64(0xFFFFFFFFFFFFFFF8, 8))
        self.assertTrue(range_fits_u64(0xFFFFFFFFFFFFFFF0, 8))
        self.assertTrue(ranges_overlap(UINT64_MAX - 3, 8, 0x1000, 0x1000))
        self.assertFalse(ranges_overlap(0x1000, 0x1000, 0x2000, 0x1000))


class DevProxyClientTests(unittest.TestCase):
    def setUp(self) -> None:
        self.transport = MockTransport()
        self.client = DevProxyClient(self.transport)

    def test_info_and_ranges(self) -> None:
        info = self.client.info()
        self.assertEqual(info["abi_version"], ABI_VERSION)
        self.assertTrue(info["spmi_ready"])
        allow = self.client.ranges(RANGE_ALLOW_MMIO)
        deny = self.client.ranges(RANGE_DENY_DRAM)
        self.assertGreaterEqual(len(allow), 2)
        self.assertGreaterEqual(len(deny), 2)

    def test_privilege_and_disabled_gating(self) -> None:
        unpriv = DevProxyClient(MockTransport(is_admin=False))
        with self.assertRaises(DevProxyError) as ctx:
            unpriv.mmio_read(0x0C400000, 4)
        self.assertEqual(ctx.exception.status, Status.PERMISSION_DENIED)

        off_policy = default_mock_policy()
        off_policy.enabled = False
        disabled = DevProxyClient(MockTransport(off_policy))
        with self.assertRaises(DevProxyError) as ctx2:
            disabled.info()
        self.assertEqual(ctx2.exception.status, Status.DISABLED)

        # Empty deny or deny_incomplete must fail closed
        empty_deny = default_mock_policy()
        empty_deny.deny = []
        self.assertEqual(empty_deny.validate_mmio(0x0C400000, 4, is_write=False), Status.DRAM_EXCLUDED)
        self.assertEqual(empty_deny.validate_spmi_read(0, 0, 0, 1), Status.DRAM_EXCLUDED)
        self.assertEqual(empty_deny.validate_rpmh_read(0x17A20000, 4), Status.DRAM_EXCLUDED)

        inc_deny = default_mock_policy()
        inc_deny.deny_incomplete = True
        self.assertEqual(inc_deny.validate_mmio(0x0C400000, 4, is_write=False), Status.DRAM_EXCLUDED)

    def test_mmio_rw_alignment_boundaries_dram_and_audit(self) -> None:
        # 8/16/32/64-bit round-trips
        for width, val in ((1, 0xAB), (2, 0xBEEF), (4, 0xDEADBEEF), (8, 0x0102030405060708)):
            self.client.mmio_write(0x0C400010, val, width)
            self.assertEqual(self.client.mmio_read(0x0C400010, width), val)

        # Read-only MMIO range
        self.assertEqual(self.client.mmio_read(0x00400000, 4), 0)
        with self.assertRaises(DevProxyError) as ctx:
            self.client.mmio_write(0x00400000, 1, 4)
        self.assertEqual(ctx.exception.status, Status.READ_ONLY)

        # Bad width / unaligned / boundary / overflow / DRAM
        with self.assertRaises(DevProxyError) as ctx:
            self.client.mmio_read(0x0C400000, 3)
        self.assertEqual(ctx.exception.status, Status.BAD_WIDTH)

        with self.assertRaises(DevProxyError) as ctx:
            self.client.mmio_read(0x0C400002, 4)
        self.assertEqual(ctx.exception.status, Status.UNALIGNED)

        with self.assertRaises(DevProxyError) as ctx:
            self.client.mmio_read(0x0C400000 - 4, 4)
        self.assertEqual(ctx.exception.status, Status.OUT_OF_RANGE)

        with self.assertRaises(DevProxyError) as ctx:
            self.client.mmio_read(0x0C410000, 4)
        self.assertEqual(ctx.exception.status, Status.OUT_OF_RANGE)

        with self.assertRaises(DevProxyError) as ctx:
            self.client.mmio_read(0xFFFFFFFFFFFFFFF8, 8)
        self.assertEqual(ctx.exception.status, Status.OVERFLOW)

        with self.assertRaises(DevProxyError) as ctx:
            self.client.mmio_read(0x80000000, 4)
        self.assertEqual(ctx.exception.status, Status.DRAM_EXCLUDED)

        # cmd-db is excluded from MMIO R/W
        with self.assertRaises(DevProxyError) as ctx:
            self.client.mmio_read(0x81C60000, 4)
        self.assertEqual(ctx.exception.status, Status.DRAM_EXCLUDED)

        stats = self.client.audit_stats()
        self.assertEqual(stats["mmio_writes"], 4)
        self.assertGreaterEqual(stats["denied_count"], 6)
        self.assertGreaterEqual(len(self.transport.audit_log), 5)

    def test_spmi_and_rpmh_read_only(self) -> None:
        self.transport.spmi_regs[(1, 0x20, 0x04)] = 0xAA
        self.transport.spmi_regs[(1, 0x20, 0x05)] = 0x55
        self.assertEqual(self.client.spmi_read(1, 0x20, 0x04, 2), b"\xaa\x55")

        for args in ((16, 0, 0, 1), (0, 0x100, 0, 1), (0, 0, 0, 9), (0, 0, 0xFF, 2)):
            with self.assertRaises(DevProxyError):
                self.client.spmi_read(*args)

        self.transport._write_bytes(self.transport.rpmh_mem, 0x17A20000, 4, 0x12345678)
        self.transport._write_bytes(self.transport.rpmh_mem, 0x81C60000, 4, 0x0C0330DB)
        self.assertEqual(self.client.rpmh_read(0x17A20000, 4), 0x12345678)
        self.assertEqual(self.client.rpmh_read(0x81C60000, 4), 0x0C0330DB)

        # TCS rejects non-4-byte reads; cmd-db allows 1/2/4/8-byte reads
        with self.assertRaises(DevProxyError) as ctx:
            self.client.rpmh_read(0x17A20000, 8)
        self.assertEqual(ctx.exception.status, Status.BAD_WIDTH)

        # General DRAM rejected by RPMh read too
        with self.assertRaises(DevProxyError) as ctx:
            self.client.rpmh_read(0x80000000, 4)
        self.assertEqual(ctx.exception.status, Status.DRAM_EXCLUDED)

        # Direct RPMh write attempt rejected
        resp = self.transport.request({"op": "rpmh_read", "addr": 0x17A20000, "width": 4, "is_write": True})
        self.assertEqual(Status(resp["status"]), Status.READ_ONLY)

    def test_dry_run_never_mutates_transport(self) -> None:
        policy = default_mock_policy()
        transport = MockTransport(policy)
        client = DevProxyClient(transport, dry_run=True, local_policy=policy)
        client.mmio_write(0x0C400000, 0xCAFEBABE, 4)
        self.assertEqual(transport.stats["mmio_writes"], 0)
        self.assertEqual(len(transport.audit_log), 0)
        self.assertEqual(len(client.dry_run_log), 1)

        with self.assertRaises(DevProxyError) as ctx:
            client.mmio_write(0x80000000, 1, 4)
        self.assertEqual(ctx.exception.status, Status.DRAM_EXCLUDED)

    def test_ssh_transport_command_and_round_trip(self) -> None:
        ssh = SshTransport("root@pad.local", remote_cmd="/usr/local/sbin/devproxy-helper", ssh_args=("-p", "2222"))
        self.assertEqual(
            ssh.build_command(),
            ["ssh", "-o", "BatchMode=yes", "-p", "2222", "--", "root@pad.local", "/usr/local/sbin/devproxy-helper"],
        )
        fake_proc = mock.Mock()
        fake_proc.stdin = io.BytesIO()
        fake_proc.stdout = io.BytesIO(encode_message({"status": 0, "value": 0x42}))
        fake_proc.stderr = io.BytesIO(b"")
        fake_proc.wait.return_value = 0
        with mock.patch("subprocess.Popen", return_value=fake_proc):
            client = DevProxyClient(ssh)
            self.assertEqual(client.mmio_read(0x0C400000, 4), 0x42)
            client.close()
        self.assertTrue(fake_proc.stdin.closed)
        self.assertTrue(fake_proc.stdout.closed)
        self.assertTrue(fake_proc.stderr.closed)

    def test_llcc_read_only_and_reserved_deny(self) -> None:
        llcc_addrs = (0x25034000, 0x2503400C, 0x2580C004, 0x25821060, 0x25821064, 0x25821130)
        for addr in llcc_addrs:
            self.assertEqual(self.client.mmio_read(addr, 4), 0)
            with self.assertRaises(DevProxyError) as ctx:
                self.client.mmio_write(addr, 0x1234, 4)
            self.assertEqual(ctx.exception.status, Status.READ_ONLY)
        for addr in (0xFF800000, 0xFFB7FFFC, 0x80000000):
            with self.assertRaises(DevProxyError) as ctx:
                self.client.mmio_read(addr, 4)
            self.assertEqual(ctx.exception.status, Status.DRAM_EXCLUDED)
            with self.assertRaises(DevProxyError) as ctx:
                self.client.mmio_write(addr, 1, 4)
            self.assertEqual(ctx.exception.status, Status.DRAM_EXCLUDED)

    def test_sm8635_pm_and_dpu_read_only_audit(self) -> None:
        for base, size, _ in SM8635_PM_READ_ONLY_RANGES + SM8635_DPU_READ_ONLY_RANGES:
            self.assertEqual(self.client.mmio_read(base, 4), 0)
            self.assertEqual(self.client.mmio_read(base + size - 4, 4), 0)
            with self.assertRaises(DevProxyError) as ctx:
                self.client.mmio_write(base, 1, 4)
            self.assertEqual(ctx.exception.status, Status.READ_ONLY)
            with self.assertRaises(DevProxyError) as ctx2:
                self.client.mmio_write(base + size - 4, 1, 4)
            self.assertEqual(ctx2.exception.status, Status.READ_ONLY)

        # Reserved TLMM GPIOs (8..11, 56..60) must never be readable.
        for gpio in (8, 11, 56, 60):
            with self.assertRaises(DevProxyError) as ctx:
                self.client.mmio_read(SM8635_TLMM_BASE + gpio * SM8635_TLMM_PIN_SIZE, 4)
            self.assertEqual(ctx.exception.status, Status.OUT_OF_RANGE)

        # Writes rejected as READ_ONLY before allow-list lookup even on a bare policy.
        bare = PolicyConfig(
            allow=[],
            deny=[RangeEntry(RANGE_DENY_DRAM, 0x80000000, 0x40000000, FLAG_SYSTEM_DRAM, "memory")],
            enabled=True,
        )
        for base, _, _ in SM8635_PM_READ_ONLY_RANGES + SM8635_DPU_READ_ONLY_RANGES:
            self.assertEqual(bare.validate_mmio(base, 4, is_write=True), Status.READ_ONLY)
            self.assertEqual(bare.validate_mmio(base, 4, is_write=False), Status.OUT_OF_RANGE)
        self.assertEqual(bare.validate_mmio(SM8635_APPS_RSC_DRV2_BASE, 4, is_write=True), Status.READ_ONLY)

        # SMEM sits inside DRAM carveout: strictly DRAM_EXCLUDED on both read and write.
        for addr in (SM8635_SMEM_CARVEOUT_BASE, 0x81EFFFFC, 0x81C60000, 0x80000000):
            with self.assertRaises(DevProxyError) as ctx:
                self.client.mmio_read(addr, 4)
            self.assertEqual(ctx.exception.status, Status.DRAM_EXCLUDED)
            with self.assertRaises(DevProxyError) as ctx2:
                self.client.mmio_write(addr, 1, 4)
            self.assertEqual(ctx2.exception.status, Status.DRAM_EXCLUDED)

        # Provisional unverified PDC base remains unexposed.
        with self.assertRaises(DevProxyError) as ctx:
            self.client.mmio_read(0x0B220000, 4)
        self.assertEqual(ctx.exception.status, Status.OUT_OF_RANGE)

    def test_sm8635_s2idle_ro2_and_audit_helpers(self) -> None:
        import struct
        from tools.lab.devproxy.s2idle_audit import (
            DDR_STATS_MAGIC,
            DISP_RSC_DRV0_TCS_BASE,
            PCIE0_ELBI_SYS_CTRL_PA,
            PCIE0_PARF_LTSSM_PA,
            PCIE0_PORT_DEBUG1_PA,
            RPMH_STATS_SRAM_BASE,
            RPMH_STATS_SRAM_SIZE,
            XO_TICKS_PER_SEC,
            decode_rpmh_stats_sram,
            read_pcie0_elbi,
            scan_disp_rsc_drv0,
        )

        # Allow-list matching, boundaries, OOB, and write rejection for all 4 s2idle RO2 windows.
        for base, size, _ in SM8635_S2IDLE_READ_ONLY_RANGES:
            self.assertEqual(self.client.mmio_read(base, 4), 0)
            self.assertEqual(self.client.mmio_read(base + size - 4, 4), 0)
            with self.assertRaises(DevProxyError) as ctx:
                self.client.mmio_read(base - 4, 4)
            self.assertEqual(ctx.exception.status, Status.OUT_OF_RANGE)
            with self.assertRaises(DevProxyError) as ctx2:
                self.client.mmio_read(base + size, 4)
            self.assertEqual(ctx2.exception.status, Status.OUT_OF_RANGE)
            with self.assertRaises(DevProxyError) as ctx3:
                self.client.mmio_write(base, 1, 4)
            self.assertEqual(ctx3.exception.status, Status.READ_ONLY)
            with self.assertRaises(DevProxyError) as ctx4:
                self.client.mmio_write(base + size - 4, 1, 4)
            self.assertEqual(ctx4.exception.status, Status.READ_ONLY)

        # Write rejection before allow-list lookup on bare policy.
        bare = PolicyConfig(
            allow=[],
            deny=[RangeEntry(RANGE_DENY_DRAM, 0x80000000, 0x40000000, FLAG_SYSTEM_DRAM, "memory")],
            enabled=True,
        )
        for base, _, _ in SM8635_S2IDLE_READ_ONLY_RANGES:
            self.assertEqual(bare.validate_mmio(base, 4, is_write=True), Status.READ_ONLY)
            self.assertEqual(bare.validate_mmio(base, 4, is_write=False), Status.OUT_OF_RANGE)

        # Verify decoder for rpmh-stats-sram ASCII magic tags and DDR_STATS magic 0xA1157A75.
        buf = bytearray(RPMH_STATS_SRAM_SIZE)
        buf[0x00:0x04] = b"aosd"
        struct.pack_into("<I", buf, 0x04, 7)
        struct.pack_into("<Q", buf, 0x08, 100)
        struct.pack_into("<Q", buf, 0x10, 200)
        struct.pack_into("<Q", buf, 0x18, 2 * XO_TICKS_PER_SEC)
        buf[0x48:0x4C] = b"cxsd"
        struct.pack_into("<I", buf, 0x4C, 3)
        struct.pack_into("<I", buf, 0xB8, DDR_STATS_MAGIC)
        decoded = decode_rpmh_stats_sram(bytes(buf))
        tags = {e["tag"]: e for e in decoded["entries"]}
        self.assertIn("aosd", tags)
        self.assertEqual(tags["aosd"]["count"], 7)
        self.assertEqual(tags["aosd"]["accumulated_s"], 2.0)
        self.assertIn("cxsd", tags)
        self.assertEqual(tags["cxsd"]["count"], 3)
        self.assertEqual(decoded["ddr_stats_magic_hits"][0]["offset"], 0xB8)

        # Verify read_pcie0_elbi helper.
        self.transport._write_bytes(self.transport.mmio_mem, PCIE0_PORT_DEBUG1_PA, 4, 1 << 4)
        self.transport._write_bytes(self.transport.mmio_mem, PCIE0_ELBI_SYS_CTRL_PA, 4, 1 << 4)
        self.transport._write_bytes(self.transport.mmio_mem, PCIE0_PARF_LTSSM_PA, 4, (1 << 8) | 0x11)
        pcie = read_pcie0_elbi(self.client)
        self.assertTrue(pcie["dbi_port_debug1"]["link_up"])
        self.assertTrue(pcie["elbi_plus_04"]["bit4_pme_turn_off"])
        self.assertEqual(pcie["parf_ltssm"]["state"], "0x11")
        self.assertTrue(pcie["parf_ltssm"]["enabled"])

        # Verify scan_disp_rsc_drv0 detects repeating stride across 0x0af21c00..0x0af23fff.
        for slot in range(3):
            self.transport._write_bytes(self.transport.mmio_mem, DISP_RSC_DRV0_TCS_BASE + slot * 0x150, 4, 0x1)
        disp = scan_disp_rsc_drv0(self.client, start=DISP_RSC_DRV0_TCS_BASE, end=DISP_RSC_DRV0_TCS_BASE + 0x500)
        self.assertEqual(disp["nonzero_count"], 3)
        self.assertEqual(disp["stride_candidates"][0]["stride"], "0x150")
        self.assertEqual(disp["stride_candidates"][0]["estimated_slots"], 3)

        # CLI smoke test for audit-s2idle --mock.
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = cli_main(["--mock", "audit-s2idle", "--rpmh-stats", "--pcie0-elbi"])
        self.assertEqual(rc, 0)
        self.assertIn("rpmh_stats_sram", out.getvalue())
        self.assertIn("pcie0_elbi", out.getvalue())

        # Empty-flag invocation rejected with exit code 2.
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            rc = cli_main(["--mock", "audit-s2idle"])
        self.assertEqual(rc, 2)

        # Silence unused import lint if any constant is checked directly.
        self.assertEqual(
            (SM8635_RPMH_STATS_SRAM_BASE, SM8635_PCIE0_ELBI_BASE, SM8635_PCIE0_PARF_BASE, SM8635_DISP_RSC_DRV0_BASE),
            (RPMH_STATS_SRAM_BASE, 0x60000000, 0x01C00000, 0x0AF20000),
        )

    def test_cli_mock_and_dry_run(self) -> None:
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = cli_main(["--mock", "--dry-run", "mmio-write", "0x0c400000", "0x1234", "--width", "4"])
        self.assertEqual(rc, 0)
        self.assertIn("dry_run", buf.getvalue())

        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = cli_main(["--mock", "info"])
        self.assertEqual(rc, 0)
        self.assertIn('"abi_version": 1', buf.getvalue())


if __name__ == "__main__":
    unittest.main()
