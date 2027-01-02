#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Lint BOOT.BIN / boot-args against the repository golden baseline and allowlist."""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import plistlib
import runpy
import struct
import sys
import tempfile
import tomllib
import unittest
from typing import Iterable

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_BASELINE = ROOT / "boards/muyu/Sample.plist"
APPLE_COMMON_GUID = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
DEFAULT_DRIVER_DEFAULTS = {
    "piano-dpu-smmu": 2,
    "piano-dpu-cursor": 1,
    "piano-dpu-ubwc": 2,
}
HEADER_FMT = "<4I1024s"
HEADER_SIZE = struct.calcsize(HEADER_FMT)
MERGED_BOOT_ARGS_CAP = 4095


def _load_packer() -> dict:
    return runpy.run_path(str(ROOT / "tools/boot/boot-build-kc.py"))


def _load_adt_node_builder():
    adt_root = str(ROOT / "boot/adt")
    if adt_root not in sys.path:
        sys.path.insert(0, adt_root)
    from unixnu.devicetree import node

    return node


def parse_adt_node(buf: bytes, offset: int = 0) -> tuple[tuple[dict[str, bytes], list], int]:
    """Parse one Apple Device Tree node starting at `offset`."""
    if offset + 8 > len(buf):
        raise ValueError(f"truncated ADT node header at offset {offset}")
    nprops, nchildren = struct.unpack_from("<II", buf, offset)
    offset += 8
    props: dict[str, bytes] = {}
    for _ in range(nprops):
        if offset + 36 > len(buf):
            raise ValueError(f"truncated ADT property header at offset {offset}")
        raw_name, length = struct.unpack_from("<32sI", buf, offset)
        offset += 36
        aligned = (length + 3) & ~3
        if offset + aligned > len(buf):
            raise ValueError(f"truncated ADT property payload at offset {offset}")
        name = raw_name.split(b"\0", 1)[0].decode("ascii", "replace")
        props[name] = buf[offset : offset + length]
        offset += aligned
    children = []
    for _ in range(nchildren):
        child, offset = parse_adt_node(buf, offset)
        children.append(child)
    return (props, children), offset


def extract_boot_args_from_boot_bin(boot_bin_path: Path) -> tuple[str, str | None, str]:
    """Extract (head, tail, merged) boot-args from a BOOT.BIN bundle."""
    with boot_bin_path.open("rb") as fh:
        hdr = fh.read(HEADER_SIZE)
        if len(hdr) != HEADER_SIZE:
            raise ValueError(f"{boot_bin_path}: truncated BOOT.BIN header ({len(hdr)} bytes)")
        kc_len, adt_len, seed_len, trust_len, cmd_raw = struct.unpack(HEADER_FMT, hdr)
        file_size = boot_bin_path.stat().st_size
        expected_min = HEADER_SIZE + kc_len + adt_len + seed_len + trust_len
        if expected_min > file_size:
            raise ValueError(
                f"{boot_bin_path}: bundle payload ({expected_min} bytes) exceeds file size ({file_size} bytes)"
            )
        if adt_len == 0:
            raise ValueError(f"{boot_bin_path}: BOOT.BIN contains an empty ADT section")
        fh.seek(HEADER_SIZE + kc_len)
        adt_bytes = fh.read(adt_len)

    try:
        head = cmd_raw.split(b"\0", 1)[0].decode("ascii")
    except UnicodeDecodeError as exc:
        raise ValueError(f"{boot_bin_path}: non-ASCII CommandLine header: {exc}") from exc

    root, _ = parse_adt_node(adt_bytes, 0)
    tail: str | None = None
    for props, _ in root[1]:
        if props.get("name", b"").rstrip(b"\0") == b"chosen":
            raw_tail = props.get("piano-boot-args")
            if raw_tail is not None:
                try:
                    tail = raw_tail.rstrip(b"\0").decode("ascii")
                except UnicodeDecodeError as exc:
                    raise ValueError(f"{boot_bin_path}: non-ASCII /chosen/piano-boot-args: {exc}") from exc
            break
    merged = f"{head} {tail}" if tail else head
    return head, tail, merged


