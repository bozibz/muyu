# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Discover existing suites and compile standalone host tests."""
import argparse
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
os.chdir(ROOT)


class SkipTest(Exception):
    """Raised when a host test requires external headers/tools not present."""


# Tests under tests/ that are helper libraries or CLI harnesses driven by Python tests.
_NON_STANDALONE_TESTS = frozenset({
    Path("tests/boot/test_muyu_memory_fdt.c"),
    Path("userland/audio-mic-ns/tests/tap_host.c"),
    Path("userland/audio-mic-ns/tests/micns_host.c"),
    Path("userland/audio-mic-ns/tests/plugin_io_host.c"),
    Path("userland/audio-mic-ns/tests/plugin_host.c"),
})

_QUOTED_INCLUDE_RE = re.compile(r'^\s*#\s*include\s+"([^"]+)"', re.M)
_ANGLE_VULKAN_RE = re.compile(r'^\s*#\s*include\s+<vulkan/[^>]+>', re.M)


def _missing_quoted_headers(path, include_dirs):
    missing = []
    text = path.read_text(encoding="utf-8", errors="ignore")
    for inc in _QUOTED_INCLUDE_RE.findall(text):
        candidates = [path.parent / inc, *(Path(d) / inc for d in include_dirs)]
        if not any(c.is_file() for c in candidates):
            missing.append(inc)
    return missing


def _find_mesa_include():
    candidates = []
    env_dir = os.environ.get("MESA_INCLUDE_DIR")
    if env_dir:
        candidates.append(Path(env_dir).expanduser())
    home = Path.home()
    inputs = Path(os.getenv("MUYU_INPUTS") or home / "muyu-inputs").expanduser()
    build = Path(os.getenv("MUYU_BUILD_DIR") or home / "muyu-build/latest").expanduser()
    candidates.extend([
        inputs / "git/mesa-nativemetal/include",
        build / "mesa/include",
        build / "turnip/mesa/include",
    ])
    for d in candidates:
        if (d / "vulkan/vulkan_core.h").is_file():
            return d
    return None


def _needs_vulkan_header(path, include_dirs):
    seen = set()
    stack = [path]
    while stack:
        cur = stack.pop()
        try:
            key = cur.resolve()
        except OSError:
            continue
        if key in seen or not cur.is_file():
            continue
        seen.add(key)
        text = cur.read_text(encoding="utf-8", errors="ignore")
        if _ANGLE_VULKAN_RE.search(text):
            return True
        for inc in _QUOTED_INCLUDE_RE.findall(text):
            for cand in (cur.parent / inc, *(Path(d) / inc for d in include_dirs)):
                if cand.is_file():
                    stack.append(cand)
                    break
    return False


def discover():
    dirs = sorted(p for root in ("boot", "drivers", "firmware", "userland", "tools")
                  for p in Path(root).rglob("tests") if p.is_dir())
    runners = [p for d in dirs for p in d.iterdir()
               if p.name in ("run-host-tests.sh", "run_host_tests.py", "run.sh")]
    for p in runners:
        yield p
    for d in dirs:
        if any(p.parent.parent in d.parents for p in runners):
            continue
        for p in sorted(d.iterdir()):
            if p.suffix in (".cpp", ".cc", ".c", ".py") and p not in _NON_STANDALONE_TESTS:
                yield p
    extra_standalone = [
        Path("drivers/board/muyu/audio/output/output_volume_host.cpp"),
    ]
    for p in extra_standalone:
        if p.is_file():
            yield p
    micns_build = Path("userland/audio-mic-ns/build.sh")
    if micns_build.is_file():
        yield micns_build
    menu_test = Path("boot/menu/test_config.py")
    if menu_test.is_file():
        yield menu_test
    offline_dir = Path("tools/lab/offline_models")
    if offline_dir.is_dir():
        for p in sorted(offline_dir.glob("test_*.py")):
            yield p
    top_tests = Path("tests")
    if top_tests.is_dir():
        for p in sorted(top_tests.rglob("*")):
            if (p.is_file() and p.name.startswith("test_")
                    and p.suffix in (".cpp", ".c", ".py")
                    and p not in _NON_STANDALONE_TESTS):
                yield p


