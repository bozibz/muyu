#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check NOTICE, component license/provenance metadata, and GPL quarantine offline."""
from __future__ import annotations

import argparse
from dataclasses import dataclass
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import tomllib
from typing import Iterable

ROOT = Path(__file__).resolve().parents[2]

# Directories where GPL-only SPDX identifiers or GPL license headers are NEVER
# permitted in patches or diffs (even if mentioned in NOTICE).
STRICT_QUARANTINE_PREFIXES = (
    "kernel/",
    "boot/",
    "firmware/",
    "userland/",
)

# Files/prefixes that legitimately store full license texts or license indexes
# and are excluded from diff-level GPL prose checks.
DIFF_META_SKIP_PATHS = frozenset({
    "NOTICE",
    "tools/checks/check-licenses.py",
})
DIFF_META_SKIP_PREFIXES = (
    "LICENSES/",
)

SPDX_LINE_RE = re.compile(r"SPDX-License-Identifier:\s*(.+)")
GPL_TOKEN_RE = re.compile(
    r"(?i)(?<![A-Za-z0-9-])A?GPL(?:-[123]\.0(?:-only|-or-later)?|v[123]\+?)?(?![A-Za-z0-9-])"
)
PERMISSIVE_ALT_RE = re.compile(
    r"\b(?:BSD(?:-[0-9]-Clause(?:-Patent)?)?|MIT|Apache-2\.0|APSL-2\.0|ISC|Zlib|Unlicense)\b"
)
GNU_GPL_HEADER_RE = re.compile(r"(?i)\bGNU\s+(?:Affero\s+)?General\s+Public\s+License\b")
GPL_DECLARATION_RE = re.compile(
    r"(?i)\b(?:licensed?|released|distributed|terms\s+of\s+the)\b[^\n]*"
    r"(?<![A-Za-z0-9-])A?GPL(?:-[123]\.0(?:-only|-or-later)?|v[123]\+?)\b"
)
PATCH_DIFF_GIT_RE = re.compile(r"^diff --git a/(\S+) b/(\S+)")
PATCH_HUNK_RE = re.compile(r"^@@\s+-\d+(?:,\d+)?\s+\+(\d+)(?:,\d+)?\s+@@")


@dataclass(frozen=True)
class GplFinding:
    path: str
    line_no: int
    inner_path: str
    reason: str
    snippet: str

    def format(self) -> str:
        target = f" (inner: {self.inner_path})" if self.inner_path and self.inner_path != self.path else ""
        return f"{self.path}:{self.line_no}{target}: {self.reason}: {self.snippet}"


def _clean_diff_target(raw: str) -> str:
    tok = raw.split("\t", 1)[0].strip()
    if tok == "/dev/null":
        return ""
    if tok.startswith(("a/", "b/")):
        return tok[2:]
    return tok


def _has_permissive_or_alternative(text: str) -> bool:
    return bool(re.search(r"\bOR\b", text) and PERMISSIVE_ALT_RE.search(text))


def detect_gpl_line(line: str) -> str | None:
    """Return a violation reason if `line` carries a GPL-only SPDX tag or GPL license header."""
    spdx = SPDX_LINE_RE.search(line)
    if spdx:
        expr = re.sub(r"(?:\*/|-->)\s*$", "", spdx.group(1)).strip()
        if GPL_TOKEN_RE.search(expr) and not _has_permissive_or_alternative(expr):
            return f"disallowed GPL-only SPDX tag ({expr})"
        return None
    if GNU_GPL_HEADER_RE.search(line):
        if _has_permissive_or_alternative(line):
            return None
        return "disallowed GNU General Public License header"
    if GPL_DECLARATION_RE.search(line):
        if _has_permissive_or_alternative(line):
            return None
        return "disallowed GPL license declaration"
    return None


def parse_notice_gpl_allowlist(notice_text: str) -> set[str]:
    """Extract repo-relative paths explicitly documented under NOTICE's GPL section."""
    allowed: set[str] = set()
    in_gpl_section = False
    for raw in notice_text.splitlines():
        stripped = raw.strip()
        if not in_gpl_section:
            if stripped.startswith("GPL-"):
                in_gpl_section = True
            continue
        if not stripped:
            break
        if not raw.startswith((" ", "\t")):
            break
        if stripped.startswith("Note "):
            break
        # First whitespace-delimited token before any parenthetical note.
        cand = stripped.split()[0].rstrip(",;")
        if "/" in cand:
            allowed.add(cand)
    return allowed


