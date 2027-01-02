#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify one --video --idle-handoff-smoke --json report with its scoped PianoVideo log."""
import argparse
import json
import re
from pathlib import Path


def verify(report, log):
    enc = report.get("encoder", {})
    dec = report.get("decoders", [])
    delta = report.get("vtpv_delta", {})
    expected = dict(enc_frames_delta=1, dec_sessions_delta=2, dec_frames_in_delta=2,
                    dec_frames_delta=2, errors_delta=0, dropped_delta=0, refused_delta=0)
    valid = bool(report.get("mode") == "idle-handoff-smoke" and report.get("delivery_ok") and
                 report.get("counters_available") and report.get("counters_ok") and
                 report.get("distinct_sessions") and report.get("idle_ms", 0) >= 650 and
                 report.get("decoded_frames") == 2 and len(dec) == 2 and
                 all(d.get("ok") and d.get("hw_used") and d.get("hw_property_ok") and
                     d.get("matching_x420") and d.get("decoded_frames") == 1 and
                     d.get("status") == d.get("errors") == 0 for d in dec) and
                 enc.get("ok") and enc.get("hw_encoder_used") and enc.get("hw_encoder_prop_ok") and
                 enc.get("width") == 3840 and enc.get("height") == 2160 and
                 enc.get("keyframe_count") == enc.get("encoded_frames") == 1 and
                 enc.get("hvcc_profile_idc") == 2 and
                 enc.get("hvcc_bit_depth_luma") == enc.get("hvcc_bit_depth_chroma") == 10 and
                 all(delta.get(k) == v for k, v in expected.items()))
    # Native eviction prints an eight-digit hex SID. VT retirement prints decimal.
    evictions = [(i, int(m[1], 16)) for i, line in enumerate(log.splitlines())
                 if (m := re.search(r"budget evicting idle LRU session ([0-9a-fA-F]{8})\b", line))]
    confirmations = [(i, int(m[1])) for i, line in enumerate(log.splitlines())
                     if (m := re.search(r"budget retirement confirmed session (\d+)\b", line))]
    confirmed = (len(evictions) == len(confirmations) == 1 and
                 evictions[0][0] < confirmations[0][0] and 0 < evictions[0][1] == confirmations[0][1])
    errors = bool(re.search(r"poll failed rc=|first-error stage |worker close session \d+ status -?\b[1-9]", log))
    return {"all_ok": valid and confirmed and not errors, "workload_ok": valid,
            "eviction_status": "confirmed" if confirmed else
            ("incomplete-or-ambiguous" if evictions or confirmations else "not-observed"),
            "retired_sid": evictions[0][1] if confirmed else None, "driver_error": errors}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path)
    parser.add_argument("driver_events", type=Path, help="PianoVideo events from this run only, in time order")
    args = parser.parse_args()
    result = verify(json.loads(args.report.read_text()), args.driver_events.read_text())
    print(json.dumps(result, sort_keys=True))
    raise SystemExit(0 if result["all_ok"] else 1)
