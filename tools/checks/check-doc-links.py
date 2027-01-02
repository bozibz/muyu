#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check local Markdown destinations, including images and reference definitions."""
import argparse
from pathlib import Path
import re
import subprocess
import sys
import tempfile
from urllib.parse import unquote

ROOT = Path(__file__).resolve().parents[2]
FENCE = re.compile(r"^ {0,3}(`{3,}|~{3,})")
CODE = re.compile(r"(`+).*?\1")
LINK = re.compile(r"(?:\]\(\s*|^ {0,3}\[[^\]]+\]:\s*)(?:<([^>]+)>|((?:\\.|[^\s()\\]|\([^()]*\))+))")
EXTERNAL = re.compile(r"^(?:[a-zA-Z][\w+.-]*:|/)")


def heading_slugs(text):
    slugs = set()
    fence = None
    for line in text.splitlines():
        if fence:
            if re.fullmatch(r" {0,3}" + fence + r"\s*", line):
                fence = None
            continue
        start = FENCE.match(line)
        if start:
            fence = start[1][0] + "{%d,}" % len(start[1])
            continue
        m = re.match(r"^#{1,6}\s+(.+?)\s*$", line)
        if m:
            h = re.sub(r"[`*_]", "", m[1]).strip().lower()
            h = re.sub(r"[^\w\s\u4e00-\u9fff-]", "", h)
            slugs.add(re.sub(r"\s+", "-", h).strip("-"))
    return slugs


def links(text):
    fence = None
    for number, line in enumerate(text.splitlines(), 1):
        if fence:
            if re.fullmatch(r" {0,3}" + fence + r"\s*", line):
                fence = None
            continue
        start = FENCE.match(line)
        if start:
            fence = start[1][0] + "{%d,}" % len(start[1])
            continue
        for match in LINK.finditer(CODE.sub("", line)):
            target = match[1] or match[2]
            if EXTERNAL.match(target):
                continue
            path_part, _, frag = target.partition("#")
            path = path_part.split("?", 1)[0]
            if path:
                clean_path = unquote(re.sub(r"\\([()])", r"\1", path))
                yield number, f"{clean_path}#{unquote(frag)}" if frag else clean_path
            elif frag:
                yield number, f"#{unquote(frag)}"


def check(root, document, target):
    try:
        path_part, _, frag = target.partition("#")
        path = (document.parent / path_part).resolve() if path_part else document.resolve()
        if not path.is_relative_to(root):
            return "outside repository"
        if not path.exists() or (path_part.endswith("/") and not path.is_dir()):
            return "missing destination"
        if frag and path.suffix == ".md":
            if frag.lower() not in heading_slugs(path.read_text(encoding="utf-8", errors="replace")):
                return f"missing anchor #{frag}"
    except (OSError, RuntimeError, ValueError):
        return "invalid destination"


def self_test():
    sample = """[`file`](../file%20a#x) ![image](img/a(b).png "title")
[id]: <file a>
[web](https://example.org) [ref](#anchor) [mail](mailto:x@y) `[inline](gone)`
~~~text
[example](ignore)
~~~~
[bad](missing?raw=1) [dir](../) [escape](../../)
"""
    found = list(links(sample))
    assert found == [(1, "../file a#x"), (1, "img/a(b).png"), (2, "file a"), (3, "#anchor"),
                     (7, "missing"), (7, "../"), (7, "../../")], found
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()
        (root / "docs").mkdir()
        (root / "file a").touch()
        doc = root / "docs/test.md"
        doc.write_text("# Valid Heading\n", encoding="utf-8")
        assert not check(root, doc, "../file a")
        assert not check(root, doc, "../")
        assert not check(root, doc, "#valid-heading")
        assert check(root, doc, "#missing-heading")
        assert check(root, doc, "missing")
        assert check(root, doc, "../../")
    print("Documentation link self-test passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true")
    if parser.parse_args().self_test:
        return self_test()
    files = subprocess.check_output(["git", "ls-files", "-co", "--exclude-standard", "-z"], cwd=ROOT, text=True)
    docs = [ROOT / f for f in files.split("\0") if f and
            (f in ("README.md", "PROVENANCE.md") or
             (f.startswith("docs/") and f.endswith(".md")))]
    failures = count = 0
    for doc in docs:
        try:
            content = doc.read_text(encoding="utf-8")
        except (OSError, UnicodeError) as error:
            print(f"{doc.relative_to(ROOT)}: {error}", file=sys.stderr)
            failures += 1
            continue
        for number, target in links(content):
            count += 1
            error = check(ROOT, doc, target)
            if error:
                print(f"{doc.relative_to(ROOT)}:{number}: {error}: {target}", file=sys.stderr)
                failures += 1
    print(f"{len(docs)} documents, {count} local links, {failures} failures")
    return int(bool(failures))


if __name__ == "__main__":
    sys.exit(main())
