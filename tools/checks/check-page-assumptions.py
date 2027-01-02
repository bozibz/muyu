#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read-only driver page audit. Findings are review hints, budget drift fails."""
import argparse
import ast
from collections import Counter
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]
TREES = ("soc/ufs", "soc/display", "soc/gpu", "soc/video", "soc/wifi", "common/ramblock",
         "common/smmu", "soc/usb")
METAL = "userland/native-metal-v2/patches"
SOURCES = {".c", ".cc", ".cpp", ".cxx", ".h", ".hpp", ".hh", ".inc", ".m", ".mm", ".S"}
CATEGORIES = ("cpu-vm", "device-iommu", "allocation", "protocol", "budget", "statistics", "review")
TOKENS = ("4096", "0x1000", ">> 12", "<< 12", "PAGE_SIZE", "PAGE_SHIFT", "page_size", "page_shift",
          "4095", "0xfff", "16384", "0x4000", "kPage", "ppnum_t", "vm_map_page_size")
# Strip ordinary comments and literals while preserving line and column numbers.
NONCODE = re.compile(r"""//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\\n])*'""", re.S)
TOKEN = re.compile(
    r"\b(?:PAGE_SIZE|PAGE_SHIFT|page_size|page_shift|kPage|ppnum_t|vm_map_page_size)\b|"
    r"(\b(?:4095|4096|16384)|\b0[xX](?:1000|4000|[fF]{3})|(?:>>|<<)\s*12)[uUlL]*\b"
)
IOMMU = re.compile(r"smmu|iommu|iova|\bpte|granule|ttbr|\bpa\s*>>|tablepages", re.I)
ALLOC = re.compile(r"align|alloc|withcapacity|withphysicalmask", re.I)
PROTOCOL = re.compile(r"block|sector|\blba|packet|payload|descriptor|unmap|\bprd", re.I)


def classify(path, line, token):
    # A single line may combine a VM guard with a fixed device mapping.
    if token.lower().startswith("page_") or token in ("ppnum_t", "vm_map_page_size"):
        return "cpu-vm"
    if token in ("<< 12", ">> 12") and not IOMMU.search(line):
        return "review"
    if "ramblock" in path.parts:
        if re.search(r"gPhysSize|budget|reserve|limitMiB", line, re.I):
            return "budget"
        if re.search(r"resident|szIdx|_writes|stats", line, re.I):
            return "statistics"
        if re.search(r"IOFree|IOMalloc|align", line, re.I):
            return "allocation"
        if re.search(r"offset|sparse|logical|firstPage|totalPages|persist::", line, re.I):
            return "protocol"
    if token == "kPage" and "ppnum_t" in line:
        return "review"
    if token == "kPage" and "smmu" in path.parts:
        return "device-iommu"
    if re.search(r"pmap_|ppnum_t", line):
        return "cpu-vm"
    if ALLOC.search(line):
        return "allocation"
    if IOMMU.search(line) or IOMMU.search(path.stem):
        return "device-iommu"
    if PROTOCOL.search(line):
        return "protocol"
    return "review"  # Includes possible register offsets and unrelated bitfields.


def findings(path, source):
    code = NONCODE.sub(lambda m: re.sub(r"[^\n]", " ", m[0]), source)
    for number, line in enumerate(code.splitlines(), 1):
        for match in TOKEN.finditer(line):
            token = match[1] or match[0]
            if token.startswith((">>", "<<")):
                token = token[:2] + " 12"
            elif token.startswith(("0x", "0X")):
                token = token.lower()
            yield number, match.start() + 1, token, classify(path, line, token)


def patch_findings(source):
    target = None
    in_hunk = False
    lines = []
    added = set()
    for row, line in enumerate(source.splitlines() + ["diff --git "], 1):
        if line.startswith(("diff --git ", "@@ ", "--- ")) or line == "-- ":
            if lines:
                for n, col, token, label in findings(target, "\n".join(lines)):
                    if n in added:
                        yield target, start + n, col + 1, token, label
                lines, added = [], set()
            if line.startswith("@@ "):
                if target is None:
                    raise ValueError("missing +++ target in Metal patch")
                start = row
                in_hunk = True
            else:
                target = None
                in_hunk = False
        elif line.startswith("+++ ") and target is None:
            target = Path(line[4:].split("\t")[0])
            in_hunk = False
        elif target and in_hunk:
            lines.append(line[1:] if line.startswith((" ", "+")) else "")
            if line.startswith("+"):
                added.add(len(lines))


def reject_device_page_substitution(path, source):
    """Reject PAGE_SIZE in device-page code where the contract is fixed 4 KiB."""
    code = NONCODE.sub(lambda m: re.sub(r"[^\n]", " ", m[0]), source)
    for number, line in enumerate(code.splitlines(), 1):
        if re.search(r"\b(?:PAGE_SIZE|PAGE_SHIFT)\b", line) and IOMMU.search(line):
            raise ValueError(f"{path}:{number}: device granule must remain explicit 4K")


