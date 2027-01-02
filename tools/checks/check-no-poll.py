#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Static lint for polling loops, variable-interval sleepers, and sub-100 ms timers in drivers/.

Flags:
  - iosleep-in-loop: IOSleep(...) calls inside for/while/do loops (or helpers called from loops)
  - sleep-in-loop:   Timeout/sleep/deadline calls inside for/while/do loops (or helpers called from loops):
                     IODelay, assert_wait_timeout, assert_wait_deadline,
                     clock_interval_to_deadline, clock_absolutetime_interval_to_deadline,
                     IOLockSleepDeadline, thread_block / thread_block_parameter (when paired
                     with a deadline/timeout in the same loop or helper),
                     setTimeoutMS / setTimeoutUS / setTimeout, thread_call_enter_delayed
                     (including variable-interval calls)
  - short-timer:     setTimeoutMS(<100), setTimeoutUS(<100000), or
                     clock_interval_to_deadline(<100, kMillisecondScale, ...) /
                     clock_interval_to_deadline(<100000, kMicrosecondScale, ...)
                     (including numeric ternary arms)
  - variable-timer:  Non-literal interval/deadline passed to setTimeoutMS, setTimeoutUS,
                     setTimeout, or thread_call_enter_delayed outside a loop (e.g. re-arming
                     timer callbacks)

Exemptions:
  Annotate the call line, the immediately preceding comment-only line, or the
  enclosing loop header line (or the comment-only line immediately preceding it) with:
      // no-poll-exempt: <reason>
  or:
      /* no-poll-exempt: <reason> */
  An empty reason is ignored and still reported as unexempted.

Usage:
  python3 tools/checks/check-no-poll.py [--info | --strict] [--diff BASE] [--json]
                                 [--show-exempt] [--include-tests] [PATH ...]
