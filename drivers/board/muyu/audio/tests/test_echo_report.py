#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise actual capture worker counters, XML/binary plists and interrupted snapshots."""
from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
import json
from pathlib import Path
import plistlib
import sys
import tempfile

import echo_report


def run(root, *rows):
    paths = []
    for i, row in enumerate(rows):
        p = root / f"private-marker{i}.plist"
        p.write_bytes(plistlib.dumps(row, fmt=plistlib.FMT_BINARY if i else plistlib.FMT_XML))
        paths.append(str(p))
    out, err = StringIO(), StringIO()
    with redirect_stdout(out), redirect_stderr(err):
        try:
            status = echo_report.main(paths)
        except SystemExit as error:
            status = error.code
    assert "private-marker" not in out.getvalue() + err.getvalue()
    return status, json.loads(out.getvalue()) if out.getvalue() else None


def check(root, actual):
    first = {k: 0 for k in actual}
    first["CaptureEchoSnapshot"] = 2
    assert run(root, first)[0] == 1
    active = dict(actual, IOClass="MuyuAudioBackend", IOName="private-marker")
    status, result = run(root, first, [active])
    assert status == 0 and result["scope"] == "interval"
    assert result["counts"]["AlignedPeriods"] == 95 and result["pending_after"] == 0
    assert not result["acoustic_quality_measured"] and 0.98 < result["processed_fraction"] <= 1
    assert run(root, [active])[0] == 0
    assert run(root, active, active)[0] == 2 and run(root, active, first)[0] == 2
    assert run(root, [active, active])[0] == 2
    assert run(root, active, dict(first, CaptureEchoSnapshot=1000))[0] == 2
    pending = dict(first, CaptureEchoPendingPeriods=1, CaptureEchoEarlyPeriods=1)
    assert run(root, pending, active)[0] == 0
    for name, value in (("ReferenceFrames", 0), ("ReferenceFrames", 479), ("Snapshot", 1),
                        ("Snapshot", 0), ("CandidateFrames", -1), ("ReducedFrames", 1),
                        ("BypassPeriods", True), ("ReducedFrames", 0), ("PendingPeriods", 2),
                        ("AlignedPeriods", 96), ("Resets", 1.0), ("LatePeriods", "1")):
        assert run(root, dict(active, **{"CaptureEcho" + name: value}))[0] == 2


if __name__ == "__main__":
    pairs = [line.split() for line in Path(sys.argv[1]).read_text().splitlines()]
    with tempfile.TemporaryDirectory() as tmp:
        check(Path(tmp), {k: int(v) for k, v in pairs})
    print("echo counters: worker, interval, queue, reset, partial and mixed snapshots PASS")