def check_budget(build, packer):
    # Parse Python source only. Never import or execute the build tools.
    def literal(tree, key):
        values = [node.value for node in tree.body if isinstance(node, ast.Assign)
                  for target in node.targets if isinstance(target, ast.Name) and target.id == key]
        if len(values) != 1 or not isinstance(values[0], ast.Constant):
            raise ValueError(f"expected one literal assignment to {key}")
        return values[0].value

    tree = ast.parse(build)
    key4 = "VM_COMPRESSION_LIMIT_4K"
    key16 = "VM_COMPRESSION_LIMIT_16K"
    pages4 = literal(tree, key4)
    pages16 = literal(tree, key16)
    packer_tree = ast.parse(packer)
    base = literal(packer_tree, "BASE_ARGS")
    budget = 5 * (1 << 29)  # 2.5 GiB
    if type(pages4) is not int or pages4 * 4096 != budget or type(pages16) is not int or pages16 * 16384 != budget:
        raise ValueError(f"vm_compression_limit: expected 2.5 GiB, got {pages4}@4K, {pages16}@16K")
    prefix = "vm_compression_limit="
    if not isinstance(base, str) or [s for s in base.split() if s.startswith(prefix)] != [prefix + str(pages16)]:
        raise ValueError("tools/boot/boot-build-kc.py BASE_ARGS disagrees with tools/build")
    # Check the live page-profile selector and default assignments, not dead f-strings.
    functions = [n for n in tree.body if isinstance(n, ast.FunctionDef) and n.name == "build_boot_args"]
    if len(functions) != 1:
        raise ValueError("expected one build_boot_args function")
    body = functions[0].body[1:] if ast.get_docstring(functions[0]) else functions[0].body
    if len(body) < 2:
        raise ValueError("expected page_profile selector and seeded branches")
    selector, branch = body[0], body[1]
    expected_selector = (
        f"if page_profile == '4k':\n"
        f"    vm_limit = {key4}\n"
        f"elif page_profile == 'mixed16k':\n"
        f"    vm_limit = {key16}\n"
        f"else:\n"
        f"    raise ValueError(f'Unknown page profile: {{page_profile!r}}')"
    )
    if ast.unparse(selector) != expected_selector:
        raise ValueError("expected strict 4k/mixed16k vm_limit selector in build_boot_args")
    if not isinstance(branch, ast.If) or not isinstance(branch.test, ast.Name) or branch.test.id != "seeded":
        raise ValueError("expected seeded and unseeded boot argument defaults")
    for arm, required in ((branch.body, False), (branch.orelse, True)):
        assignments = [n for n in arm if isinstance(n, ast.Assign) and
                       any(isinstance(t, ast.Name) and t.id == "args" for t in n.targets)]
        if len(assignments) != 1 or not isinstance(assignments[0].value, ast.JoinedStr):
            raise ValueError("expected one args template per seeded branch")
        words = ast.unparse(assignments[0].value).strip("f'\"").split()
        limits = [w for w in words if w.startswith(prefix)]
        allowed = ([prefix + "{vm_limit}"],) if required else ([], [prefix + "{vm_limit}"])
        if limits not in allowed:
            raise ValueError("incorrect or duplicate vm_compression_limit in boot arguments")
    vm_limit_stores = [n for n in ast.walk(functions[0])
                       if isinstance(n, ast.Name) and n.id == "vm_limit" and isinstance(n.ctx, ast.Store)]
    if len(vm_limit_stores) != 2:
        raise ValueError("unexpected vm_limit reassignment")
    for module, expected_counts, names in ((tree, (1, 2), (key4, key16)), (packer_tree, (1,), ("BASE_ARGS",))):
        literals = [n.value for n in ast.walk(module) if isinstance(n, ast.Constant) and isinstance(n.value, str)]
        if sum(v.count(prefix) for v in literals) not in expected_counts:
            raise ValueError("unexpected compression budget override")
        for name in names:
            stores = [n for n in ast.walk(module) if isinstance(n, ast.Name) and n.id == name and isinstance(n.ctx, ast.Store)]
            if len(stores) != 1:
                raise ValueError(f"unexpected reassignment to {name}")
    return f"vm_compression_limit: {pages4} pages @ 4K = {pages16} pages @ 16K = 2.5 GiB"


def audit(details):
    print(check_budget(*(p.read_text(encoding="utf-8") for p in
                         (ROOT / "tools/build", ROOT / "tools/boot/boot-build-kc.py"))))
    totals = Counter()
    print("Heuristic occurrences (including tests). SM8635 待对照 muyu 实时 FDT/厂商模块核实")
    all_tests = 0
    for tree in (*TREES, METAL):
        directory = ROOT / METAL if tree == METAL else ROOT / "drivers" / tree
        extensions = {".patch"} if tree == METAL else SOURCES
        files = sorted(p for p in directory.rglob("*") if p.suffix in extensions
                       and not p.is_symlink() and p.is_file())
        if not files:
            raise ValueError(f"no driver sources in {tree}")
        counts = Counter()
        tests = 0
        for file in files:
            path = file.relative_to(ROOT)
            source = file.read_text(encoding="utf-8")
            reject_device_page_substitution(path, source)
            entries = (patch_findings(source) if tree == METAL else
                       ((path, *hit) for hit in findings(path, source)))
            for target, row, col, token, category in entries:
                totals[token] += 1
                counts[category] += 1
                is_test = bool({"test", "tests"} & set(target.parts) or target.stem.startswith("test_")
                               or target.stem.endswith(("_test", "_tests")))
                tests += is_test
                if details:
                    print(f"{path}:{row}:{col}: {category} {token}", "test" if is_test else "production")
        all_tests += tests
        print(f"{tree}: {len(files)} files, {sum(counts.values())} hits (production={sum(counts.values()) - tests}, tests={tests}),",
              " ".join(f"{k}={counts[k]}" for k in CATEGORIES))
    print(f"production={sum(totals.values()) - all_tests}, tests={all_tests}")
    print(f"Total {sum(totals.values())}:", ", ".join(f"{k}={totals[k]}" for k in TOKENS))


