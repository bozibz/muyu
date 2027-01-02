#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Inspect indexed Git objects without printing sensitive values."""
import argparse
from collections import Counter
from hashlib import sha256
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
BASELINE = ROOT / "tools/privacy-baseline.txt"
SYNTHETIC_MACS = re.compile(
    rb"^(?:ff:ff:ff:ff:ff:ff|00:25:00:ff:94:73|aa:bb:cc:dd:ee:ff|02:50:49:41:4e:0[1-4])$", re.I
)
EXEMPT_IPV4 = re.compile(
    rb"^(?:127\.|192\.0\.2\.|198\.51\.100\.|203\.0\.113\.|169\.254\.77\.[12]$|192\.168\.1\.1$)"
)
EXEMPT_FE80 = re.compile(rb"^fe80::(?:$|/10\b|1\b|0\b|xxxx\b)", re.I)
HEX8_TOKEN = re.compile(rb"\b[0-9a-f]{8}\b", re.I)
BLOCKED_SERIAL_SHA256 = frozenset({
    "618bd8e45225f0d0ac40ff39b2b5422eaa17f21025c633794a6bb4538c0ffaf9",
})
PATTERNS = {
    "home": re.compile(rb"(?:/(?:Users|home)/[\w.-]+(?:/|$)|[A-Z]:\\Users\\[\w.-]+\\|~/" + rb"muyu-private-dump\b)", re.I),
    "mac": re.compile(rb"(?<![\da-f])(?:[\da-f]{2}[:-]){5}[\da-f]{2}(?![\da-f])", re.I),
    "serial": re.compile(r"""(?i)(?:\b(?:serial(?:no|number|_number)?|device_id|imei|androidboot\.serialno|s/n|序列号)\b["']?\s*[:=]\s*["']?[a-z0-9_-]{6,}|(?:adb|fastboot)\s+-s\s+[a-z0-9_-]{6,})""".encode()),
    "device-id": re.compile(rb"\b[0-9a-f]{8}(?=\s+(?:fastboot|device)\b)", re.I),
    "log": re.compile(rb"(?:^|\s)(?:<\d+>)?\[\s*\d+\.\d{4,}\]\s+|^panic\(cpu ", re.M),
    "private-ip": re.compile(rb"(?<![\d.])(?:10(?:\.\d{1,3}){3}|172\.(?:1[6-9]|2\d|3[01])(?:\.\d{1,3}){2}|192\.168(?:\.\d{1,3}){2}|169\.254\.77\.[12])(?![\d.])"),
    "utun": re.compile(rb"\butun\d+\b"),
    "fe80": re.compile(rb"\bfe80::[0-9a-f:]{4,}(?:%\w+)?\b", re.I),
    "brain-path": re.compile(rb"\.gemini/" + rb"antigravity/brain/", re.I),
}
BLOCKED = re.compile(rb"(?i)(?:^|/)(?:private-dump|muyu-private-dump|logcat|dmesg|nvram|ramdump)(?:/|\.|$)|\.(?:bin|mbn|elf|fw|img|dtb|dtbo|ko|log|pcapng?|dump|raw|ips|panic|dmp|zip|7z|tgz|tar|gz|xz|zst|pem|key|hex|macho|blob|ucode|img4|dbgc|nvram|crash)$")


def git(*args):
    return subprocess.check_output(["git", *args], cwd=ROOT)


def inspect(path, data, blocked_serials=BLOCKED_SERIAL_SHA256):
    if path == b"tools/privacy-scan.py":
        return
    if BLOCKED.search(path) or data.startswith((b"ANDROID!", b"\x7fELF", b"\xd0\r\xfe\xed", b"PK\x03\x04")):
        yield "artifact", 0, b"blocked artifact"
    if b"\0" in data:
        if not path.lower().endswith((b".png", b".jpg", b".mp4", b".webp", b".pdf", b".woff2")):
            yield "binary", 0, b"binary content"
        if path != b"change": return
        data = b"\n".join(line for line in data.splitlines() if b"\0" not in line)
    for n, line in enumerate([path, *data.splitlines()], 1):
        matched_serial = False
        for kind, pattern in PATTERNS.items():
            for match in pattern.finditer(line):
                val = match.group(0)
                if kind == "mac" and SYNTHETIC_MACS.match(val.replace(b"-", b":")):
                    continue
                if kind == "private-ip" and EXEMPT_IPV4.match(val):
                    continue
                if kind == "fe80" and EXEMPT_FE80.match(val):
                    continue
                yield kind, n, line
                if kind == "serial":
                    matched_serial = True
                break
        if not matched_serial and blocked_serials:
            for match in HEX8_TOKEN.finditer(line):
                if sha256(match.group(0).lower()).hexdigest() in blocked_serials:
                    yield "serial", n, line
                    break


