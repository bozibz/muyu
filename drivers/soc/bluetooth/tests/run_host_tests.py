#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile and run all Sm8750Bluetooth host unit tests under ASan + UBSan."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

HFP_TESTS = ("hfp_negotiation_host",)
SCO_TESTS = (
    "voice_host",
    "voice_route_host",
    "voice_admission_host",
    "voice_control_host",
    "voice_coexist_host",
    "voice_media_host",
    "voice_long_host",
    "voice_stock_host",
)

VOICE_TESTS = HFP_TESTS + SCO_TESTS
CPP_TESTS = (
    "bt_coex_host",
    "bt_host",
    "bt_bringup_host",
    "h4_att_mtu_replay",
    "h4_decoder_replay",
    "hci_shim",
    *VOICE_TESTS,
    "nvm",
    "sleep_resume_host",
    "uart_irq",
)

SANITIZER_FLAGS = (
    "-O1",
    "-g",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-fsanitize=address,undefined",
    "-fno-sanitize-recover=all",
    "-fno-omit-frame-pointer",
)


def run_cmd(cmd: list[str]) -> None:
    subprocess.run(cmd, check=True)


def run_suite(out_dir: Path, suite: str = "all", ffmpeg: Path | None = None) -> None:
    bt_dir = Path(__file__).resolve().parents[1]
    repo = bt_dir.parents[2]
    wifi_dir = repo / "drivers/soc/wifi"
    board_toml = repo / "boards/muyu/board.toml"
    board_header = out_dir / "MuyuWifiBoard.h"

    cxx = os.environ.get("CXX", "clang++")
    cc = os.environ.get("CC", "cc")

    if suite == "all":
        run_cmd([sys.executable, "-B", str(wifi_dir / "board-header.py"), str(board_toml), str(board_header)])

    cpp_flags = [
        "-std=c++20",
        *SANITIZER_FLAGS,
        "-I",
        str(bt_dir),
        "-I",
        str(out_dir),
        "-I",
        str(wifi_dir / "include"),
        "-I",
        str(repo / "drivers/common/include"),
    ]

    passed = 0
    tests = {"all": CPP_TESTS, "voice": VOICE_TESTS, "hfp": HFP_TESTS, "sco": SCO_TESTS}[suite]
    for name in tests:
        src = bt_dir / "tests" / f"{name}.cpp"
        bin_path = out_dir / name
        run_cmd([cxx, *cpp_flags, str(src), "-o", str(bin_path)])
        run_cmd([str(bin_path)])
        print(f"PASS {name}")
        passed += 1

    if suite != "sco":
        run_cmd([sys.executable, "-B", str(bt_dir / "tests/check_muyu_hfp.py"), "--self-test"])
    if suite != "hfp":
        for script in ("check_muyu_bt_controller", "check_muyu_bt_routes",
                       "check_voice_history", "check_muyu_msbc"):
            run_cmd([sys.executable, "-B", str(bt_dir / "tests" / f"{script}.py"), "--self-test"])
        pipe = out_dir / "voice_msbc_transport"
        run_cmd([cxx, *cpp_flags, str(bt_dir / "tests/voice_msbc_transport.cpp"), "-o", str(pipe)])
        if ffmpeg is not None:
            run_cmd([sys.executable, "-B", str(bt_dir / "tests/check_muyu_msbc.py"),
                     "--ffmpeg", str(ffmpeg), "--transport", str(pipe)])
        if suite in ("all", "voice"):
            trace = out_dir / "voice_replay"
            run_cmd([cxx, *cpp_flags, str(bt_dir / "replay/main.cpp"), "-o", str(trace)])
            run_cmd([sys.executable, "-B", str(bt_dir / "replay/test_cli.py"), str(trace), str(pipe)])
    if suite != "all":
        print(f"PASS: {passed}/{len(tests)} Bluetooth {suite} host tests")
        return

    with tempfile.TemporaryDirectory(prefix="bt-fw-host-") as fw_tmp:
        inc = Path(fw_tmp)
        (inc / "sys").mkdir()
        (inc / "IOKit").mkdir()
        (inc / "sys/systm.h").write_text("#include <string.h>\n#include <errno.h>\n", encoding="utf-8")
        (inc / "IOKit/IOLib.h").write_text(
            "#include <stddef.h>\n"
            "extern void *bt_fw_alloc(size_t);\n"
            "extern void bt_fw_free(void *);\n"
            "#define IOMallocType(t) ((t *)bt_fw_alloc(sizeof(t)))\n"
            "#define IOFreeType(p,t) bt_fw_free(p)\n"
            "#define IOLog(...) ((void)0)\n",
            encoding="utf-8",
        )
        fw_bin = out_dir / "firmware_host"
        run_cmd([
            cc,
            "-std=c11",
            *SANITIZER_FLAGS,
            "-I",
            str(inc),
            "-I",
            str(bt_dir),
            "-I",
            str(repo / "drivers/soc/adsp"),
            str(bt_dir / "tests/firmware_host.c"),
            str(bt_dir / "BtFirmware.c"),
            str(repo / "drivers/soc/adsp/FatVolume.c"),
            "-o",
            str(fw_bin),
        ])
        run_cmd([str(fw_bin)])
        print("PASS firmware_host")
        passed += 1

    print(f"PASS: {passed}/{len(CPP_TESTS) + 1} Bluetooth host tests")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, help="Output directory for generated headers and test binaries")
    group = parser.add_mutually_exclusive_group()
    for suite in ("hfp", "sco", "voice"):
        group.add_argument(f"--{suite}-only", dest="suite", action="store_const", const=suite,
                           help=f"Run only {suite} tests (voice includes HFP, SCO and replay)")
    parser.set_defaults(suite="all")
    parser.add_argument("--ffmpeg", type=Path, help="Also test the mSBC loop with this local FFmpeg executable")
    args = parser.parse_args()

    if args.suite == "hfp" and args.ffmpeg:
        parser.error("--ffmpeg requires SCO transport tests")
    if args.out is not None:
        args.out.mkdir(parents=True, exist_ok=True)
        run_suite(args.out.resolve(), args.suite, args.ffmpeg)
    else:
        with tempfile.TemporaryDirectory(prefix="bt-host-tests-") as tmp:
            run_suite(Path(tmp), args.suite, args.ffmpeg)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