def run(path, tmp, sanitize, timeout):
    deadline = time.monotonic() + timeout

    def execute(cmd, **kwargs):
        # A suite can spawn compilers and test binaries. Stop the entire group
        # on timeout so no descendants keep running after the next entry starts.
        with subprocess.Popen(cmd, start_new_session=True, **kwargs) as proc:
            try:
                stdout, _ = proc.communicate(timeout=deadline - time.monotonic())
            except (subprocess.TimeoutExpired, KeyboardInterrupt):
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                raise
            if proc.returncode:
                raise subprocess.CalledProcessError(proc.returncode, cmd)
            return stdout

    arm64 = os.environ.get("MUYU_XNU_ARM64")
    if path in (Path("tests/kernel/test_piano_pon_recovery.py"),
                Path("tests/kernel/test_piano_sleep_votes.py"),
                Path("tests/kernel/test_piano_video_active.py"),
                Path("tests/kernel/test_piano_wake_promotion.py")):
        if not arm64:
            raise SkipTest("set MUYU_XNU_ARM64 to the post-series osfmk/arm64 directory")
        execute([sys.executable, str(path), arm64])
        return
    if path.suffix == ".py":
        if path.parts[:3] == ("tests", "metal", "compiler") and not os.environ.get("METAL_COMPILER_LAB"):
            raise SkipTest("METAL_COMPILER_LAB not set")
        execute([sys.executable, str(path)])
        return
    if path.suffix == ".sh":
        if path == Path("userland/audio-mic-ns/build.sh"):
            env = {**os.environ, "TEST_ONLY": "1", "OUT_DIR": str(tmp / "piano-micns")}
            execute(["bash", str(path)], env=env)
            return
        if sanitize and path == Path("drivers/soc/gpu/include/tests/run.sh"):
            flags = ["--sanitize"]
        elif not sanitize and path == Path("drivers/soc/gpu/macos/tests/run-host-tests.sh"):
            flags = ["--no-sanitize"]
        else:
            flags = []
        execute(["bash", str(path), *flags])
        return
    src = path.parent.parent
    cmd = ([os.getenv("CC", "clang"), "-std=c11"] if path.suffix == ".c"
           else [os.getenv("CXX", "clang++"), "-std=c++20"])
    flags = (["-fsanitize=address,undefined", "-fno-omit-frame-pointer",
              "-fno-sanitize-recover=all", "-g"] if sanitize else [])
    cmd += flags
    cmd += ["-O1", "-pthread", "-I", str(src), "-I", str(ROOT / "drivers/common/include"), str(path)]
    cmd += ["-I", str(tmp)]
    if path.parts[0] == "tests":
        extra_inc = [ROOT / "boot/stage0", ROOT / "boot/guard",
                     ROOT / "boot/darwin", ROOT / "drivers/common/power",
                     ROOT / "drivers/common/include"]
        for d in extra_inc:
            cmd += ["-I", str(d)]
        # Use -iquote for repo root on non-metal tests so case-insensitive APFS
        # never shadows C++20 <version> with the top-level VERSION file.
        if path.parts[1] != "metal":
            extra_inc.append(ROOT)
            cmd += ["-iquote", str(ROOT)]
        if path.parts[1] == "kernel":
            if arm64:
                # Keep XNU kern/assert.h out of the host system include path.
                for directory in (Path(arm64), Path(arm64).parent / "kern"):
                    extra_inc.append(directory)
                    cmd += ["-iquote", str(directory)]
            missing = _missing_quoted_headers(path, extra_inc)
            if missing:
                raise SkipTest(f"missing external XNU header(s): {', '.join(missing)}")
        if path.name == "test_muyu_guard.c":
            cmd.append(str(ROOT / "boot/stage0/muyu_guard.c"))
        elif path.name == "test_ufs_nvram_write.c":
            cmd += ["-DDARWIN_IDENTITY_HOST_TEST", "-Wno-macro-redefined",
                    str(ROOT / "boot/darwin/DarwinBundle.c")]
        elif path == Path("tests/metal/conformance/host/test_runner.cpp"):
            cmd.append(str(ROOT / "tests/metal/conformance/Runner.cpp"))
    if path.parts[:2] == ("userland", "metal"):
        metal_incs = [src, ROOT / "drivers/common/include"]
        missing = _missing_quoted_headers(path, metal_incs)
        if missing:
            raise SkipTest(f"missing external Mesa/Turnip header(s): {', '.join(missing)}")
        if _needs_vulkan_header(path, metal_incs):
            mesa_inc = _find_mesa_include()
            if mesa_inc:
                cmd += ["-I", str(mesa_inc)]
            else:
                raise SkipTest("missing external Mesa/Vulkan header(s): vulkan/vulkan_core.h")
    if src.name == "PianoAirLink":
        cmd += ["-I", str(src.parent / "include")]
    if src.name == "PianoDpu":
        sys.path.insert(0, str(ROOT / "tools/build-support"))
        import dpu_board
        dpu_board.write_header(ROOT, tmp)
        cmd += ["-I", str(ROOT / "drivers/soc/gpu")]
    if src.name == "NativeGopDisplay":
        cmd += ["-I", str(ROOT / "drivers/soc/gpu")]
    if src.name == "PianoWifi":
        if not (tmp / "MuyuWifiBoard.h").exists():
            execute([sys.executable, src.parent / "board-header.py",
                     "boards/muyu/board.toml", tmp / "MuyuWifiBoard.h"])
        cmd += ["-I", str(src.parent / "include")]
        if path.name == "qmi_host.cpp":
            obj = tmp / "WifiQrtr.o"
            execute([os.getenv("CC", "clang"), "-std=c11", *flags, "-c",
                     src / "WifiQrtr.c", "-o", obj])
            cmd.append(str(obj))
    if path.name == "test_boot_manager.c":
        inputs = Path(os.getenv("MUYU_INPUTS") or Path.home() / "muyu-inputs").expanduser()
        toml = inputs / "git/UniXNU/package/UniXNUPkg/Library/UniXNULib/Toml.c"
        if toml.is_file():
            cmd += [f'-DUNIXNU_TOML_SRC="{toml}"', "-I", str(toml.parent)]
    if path.name == "keystore.cpp":
        cmd += ["-DMUYU_KEYSTORE_HOST_TEST"]
        cmd += execute(["pkg-config", "--cflags", "--libs", "libcrypto"],
                       stdout=subprocess.PIPE, text=True).split()
    if src.name == "menubar" and path.name == "test_muyu_control_core.c":
        cmd += [str(src / "MuyuControlCore.c"), "-lm"]
    if src.name == "darwin":
        if path.name == "memory_handoff_test.c":
            cmd += ["-I", str(src / "muyu"),
                    str(src / "muyu/MuyuMemoryFdt.c"),
                    str(src / "muyu/MuyuMemoryHandoff.c")]
        elif path.name == "muyucore_test.c":
            cmd += ["-DDARWIN_IDENTITY_HOST_TEST", "-I", str(src / "muyu"),
                    str(src / "muyu/MuyuCore.c"),
                    str(src / "DarwinBundle.c")]
        else:
            cmd += ["-DDARWIN_IDENTITY_HOST_TEST", str(src / "DarwinBundle.c")]
    exe = tmp / path.stem
    execute([*cmd, "-o", str(exe)])
    execute([str(exe)])


