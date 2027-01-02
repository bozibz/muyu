#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Synthetic CLI, framing and redaction checks. No external input data."""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def report(op, payload, rid=0x22, protocol=0x31, source=0x38):
    size = {0x22: 16, 0x23: 32, 0x24: 64, 0x26: 64}[rid]
    body = bytes((rid, protocol, source, 0x80, op, len(payload))) + bytes(payload)
    return (body + bytes((sum(body) & 255,))).ljust(size, b"\0")


def attach(state=0x23, error=0, current=0):
    return report(0xA2, [1, error, 255, state] + [0]*8 + [current], 0x23)


def android(*reports):
    return b"".join(bytes((0xAA, len(p))) + p for p in reports)


def transmit(op, value):
    body = bytes((0x4E, 0x31, 0x80, 0x38, op, 1, value))
    return bytes((0x4C, 0x32, 0)) + body + bytes((sum(body) & 255,)) + bytes(56)


def mutated(data, index):
    buf = bytearray(data)
    buf[index] ^= 1
    return bytes(buf)


def frame(seq, *reports):
    body = bytes(((0, 0x39, 0x4A, 0x5B, 0x6C)[len(reports)],)) + b"".join(reports)
    assert len(body) <= 65
    return bytes((0x57, seq)) + body.ljust(65, b"\0") + bytes((sum(body) & 255,))


def touch(total, ids, x=150, y=330):
    assert len(ids) <= 3
    slots = b"".join(struct.pack("<BBHH", 7, ident, x, y) for ident in ids)
    return bytes((0x19, 0)) + slots.ljust(18, b"\0") + bytes((total,))