def parse_boot_arg_tokens(text: str) -> tuple[dict[str, str | None], dict[str, str], list[str]]:
    """Parse whitespace-separated boot-args into key->value, key->token, and duplicate keys."""
    values: dict[str, str | None] = {}
    tokens: dict[str, str] = {}
    duplicates: list[str] = []
    for tok in text.split():
        if "=" in tok:
            key, val = tok.split("=", 1)
        else:
            key, val = tok, None
        if key in values and key not in duplicates:
            duplicates.append(key)
        values[key] = val
        tokens[key] = tok
    return values, tokens, duplicates


def load_golden_baseline(path: Path = DEFAULT_BASELINE) -> tuple[dict[str, str | None], dict[str, str], set[str], dict]:
    """Load and validate the golden boot-args baseline from Sample.plist (or legacy TOML shim)."""
    if path.suffix.lower() == ".plist":
        plist_data = plistlib.loads(path.read_bytes())
        boot_args_str = (
            plist_data.get("NVRAM", {})
            .get("Add", {})
            .get(APPLE_COMMON_GUID, {})
            .get("boot-args")
        )
        if not isinstance(boot_args_str, str) or not boot_args_str.strip():
            raise ValueError(f"{path}: NVRAM.Add.{APPLE_COMMON_GUID}.boot-args must be a non-empty string")
        raw_tokens = boot_args_str.split()
        raw_allow: list[str] = []
        data = {
            "recipe": {
                "name": "winN-final-12g-27ff",
                "page_profile": "4k",
                "persistent_data": True,
                "project_image": True,
                "reset_after": 0,
            },
            "defaults": dict(DEFAULT_DRIVER_DEFAULTS),
            "baseline": {"tokens": raw_tokens},
            "allowlist": {"keys": raw_allow},
        }
    else:
        # Backward-compatibility path for explicit legacy .toml recipe files.
        data = tomllib.loads(path.read_text(encoding="utf-8"))
        raw_tokens = data.get("baseline", {}).get("tokens")
        if not isinstance(raw_tokens, list) or not raw_tokens or not all(isinstance(t, str) for t in raw_tokens):
            raise ValueError(f"{path}: [baseline].tokens must be a non-empty list of strings")
        raw_allow = data.get("allowlist", {}).get("keys", [])
        if not isinstance(raw_allow, list) or not all(isinstance(k, str) for k in raw_allow):
            raise ValueError(f"{path}: [allowlist].keys must be a list of strings")

    golden_text = " ".join(raw_tokens)
    golden_vals, golden_toks, dups = parse_boot_arg_tokens(golden_text)
    if dups:
        raise ValueError(f"{path}: duplicate keys in baseline tokens: {', '.join(dups)}")

    packer = _load_packer()
    head, tail = packer["split_boot_args"](golden_text)
    head_cap = packer["COMMAND_LINE_HEAD_CAP"] - 1
    merged_len = len(head) + (1 + len(tail) if tail else 0)
    if len(head) > head_cap or merged_len > MERGED_BOOT_ARGS_CAP:
        raise ValueError(f"{path}: baseline exceeds CommandLine budget ({len(head)}/{head_cap}, {merged_len}/{MERGED_BOOT_ARGS_CAP})")
    return golden_vals, golden_toks, set(raw_allow), data


def compare_against_golden(
    boot_args_text: str,
    golden_vals: dict[str, str | None],
    golden_toks: dict[str, str],
    allowlist: Iterable[str] = (),
) -> list[str]:
    """Compare `boot_args_text` against the golden baseline; return list of drift errors."""
    allowed = set(allowlist)
    actual_vals, actual_toks, dups = parse_boot_arg_tokens(boot_args_text)
    errors: list[str] = []
    if dups:
        errors.append(f"duplicate keys: {', '.join(dups)}")
    for key in sorted(set(actual_vals) - set(golden_vals)):
        if key not in allowed:
            errors.append(f"added: {actual_toks[key]}")
    for key in sorted(set(golden_vals) - set(actual_vals)):
        if key not in allowed:
            errors.append(f"missing: {golden_toks[key]}")
    for key in sorted(set(actual_vals) & set(golden_vals)):
        if actual_vals[key] != golden_vals[key] and key not in allowed:
            errors.append(f"changed: {key} expected={golden_toks[key]} actual={actual_toks[key]}")
    return errors