def tree():
    with subprocess.Popen(["git", "cat-file", "--batch"], cwd=ROOT, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE) as proc:
        for record in git("ls-files", "-sz").split(b"\0"):
            if not record:
                continue
            meta, path = record.split(b"\t", 1)
            mode, oid, stage = meta.split()
            if mode == b"160000":
                continue
            if stage != b"0":
                raise ValueError("unmerged index")
            proc.stdin.write(oid + b"\n")
            proc.stdin.flush()
            header = proc.stdout.readline().split()
            size = int(header[2])
            data = proc.stdout.read(size)
            if proc.stdout.read(1) != b"\n":
                raise ValueError("invalid git object")
            yield path, data
        proc.stdin.close()


def main():
    parser = argparse.ArgumentParser()
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--diff", metavar="BASE")
    group.add_argument("--staged", action="store_true")
    group.add_argument("--fingerprints", action="store_true")
    group.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        home = b"owner /" + b"Users/alice/private"
        assert list(inspect(b"docs/test.md", home))[0][0] == "home"
        assert list(inspect(b"private-dump/log.bin", b"fake"))[0][0] == "artifact"
        mac = b"ap=02:11:22:33:44:" + b"55"
        assert list(inspect(b"docs/test.md", mac))[0][0] == "mac"
        serial = b"fastboot -s " + b"abc12345 boot image"
        assert list(inspect(b"docs/test.md", serial))[0][0] == "serial"
        fake_serial_hash = frozenset({sha256(b"deadc0de").hexdigest()})
        assert list(inspect(b"docs/test.md", b"unit DEADC0DE noted", fake_serial_hash))[0][0] == "serial"
        assert list(inspect(b"docs/test.md", b"unit deadc0de noted", fake_serial_hash))[0][0] == "serial"
        assert list(inspect(b"docs/test.md", b"token cafebabe benign", fake_serial_hash)) == []
        log = b"[" + b"123.456789] private output"
        assert list(inspect(b"docs/test.md", log))[0][0] == "log"
        assert list(inspect(b"safe.md", b"fixed firmware defaults")) == []
        print("privacy scanner self-test passed")
        return 0
    failures = 0
    allowed = Counter(BASELINE.read_text().splitlines()) if BASELINE.exists() else Counter()
    for path, data in tree():
        for kind, n, raw in inspect(path, data):
            digest = sha256(b"\0".join((path, kind.encode(), raw))).hexdigest()
            if args.fingerprints:
                print(digest)
            elif allowed[digest]:
                allowed[digest] -= 1
            else:
                shown = sha256(path).hexdigest()[:12] if n == 1 else repr(path)
                print(kind, shown, n)
                failures += 1
    if args.diff or args.staged:
        base = git("rev-parse", "--verify", "--end-of-options", (args.diff or "HEAD") + "^{commit}").strip().decode()
        change = (git("diff", base, "--no-ext-diff", "--no-textconv", "--no-renames", "-U0", "HEAD") if args.diff else git("diff", "--cached", "--no-ext-diff", "--no-textconv", "--no-renames", "-U0", base))
        lines = [line[1:] for line in change.splitlines() if line.startswith(b"+") and not line.startswith(b"+++ ")]
        if args.diff:
            lines.extend(git("log", "--format=%B", base + "..HEAD").splitlines())
        for kind, n, _ in inspect(b"change", b"\n".join(lines)):
            print(kind, "added content or commit message", n)
            failures += 1
    return int(bool(failures))


if __name__ == "__main__":
    sys.exit(main())
