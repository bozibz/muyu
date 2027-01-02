#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify MUYU anti-regression guardrails and kernel stack frame build flags."""
from __future__ import annotations

import argparse
from pathlib import Path
import re
import sys
import tempfile
from typing import Iterable

ROOT = Path(__file__).resolve().parents[2]

C_COMMENT_RE = re.compile(r"//[^\n]*|/\*.*?\*/", re.S)
HASH_COMMENT_RE = re.compile(r"#[^\n]*")


def strip_c_comments(text: str) -> str:
    """Remove C/C++ line and block comments while preserving line structure."""
    def _repl(match: re.Match[str]) -> str:
        return "\n" * match.group(0).count("\n")
    return C_COMMENT_RE.sub(_repl, text)


def strip_python_comments(text: str) -> str:
    """Remove simple `# ...` comments outside quoted strings."""
    out: list[str] = []
    for line in text.splitlines():
        in_quote: str | None = None
        escaped = False
        cut = len(line)
        for idx, ch in enumerate(line):
            if escaped:
                escaped = False
                continue
            if ch == "\\" and in_quote is not None:
                escaped = True
                continue
            if in_quote is not None:
                if ch == in_quote:
                    in_quote = None
                continue
            if ch in ("'", '"'):
                in_quote = ch
                continue
            if ch == "#":
                cut = idx
                break
        out.append(line[:cut])
    return "\n".join(out)


def _extract_c_function_body(code: str, signature_pattern: str) -> str | None:
    match = re.search(signature_pattern, code)
    if not match:
        return None
    brace_start = code.find("{", match.end())
    if brace_start < 0:
        return None
    depth = 0
    for idx in range(brace_start, len(code)):
        ch = code[idx]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return code[brace_start : idx + 1]
    return None


def check_adreno_ring_guardrail(root: Path) -> list[str]:
    """Guardrail 1: NativeAdrenoRing.cpp must retain RingCacheFlush7/RingCacheInvalidate7/RingWaitForIdle."""
    rel = "drivers/soc/gpu/drivers/Adreno740/NativeAdrenoRing.cpp"
    path = root / rel
    if not path.is_file():
        return [f"[adreno-ring] missing {rel}"]
    code = strip_c_comments(path.read_text(encoding="utf-8", errors="replace"))
    errors: list[str] = []
    for sym, expected_val in (
        ("RingCacheFlush7", "0x32"),
        ("RingCacheInvalidate7", "0x33"),
        ("RingWaitForIdle", "0x26"),
    ):
        if not re.search(rf"\b{sym}\s*=\s*{expected_val}\b", code, re.I):
            errors.append(f"[adreno-ring] {rel}: missing definition {sym} = {expected_val}")

    body = _extract_c_function_body(code, r"\bNativeAdrenoRing::emitPrologue\s*\([^)]*\)")
    if body is None:
        errors.append(f"[adreno-ring] {rel}: missing NativeAdrenoRing::emitPrologue() body")
        return errors

    positions: dict[str, int] = {}
    for sym in ("RingCacheFlush7", "RingCacheInvalidate7", "RingWaitForIdle"):
        m = re.search(rf"\b{sym}\b", body)
        if not m:
            errors.append(f"[adreno-ring] {rel}: emitPrologue() must emit {sym}")
        else:
            positions[sym] = m.start()
    if len(positions) == 3:
        if not (positions["RingCacheFlush7"] < positions["RingWaitForIdle"]
                and positions["RingCacheInvalidate7"] < positions["RingWaitForIdle"]):
            errors.append(
                f"[adreno-ring] {rel}: emitPrologue() must emit RingCacheFlush7 and "
                "RingCacheInvalidate7 before RingWaitForIdle"
            )
    return errors