def lint_boot_args_text(
    boot_args_text: str,
    baseline_path: Path = DEFAULT_BASELINE,
    extra_allow: Iterable[str] = (),
) -> tuple[bool, list[str]]:
    """Validate a raw boot-args string against budget and golden baseline."""
    golden_vals, golden_toks, base_allow, _ = load_golden_baseline(baseline_path)
    errors = compare_against_golden(boot_args_text, golden_vals, golden_toks, base_allow | set(extra_allow))
    return not errors, errors


def lint_boot_bin(
    boot_bin_path: Path,
    baseline_path: Path = DEFAULT_BASELINE,
    extra_allow: Iterable[str] = (),
) -> tuple[bool, str, list[str]]:
    """Extract boot-args from `boot_bin_path` and lint against the golden baseline."""
    head, tail, merged = extract_boot_args_from_boot_bin(boot_bin_path)
    packer = _load_packer()
    head_cap = packer["COMMAND_LINE_HEAD_CAP"] - 1
    errors: list[str] = []
    if len(head.encode("ascii")) > head_cap:
        errors.append(f"head exceeds {head_cap} bytes: {len(head.encode('ascii'))}")
    if len(merged.encode("ascii")) > MERGED_BOOT_ARGS_CAP:
        errors.append(f"merged exceeds {MERGED_BOOT_ARGS_CAP} bytes: {len(merged.encode('ascii'))}")
    golden_vals, golden_toks, base_allow, _ = load_golden_baseline(baseline_path)
    errors.extend(compare_against_golden(merged, golden_vals, golden_toks, base_allow | set(extra_allow)))
    return not errors, merged, errors


def build_synthetic_boot_bin(boot_args_text: str, out_path: Path, *, include_tail: bool = True) -> Path:
    """Create a minimal synthetic BOOT.BIN in `out_path` for offline testing."""
    packer = _load_packer()
    node = _load_adt_node_builder()
    head, tail = packer["split_boot_args"](boot_args_text)
    chosen_props = [("piano-boot-args", tail.encode("ascii") + b"\0")] if (tail and include_tail) else []
    adt = node("device-tree", (), (node("chosen", chosen_props, ()),))
    bundle = struct.pack(HEADER_FMT, 0, len(adt), 0, 0, head) + adt
    out_path.write_bytes(bundle)
    return out_path


