# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Paired host timing including the real loader and a simulated DSP."""
import csv
import os
from pathlib import Path
import statistics
import subprocess
import sys

import make_native_rows


def fields(line):
    return dict(word.split("=", 1) for word in line.split())


def measure(model, temp, out, rounds, records):
    names = ("t937", "t938", "t939", "c937", "c938", "c939")
    for key in names:
        make_native_rows.generate(model, temp/key, int(key[1:]), key[0] == "c", True)
    for pair in range(24):
        offset = pair % 6
        inputs = names[offset:] + names[:offset]
        # A single cold call, then one warm call per input. Alternate both
        # directions. A session rollover must not silently become a warm call.
        samples = [inputs[-1], *inputs]
        order = ("step", "compact") if pair % 4 in (0, 3) else ("compact", "step")
        for slot, method in enumerate(order):
            p = subprocess.run([temp/method, method, model, *[temp/key for key in samples]],
                               env={**os.environ, "MUYU_CDSP_SHELL_PATH": str(temp/"mock.elf")},
                               capture_output=True, text=True, timeout=45)
            lines = p.stdout.splitlines()
            if p.returncode or len(lines) != 9:
                raise RuntimeError((method, p.returncode, p.stdout[-320:], p.stderr[-320:]))
            assert lines[0] == "transport=host-simulation"
            for index, line in enumerate(lines[1:-1]):
                f = fields(line)
                key = samples[index]
                assert int(f["frame"]) == index and f["matched"] == "8192" and f["rpc"] == "1"
                assert f["phase"] == ("warm" if index else "cold")
                assert int(f["tiles"]) == (48 if method == "compact" else 3200 if key[0] == "t" else 5120)
                records.append([pair, slot, method, key, f["phase"], int(f["tiles"]), int(f["ns"])])
            run = fields(lines[-1])
            assert run["profile"] == method and run["frames"] == run["rpc"] == "7"
            assert run["exits"] == "1" and run["maps"] == "3"
            rounds.append([pair, slot, method, 7, 7, 1, 3, int(run["wall_ns"]), int(run["release_ns"])])
    for name, columns, rows in (
        ("timings", "pair order method sample phase tiles ns", records),
        ("rounds", "pair order method frames RPCs exits maps wall_ns release_ns", rounds)
    ):
        with (out/(name+".csv")).open("w") as file:
            writer = csv.writer(file)
            writer.writerow(columns.split())
            writer.writerows(rows)


def main(model, temp, out):
    rounds, records = [], []
    measure(model, temp, out, rounds, records)
    ratios = []
    for i in range(24):
        durations = {r[2]: r[7] for r in rounds if r[0] == i}
        ratios.append(durations["step"]/durations["compact"])
    print("Host simulation only. Verified", len(records), "frames.")
    for method in ("step", "compact"):
        for group in ("t", "c"):
            t = sorted(r[-1] for r in records if r[2] == method and r[4] == "warm" and r[3].startswith(group))
            assert len(t) == 72
            print(method, group, "median ms", statistics.median(t)/1e6, "p95 ms", t[68]/1e6)
    print("Median paired old/new wall time ratio", statistics.median(ratios))


if __name__ == "__main__":
    main(*map(Path, sys.argv[1:]))
