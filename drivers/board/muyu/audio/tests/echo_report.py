#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Validate echo-reducer activity in saved MuyuAudioBackend plists.

Reports lifetime counts, or increments between two snapshots of one boot.
Counts cannot measure acoustic echo loss or preservation of near-end speech.
"""
import argparse
import json
from pathlib import Path

from playback_report import read_backend, require

COUNTERS = (
    "ReferenceFrames", "CandidateFrames", "ReducedFrames", "Resets",
    "MissingPeriods", "BypassPeriods", "EarlyPeriods", "AlignedPeriods",
    "LatePeriods", "DiscardedPeriods",
)


def checked(node):
    counts = {}
    for name in (*COUNTERS, "PendingPeriods", "Snapshot"):
        value = node.get("CaptureEcho" + name)
        require(type(value) is int and 0 <= value < 1 << 64, "bad echo counter " + name)
        counts[name] = value
    require(counts["Snapshot"] and not counts["Snapshot"] % 2, "unfinished snapshot")
    require(counts["PendingPeriods"] <= 1, "invalid queue depth")
    require(counts["EarlyPeriods"] == sum(counts[key] for key in
            ("AlignedPeriods", "LatePeriods", "DiscardedPeriods", "PendingPeriods")), "queue balance")
    require(not counts["ReferenceFrames"] % 480, "partial playback period")
    require(not counts["ReducedFrames"] % 240, "partial mic period")
    require(counts["CandidateFrames"] == counts["ReducedFrames"] + 240 * counts["BypassPeriods"],
            "mic period accounting")
    require(not counts["CandidateFrames"] or counts["ReferenceFrames"], "missing reference history")
    return counts


def activity(first, second=None):
    start, end = (None, checked(first)) if second is None else (checked(first), checked(second))
    values = {k: end[k] - (start[k] if start else 0) for k in COUNTERS}
    if start:
        require(end["Snapshot"] > start["Snapshot"], "repeated or reversed snapshots")
        require(min(values.values()) >= 0, "counters reset between snapshots")
    n, r = values["CandidateFrames"], values["ReducedFrames"]
    return dict(scope="interval" if start else "boot", counts=values,
                pending_before=start["PendingPeriods"] if start else 0, pending_after=end["PendingPeriods"],
                processed_fraction=r / n if n else None, activity_observed=r != 0,
                acoustic_quality_measured=False)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("first", type=Path)
    parser.add_argument("second", nargs="?", type=Path)
    args = parser.parse_args(argv)
    try:
        result = activity(read_backend(args.first), read_backend(args.second) if args.second else None)
    except (ValueError, OverflowError) as exc:
        parser.error(str(exc))
    print(json.dumps(result, allow_nan=False, sort_keys=True))
    return 0 if result["activity_observed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