class GoldenBootArgsLintTest(unittest.TestCase):
    baseline_path = DEFAULT_BASELINE

    def test_golden_baseline_and_build_recipe_match(self):
        golden_vals, golden_toks, allow, data = load_golden_baseline(self.baseline_path)
        expected_allow = (
            set()
            if self.baseline_path.suffix.lower() == ".plist"
            else {"armcpu-edge", "muyu-cpufreq-mid", "piano-wifi-l8status"}
        )
        self.assertEqual(allow, expected_allow)
        self.assertEqual(golden_vals.get("muyu-thermal-performance"), "1")
        self.assertNotIn("piano-dpu-smmu", golden_vals)  # PianoDpu.cpp:78 default is 2
        self.assertNotIn("piano-dpu-cursor", golden_vals)  # DpuFlip.cpp default is 1
        self.assertNotIn("piano-dpu-ubwc", golden_vals)  # DpuFlip.cpp:1093 default is 2
        self.assertEqual(data["defaults"]["piano-dpu-smmu"], 2)
        self.assertEqual(data["defaults"]["piano-dpu-cursor"], 1)
        self.assertEqual(data["defaults"]["piano-dpu-ubwc"], 2)

        build_mod = runpy.run_path(str(ROOT / "tools/build"))
        recipe = build_mod["load_boot_recipe"]("golden")
        assembled = build_mod["build_boot_args"](
            0xA7000000,
            0x100000,
            reset_after=recipe["reset_after"],
            persistent=True,
            seeded=True,
            project_image=True,
            boot_recipe=recipe,
        )
        errors = compare_against_golden(assembled, golden_vals, golden_toks, allow)
        self.assertEqual(errors, [])

    def test_synthetic_golden_boot_bin_passes(self):
        _, _, _, data = load_golden_baseline(self.baseline_path)
        golden_text = " ".join(data["baseline"]["tokens"])
        with tempfile.TemporaryDirectory() as tmp:
            bundle = build_synthetic_boot_bin(golden_text, Path(tmp) / "BOOT-golden.BIN")
            ok, merged, errors = lint_boot_bin(bundle, self.baseline_path)
            self.assertTrue(ok, errors)
            self.assertEqual(errors, [])
            self.assertEqual(len(merged.split()), len(data["baseline"]["tokens"]))

    def test_synthetic_winf_drift_fails(self):
        _, _, _, data = load_golden_baseline(self.baseline_path)
        winf_tokens = [t for t in data["baseline"]["tokens"] if not t.startswith("muyu-thermal-performance=")]
        winf_tokens.append("piano-dpu-smmu=3")
        with tempfile.TemporaryDirectory() as tmp:
            bundle = build_synthetic_boot_bin(" ".join(winf_tokens), Path(tmp) / "BOOT-winf.BIN")
            ok, _, errors = lint_boot_bin(bundle, self.baseline_path)
            self.assertFalse(ok)
            self.assertIn("added: piano-dpu-smmu=3", errors)
            self.assertIn("missing: muyu-thermal-performance=1", errors)

    def test_synthetic_added_missing_changed_and_duplicate_fail(self):
        _, _, _, data = load_golden_baseline(self.baseline_path)
        base_tokens = list(data["baseline"]["tokens"])
        with tempfile.TemporaryDirectory() as tmp:
            # Added key
            added_bin = build_synthetic_boot_bin(" ".join([*base_tokens, "piano-dpu-cursor=1"]), Path(tmp) / "add.BIN")
            ok, _, errs = lint_boot_bin(added_bin, self.baseline_path)
            self.assertFalse(ok)
            self.assertIn("added: piano-dpu-cursor=1", errs)

            # Missing key
            missing_tokens = [t for t in base_tokens if not t.startswith("muyu-audio=")]
            missing_bin = build_synthetic_boot_bin(" ".join(missing_tokens), Path(tmp) / "miss.BIN")
            ok, _, errs = lint_boot_bin(missing_bin, self.baseline_path)
            self.assertFalse(ok)
            self.assertIn("missing: muyu-audio=192", errs)

            # Changed value
            changed_tokens = ["muyu-cpufreq=80" if t == "muyu-cpufreq=65" else t for t in base_tokens]
            changed_bin = build_synthetic_boot_bin(" ".join(changed_tokens), Path(tmp) / "chg.BIN")
            ok, _, errs = lint_boot_bin(changed_bin, self.baseline_path)
            self.assertFalse(ok)
            self.assertIn("changed: muyu-cpufreq expected=muyu-cpufreq=65 actual=muyu-cpufreq=80", errs)

            # Duplicate key in raw text / BOOT.BIN head
            ok, errs = lint_boot_args_text(" ".join([*base_tokens, "muyu-audio=192"]), self.baseline_path)
            self.assertFalse(ok)
            self.assertIn("duplicate keys: muyu-audio", errs)

    def test_explicit_allowlist_permits_only_allowlisted_keys(self):
        _, _, _, data = load_golden_baseline(self.baseline_path)
        winf_tokens = [t for t in data["baseline"]["tokens"] if not t.startswith("muyu-thermal-performance=")]
        winf_tokens.append("piano-dpu-smmu=3")
        with tempfile.TemporaryDirectory() as tmp:
            bundle = build_synthetic_boot_bin(" ".join(winf_tokens), Path(tmp) / "BOOT-winf.BIN")
            ok, _, errs = lint_boot_bin(bundle, self.baseline_path, extra_allow={"piano-dpu-smmu"})
            self.assertFalse(ok)
            self.assertEqual(errs, ["missing: muyu-thermal-performance=1"])

            ok, _, errs = lint_boot_bin(
                bundle,
                self.baseline_path,
                extra_allow={"piano-dpu-smmu", "muyu-thermal-performance"},
            )
            self.assertTrue(ok, errs)

    def test_synthetic_boot_bin_without_adt_tail_and_corrupt_header(self):
        _, _, _, data = load_golden_baseline(self.baseline_path)
        golden_text = " ".join(data["baseline"]["tokens"])
        with tempfile.TemporaryDirectory() as tmp:
            no_tail = build_synthetic_boot_bin(golden_text, Path(tmp) / "notail.BIN", include_tail=False)
            ok, _, errs = lint_boot_bin(no_tail, self.baseline_path)
            self.assertFalse(ok)
            self.assertIn("missing: muyu-thermal-performance=1", errs)

            bad = Path(tmp) / "bad.BIN"
            bad.write_bytes(b"short")
            with self.assertRaises(ValueError):
                extract_boot_args_from_boot_bin(bad)