"""
from __future__ import annotations

import argparse
from dataclasses import asdict, dataclass
import json
from pathlib import Path
import re
import subprocess
import sys
from typing import Iterable, Sequence

ROOT = Path(__file__).resolve().parents[2]
SOURCE_EXTS = {".c", ".cc", ".cpp", ".cxx", ".h", ".hpp", ".m", ".mm", ".inc"}
TEST_DIR_NAMES = {"tests", "test", "stubs", "stubs_mem"}
EXEMPT_RE = re.compile(r"\bno-poll-exempt\s*:\s*(\S[^\n*]*)")
INT_LIT_RE = re.compile(r"^\s*(0[xX][0-9a-fA-F']+|\d[\d']*)\s*(?:[uUlL]{0,3})\s*$")
TIMER_CALL_RE = re.compile(r"\b(setTimeoutMS|setTimeoutUS|clock_interval_to_deadline)\s*\(")
REARM_TIMER_RE = re.compile(r"\b(setTimeoutMS|setTimeoutUS|setTimeout|thread_call_enter_delayed)\s*\(")
IOSLEEP_RE = re.compile(r"\bIOSleep\s*\(")
LOOP_SLEEP_RE = re.compile(
    r"\b("
    r"IODelay"
    r"|assert_wait_timeout"
    r"|assert_wait_deadline"
    r"|clock_interval_to_deadline"
    r"|clock_absolutetime_interval_to_deadline"
    r"|IOLockSleepDeadline"
    r"|thread_block_parameter"
    r"|thread_block"
    r"|setTimeoutMS"
    r"|setTimeoutUS"
    r"|setTimeout"
    r"|thread_call_enter_delayed"
    r")\s*\("
)
DEADLINE_HINT_RE = re.compile(
    r"\b(?:"
    r"assert_wait_timeout"
    r"|assert_wait_deadline"
    r"|clock_interval_to_deadline"
    r"|clock_absolutetime_interval_to_deadline"
    r"|nanoseconds_to_absolutetime"
    r"|IOLockSleepDeadline"
    r"|deadline|timeout|dl"
    r")\b",
    re.IGNORECASE,
)
CONTROL_KEYWORDS = {"if", "for", "while", "do", "switch", "catch", "else", "return", "sizeof", "alignof"}
FUNC_NAME_BEFORE_PAREN_RE = re.compile(r"([A-Za-z_]\w*)\s*$")
FUNC_QUAL_RE = re.compile(r"^(?:\s*(?:const|noexcept|override|final))*\s*\{")
TOKEN_RE = re.compile(r"\b(for|while|do)\b|[{}();]")
HUNK_RE = re.compile(r"^@@ -\d+(?:,\d+)? \+(\d+)(?:,(\d+))? @@")


@dataclass(frozen=True)
class Finding:
    path: str
    line: int
    rule: str          # iosleep-in-loop | sleep-in-loop | short-timer | variable-timer
    severity: str      # high | medium
    message: str
    exempt: bool = False
    exempt_reason: str = ""
    snippet: str = ""


@dataclass(frozen=True)
class LoopSpan:
    start: int
    end: int
    keyword: str
    header_pos: int


def strip_comments_and_strings(text: str) -> tuple[str, dict[int, str], set[int]]:
    """Strip C/C++ comments and string/char literals while preserving line numbers.

    Returns (sanitized_code, exemptions_by_line, comment_only_exemption_lines).
    """
    out: list[str] = []
    exemptions: dict[int, str] = {}
    i = 0
    n = len(text)
    line = 1

    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""

        if ch == "/" and nxt == "/":
            end = text.find("\n", i)
            if end == -1:
                end = n
            comment = text[i + 2 : end]
            m = EXEMPT_RE.search(comment)
            if m:
                exemptions[line] = m.group(1).strip()
            out.append(" " * (end - i))
            i = end
            continue

        if ch == "/" and nxt == "*":
            end = text.find("*/", i + 2)
            if end == -1:
                end = n
                comment = text[i + 2 : end]
            else:
                comment = text[i + 2 : end]
                end += 2
            start_line = line
            for c in text[i:end]:
                if c == "\n":
                    out.append("\n")
                    line += 1
                else:
                    out.append(" ")
            m = EXEMPT_RE.search(comment)
            if m:
                exemptions[line] = m.group(1).strip()
                exemptions.setdefault(start_line, m.group(1).strip())
            i = end
            continue

        if ch in ('"', "'"):
            quote = ch
            out.append(" ")
            i += 1
            while i < n:
                c = text[i]
                if c == "\\" and i + 1 < n:
                    if text[i + 1] == "\n":
                        out.append(" \n")
                        line += 1
                    else:
                        out.append("  ")
                    i += 2
                    continue
                if c == "\n":
                    out.append("\n")
                    line += 1
                    i += 1
                    continue
                out.append(" ")
                i += 1
                if c == quote:
                    break
            continue

        if ch == "\n":
            line += 1
        out.append(ch)
        i += 1

    sanitized = "".join(out)
    sanitized_lines = sanitized.splitlines()
    comment_only_lines = {
        ln for ln in exemptions
        if 1 <= ln <= len(sanitized_lines) and not sanitized_lines[ln - 1].strip()
    }
    return sanitized, exemptions, comment_only_lines


def _line_offsets(text: str) -> list[int]:
    offsets = [0]
    pos = text.find("\n")
    while pos != -1:
        offsets.append(pos + 1)
        pos = text.find("\n", pos + 1)
    return offsets


def _pos_to_line(offsets: Sequence[int], pos: int) -> int:
    lo, hi = 0, len(offsets) - 1
    while lo <= hi:
        mid = (lo + hi) // 2
        if offsets[mid] <= pos:
            lo = mid + 1
        else:
            hi = mid - 1
    return hi + 1


def _find_matching_paren(text: str, open_idx: int) -> int:
    depth = 0
    for i in range(open_idx, len(text)):
        ch = text[i]
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
            if depth == 0:
                return i
    return -1


def _find_matching_brace(text: str, open_idx: int) -> int:
    depth = 0
    n = len(text)
    for p in range(open_idx, n):
        c = text[p]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return p
    return n - 1


def _split_top_level_args(arg_text: str) -> list[str]:
    args: list[str] = []
    start = 0
    depth = 0
    for i, ch in enumerate(arg_text):
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth = max(0, depth - 1)
        elif ch == "," and depth == 0:
            args.append(arg_text[start:i].strip())
            start = i + 1
    tail = arg_text[start:].strip()
    if tail:
        args.append(tail)
    return args


def _parse_int_literal(expr: str) -> int | None:
    expr = expr.strip()
    while expr.startswith("(") and expr.endswith(")") and _find_matching_paren(expr, 0) == len(expr) - 1:
        expr = expr[1:-1].strip()
    m = INT_LIT_RE.match(expr)
    if not m:
        return None
    raw = m.group(1).replace("'", "")
    try:
        return int(raw, 0)
    except ValueError:
        return None


def _short_numeric_values(expr: str, limit: int) -> list[int]:
    """Return numeric literal values < limit from expr or top-level ternary arms."""
    direct = _parse_int_literal(expr)
    if direct is not None:
        return [direct] if direct < limit else []

    values: list[int] = []
    depth = 0
    q_idx = -1
    for i, ch in enumerate(expr):
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth = max(0, depth - 1)
        elif ch == "?" and depth == 0:
            q_idx = i
            break
    if q_idx == -1:
        return []

    ternary_depth = 0
    colon_idx = -1
    depth = 0
    for i in range(q_idx + 1, len(expr)):
        ch = expr[i]
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth = max(0, depth - 1)
        elif depth == 0:
            if ch == "?":
                ternary_depth += 1
            elif ch == ":":
                if ternary_depth == 0:
                    colon_idx = i
                    break
                ternary_depth -= 1
    if colon_idx == -1:
        return []

    left = expr[q_idx + 1 : colon_idx].strip()
    right = expr[colon_idx + 1 :].strip()
    values.extend(_short_numeric_values(left, limit))
    values.extend(_short_numeric_values(right, limit))
    return values


def _loop_spans(code: str) -> list[LoopSpan]:
    """Return LoopSpan entries for loop bodies in sanitized code."""
    spans: list[LoopSpan] = []
    n = len(code)
    i = 0

    def skip_ws(pos: int) -> int:
        while pos < n and code[pos].isspace():
            pos += 1
        return pos

    def find_stmt_end(start: int) -> int:
        paren = 0
        brace = 0
        for p in range(start, n):
            c = code[p]
            if c == "(":
                paren += 1
            elif c == ")":
                paren = max(0, paren - 1)
            elif c == "{":
                brace += 1
            elif c == "}":
                if brace == 0:
                    return p
                brace -= 1
            elif c == ";" and paren == 0 and brace == 0:
                return p
        return n - 1

    while i < n:
        m = TOKEN_RE.search(code, i)
        if not m:
            break
        tok = m.group(0)
        if tok in ("for", "while"):
            p = skip_ws(m.end())
            if p >= n or code[p] != "(":
                i = m.end()
                continue
            close_paren = _find_matching_paren(code, p)
            if close_paren == -1:
                i = m.end()
                continue
            body_start = skip_ws(close_paren + 1)
            if body_start >= n or code[body_start] == ";":
                i = body_start + 1
                continue
            if code[body_start] == "{":
                body_end = _find_matching_brace(code, body_start)
                spans.append(LoopSpan(body_start, body_end, tok, m.start()))
                i = body_start + 1
            else:
                body_end = find_stmt_end(body_start)
                spans.append(LoopSpan(body_start, body_end, tok, m.start()))
                i = body_start
            continue
        if tok == "do":
            body_start = skip_ws(m.end())
            if body_start < n and code[body_start] == "{":
                body_end = _find_matching_brace(code, body_start)
                spans.append(LoopSpan(body_start, body_end, "do", m.start()))
                i = body_start + 1
                continue
            if body_start < n and code[body_start] != ";":
                body_end = find_stmt_end(body_start)
                spans.append(LoopSpan(body_start, body_end, "do", m.start()))
                i = body_start
                continue
        i = m.end()
    return spans


def _function_defs(code: str) -> list[tuple[str, int, int]]:
    """Return (name, body_start, body_end) for C/C++ function definitions in sanitized code.

    Linear-time scan (no backtracking regex): locates '{', checks for optional qualifiers
    and a preceding balanced '(...)' parameter list with an identifier before '('.
    """
    defs: list[tuple[str, int, int]] = []
    n = len(code)
    # Track matching '(' positions with a simple stack so lookup is O(1).
    paren_stack: list[int] = []
    open_for_close: dict[int, int] = {}
    for idx, ch in enumerate(code):
        if ch == "(":
            paren_stack.append(idx)
        elif ch == ")" and paren_stack:
            open_for_close[idx] = paren_stack.pop()

    # Scan candidate '{' braces that follow a parameter list.
    for open_brace in range(n):
        if code[open_brace] != "{":
            continue
        p = open_brace - 1
        while p >= 0 and code[p].isspace():
            p -= 1
        # Skip optional trailing qualifiers: const, noexcept, override, final
        while p >= 0:
            end_w = p
            while p >= 0 and (code[p].isalnum() or code[p] == "_"):
                p -= 1
            word = code[p + 1 : end_w + 1]
            if word in ("const", "noexcept", "override", "final"):
                while p >= 0 and code[p].isspace():
                    p -= 1
                continue
            p = end_w
            break
        if p < 0 or code[p] != ")":
            continue
        open_paren = open_for_close.get(p)
        if open_paren is None:
            continue
        # Ensure parameter list has no ';' or '{' or '}'.
        params = code[open_paren + 1 : p]
        if ";" in params or "{" in params or "}" in params:
            continue
        # Look backwards at the identifier immediately before '('.
        pre_start = max(0, open_paren - 128)
        pre = code[pre_start:open_paren]
        nm = FUNC_NAME_BEFORE_PAREN_RE.search(pre)
        if not nm:
            continue
        name = nm.group(1)
        if name in CONTROL_KEYWORDS:
            continue
        # Require the prefix before the name (up to previous ';', '{', '}', or start)
        # to look like a declaration/definition header (not a call or control header).
        name_abs = pre_start + nm.start(1)
        hdr_start = name_abs
        while hdr_start > 0 and code[hdr_start - 1] not in ";{}":
            hdr_start -= 1
        hdr = code[hdr_start:name_abs]
        if re.search(r"\b(?:class|struct|namespace|enum|union|extern)\b", hdr):
            continue
        if "=" in hdr:
            continue
        # Skip method definitions with empty/no return type only when inside a class? Keep simple:
        # check that body isn't empty.
        close_brace = _find_matching_brace(code, open_brace)
        if close_brace > open_brace:
            defs.append((name, open_brace, close_brace))
    return defs


def _build_loop_called_helpers(
    code: str,
    spans: Sequence[LoopSpan],
    defs: Sequence[tuple[str, int, int]],
    offsets: Sequence[int],
) -> dict[tuple[int, int], tuple[str, int, LoopSpan]]:
    """Map helper (body_start, body_end) -> (name, call_line, enclosing_loop_span)
    for same-file functions directly called from inside a for/while/do loop body.
    """
    if not spans or not defs:
        return {}
    by_name: dict[str, list[tuple[int, int]]] = {}
    for name, bstart, bend in defs:
        by_name.setdefault(name, []).append((bstart, bend))

    called: dict[tuple[int, int], tuple[str, int, LoopSpan]] = {}
    call_re = re.compile(r"\b([A-Za-z_]\w*)\s*\(")
    for span in spans:
        body = code[span.start : span.end + 1]
        for cm in call_re.finditer(body):
            fname = cm.group(1)
            if fname not in by_name or fname in CONTROL_KEYWORDS:
                continue
            # Avoid matching member calls on unrelated objects (obj.foo() / ptr->foo()).
            abs_pos = span.start + cm.start()
            prev = code[abs_pos - 1] if abs_pos > 0 else ""
            if prev in (".", ">"):
                continue
            call_line = _pos_to_line(offsets, abs_pos)
            for bstart, bend in by_name[fname]:
                # Do not treat a recursive call inside the helper itself as a caller loop
                # if it wasn't inside a real outer loop; still ok since span is a loop.
                if bstart <= abs_pos <= bend:
                    continue
                if (bstart, bend) not in called:
                    called[(bstart, bend)] = (fname, call_line, span)
    return called


def _exemption_for(
    exemptions: dict[int, str],
    comment_only_lines: set[int],
    line: int,
    extra_lines: Sequence[int] = (),
) -> str | None:
    if line in exemptions:
        return exemptions[line]
    if (line - 1) in comment_only_lines:
        return exemptions[line - 1]
    for el in extra_lines:
        if el in exemptions:
            return exemptions[el]
        if (el - 1) in comment_only_lines:
            return exemptions[el - 1]
    return None


def _sleep_severity(fn: str, args: Sequence[str]) -> str:
    if fn in ("IOSleep", "setTimeoutMS"):
        if args:
            val = _parse_int_literal(args[0])
            if val is not None and val >= 100:
                return "medium"
        return "high"
    if fn == "setTimeoutUS":
        if args:
            val = _parse_int_literal(args[0])
            if val is not None and val >= 100_000:
                return "medium"
        return "high"
    if fn == "clock_interval_to_deadline" and len(args) >= 2:
        val = _parse_int_literal(args[0])
        scale = args[1].strip()
        if val is not None:
            if scale == "kMillisecondScale" and val >= 100:
                return "medium"
            if scale == "kMicrosecondScale" and val >= 100_000:
                return "medium"
            if scale == "kSecondScale" and val >= 1:
                return "medium"
        return "high"
    return "high"


def _is_variable_timer_arg(fn: str, args: Sequence[str]) -> tuple[bool, str]:
    """Return (is_variable, arg_expr) for re-arming timer/delayed-call APIs."""
    if not args:
        return False, ""
    if fn == "thread_call_enter_delayed":
        if len(args) >= 2:
            expr = args[1]
            return _parse_int_literal(expr) is None, expr
        return False, ""
    expr = args[0]
    if _parse_int_literal(expr) is not None:
        return False, expr
    return True, expr


def scan_text(text: str, rel_path: str) -> list[Finding]:
    """Scan a single C/C++ source string and return all findings."""
    raw_lines = text.splitlines()
    code, exemptions, comment_only_lines = strip_comments_and_strings(text)
    offsets = _line_offsets(code)
    findings: list[Finding] = []
    seen: set[tuple[int, str]] = set()

    spans = _loop_spans(code)
    defs = _function_defs(code)
    loop_helpers = _build_loop_called_helpers(code, spans, defs, offsets)

    def enclosing_context(pos: int) -> tuple[str, int, list[int], str] | None:
        """Return (context_desc, context_start, exempt_extra_lines, body_slice_for_hints) or None."""
        enclosing = [s for s in spans if s.start <= pos <= s.end]
        if enclosing:
            inner = min(enclosing, key=lambda s: s.end - s.start)
            hdr_line = _pos_to_line(offsets, inner.header_pos)
            return (
                f"{inner.keyword} loop",
                inner.start,
                [hdr_line],
                code[inner.start : inner.end + 1],
            )
        for (bstart, bend), (fname, call_line, loop_span) in loop_helpers.items():
            if bstart <= pos <= bend:
                hdr_line = _pos_to_line(offsets, loop_span.header_pos)
                return (
                    f"{fname}() called from {loop_span.keyword} loop at line {call_line}",
                    bstart,
                    [hdr_line, call_line],
                    code[bstart : bend + 1],
                )
        return None

    # 1. IOSleep(...) inside for/while/do loop body (or helper called from a loop).
    for m in IOSLEEP_RE.finditer(code):
        pos = m.start()
        ctx = enclosing_context(pos)
        if ctx is None:
            continue
        ctx_desc, _, extra_lines, _ = ctx
        line = _pos_to_line(offsets, pos)
        if (line, "iosleep-in-loop") in seen:
            continue
        seen.add((line, "iosleep-in-loop"))
        open_paren = m.end() - 1
        close_paren = _find_matching_paren(code, open_paren)
        args = _split_top_level_args(code[open_paren + 1 : close_paren]) if close_paren != -1 else []
        arg_str = args[0] if args else "?"
        severity = _sleep_severity("IOSleep", args)
        reason = _exemption_for(exemptions, comment_only_lines, line, extra_lines)
        snippet = raw_lines[line - 1].strip() if 1 <= line <= len(raw_lines) else ""
        findings.append(
            Finding(
                path=rel_path,
                line=line,
                rule="iosleep-in-loop",
                severity=severity,
                message=f"IOSleep({arg_str}) inside {ctx_desc}",
                exempt=reason is not None,
                exempt_reason=reason or "",
                snippet=snippet[:160],
            )
        )

    # 2. Other sleep / delay / wait / deadline / timer calls inside loops (or helpers called from loops).
    flagged_loop_timer_lines: set[int] = set()
    for m in LOOP_SLEEP_RE.finditer(code):
        fn = m.group(1)
        pos = m.start()
        ctx = enclosing_context(pos)
        if ctx is None:
            continue
        ctx_desc, _, extra_lines, body_slice = ctx
        open_paren = m.end() - 1
        close_paren = _find_matching_paren(code, open_paren)
        args = _split_top_level_args(code[open_paren + 1 : close_paren]) if close_paren != -1 else []

        # thread_block / thread_block_parameter only flagged when paired with deadline/timeout.
        if fn in ("thread_block", "thread_block_parameter"):
            if not DEADLINE_HINT_RE.search(body_slice):
                continue

        line = _pos_to_line(offsets, pos)
        if (line, "sleep-in-loop") in seen:
            continue
        seen.add((line, "sleep-in-loop"))
        if fn in ("setTimeoutMS", "setTimeoutUS", "setTimeout", "thread_call_enter_delayed"):
            flagged_loop_timer_lines.add(line)
        arg_str = ", ".join(args) if args else ""
        is_var = bool(args) and _parse_int_literal(args[0]) is None and fn not in (
            "thread_block",
            "thread_block_parameter",
            "thread_call_enter_delayed",
        )
        if fn == "thread_call_enter_delayed" and len(args) >= 2:
            is_var = _parse_int_literal(args[1]) is None
        severity = _sleep_severity(fn, args)
        suffix = " (variable interval)" if is_var else ""
        reason = _exemption_for(exemptions, comment_only_lines, line, extra_lines)
        snippet = raw_lines[line - 1].strip() if 1 <= line <= len(raw_lines) else ""
        findings.append(
            Finding(
                path=rel_path,
                line=line,
                rule="sleep-in-loop",
                severity=severity,
                message=f"{fn}({arg_str}) inside {ctx_desc}{suffix}",
                exempt=reason is not None,
                exempt_reason=reason or "",
                snippet=snippet[:160],
            )
        )

    # 3. Sub-100 ms literal/ternary timers anywhere in file.
    short_timer_lines: set[int] = set()
    for m in TIMER_CALL_RE.finditer(code):
        fn = m.group(1)
        open_paren = m.end() - 1
        close_paren = _find_matching_paren(code, open_paren)
        if close_paren == -1:
            continue
        args = _split_top_level_args(code[open_paren + 1 : close_paren])
        if not args:
            continue

        short_vals: list[int] = []
        unit = "ms"
        limit = 100
        if fn == "setTimeoutMS":
            short_vals = _short_numeric_values(args[0], 100)
        elif fn == "setTimeoutUS":
            unit = "us"
            limit = 100_000
            short_vals = _short_numeric_values(args[0], 100_000)
        elif fn == "clock_interval_to_deadline" and len(args) >= 2:
            scale = args[1].strip()
            if scale == "kMillisecondScale":
                short_vals = _short_numeric_values(args[0], 100)
            elif scale == "kMicrosecondScale":
                unit = "us"
                limit = 100_000
                short_vals = _short_numeric_values(args[0], 100_000)
            else:
                continue
        else:
            continue

        if not short_vals:
            continue
        line = _pos_to_line(offsets, m.start())
        if (line, "short-timer") in seen:
            continue
        seen.add((line, "short-timer"))
        short_timer_lines.add(line)
        reason = _exemption_for(exemptions, comment_only_lines, line)
        snippet = raw_lines[line - 1].strip() if 1 <= line <= len(raw_lines) else ""
        smallest = min(short_vals)
        msg = (
            f"{fn}({args[0]}) uses {smallest} {unit} (< {limit} {unit})"
            if len(short_vals) == 1
            else f"{fn}({args[0]}) has interval < {limit} {unit} (min {smallest} {unit})"
        )
        findings.append(
            Finding(
                path=rel_path,
                line=line,
                rule="short-timer",
                severity="high",
                message=msg,
                exempt=reason is not None,
                exempt_reason=reason or "",
                snippet=snippet[:160],
            )
        )

    # 4. Variable-interval re-arming timers / delayed calls outside loops.
    for m in REARM_TIMER_RE.finditer(code):
        fn = m.group(1)
        line = _pos_to_line(offsets, m.start())
        if line in flagged_loop_timer_lines or line in short_timer_lines:
            continue
        open_paren = m.end() - 1
        close_paren = _find_matching_paren(code, open_paren)
        if close_paren == -1:
            continue
        args = _split_top_level_args(code[open_paren + 1 : close_paren])
        is_var, expr = _is_variable_timer_arg(fn, args)
        if not is_var:
            continue
        if (line, "variable-timer") in seen:
            continue
        seen.add((line, "variable-timer"))
        reason = _exemption_for(exemptions, comment_only_lines, line)
        snippet = raw_lines[line - 1].strip() if 1 <= line <= len(raw_lines) else ""
        findings.append(
            Finding(
                path=rel_path,
                line=line,
                rule="variable-timer",
                severity="high",
                message=f"{fn}({expr}) uses variable interval/deadline",
                exempt=reason is not None,
                exempt_reason=reason or "",
                snippet=snippet[:160],
            )
        )

    findings.sort(key=lambda f: (f.path, f.line, f.rule))
    return findings


def is_test_path(rel_path: Path) -> bool:
    parts = set(rel_path.parts)
    if parts & TEST_DIR_NAMES:
        return True
    name = rel_path.name
    return "_host." in name or "_test." in name or name.startswith("test_")


def iter_source_files(root: Path, targets: Sequence[Path], include_tests: bool) -> Iterable[tuple[Path, str]]:
    seen: set[Path] = set()
    for target in targets:
        abs_target = target if target.is_absolute() else root / target
        if not abs_target.exists():
            continue
        candidates = [abs_target] if abs_target.is_file() else sorted(abs_target.rglob("*"))
        for path in candidates:
            if not path.is_file() or path.suffix not in SOURCE_EXTS:
                continue
            resolved = path.resolve()
            if resolved in seen:
                continue
            seen.add(resolved)
            try:
                rel = resolved.relative_to(root.resolve())
            except ValueError:
                rel = path
            if not include_tests and is_test_path(rel):
                continue
            yield path, rel.as_posix()


def git_changed_lines(root: Path, diff_base: str) -> dict[str, set[int]]:
    """Return mapping of repo-relative path -> added/modified line numbers vs diff_base."""
    out = subprocess.check_output(
        ["git", "-C", str(root), "diff", "-U0", "--no-color", diff_base, "--"],
        text=True,
    )
    changed: dict[str, set[int]] = {}
    cur_file: str | None = None
    for line in out.splitlines():
        if line.startswith("+++ b/"):
            cur_file = line[6:]
            changed.setdefault(cur_file, set())
        elif line.startswith("+++ /dev/null"):
            cur_file = None
        elif line.startswith("@@") and cur_file is not None:
            m = HUNK_RE.match(line)
            if not m:
                continue
            start = int(m.group(1))
            count = int(m.group(2)) if m.group(2) is not None else 1
            if count > 0:
                changed[cur_file].update(range(start, start + count))
    return changed


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("paths", nargs="*", help="Files or directories to scan (default: drivers/)")
    parser.add_argument("--root", type=Path, default=ROOT, help="Repository root (default: auto-detected)")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--info", action="store_true", help="Report findings without failing (default)")
    mode.add_argument("--strict", action="store_true", help="Exit 1 if any unexempted finding is present")
    parser.add_argument(
        "--diff",
        metavar="BASE",
        default=None,
        help="Check only added/modified lines against Git revision BASE (exits 1 unless --info)",
    )
    parser.add_argument("--json", action="store_true", help="Emit JSON report")
    parser.add_argument("--show-exempt", action="store_true", help="Also print exempted sites in text output")
    parser.add_argument("--include-tests", action="store_true", help="Include tests/ and stubs/ files")
    args = parser.parse_args(argv)

    root = args.root.resolve()
    targets = [Path(p) for p in args.paths] if args.paths else [Path("drivers")]

    changed: dict[str, set[int]] | None = None
    if args.diff is not None:
        try:
            changed = git_changed_lines(root, args.diff)
        except subprocess.CalledProcessError as exc:
            print(f"no-poll: git diff failed for {args.diff}: {exc}", file=sys.stderr)
            return 2

    all_findings: list[Finding] = []
    scanned_files = 0
    for path, rel in iter_source_files(root, targets, include_tests=args.include_tests):
        if changed is not None and rel not in changed:
            continue
        scanned_files += 1
        try:
            content = path.read_text(encoding="utf-8", errors="replace")
        except OSError as exc:
            print(f"no-poll: failed to read {rel}: {exc}", file=sys.stderr)
            continue
        for f in scan_text(content, rel):
            if changed is not None and f.line not in changed[rel]:
                continue
            all_findings.append(f)

    unexempted = [f for f in all_findings if not f.exempt]
    exempted = [f for f in all_findings if f.exempt]
    iosleep_count = sum(1 for f in unexempted if f.rule == "iosleep-in-loop")
    sleep_count = sum(1 for f in unexempted if f.rule == "sleep-in-loop")
    timer_count = sum(1 for f in unexempted if f.rule == "short-timer")
    var_timer_count = sum(1 for f in unexempted if f.rule == "variable-timer")

    if args.json:
        payload = {
            "scanned_files": scanned_files,
            "diff_base": args.diff,
            "counts": {
                "unexempted": len(unexempted),
                "exempted": len(exempted),
                "iosleep_in_loop": iosleep_count,
                "sleep_in_loop": sleep_count,
                "short_timer": timer_count,
                "variable_timer": var_timer_count,
            },
            "findings": [asdict(f) for f in all_findings],
        }
        print(json.dumps(payload, indent=2))
    else:
        print(
            f"no-poll: scanned={scanned_files} unexempted={len(unexempted)} "
            f"(iosleep_in_loop={iosleep_count}, sleep_in_loop={sleep_count}, "
            f"short_timer={timer_count}, variable_timer={var_timer_count}) "
            f"exempted={len(exempted)}"
        )
        for f in unexempted:
            print(f"  [{f.severity:<6}] {f.path}:{f.line}: {f.rule}: {f.message}")
        if args.show_exempt:
            for f in exempted:
                print(f"  [exempt] {f.path}:{f.line}: {f.rule}: {f.message} ({f.exempt_reason})")

    fail_on_findings = args.strict or (args.diff is not None and not args.info)
    if fail_on_findings and unexempted:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