def check_pmap_batch_wimg_flush_guardrail(root: Path) -> list[str]:
    """Guardrail 2: XNU patch series must actively include local/pmap-batch-wimg-flush.patch."""
    series_rel = "kernel/patches/xnu-12377.121.6/series"
    patch_rel = "kernel/patches/xnu-12377.121.6/local/pmap-batch-wimg-flush.patch"
    series_path = root / series_rel
    patch_path = root / patch_rel
    errors: list[str] = []
    if not series_path.is_file():
        errors.append(f"[pmap-wimg-flush] missing {series_rel}")
    else:
        active = [
            HASH_COMMENT_RE.sub("", line).strip()
            for line in series_path.read_text(encoding="utf-8", errors="replace").splitlines()
        ]
        if "local/pmap-batch-wimg-flush.patch" not in active:
            errors.append(
                f"[pmap-wimg-flush] {series_rel} must contain active entry local/pmap-batch-wimg-flush.patch"
            )
    if not patch_path.is_file() or not patch_path.read_text(encoding="utf-8", errors="replace").strip():
        errors.append(f"[pmap-wimg-flush] missing or empty {patch_rel}")
    return errors


def check_piano_irq_spread_guardrail(root: Path) -> list[str]:
    """Guardrail 3: PianoIrq.h must keep piano-irq-spread default 0."""
    rel = "drivers/common/irq/PianoIrq.h"
    path = root / rel
    if not path.is_file():
        return [f"[piano-irq-spread] missing {rel}"]
    code = strip_c_comments(path.read_text(encoding="utf-8", errors="replace"))
    if not re.search(
        r"\birqSpreadEnabled\s*\(\s*\)\s*\{[^}]*\bbootArg\s*\(\s*\"piano-irq-spread\"\s*,\s*0[uU]?\s*\)",
        code,
        re.S,
    ):
        return [
            f"[piano-irq-spread] {rel}: irqSpreadEnabled() must keep bootArg(\"piano-irq-spread\", 0) default"
        ]
    return []


def check_data_persist_defaults_guardrail(root: Path) -> list[str]:
    """Guardrail 4: Safe volatile data-persist=0 defaults must remain intact."""
    errors: list[str] = []

    ufs_rel = "drivers/soc/ufs/NativeUfs.cpp"
    ufs_path = root / ufs_rel
    if not ufs_path.is_file():
        errors.append(f"[data-persist] missing {ufs_rel}")
    else:
        ufs_code = strip_c_comments(ufs_path.read_text(encoding="utf-8", errors="replace"))
        if not re.search(
            r'MuyuConfig::get\s*\(\s*"data-persist"\s*,\s*(?:uint32_t\s*\(\s*0[uU]?\s*\)|0[uU]?\b)',
            ufs_code,
        ):
            errors.append(f"[data-persist] {ufs_rel}: MuyuConfig::get(\"data-persist\", ...) must default to 0")

    kc_rel = "tools/boot/boot-build-kc.py"
    kc_path = root / kc_rel
    if not kc_path.is_file():
        errors.append(f"[data-persist] missing {kc_rel}")
    else:
        kc_code = strip_python_comments(kc_path.read_text(encoding="utf-8", errors="replace"))
        if not re.search(r"data-persist=0", kc_code):
            errors.append(f"[data-persist] {kc_rel}: default boot-args must preserve data-persist=0")

    build_rel = "tools/build"
    build_path = root / build_rel
    if not build_path.is_file():
        errors.append(f"[data-persist] missing {build_rel}")
    else:
        build_code = strip_python_comments(build_path.read_text(encoding="utf-8", errors="replace"))
        if not re.search(r"def\s+build_boot_args\s*\([^)]*persistent\s*=\s*False\b", build_code, re.S):
            errors.append(f"[data-persist] {build_rel}: build_boot_args() must default persistent=False")
        if "data-persist=0" not in build_code:
            errors.append(f"[data-persist] {build_rel}: non-persistent boot-args path must emit data-persist=0")

    return errors


def check_frame_size_guardrail(root: Path) -> list[str]:
    """Guardrail 5: tools/build-support/{drivers,kernel}.py must keep -Wframe-larger-than=2048."""
    errors: list[str] = []
    for rel in ("tools/build-support/drivers.py", "tools/build-support/kernel.py"):
        path = root / rel
        if not path.is_file():
            errors.append(f"[frame-warn] missing {rel}")
            continue
        code = strip_python_comments(path.read_text(encoding="utf-8", errors="replace"))
        if not re.search(r"['\"]-Wframe-larger-than=2048['\"]", code):
            errors.append(f"[frame-warn] {rel}: missing -Wframe-larger-than=2048 compiler flag")
    return errors