def resolve_external_dir(explicit: Path | None = None) -> Path | None:
    if explicit is not None:
        return explicit.expanduser()
    env = os.environ.get("MUYU_PREFLASH_DIR")
    if env:
        return Path(env).expanduser()
    return None


def check_external_boot_args(
    baseline_path: Path,
    *,
    external_dir: Path | None = None,
    boot_bin: Path | None = None,
    negative_boot_bin: Path | None = None,
    require_external: bool = False,
) -> tuple[bool, list[str]]:
    """Verify external BOOT.BIN artifact(s) against the golden boot-args baseline.

    Modes:
      - Explicit --boot-bin (with optional --negative-boot-bin)
      - --external-dir (or $MUYU_PREFLASH_DIR):
        * Dual mode when both BOOT-27ff.BIN (positive) and BOOT.BIN (negative) exist.
        * Single mode when only BOOT.BIN (or only BOOT-27ff.BIN) exists.
      - No path specified: SKIP by default, or FAIL if require_external=True.
    """
    notes: list[str] = []
    ok = True
    pos_bin: Path | None = None
    neg_bin: Path | None = negative_boot_bin.expanduser() if negative_boot_bin is not None else None

    if boot_bin is not None:
        pos_bin = boot_bin.expanduser()
    elif external_dir is not None:
        golden_bin = external_dir / "BOOT-27ff.BIN"
        mixed16k_bin = external_dir / "BOOT-16k.BIN"
        default_bin = external_dir / "BOOT.BIN"
        if golden_bin.is_file() and default_bin.is_file():
            pos_bin = golden_bin
            if neg_bin is None:
                neg_bin = default_bin
        elif mixed16k_bin.is_file():
            pos_bin = mixed16k_bin
        elif default_bin.is_file():
            pos_bin = default_bin
        elif golden_bin.is_file():
            pos_bin = golden_bin
        else:
            if require_external:
                return False, [f"FAIL missing external BOOT.BIN in {external_dir}"]
            return True, [f"SKIP external BOOT.BIN (not present in {external_dir})"]
    else:
        if require_external:
            return False, ["FAIL --require-external requires --external-dir or --boot-bin (or $MUYU_PREFLASH_DIR)"]
        return True, ["SKIP external BOOT.BIN check (no --external-dir or --boot-bin specified)"]

    if pos_bin.is_file():
        passed, _, errs = lint_boot_bin(pos_bin, baseline_path)
        if passed:
            notes.append(f"PASS external {pos_bin.name} matches golden baseline")
        else:
            ok = False
            notes.append(f"FAIL external {pos_bin.name}: {'; '.join(errs)}")
    elif require_external:
        ok = False
        notes.append(f"FAIL missing external {pos_bin}")
    else:
        notes.append(f"SKIP external {pos_bin} (not present)")

    if neg_bin is not None:
        if neg_bin.is_file():
            passed, _, errs = lint_boot_bin(neg_bin, baseline_path)
            if (
                not passed
                and "added: piano-dpu-smmu=3" in errs
                and "missing: muyu-thermal-performance=1" in errs
            ):
                notes.append(
                    f"PASS external negative {neg_bin.name} rejected as expected "
                    "(smmu=3, missing thermal-performance=1)"
                )
            else:
                ok = False
                notes.append(
                    f"FAIL external negative {neg_bin.name} unexpected result: passed={passed} errs={errs}"
                )
        elif require_external:
            ok = False
            notes.append(f"FAIL missing external negative {neg_bin}")
        else:
            notes.append(f"SKIP external negative {neg_bin} (not present)")

    return ok, notes