class Tests(unittest.TestCase):
    def test_tokens(self):
        source = ('// 4096\n/* <<12\nPAGE_SHIFT */ "0x1000" myPAGE_SIZE 40960 0x10000 >>120\n'
                  '4096ULL 0X1000u a>>12 b << 12U PAGE_SIZE PAGE_SHIFT page_size page_shift '
                  '4095u 0xFFF 16384 0X4000UL kPage ppnum_t vm_map_page_size')
        hits = list(findings(Path("x.h"), source))
        self.assertEqual(tuple(hit[2] for hit in hits), TOKENS)
        self.assertEqual(hits[0][:2], (4, 1))

    def test_labels(self):
        line = "page_size == 4096 && (iova >> 12)"
        self.assertEqual([h[3] for h in findings(Path("x.h"), line)],
                         ["cpu-vm", "device-iommu", "device-iommu"])
        for text, label in (("align(4096)", "allocation"), ("blocks * 4096", "protocol"),
                            ("flag << 12", "review")):
            self.assertEqual(classify(Path("x.h"), text, text.split()[-1]), label)

    def test_patch(self):
        diff = ("--- a/x\n+++ b/tests/x\n@@ -1,2 +1,2 @@\n 4095\n-4096\n+16384\n"
                "--- a/y\n+++ b/y\n@@ -1 +1 @@\n-0xfff\n+0x4000\n-- \n+4096\n")
        self.assertEqual([(p.name, row, tok) for p, row, _, tok, _ in patch_findings(diff)],
                         [("x", 6, "16384"), ("y", 11, "0x4000")])

    def test_ramblock(self):
        for line, label in (("gPhysSize/4096", "budget"), ("IOMallocZeroData(4096)", "allocation"),
                            ("offset/4096", "protocol"), ("resident -= 4096", "statistics"),
                            ("flags << 12", "review")):
            self.assertEqual(next(findings(Path("ramblock/x.h"), line))[3], label)

    def test_budget(self):
        template = "        args = f'vm_compression_limit={vm_limit}'\n"
        build = (
            "VM_COMPRESSION_LIMIT_4K = 655360\n"
            "VM_COMPRESSION_LIMIT_16K = 163840\n"
            "def build_boot_args(seeded, page_profile='mixed16k'):\n"
            "    if page_profile == '4k':\n"
            "        vm_limit = VM_COMPRESSION_LIMIT_4K\n"
            "    elif page_profile == 'mixed16k':\n"
            "        vm_limit = VM_COMPRESSION_LIMIT_16K\n"
            "    else:\n"
            "        raise ValueError(f'Unknown page profile: {page_profile!r}')\n"
            "    if seeded:\n" + template + "    else:\n" + template
        )
        base = "BASE_ARGS = '-v vm_compression_limit=163840'"
        check_budget(build, base)
        for bad_build, bad_base in (
            (build.replace("655360", "655361"), base),
            (build.replace("163840", "655360"), base),
            (build.replace("vm_limit = VM_COMPRESSION_LIMIT_4K", "vm_limit = VM_COMPRESSION_LIMIT_16K"), base),
            (build.replace("    else:\n        raise ValueError(f'Unknown page profile: {page_profile!r}')\n", ""), base),
            (build, base.replace("163840", "1")),
            (build.replace("={", "=0{"), base),
            (build.replace("if seeded", "if False"), base),
            (build.replace("    if seeded:\n" + template + "    else:\n", "    if seeded:\n" + template), base),
            (build + "    vm_limit = 1\n", base),
            (build + "    args += ' vm_compression_limit=1'", base),
            (build, base + "\nBASE_ARGS += ' vm_compression_limit=1'"),
        ):
            with self.assertRaises(ValueError):
                check_budget(bad_build, bad_base)

    def test_device_page_substitution(self):
        reject_device_page_substitution(Path("drivers/soc/video/x.cpp"),
                                        "size = PAGE_SIZE; // cpu mapping")
        with self.assertRaises(ValueError):
            reject_device_page_substitution(Path("drivers/soc/video/x.cpp"),
                                             "iova_size = PAGE_SIZE;")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--details", action="store_true", help="show path:line:column for every match")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        unittest.main(argv=[__file__])
    try:
        audit(args.details)
    except (OSError, SyntaxError, ValueError) as error:
        parser.error(str(error))