def _is_allowlisted(rel_path: str, allowlist: set[str]) -> bool:
    norm = rel_path.replace("\\", "/").lstrip("./")
    if norm.startswith(STRICT_QUARANTINE_PREFIXES):
        return False
    base = norm.removesuffix(".license")
    if norm in allowlist or base in allowlist:
        return True
    for entry in allowlist:
        prefix = entry.rstrip("/") + "/"
        if norm.startswith(prefix) or base.startswith(prefix):
            return True
    return False


def scan_patch_text(
    rel_path: str,
    text: str,
    *,
    allowlist: set[str] | None = None,
) -> list[GplFinding]:
    """Scan added lines inside unified diff hunks of a `.patch`/`.diff` file."""
    allow = allowlist or set()
    if _is_allowlisted(rel_path, allow):
        return []
    findings: list[GplFinding] = []
    inner_path = ""
    in_hunk = False
    for line_no, raw in enumerate(text.splitlines(), 1):
        m_git = PATCH_DIFF_GIT_RE.match(raw)
        if m_git:
            inner_path = m_git.group(2) if m_git.group(2) != "/dev/null" else m_git.group(1)
            in_hunk = False
            continue
        if raw.startswith("--- "):
            cand = _clean_diff_target(raw[4:])
            if cand and not inner_path:
                inner_path = cand
            in_hunk = False
            continue
        if raw.startswith("+++ "):
            cand = _clean_diff_target(raw[4:])
            if cand:
                inner_path = cand
            in_hunk = False
            continue
        if PATCH_HUNK_RE.match(raw):
            in_hunk = True
            continue
        if raw == "-- ":
            in_hunk = False
            continue
        if not in_hunk:
            continue
        if not raw.startswith("+") or raw.startswith("+++ "):
            continue
        payload = raw[1:]
        reason = detect_gpl_line(payload)
        if reason is not None:
            findings.append(
                GplFinding(
                    path=rel_path,
                    line_no=line_no,
                    inner_path=inner_path,
                    reason=reason,
                    snippet=payload.strip()[:120],
                )
            )
    return findings


def _iter_repo_files(root: Path, suffixes: tuple[str, ...] | None = None, names: set[str] | None = None) -> list[Path]:
    matched: list[Path] = []
    for path in sorted(root.rglob("*")):
        try:
            rel_parts = path.relative_to(root).parts
        except ValueError:
            continue
        if ".git" in rel_parts or not path.is_file():
            continue
        if names is not None and path.name in names:
            matched.append(path)
        elif suffixes is not None and path.suffix.lower() in suffixes:
            matched.append(path)
    return matched


def scan_all_patches(root: Path, allowlist: set[str]) -> tuple[int, list[GplFinding]]:
    """Scan all `.patch` and `.diff` files under `root` for disallowed GPL additions."""
    patches = _iter_repo_files(root, suffixes=(".patch", ".diff"))
    findings: list[GplFinding] = []
    for patch_path in patches:
        rel = patch_path.relative_to(root).as_posix()
        text = patch_path.read_text(encoding="utf-8", errors="replace")
        findings.extend(scan_patch_text(rel, text, allowlist=allowlist))
    return len(patches), findings


