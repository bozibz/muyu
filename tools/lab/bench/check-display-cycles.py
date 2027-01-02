#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify ordinary display off/on cycles without counting them as system sleep."""
import argparse
from pathlib import Path
import re
import runpy


sleep = runpy.run_path(str(Path(__file__).with_name("check-sleep.py")))
field = sleep["field"]


def check_fallback(before, after, kernel_log):
    """Require one lazy RAW session, with both driver and guest completion evidence."""
    def delta(key):
        pattern = rf'"piano-video-vt-{key}" = (\d+)$'
        return int(field(after, pattern)) - int(field(before, pattern))

    # A direct-only run can have just as many decoded frames. Correlate the
    # allocation, successful non-ZC open and clean close by slot and session.
    allocation = field(kernel_log, r"V6 mixed-arena slot=(\d+) lazy fallback RAW allocated count=(\d+) "
                                   r"\(\d+ MiB\) separate backing sid=([0-9a-f]{8})")
    slot, count, sid = allocation
    opening = rf"V6 native open ok slot={slot} session {sid} codec \d+ (\d+x\d+ \d+bit) [^\n]* zc 0$"
    closing = (rf"V6 native close session {sid} slot {slot} result 0 gone 0 ETB (\d+) EBD (\d+) PSC 1 decoded (\d+) "
               r"drain-ack \d+ LAST \d+ STOP 1/1 CLOSE 1 held 0 watchdog 0 fault-bits 00000000$")
    geometry = field(kernel_log, opening)
    queued, returned, decoded = map(int, field(kernel_log, closing))
    if not (kernel_log.index("lazy fallback RAW allocated") <
            kernel_log.index(f"V6 native open ok slot={slot} session {sid} ") <
            kernel_log.index(f"V6 native close session {sid} ")):
        raise ValueError("unexpected fallback session order")
    copied = delta("zc-misses")
    if (int(count) < 2 or queued != returned or queued != delta("dec-frames-in") or
            not 0 < copied == delta("dec-frames") <= decoded <= queued or delta("zc-hits") != 0):
        raise ValueError("fallback counters disagree or window contains other sessions")
    return f"Separate RAW backing: {geometry}, {count} buffers, {decoded} decoded, {copied} copied, clean close"


def check(before, after, log, require_vt=False, require_decode=False, fallback_log=None):
    for pattern in (r"^kern.boottime: (.+)$", r"^(\d+)$", r"; suspends (\d+) \(aborted (\d+)\)",
                    r'"piano-dpu-cold-sleeps" = (\d+)', r'"piano-dpu-cold-wakes" = (\d+)',
                    r'"piano-dpu-cold-failures" = (\d+)', r'"piano-dpu-frame-stalls" = (\d+)',
                    r'"muyu-display-restored" = (\d+)'):
        if field(before, pattern) != field(after, pattern):
            raise ValueError(f"boot, WindowServer, system sleep or display counters changed ({pattern})")
    for data in (before, after):
        for prop, expected in (("muyu-display-phase", '"active"'), ("piano-dpu-panel", '"awake"'),
                               ("piano-display-scanout", "Yes")):
            if field(data, rf'"{prop}" = (\S+)$') != expected:
                raise ValueError(f"inactive display at endpoint ({prop})")
        if int(field(data, r'"brightness"=\{[^}]*"value"=(\d+)')) <= 0:
            raise ValueError("backlight off at endpoint")

    ws = field(before, r"^(\d+)$")
    count, pid = field(log, r"^PASS cycles=(\d+) WindowServer=(\d+)$")
    if pid != ws or int(count) == 0 or not log.rstrip().endswith(f"PASS cycles={count} WindowServer={pid}"):
        raise ValueError("missing or mismatched final display result")
    # Polls may report the old state for a while. Require the full ordered
    # transition for every request and reject a late fault or a partial log.
    complete = 0
    waiting = "initial"
    for line in log.strip().splitlines()[:-1]:
        match = re.fullmatch(r"\d\d:\d\d:\d\d (\d+) (requesting display sleep|phase=(\S*) brightness=(\d*))", line)
        if not match:
            raise ValueError(f"unexpected display log line: {line}")
        index, _, phase, level = match.groups()
        if int(index) != complete + int(waiting != "initial"):
            raise ValueError("out-of-order display cycle")
        if phase is None:
            if waiting != "request":
                raise ValueError("unexpected display sleep request")
            waiting = "blanked"
        elif phase == "fault" or waiting == "request":
            raise ValueError("display fault or unexpected phase")
        elif waiting == "blanked" and phase == "blanked" and level == "0":
            waiting = "active"
        elif waiting in ("initial", "active") and phase == "active" and level and int(level) > 0:
            complete += int(waiting == "active")
            waiting = "request"
    if waiting != "request" or complete != int(count):
        raise ValueError("missing blanked or active confirmation")
    noun = "cycle" if complete == 1 else "cycles"
    summary = f"{complete} display {noun}, WindowServer {ws} unchanged, no system sleep or new frame stalls"
    if require_vt or require_decode or fallback_log is not None:
        summary += "\n" + sleep["check_video"](before, after, require_decode)
    if fallback_log is not None:
        summary += "\n" + check_fallback(before, after, fallback_log)
    return summary


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", type=Path)
    parser.add_argument("after", type=Path)
    parser.add_argument("log", type=Path, help="complete output of display-cycles.sh")
    parser.add_argument("--require-vt", action="store_true")
    parser.add_argument("--require-vt-decode", action="store_true")
    parser.add_argument("--fallback-log", type=Path,
                        help="require a single separate RAW session in the matching kernel log")
    args = parser.parse_args()
    try:
        print(check(args.before.read_text(), args.after.read_text(), args.log.read_text(),
                    args.require_vt, args.require_vt_decode,
                    args.fallback_log.read_text() if args.fallback_log else None))
    except (ValueError, OSError) as error:
        parser.exit(1, f"FAIL: {error}\n")
