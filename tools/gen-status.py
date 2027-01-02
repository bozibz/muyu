#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Print the porting report to stdout without modifying project documentation."""
import argparse
from collections import Counter
from pathlib import Path
import tomllib

ROOT = Path(__file__).resolve().parents[1]
HEADER = "| 子系统 | 证据等级 | 下一步 |"


def render(areas):
    lines = [HEADER, "| --- | --- | --- |"]
    for area in areas:
        grade = area["status"] + (" *" if area.get("evidence_incomplete") else "")
        cells = [area["title"], grade, area["review"]]
        lines.append("| " + " | ".join(cell.replace("|", r"\|").replace("\n", " ") for cell in cells) + " |")
    return "\n".join(lines)


def has_embedded_report(text):
    return any(token in text for token in (HEADER, "<!-- status:start -->", "<!-- status:end -->"))


def summary(areas, patches):
    def counts(rows, key):
        totals = Counter(row[key] for row in rows)
        return ", ".join(f"{name}={n}" for name, n in sorted(totals.items()))

    return (f"areas ({len(areas)}): {counts(areas, 'status')}\n"
            f"patches ({len(patches)}): {counts(patches.values(), 'classification')}")


def self_test():
    data = [dict(title="A|B", status="code-written", evidence_incomplete=True, review="C\nD")]
    patches = {"first": {"classification": "b"}, "second": {"classification": "a"}}
    assert summary(data * 2, patches) == "areas (2): code-written=2\npatches (2): a=1, b=1"
    result = render(data)
    assert result.splitlines()[-1] == r"| A\|B | code-written * | C D |"
    assert has_embedded_report(result)
    assert has_embedded_report("<!-- status:start -->")
    assert has_embedded_report("<!-- status:end -->")
    assert not has_embedded_report("| 项目 | 状态 | 说明 |")
    print("status rendering tests passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--check", action="store_true", help="check that project docs omit the generated report")
    mode.add_argument("--summary", action="store_true", help="print evidence and patch counts only")
    mode.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if args.check:
        docs = [*ROOT.glob("README*.md"), *(ROOT / "docs").rglob("*.md")]
        for path in docs:
            if has_embedded_report(path.read_text(encoding="utf-8")):
                raise SystemExit(f"{path.relative_to(ROOT)} contains an embedded porting report")
        print(f"{len(docs)} documents checked for embedded porting reports")
        return
    areas = tomllib.loads((ROOT / "porting.toml").read_text(encoding="utf-8"))["area"]
    if args.summary:
        inventory = ROOT / "kernel/patches/xnu-12377.121.6/CLASSIFICATION.toml"
        patches = tomllib.loads(inventory.read_text(encoding="utf-8"))["patches"]
        print(summary(areas, patches))
        return
    print(render(areas))


if __name__ == "__main__":
    main()