def scan_unified_diff(
    diff_text: str,
    *,
    allowlist: set[str] | None = None,
) -> list[GplFinding]:
    """Scan added lines in a `git diff` output (for both source files and `.patch` files)."""
    allow = allowlist or set()
    findings: list[GplFinding] = []
    cur_file = ""
    cur_new_line = 0
    in_hunk = False
    for raw in diff_text.splitlines():
        m_git = PATCH_DIFF_GIT_RE.match(raw)
        if m_git:
            cur_file = m_git.group(2) if m_git.group(2) != "/dev/null" else ""
            in_hunk = False
            continue
        if raw.startswith("+++ "):
            cur_file = _clean_diff_target(raw[4:])
            in_hunk = False
            continue
        if raw.startswith("--- "):
            in_hunk = False
            continue
        m_hunk = PATCH_HUNK_RE.match(raw)
        if m_hunk:
            cur_new_line = int(m_hunk.group(1))
            in_hunk = True
            continue
        if not in_hunk or not cur_file:
            continue
        if raw.startswith(" "):
            cur_new_line += 1
            continue
        if raw.startswith("-"):
            continue
        if not raw.startswith("+") or raw.startswith("+++ "):
            continue
        line_no = cur_new_line
        cur_new_line += 1
        if cur_file in DIFF_META_SKIP_PATHS or cur_file.startswith(DIFF_META_SKIP_PREFIXES):
            continue
        if _is_allowlisted(cur_file, allow):
            continue
        outer_payload = raw[1:]
        if cur_file.endswith((".patch", ".diff")):
            # Only inspect lines that are added inside the inner patch hunk (`++...`).
            if not outer_payload.startswith("+") or outer_payload.startswith("+++ "):
                continue
            payload = outer_payload[1:]
        else:
            payload = outer_payload
        reason = detect_gpl_line(payload)
        if reason is not None:
            findings.append(
                GplFinding(
                    path=cur_file,
                    line_no=line_no,
                    inner_path=cur_file,
                    reason=reason,
                    snippet=payload.strip()[:120],
                )
            )
    return findings


def _git_diff(root: Path, *, diff_base: str | None = None, staged: bool = False) -> str:
    if diff_base is not None:
        base = subprocess.check_output(
            ["git", "rev-parse", "--verify", "--end-of-options", diff_base + "^{commit}"],
            cwd=root,
            text=True,
        ).strip()
        return subprocess.check_output(
            ["git", "diff", "--no-ext-diff", "--no-textconv", "--no-renames", "-U0", base, "--"],
            cwd=root,
            text=True,
            errors="replace",
        )
    if staged:
        return subprocess.check_output(
            ["git", "diff", "--cached", "--no-ext-diff", "--no-textconv", "--no-renames", "-U0", "--"],
            cwd=root,
            text=True,
            errors="replace",
        )
    return ""


def check(
    root: Path = ROOT,
    *,
    diff_base: str | None = None,
    staged: bool = False,
) -> int:
    errors: list[str] = []
    notice = root / "NOTICE"
    notice_text = ""
    if not notice.is_file() or not (notice_text := notice.read_text(encoding="utf-8")).strip():
        errors.append("NOTICE is missing or empty")

    allowlist = parse_notice_gpl_allowlist(notice_text)

    licenses = _iter_repo_files(root, names={"LICENSE", "LICENSE.license"})
    for path in licenses:
        text = path.read_text(encoding="utf-8", errors="replace")
        if not re.search(r"(?i)(spdx-license-identifier|license|copyright)", text):
            errors.append(f"{path.relative_to(root)} has no recognizable license text")

    origins = _iter_repo_files(root, names={"ORIGIN.toml"})
    for path in origins:
        try:
            data = tomllib.loads(path.read_text(encoding="utf-8"))
        except (OSError, tomllib.TOMLDecodeError) as exc:
            errors.append(f"{path.relative_to(root)}: {exc}")
            continue
        upstream = bool(data.get("url") and re.fullmatch(r"[0-9a-f]{40}", str(data.get("commit", ""))))
        local_record = bool(data.get("scope") and data.get("comparison"))
        if not data.get("license") or not (upstream or local_record):
            errors.append(f"{path.relative_to(root)}: license and upstream pin or local scope/comparison required")

    patch_count, patch_findings = scan_all_patches(root, allowlist)
    for finding in patch_findings:
        errors.append(f"GPL quarantine (patch): {finding.format()}")

    diff_checked = False
    if diff_base is not None or staged:
        diff_checked = True
        try:
            diff_text = _git_diff(root, diff_base=diff_base, staged=staged)
        except (OSError, subprocess.CalledProcessError) as exc:
            errors.append(f"failed to read git diff: {exc}")
        else:
            for finding in scan_unified_diff(diff_text, allowlist=allowlist):
                errors.append(f"GPL quarantine (diff): {finding.format()}")

    if errors:
        print("\n".join(errors), file=sys.stderr)
        return 1
    diff_note = f", diff={'staged' if staged else diff_base}" if diff_checked else ""
    print(
        f"license check passed: NOTICE, {len(licenses)} license files, "
        f"{len(origins)} ORIGIN files, {patch_count} patches scanned{diff_note}"
    )
    return 0