def tests(binary, directory):
    source = directory / "MUST_NOT_APPEAR.raw"
    source.touch(mode=0o600)
    runs = 0

    def run(*args, code=0):
        nonlocal runs
        process = subprocess.run([str(binary), *map(str, args)], capture_output=True, timeout=8)
        runs += 1
        assert process.returncode == code and not process.stderr, (runs, process.returncode)
        assert process.stdout.count(b"\n") == 1 and len(process.stdout) < 1500
        assert all(x not in process.stdout for x in (b"MUST_NOT_APPEAR", b"PRIVATE", os.fsencode(directory)))
        obj = json.loads(process.stdout)
        assert obj["ok"] == (code == 0)
        if "error" not in obj:
            assert set(obj) == {"ok", "records", "accepted", "tx", "idle", "errors", "counter",
                                "reports", "contacts", "attachment", "bridge", "effects",
                                "outside_tx_profile"}
            for value in obj.values():
                nums = value.values() if isinstance(value, dict) else (value,)
                assert all(isinstance(n, int) and n >= 0 for n in nums)
        else:
            assert set(obj) == {"ok", "error"}
        return obj

    def check(fmt, data, code=0):
        source.write_bytes(data)
        return run("--format", fmt, source, code=code)

    run(code=2)
    run("--format", "unknown", source, code=2)
    run("--format", "tx", "-", code=2)
    run("--format", "tx", source, "--raw", code=2)
    run("--format", "i2c", directory / "missing", code=2)
    for fmt in ("android", "vendor", "tx", "i2c"):
        check(fmt, b"", 1)

    # Write-side validation accepts only one exact, padded functional command.
    template = check("tx", transmit(0x21, 1))
    assert template["tx"] == template["accepted"] == template["records"] == 1
    for op, value in ((0x21, 0), (0x23, 0), (0x23, 100), (0x25, 1), (0xA1, 1),
                      (0x2E, 0xFD), (0x2E, 0xFC), (0x2E, 0xF7), (0x2E, 0xF3)):
        assert check("tx", transmit(op, value)) == template
    for op, value in ((0x21, 2), (0x23, 101), (0x25, 0), (0x2E, 1), (0xA1, 0), (0x06, 1)):
        check("tx", transmit(op, value), 1)
    tx = transmit(0x23, 50)
    for bad in (tx[:-1], tx*2, bytes((0x5C, 6)) + bytes(65), mutated(tx, 0), mutated(tx, 2),
                mutated(tx, 8), mutated(tx, 10), mutated(tx, 66)):
        check("tx", bad, 1)

    # Explicit envelopes and the inner ID+length must agree.
    good = report(0x21, [1])
    assert check("vendor", good)["effects"] == 1
    assert check("vendor", good) == check("android", android(good))
    assert check("vendor", report(0x2E, [0xFD])) == check("vendor", report(0x2E, [0xFC]))
    assert check("vendor", report(0x25, [0]))["outside_tx_profile"] == 1
    for ident in (0x24, 0x26):
        long_report = report(1, b"PRIVATE", ident, 0x30, 0x18)
        obj = check("vendor", long_report)
        assert obj["reports"]["vendor"] == 1 and obj["effects"] == 0
    for bad in (good[:-1], good+good, good+bytes(48), good+bytes(3), tx[:16],
                mutated(good, 7), report(0x21, [1, 2]), report(0xF0, [1]),
                report(0xA2, [1]*4), report(0x21, [1], source=0x39),
                report(0x21, [1], protocol=0x32), report(0x21, [1], rid=0x23)):
        check("vendor", bad, 1)
    for bad in (good, b"\xAA", android(good)[:-1], android(good)+b"\xAA", b"\xAA\xFF"+good,
                b"\xAA\x00", b"\xAA\x11"+good+b"\0", b"\xAB\x10"+good):
        check("android", bad, 1)
    statuses = [report(0xF0, [0x2E, s]) for s in (0, 1, 2, 3, 4, 255)]
    obj = check("android", android(*statuses, good))
    assert obj["records"] == 7 and obj["effects"] == 1
    assert obj["bridge"] == dict(queued=1, unsupported=1, disconnected=1, busy=1,
                                 send_failed=1, other=1)
    notices = (attach(), attach(0), attach(0x43), attach(1), attach(current=1),
               attach(error=1), attach(current=2))
    obj = check("android", android(*notices))
    assert obj["attachment"] == dict(ready=1, removed=1, pogo_fault=1, transport_fault=1,
                                     overcurrent=1, rejected=2)

    # Repeated reports use the production part() order. Neither consumer
    # usage, the key values nor the coordinates appear in the result.
    kbd = bytes((5, 0, 0, 4)) + bytes(5)
    mouse = bytes((2, 0)) + struct.pack("<hhh", 1234, -2134, 0)
    consumer = bytes((6, 0xE9, 0, 0, 0))
    inputs = frame(7, kbd, kbd, consumer, mouse)
    summary = check("i2c", inputs)
    assert summary["reports"] == dict(keyboard=2, consumer=1, mouse=1, touch=0, vendor=0)
    other = frame(78, mutated(kbd, 1), mutated(kbd, 3),
                  mutated(mutated(consumer, 1), 3), mutated(mouse, 2))
    assert check("i2c", other) == summary
    assert check("i2c", frame(9, touch(2, [14, 15], 1971, 1337))) == \
        check("i2c", frame(77, touch(2, [7, 8], 300, 200)))
    combined = check("i2c", frame(3, statuses[0], good, attach()))
    assert combined["reports"]["vendor"] == 3 and combined["bridge"]["queued"] == 1
    assert combined["effects"] == combined["attachment"]["ready"] == 1
    # A valid leading report never contributes through a damaged frame.
    broken = frame(2, kbd, mutated(good, 7))
    bad = check("i2c", broken + mutated(inputs, 67) + mutated(inputs, 0) + inputs, 1)
    assert bad["accepted"] == 1 and bad["reports"] == summary["reports"]
    assert bad["errors"] == dict(header=1, outer_sum=1, report=1)
    for data in (inputs[:-1], inputs+b"X", frame(99, b"\xEF"), frame(0, touch(9, [1])),
                 frame(0, touch(1, [1], 65535, 1))):
        check("i2c", data, 1)
    marker = bytes((0x57, 255, 0, 0, 0x33)) + bytes(63)
    seq = check("i2c", frame(254) + marker + frame(0, good) + frame(0, kbd) + frame(2))
    assert seq["idle"] == 3 and seq["counter"] == dict(repeated=1, jumps=1)
    assert check("i2c", mutated(marker, 66), 1)["accepted"] == 0

    chunks = [touch(3, [1, 2, 3]), touch(2, [4, 5]), touch(0, [])]
    joined = check("i2c", frame(255, *chunks))
    separate = check("i2c", b"".join(frame((255+i) & 255, p) for i, p in enumerate(chunks)))
    assert joined["reports"] == separate["reports"]
    assert joined["reports"]["touch"] == 3
    assert joined["contacts"] == separate["contacts"] == dict(declared=5, peak=3, tip_slots=5)
    for malformed in (touch(0, [1]), touch(1, [1, 2]), touch(2, [3, 3]), touch(1, [16]),
                      touch(3, [1, 2, 255]), *(touch(n, [1, 2, 3]) for n in range(4, 9))):
        obj = check("i2c", frame(8, good, malformed), 1)
        assert obj["errors"]["report"] == 1 and obj["effects"] == obj["reports"]["touch"] == 0

    # Never open devices or real user files. Every non-regular input below is local.
    source.write_bytes(inputs)
    source.chmod(0o400)
    run("--format", "i2c", source)
    for mode in (0o604, 0o640, 0o700):
        source.chmod(mode)
        run("--format", "i2c", source, code=2)
    source.chmod(0o600)
    alias = directory / "MUST_NOT_APPEAR.alias"
    alias.symlink_to(source)
    run("--format", "i2c", alias, code=2)
    alias.unlink()
    os.link(source, alias)
    run("--format", "i2c", source, code=2)
    alias.unlink()
    os.mkfifo(alias, 0o600)
    run("--format", "i2c", alias, code=2)
    run("--format", "i2c", directory, code=2)
    os.truncate(source, 68*65537)
    run("--format", "i2c", source, code=2)
    print(f"Keyboard replay passed {runs} synthetic CLI checks")


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: test_cli.py REPLAY_BINARY")
    with tempfile.TemporaryDirectory(prefix="muyu-replay-") as folder:
        tests(Path(sys.argv[1]).resolve(), Path(folder))


if __name__ == "__main__":
    main()
