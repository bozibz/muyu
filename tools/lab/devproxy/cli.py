# SPDX-License-Identifier: BSD-2-Clause-Patent
"""CLI wrapper for tools/devproxy."""
from __future__ import annotations

import argparse
import json
import sys
from typing import Sequence

from .client import DevProxyClient, MockTransport, SshTransport, default_mock_policy
from .protocol import DevProxyError
from .s2idle_audit import (
    decode_rpmh_stats_sram,
    dump_rpmh_stats_sram,
    read_pcie0_elbi,
    scan_disp_rsc_drv0,
)


def _parse_int(value: str) -> int:
    return int(value, 0)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="devproxy", description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--ssh", metavar="HOST", help="Connect to remote root helper over SSH stdio tunnel")
    mode.add_argument("--mock", action="store_true", help="Use offline in-memory MockTransport")
    parser.add_argument("--remote-cmd", default="sudo muyu-devproxy-helper", help="Remote helper command for --ssh")
    parser.add_argument("--dry-run", action="store_true", help="Validate locally and log without executing I/O")

    sub = parser.add_subparsers(dest="cmd", required=True)
    sub.add_parser("info")
    p_ranges = sub.add_parser("ranges")
    p_ranges.add_argument("--kind", type=_parse_int, default=None)

    p_rd = sub.add_parser("mmio-read")
    p_rd.add_argument("addr", type=_parse_int)
    p_rd.add_argument("--width", type=_parse_int, default=4)

    p_wr = sub.add_parser("mmio-write")
    p_wr.add_argument("addr", type=_parse_int)
    p_wr.add_argument("value", type=_parse_int)
    p_wr.add_argument("--width", type=_parse_int, default=4)

    p_spmi = sub.add_parser("spmi-read")
    p_spmi.add_argument("sid", type=_parse_int)
    p_spmi.add_argument("periph", type=_parse_int)
    p_spmi.add_argument("reg", type=_parse_int)
    p_spmi.add_argument("--count", type=_parse_int, default=1)

    p_rpmh = sub.add_parser("rpmh-read")
    p_rpmh.add_argument("addr", type=_parse_int)
    p_rpmh.add_argument("--width", type=_parse_int, default=4)

    sub.add_parser("audit-stats")

    p_s2 = sub.add_parser(
        "audit-s2idle",
        help="Read-only SM8635 s2idle audit helpers (opt-in flags for clock-gated blocks)",
    )
    p_s2.add_argument("--rpmh-stats", action="store_true", help="Dump and decode 0x400-byte rpmh-stats-sram")
    p_s2.add_argument("--pcie0-elbi", action="store_true", help="Read PCIe0 DBI/ELBI+0x04 and PARF (ONLY while en0 enabled)")
    p_s2.add_argument("--disp-rsc", action="store_true", help="Scan disp-rsc-drv0 0x0af21c00..0x0af23fff (ONLY while display lit)")
    p_s2.add_argument("--hex", action="store_true", help="Include raw hex bytes for --rpmh-stats")
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    if args.mock:
        policy = default_mock_policy()
        transport = MockTransport(policy)
        local_policy = policy if args.dry_run else None
    else:
        transport = SshTransport(args.ssh, remote_cmd=args.remote_cmd)
        local_policy = None

    try:
        with DevProxyClient(transport, dry_run=args.dry_run, local_policy=local_policy) as client:
            if args.cmd == "info":
                print(json.dumps(client.info(), indent=2))
            elif args.cmd == "ranges":
                print(json.dumps([r.to_dict() for r in client.ranges(args.kind)], indent=2))
            elif args.cmd == "mmio-read":
                val = client.mmio_read(args.addr, args.width)
                print(f"0x{val:0{args.width * 2}x}")
            elif args.cmd == "mmio-write":
                client.mmio_write(args.addr, args.value, args.width)
                if args.dry_run:
                    print(json.dumps({"dry_run": True, "actions": client.dry_run_log}, indent=2))
                else:
                    print("ok")
            elif args.cmd == "spmi-read":
                data = client.spmi_read(args.sid, args.periph, args.reg, args.count)
                print(data.hex(" "))
            elif args.cmd == "rpmh-read":
                val = client.rpmh_read(args.addr, args.width)
                print(f"0x{val:0{args.width * 2}x}")
            elif args.cmd == "audit-stats":
                print(json.dumps(client.audit_stats(), indent=2))
            elif args.cmd == "audit-s2idle":
                if not (args.rpmh_stats or args.pcie0_elbi or args.disp_rsc):
                    print("devproxy error: specify at least one of --rpmh-stats, --pcie0-elbi, --disp-rsc", file=sys.stderr)
                    return 2
                report: dict[str, object] = {}
                if args.rpmh_stats:
                    raw = dump_rpmh_stats_sram(client)
                    decoded = decode_rpmh_stats_sram(raw)
                    if args.hex:
                        decoded["raw_hex"] = raw.hex()
                    report["rpmh_stats_sram"] = decoded
                if args.pcie0_elbi:
                    report["pcie0_elbi"] = read_pcie0_elbi(client)
                if args.disp_rsc:
                    report["disp_rsc_drv0"] = scan_disp_rsc_drv0(client)
                print(json.dumps(report, indent=2))
    except DevProxyError as exc:
        print(f"devproxy error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