def run_self_tests(
    baseline_path: Path,
    *,
    check_external: bool = True,
    require_external: bool = False,
    external_dir: Path | None = None,
    negative_boot_bin: Path | None = None,
) -> int:
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(GoldenBootArgsLintTest)
    GoldenBootArgsLintTest.baseline_path = baseline_path
    result = unittest.TextTestRunner(stream=sys.stdout, verbosity=1).run(suite)
    if not result.wasSuccessful():
        return 1
    if check_external:
        ext_ok, notes = check_external_boot_args(
            baseline_path,
            external_dir=external_dir,
            negative_boot_bin=negative_boot_bin,
            require_external=require_external,
        )
        for line in notes:
            print(line)
        if not ext_ok:
            return 1
    print("golden boot-args lint checks passed")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--boot-bin", type=Path, help="verify boot-args extracted from a BOOT.BIN bundle")
    group.add_argument("--boot-args", help="verify an explicit merged boot-args string")
    group.add_argument("--self-test", action="store_true", help="run unit and negative tests (default when bare)")
    parser.add_argument(
        "--external-dir",
        type=Path,
        default=None,
        help="directory holding BOOT.BIN (single mode) or BOOT-27ff.BIN + BOOT.BIN (dual mode); "
             "defaults to $MUYU_PREFLASH_DIR if set",
    )
    parser.add_argument(
        "--negative-boot-bin",
        type=Path,
        default=None,
        help="optional negative-control BOOT.BIN expected to fail baseline lint (smmu=3, missing thermal-performance=1)",
    )
    parser.add_argument("--baseline", type=Path, default=DEFAULT_BASELINE, help="golden baseline Sample.plist (or legacy TOML) path")
    parser.add_argument("--allow", action="append", default=[], metavar="KEY", help="explicitly allowlisted boot-arg key")
    parser.add_argument("--no-external", action="store_true", help="skip optional external BOOT.BIN checks")
    parser.add_argument("--require-external", action="store_true", help="fail if external BOOT.BIN files are missing")
    args = parser.parse_args(argv)

    if args.boot_bin is not None:
        if not args.boot_bin.is_file():
            print(f"error: BOOT.BIN not found: {args.boot_bin}", file=sys.stderr)
            return 2
        try:
            ok, merged, errors = lint_boot_bin(args.boot_bin, args.baseline, args.allow)
        except (OSError, ValueError, tomllib.TOMLDecodeError, plistlib.InvalidFileException) as exc:
            print(f"error: {exc}", file=sys.stderr)
            return 2
        if not ok:
            print(f"FAIL {args.boot_bin}: boot-args drift from {args.baseline}:", file=sys.stderr)
            for err in errors:
                print(f"  - {err}", file=sys.stderr)
            return 1
        print(f"PASS {args.boot_bin}: {len(merged.split())} tokens ({len(merged.encode('ascii'))}/4095 bytes) match golden baseline")
        if args.negative_boot_bin is not None:
            neg_ok, neg_notes = check_external_boot_args(
                args.baseline,
                boot_bin=args.boot_bin,
                negative_boot_bin=args.negative_boot_bin,
                require_external=args.require_external,
            )
            for line in neg_notes:
                print(line, file=sys.stdout if neg_ok else sys.stderr)
            if not neg_ok:
                return 1
        return 0

    if args.boot_args is not None:
        try:
            ok, errors = lint_boot_args_text(args.boot_args, args.baseline, args.allow)
        except (OSError, ValueError, tomllib.TOMLDecodeError, plistlib.InvalidFileException) as exc:
            print(f"error: {exc}", file=sys.stderr)
            return 2
        if not ok:
            print(f"FAIL boot-args drift from {args.baseline}:", file=sys.stderr)
            for err in errors:
                print(f"  - {err}", file=sys.stderr)
            return 1
        print(f"PASS boot-args ({len(args.boot_args.split())} tokens) match golden baseline")
        return 0

    return run_self_tests(
        args.baseline,
        check_external=not args.no_external,
        require_external=args.require_external,
        external_dir=resolve_external_dir(args.external_dir),
        negative_boot_bin=args.negative_boot_bin,
    )


if __name__ == "__main__":
    sys.exit(main())