def self_test() -> int:
    assert re.fullmatch(r"[0-9a-f]{40}", "a" * 40)
    assert not re.fullmatch(r"[0-9a-f]{40}", "z" * 40)

    gpl2 = "GPL-" + "2.0-only"
    gpl3 = "GPL-" + "3.0-or-later"
    gnu_hdr = "GNU General " + "Public License"
    spdx_pfx = "SPDX-License-" + "Identifier: "

    assert detect_gpl_line(f"// {spdx_pfx}{gpl2}") is not None
    assert detect_gpl_line(f"/* {spdx_pfx}{gpl3} */") is not None
    assert detect_gpl_line(f"// {spdx_pfx}{gpl2} WITH Linux-syscall-note") is not None
    assert detect_gpl_line(f"// {spdx_pfx}{gpl2} AND MIT") is not None
    assert detect_gpl_line(f" * distributed under the {gnu_hdr} v2") is not None
    # Permissive and dual-licensed forms must pass.
    assert detect_gpl_line(f"// {spdx_pfx}BSD-2-Clause-Patent") is None
    assert detect_gpl_line(f"// {spdx_pfx}GPL-2.0 OR MIT") is None
    assert detect_gpl_line(f"// {spdx_pfx}(BSD-2-Clause OR {gpl2})") is None
    assert detect_gpl_line("// Clean-room note: zero GPL code copied (read as specification only).") is None

    # Patch hunk scanning rejects added GPL lines and ignores context/removed lines.
    bad_patch = (
        "diff --git a/osfmk/foo.c b/osfmk/foo.c\n"
        "--- a/osfmk/foo.c\n"
        "+++ b/osfmk/foo.c\n"
        "@@ -1,2 +1,3 @@\n"
        f"-// {spdx_pfx}{gpl2}\n"
        f" // context {gpl2}\n"
        f"+// {spdx_pfx}{gpl2}\n"
    )
    findings = scan_patch_text("kernel/patches/test.patch", bad_patch)
    assert len(findings) == 1 and findings[0].line_no == 7, findings

    # Strict quarantine paths cannot be allowlisted.
    findings_strict = scan_patch_text("kernel/patches/test.patch", bad_patch, allowlist={"kernel/patches/test.patch"})
    assert len(findings_strict) == 1, findings_strict

    # Non-quarantined NOTICE-allowlisted image patch is accepted.
    assert scan_patch_text("image/patches/ok.patch", bad_patch, allowlist={"image/patches/ok.patch"}) == []

    # Outer git diff scanning checks both direct file additions and inner patch additions.
    outer_diff = (
        "diff --git a/drivers/soc/demo/Foo.cpp b/drivers/soc/demo/Foo.cpp\n"
        "--- /dev/null\n"
        "+++ b/drivers/soc/demo/Foo.cpp\n"
        "@@ -0,0 +1,2 @@\n"
        f"+// {spdx_pfx}{gpl2}\n"
        "+int x = 1;\n"
    )
    diff_hits = scan_unified_diff(outer_diff)
    assert len(diff_hits) == 1 and diff_hits[0].path == "drivers/soc/demo/Foo.cpp", diff_hits

    with tempfile.TemporaryDirectory() as td:
        tmp_root = Path(td)
        (tmp_root / "NOTICE").write_text("BSD-2-Clause-Patent\n  tools/\n", encoding="utf-8")
        assert check(tmp_root) == 0

    print("license checker self-test passed")
    return 0


def parse_args(argv: Iterable[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true", help="Run built-in unit tests.")
    parser.add_argument("--root", type=Path, default=ROOT, help="Repository root to inspect.")
    scope = parser.add_mutually_exclusive_group()
    scope.add_argument("--diff", metavar="BASE", help="Also scan added lines in git diff BASE --.")
    scope.add_argument("--staged", action="store_true", help="Also scan added lines in git diff --cached.")
    return parser.parse_args(list(argv) if argv is not None else None)


def main(argv: Iterable[str] | None = None) -> int:
    args = parse_args(argv)
    if args.self_test:
        return self_test()
    return check(args.root, diff_base=args.diff, staged=args.staged)


if __name__ == "__main__":
    sys.exit(main())