def check_all(root: Path = ROOT) -> list[str]:
    errors: list[str] = []
    errors.extend(check_adreno_ring_guardrail(root))
    errors.extend(check_pmap_batch_wimg_flush_guardrail(root))
    errors.extend(check_piano_irq_spread_guardrail(root))
    errors.extend(check_data_persist_defaults_guardrail(root))
    errors.extend(check_frame_size_guardrail(root))
    return errors


def _write_synthetic_valid_tree(root: Path) -> None:
    files = {
        "drivers/soc/gpu/drivers/Adreno740/NativeAdrenoRing.cpp": (
            "enum { RingCacheFlush7 = 0x32, RingCacheInvalidate7 = 0x33, RingWaitForIdle = 0x26 };\n"
            "IOReturn NativeAdrenoRing::emitPrologue(uint32_t at) {\n"
            "  const uint32_t flush = RingCacheFlush7, inv = RingCacheInvalidate7;\n"
            "  packet(words, n, RingWaitForIdle, nullptr, 0);\n"
            "  return 0;\n"
            "}\n"
        ),
        "kernel/patches/xnu-12377.121.6/series": "local/pmap-batch-wimg-flush.patch\n",
        "kernel/patches/xnu-12377.121.6/local/pmap-batch-wimg-flush.patch": "--- a/x\n+++ b/x\n",
        "drivers/common/irq/PianoIrq.h": (
            'inline bool irqSpreadEnabled() { return bootArg("piano-irq-spread", 0) != 0; }\n'
        ),
        "drivers/soc/ufs/NativeUfs.cpp": (
            'uint32_t v = MuyuConfig::get("data-persist", uint32_t(0), opts);\n'
        ),
        "tools/boot/boot-build-kc.py": 'args.boot_args = "offline-apfs-load=1 data-persist=0"\n',
        "tools/build": (
            "def build_boot_args(c, s, *, persistent=False):\n"
            "    return 'data-persist=2' if persistent else 'data-persist=0'\n"
        ),
        "tools/build-support/drivers.py": "command += ['-Wframe-larger-than=2048']\n",
        "tools/build-support/kernel.py": "command += ['-Wframe-larger-than=2048']\n",
    }
    for rel, content in files.items():
        dest = root / rel
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_text(content, encoding="utf-8")


def self_test() -> int:
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        _write_synthetic_valid_tree(root)
        assert check_all(root) == [], check_all(root)

        # Commenting out a guardrail must fail.
        irq_h = root / "drivers/common/irq/PianoIrq.h"
        orig_irq = irq_h.read_text(encoding="utf-8")
        irq_h.write_text(
            'inline bool irqSpreadEnabled() { return bootArg("piano-irq-spread", 1) != 0; }\n',
            encoding="utf-8",
        )
        errs = check_all(root)
        assert len(errs) == 1 and "piano-irq-spread" in errs[0], errs
        irq_h.write_text(orig_irq, encoding="utf-8")

        # Commenting out -Wframe-larger-than=2048 must fail.
        drv_py = root / "tools/build-support/drivers.py"
        drv_py.write_text("# '-Wframe-larger-than=2048'\ncommand += []\n", encoding="utf-8")
        errs = check_all(root)
        assert len(errs) == 1 and "drivers.py" in errs[0], errs

    print("guardrails checker self-test passed")
    return 0


def parse_args(argv: Iterable[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true", help="Run built-in unit tests.")
    parser.add_argument("--root", type=Path, default=ROOT, help="Repository root to inspect.")
    return parser.parse_args(list(argv) if argv is not None else None)


def main(argv: Iterable[str] | None = None) -> int:
    args = parse_args(argv)
    if args.self_test:
        return self_test()
    errors = check_all(args.root)
    if errors:
        for err in errors:
            print(f"FAIL: {err}", file=sys.stderr)
        return 1
    print(
        "guardrails check passed: adreno-ring, pmap-wimg-flush, piano-irq-spread=0, "
        "data-persist=0 defaults, -Wframe-larger-than=2048"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