def report(results, junit):
    # Never include runtime output, absolute paths, compiler arguments or env.
    print("Slowest entries (including compilation):")
    for elapsed, path, _, _ in sorted(results, reverse=True)[:10]:
        print(f"  {elapsed:.3f}s {path}")
    if junit:
        suite = ET.Element("testsuite", name="host", tests=str(len(results)),
                           failures=str(sum(r[2] == "fail" for r in results)),
                           skipped=str(sum(r[2] == "skip" for r in results)),
                           time=f"{sum(r[0] for r in results):.6f}")
        for elapsed, path, status, reason in results:
            case = ET.SubElement(suite, "testcase", classname="host",
                                 name=str(path), time=f"{elapsed:.6f}")
            if status == "fail":
                ET.SubElement(case, "failure", message=reason)
            elif status == "skip":
                ET.SubElement(case, "skipped", message=reason)
        junit.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(dir=junit.parent, delete=False) as output:
            ET.ElementTree(suite).write(output, encoding="utf-8", xml_declaration=True)
        os.replace(output.name, junit)


def main():
    parser = argparse.ArgumentParser()
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--list", action="store_true")
    group.add_argument("--all", action="store_true")
    group.add_argument("--run", nargs="*", metavar="FILTER")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--sanitize", dest="sanitize", action="store_true", default=True)
    mode.add_argument("--no-sanitize", dest="sanitize", action="store_false")
    parser.add_argument("--junit", type=Path, help="write metadata-only JUnit XML relative to repo root or absolute")
    parser.add_argument("--shard", type=int, default=0, help="zero-based shard index")
    parser.add_argument("--shards", type=int, default=1)
    parser.add_argument("--timeout", type=int, default=300, metavar="SECONDS",
                        help="time limit per entry including compilation (default: %(default)s)")
    args = parser.parse_args()
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    if not 0 <= args.shard < args.shards:
        parser.error('invalid shard index/count')
    tests = sorted(discover())
    if args.run == []:
        args.run = [""]
    for key in args.run or []:
        if not any(key in str(p) for p in tests):
            parser.error(f"unknown test: {key}")
    if args.run:
        tests = [p for p in tests if any(k in str(p) for k in args.run)]
    tests = tests[args.shard::args.shards]
    if not tests:
        parser.error("no tests found")
    if not args.all and args.run is None:
        print(*tests, sep="\n")
        return 0
    results = []
    with tempfile.TemporaryDirectory() as tmp:
        for p in tests:
            print(f"RUN {p}", flush=True)
            start = time.monotonic()
            status = "pass"
            reason = None
            try:
                run(p, Path(tmp), args.sanitize, args.timeout)
            except SkipTest as skip:
                print(f"SKIP {p} ({skip})", flush=True)
                status = "skip"
                reason = str(skip)
            except subprocess.TimeoutExpired:
                print(f"{p} timed out after {args.timeout}s", file=sys.stderr)
                status = "fail"
                reason = "timeout"
            except (subprocess.CalledProcessError, OSError, ValueError) as error:
                print(error, file=sys.stderr)
                status = "fail"
                reason = "execution failed"
            results.append((time.monotonic() - start, p, status, reason))
    report(results, args.junit)
    failures = [path for _, path, status, _ in results if status == "fail"]
    skipped = [path for _, path, status, _ in results if status == "skip"]
    print(f"{len(tests)} entries, {len(failures)} failed, {len(skipped)} skipped", *failures, sep="\n")
    return int(bool(failures))


if __name__ == "__main__":
    sys.exit(main())
