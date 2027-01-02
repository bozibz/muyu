#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Package a fileset KC and Xiaomi Pad 7 Pro (muyu) ADT for a temporary v2 RAM boot."""
import argparse
import io
import json
import os
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import tomllib
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[2]
BOARD = ROOT / "boards/muyu"
ADT = ROOT / "boot/adt"
BASE_ARGS = "-v pstore-console=0xa7000000 pstore-console-size=0x100000 vm_compression_limit=163840"
PLACEHOLDER_ECID = "0000000000000001"


def abl_dtb(path, work, splash_region):
    if not splash_region:
        return path.read_bytes()
    gop = tomllib.loads((BOARD / "gop.toml").read_text())["arm-io"]["gop-display"]["u64"]
    hook = runpy.run_path(str(ROOT / "tools/boot/boot-hook.py"))
    return hook["ensure_splash_dtb"](path.read_bytes(), gop["framebuffer-base"], gop["framebuffer-size"])


def platform_config(boot_args, ane_type=1):
    """Add the logical ANE node only to an explicit CDSP discovery boot."""
    config = (BOARD / "gop.toml").read_text()
    tokens = boot_args.split()
    if ane_type not in (1, 544):
        raise ValueError("unsupported logical ANE type")
    required = {"muyu-cdsp": "1", "muyu-ane-discovery": "1"}
    if ane_type == 544:
        required["muyu-ane-hwx"] = "17"
    for option, value in required.items():
        if [t for t in tokens if t.partition("=")[0] == option] != [option + "=" + value]:
            if ane_type != 1:
                raise ValueError(f"ANE type 544 requires exactly one {option}={value}")
            return config
    # The CDSP driver owns hardware access. Do not advertise Apple MMIO,
    # interrupts or a second hardware provider. Only the compiler target varies.
    return config + f"""
[arm-io.ane.string]
device_type = "ane"
compatible = "muyu,cdsp-hmx"

[arm-io.ane.u32]
ane-type = {ane_type}
"""


def stage_adt_sources(work):
    """Patch temporary copies of the imported generator modules (boot/adt/unixnu)."""
    target = work / "UniXNU"
    modules = target / "scripts/unixnu"
    modules.mkdir(parents=True)
    for name in ("__init__.py", "config.py", "devicetree.py", "profiles.py", "util.py"):
        shutil.copyfile(ADT / "unixnu" / name, modules / name)
    for patch in ("unixnu-chosen-children.patch", "adt-memory-banks.patch", "adt-tricluster-mcore.patch"):
        subprocess.run(["patch", "--batch", "--fuzz=0", "-p1", "-i", ROOT / "boot/patches" / patch],
                       cwd=target, check=True)


USERLAND_BOOT_PREFIXES = (
    "-v",
    "sheng-smp",
    "rootauth",
    "union-hide-lower",
    "offline-apfs-load",
    "native-ufs-root",
    "data-",
    "project-image",
    "piano-rotate",
    "sm8750-bt",
    "ca-",
)

# Verified PE_parse_boot_argn() / kern.piano_bootargs consumers that are not
# needed before PE_boot_args_extend() runs right after SecureDTInit().
TAIL_ONLY_BOOT_PREFIXES = (
    "piano-dpu-",
    "piano-wifi=",
    "piano-wifi-",
    "sheng-gpu-",
    "native-gop-display-",
    "piano-video=",
    "piano-video-",
    "muyu-audio=",
    "muyu-touch-irq=",
    "muyu-power=",
    "muyu-thermal-",
    "piano-usbhost=",
    "piano-usbhost-",
    "piano-reset-after=",
)

COMMAND_LINE_HEAD_CAP = 896
PROJECT_IMAGE_HEAD_CAP = 780
MAX_RAMDISK_FIELD_BYTES = 256 * 1024 * 1024


def merge_boot_args(args, extra):
    """Return boot-args with extra tokens replacing matching keys in place or appended."""
    tokens = []
    index = {}
    for token in (*args.split(), *extra):
        name = token.split("=", 1)[0]
        at = index.get(name)
        if at is None:
            index[name] = len(tokens)
            tokens.append(token)
        else:
            tokens[at] = token
    return " ".join(tokens)


def _image_module(name):
    image_dir = str(ROOT / "image")
    if image_dir not in sys.path:
        sys.path.insert(0, image_dir)
    return __import__(name)


def classify_project_image(blob):
    """Classify project image bytes as 'dbrdisk1', 'tar', 'raw-apfs', or 'unknown'."""
    if len(blob) >= 8 and blob[:8] == b"DBRDISK1":
        return "dbrdisk1"
    if len(blob) >= 4096 and blob[32:36] == b"NXSB":
        return "raw-apfs"
    if len(blob) >= 512:
        try:
            with tarfile.open(fileobj=io.BytesIO(blob), mode="r:") as archive:
                if archive.getmembers():
                    return "tar"
        except (tarfile.TarError, OSError, EOFError):
            pass
    return "unknown"


def load_project_image_pair(data_seed_path, project_image_path):
    """Read and validate a (DBRDISK1 seed, DBRDISK1 project) pair without altering the seed."""
    seed_blob = data_seed_path.read_bytes()
    project_blob = project_image_path.read_bytes()
    kind = classify_project_image(project_blob)
    if kind == "tar":
        raise ValueError(
            f"{project_image_path}: tools/project_overlay.py tar archive cannot be packed into "
            "a DBRDISK1 boot bundle; verify the archive with tools/project_overlay.py --verify, "
            "then build a read-only APFS volume via image/apfs_macos.py:stage_project() or "
            "image/build_volumes.py:project() and pack it with image/packed_ramdisk.py:pack()"
        )
    if kind == "raw-apfs":
        raise ValueError(
            f"{project_image_path}: unpacked raw APFS container cannot be appended directly to "
            "the DBRDISK1 RAM disk field; pack it with image/packed_ramdisk.py:pack() first"
        )
    if kind != "dbrdisk1":
        raise ValueError(
            f"{project_image_path}: unsupported project image format (expected a single DBRDISK1 "
            "packed APFS image)"
        )

    packed_ramdisk = _image_module("packed_ramdisk")
    try:
        seed_parts = packed_ramdisk.split(seed_blob)
    except ValueError as err:
        raise ValueError(f"{data_seed_path}: invalid DBRDISK1 Data seed for --project-image: {err}") from err
    if len(seed_parts) != 1:
        raise ValueError(
            f"{data_seed_path}: expected exactly 1 DBRDISK1 image in --data-seed, got {len(seed_parts)}"
        )
    try:
        project_parts = packed_ramdisk.split(project_blob)
    except ValueError as err:
        raise ValueError(f"{project_image_path}: invalid DBRDISK1 project image: {err}") from err
    if len(project_parts) != 1:
        raise ValueError(
            f"{project_image_path}: expected exactly 1 DBRDISK1 image in --project-image, got {len(project_parts)}"
        )
    combined_size = len(seed_blob) + len(project_blob)
    if combined_size > MAX_RAMDISK_FIELD_BYTES:
        raise ValueError(
            f"Data seed and project image together ({combined_size} bytes) exceed the 256 MiB RAM disk field"
        )
    return seed_blob, project_blob


def verify_boot_payload_trust(
    trust_inventory_path,
    root_image_path,
    data_seed_path,
    payload_path,
    *,
    project_image=None,
    project_trustcache=None,
):
    """Run image/trust_gate.py coverage checks (and optional standalone project trustcache check)."""
    trust_gate = _image_module("trust_gate")
    inventory = json.loads(trust_inventory_path.read_text(encoding="utf-8"))
    if project_trustcache is not None:
        tc_bytes = project_trustcache.read_bytes()
        try:
            project_hashes = trust_gate.trusted(tc_bytes)
        except (ValueError, struct.error) as err:
            raise ValueError(f"{project_trustcache}: invalid v2 project trustcache: {err}") from err
        project_records = [r for r in inventory["records"] if r["path"].startswith("/image/Project/")]
        checked, _excluded = trust_gate.signable_records(project_records)
        absent = [r for r in checked if not r["cdhash"] or (r["cdhash"], r["hash_type"]) not in project_hashes]
        if absent:
            detail = ", ".join(f"{r['path']} ({r['cdhash'] or 'UNSIGNED'})" for r in absent)
            raise ValueError(f"{project_trustcache}: project trustcache missing Mach-O slice(s): {detail}")
    return trust_gate.gate(inventory, root_image_path, data_seed_path, [payload_path], project_image)


def split_boot_args(text):
    raw = text.encode("ascii")
    if any(b < 0x20 or b > 0x7E for b in raw):
        raise ValueError("boot-args must be printable ASCII")
    tokens = text.split()
    if not tokens:
        raise ValueError("boot-args must not be empty")
    if any(t.startswith("piano-boot-args=") for t in tokens):
        raise ValueError("piano-boot-args is reserved for the generated ADT tail")
    raw = " ".join(tokens).encode("ascii")
    if len(raw) < COMMAND_LINE_HEAD_CAP:
        return raw, None
    if len(raw) >= 4096:
        raise ValueError(f"boot-args ({len(raw)} bytes) exceeds merged 4095-byte kernel buffer")
    priority = [t for t in tokens if t.startswith(USERLAND_BOOT_PREFIXES)]
    tail_only = [t for t in tokens if not t.startswith(USERLAND_BOOT_PREFIXES) and t.startswith(TAIL_ONLY_BOOT_PREFIXES)]
    rest = [t for t in tokens if not t.startswith(USERLAND_BOOT_PREFIXES) and not t.startswith(TAIL_ONLY_BOOT_PREFIXES)]
    ordered = priority + rest
    head_tokens, tail_tokens = [], []
    deferred_keys = set()
    head_len = 0
    for tok in ordered:
        added = len(tok) if not head_tokens else 1 + len(tok)
        key = tok.partition('=')[0]
        if key not in deferred_keys and head_len + added < COMMAND_LINE_HEAD_CAP:
            head_tokens.append(tok)
            head_len += added
        else:
            if tok.startswith(USERLAND_BOOT_PREFIXES):
                raise ValueError("userland-visible boot-args exceed CommandLine head budget")
            deferred_keys.add(key)
            tail_tokens.append(tok)
    for tok in tail_only:
        deferred_keys.add(tok.partition('=')[0])
        tail_tokens.append(tok)
    head = " ".join(head_tokens).encode("ascii")
    tail = " ".join(tail_tokens)
    if not head or not tail or len(head) >= COMMAND_LINE_HEAD_CAP or len(head) + 1 + len(tail.encode("ascii")) >= 4096:
        raise ValueError("split boot-args exceeds DarwinBoot or merged kernel limits")
    return head, tail


def write_identity_with_tail(src, dst, tail, persistent=False):
    text = src.read_text()
    if persistent:
        section = "[payload.adt]\n"
        if section not in text:
            raise ValueError(f"missing {section.strip()} section in {src}")
        text = text.replace(section, section + "persistent_data = true\n", 1)
    values = runpy.run_path(str(ROOT / 'tools/project_identity.py'))['firmware']()
    if tail:
        if 'piano-boot-args' in tomllib.loads(text)['adt']['chosen']['string']:
            raise ValueError('duplicate piano-boot-args in board identity')
        values['piano-boot-args'] = tail
    needle = "[adt.chosen.string]\n"
    if needle not in text:
        raise ValueError(f"missing {needle.strip()} section in {src}")
    injected = ''.join(f'{key} = {json.dumps(value)}\n' for key, value in values.items())
    out = text.replace(needle, needle + injected, 1)
    dst.write_text(out)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("kc", "fd", "dtb", "output", "adt-tools"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--board-config", type=Path, default=BOARD / "board.toml")
    parser.add_argument("--root-volume-uuid")
    parser.add_argument("--systemos-uuid")
    parser.add_argument("--abl-splash-region", action="store_true",
                        help="Ensure /reserved-memory/splash_region exists in the ABL DTB")
    parser.add_argument("--esp-bundle", type=Path,
                        help="write the payload separately for EFI/DARWIN/BOOT.BIN and package only shim + FD")
    parser.add_argument("--boot-args")
    parser.add_argument("--data-seed", type=Path)
    parser.add_argument("--project-image", type=Path,
                        help="packed DBRDISK1 project image appended after the Data seed (enables project-image=1)")
    parser.add_argument("--project-trustcache", type=Path,
                        help="optional standalone v2 trustcache verified against /image/Project/ inventory slices")
    parser.add_argument("--root-image", type=Path,
                        help="assembled OS/SystemOS root image for image/trust_gate.py verification")
    parser.add_argument("--trust-inventory", type=Path,
                        help="trust_gate.py inventory JSON matching root, data seed, and optional project image")
    parser.add_argument("--trust-cache", type=Path)
    parser.add_argument("--memory-map", type=Path, required=True)
    parser.add_argument("--ane-type", type=int, choices=(1, 544), default=1,
                        help="logical ANE compiler target for an opt-in CDSP discovery image")
    parser.add_argument("--unique-chip-id", default=PLACEHOLDER_ECID, metavar="HEX")
    args = parser.parse_args()

    if args.project_image and not args.data_seed:
        parser.error("--project-image follows the Data seed in the bundle; supply --data-seed")
    if args.project_image and not args.trust_cache:
        parser.error("--project-image requires --trust-cache for full Mach-O trust coverage")
    if args.project_trustcache and not args.project_image:
        parser.error("--project-trustcache requires --project-image")
    if (args.root_image is None) != (args.trust_inventory is None):
        parser.error("--root-image and --trust-inventory must be supplied together")
    if args.trust_inventory and not args.data_seed:
        parser.error("--trust-inventory requires --data-seed")

    seed_blob = None
    project_blob = None
    if args.project_image:
        try:
            seed_blob, project_blob = load_project_image_pair(args.data_seed, args.project_image)
        except (OSError, ValueError) as err:
            parser.error(str(err))
        if not (args.root_image and args.trust_inventory):
            parser.error(
                "--project-image (DBRDISK1 APFS) requires --root-image and --trust-inventory from "
                "image/trust_gate.py to verify full Mach-O trustcache coverage; refusing to skip verification"
            )

    config_path = args.board_config.resolve()
    board = tomllib.loads(config_path.read_text())
    board_memory = runpy.run_path(str(ROOT / "tools/firmware/fw-prepare-diagnostic.py"))["board_memory"]
    memory = runpy.run_path(str(ROOT / "tools/muyu-memory.py"))
    layout = memory['load'](args.memory_map)
    _, _, dts = board_memory(board, layout)
    if args.root_volume_uuid is None:
        args.root_volume_uuid = board["payload"]["adt"]["root_match_volume_uuid"]
    if args.systemos_uuid is None:
        args.systemos_uuid = board["adt"]["chosen"]["string"]["owner-systemos-uuid"]
    if args.boot_args is None:
        if args.data_seed and args.trust_cache:
            args.boot_args = (BASE_ARGS + " sheng-smp=1 piano-reset-after=300 piano-fbdump=1 droidvm-timebase-hz=24000000 native-ufs-root=1"
                              " offline-apfs-load=1 data-persist=0 rootauth=0 union-hide-lower=1")
        else:
            args.boot_args = BASE_ARGS + " sheng-smp=1 piano-reset-after=60"
    if args.project_image:
        args.boot_args = merge_boot_args(args.boot_args, ("project-image=1",))

    try:
        platform = platform_config(args.boot_args, args.ane_type)
    except ValueError as error:
        parser.error(str(error))
    tools = runpy.run_path(str(ROOT / "tools/boot/boot-build-diagnostics.py"))
    config = tomllib.loads((ROOT / "pins/firmware.lock.toml").read_text())["muyu"]
    output = args.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        work = Path(tmp)
        device = work / "board"
        for sub in ("tooling/adt", "dts", "configs"):
            (device / sub).mkdir(parents=True)
        generator = device / "tooling/adt/make-piano-adt.py"
        shutil.copyfile(args.adt_tools / generator.name, generator)
        try:
            command, boot_args_tail = split_boot_args(args.boot_args)
        except ValueError as err:
            parser.error(str(err))
        if args.project_image:
            merged_len = len(command) + (1 + len(boot_args_tail.encode("ascii")) if boot_args_tail else 0)
            if len(command) > PROJECT_IMAGE_HEAD_CAP:
                parser.error(
                    f"CommandLine head ({len(command)} bytes) exceeds {PROJECT_IMAGE_HEAD_CAP}-byte "
                    "budget with project-image=1"
                )
            if merged_len > 4095:
                parser.error(f"boot-args ({merged_len} bytes) exceeds merged 4095-byte kernel buffer")
        identity_path = work / "board-identity.toml"
        persistent = next((a != "data-persist=0" for a in reversed(args.boot_args.split())
                           if a.startswith("data-persist=")), False)
        write_identity_with_tail(config_path, identity_path, boot_args_tail, persistent)
        (device / "board.toml").symlink_to(identity_path)
        (device / "dts/piano.dts").write_text(dts)
        (device / "configs/k27-gop-display.toml").write_text(platform)
        stage_adt_sources(work)
        common = work / "UniXNU-sm8750-common"
        common.mkdir()
        (common / "dts").symlink_to(ADT / "dts")
        tree = work / "muyu.adt"
        subprocess.run([sys.executable, generator, tree, "--identity", identity_path,
                        "--root-volume-uuid", args.root_volume_uuid, "--systemos-uuid", args.systemos_uuid,
                        "--unique-chip-id", args.unique_chip_id, "--no-bt-address",
                        *(["--data"] if args.data_seed else []), *(["--trust"] if args.trust_cache else [])],
                       check=True, env=dict(os.environ, UNIXNU_RESEARCH=str(work), PYTHONDONTWRITEBYTECODE="1"))
        tree.write_bytes(memory['update_adt'](tree.read_bytes(), layout))
        if args.project_image:
            # Keep the Data seed bytes untouched; NativeProjectDisk reads the second DBRDISK1 image behind it.
            fields = [args.kc.read_bytes(), tree.read_bytes(), seed_blob + project_blob,
                      args.trust_cache.read_bytes()]
        else:
            fields = [path.read_bytes() if path else b"" for path in (args.kc, tree, args.data_seed, args.trust_cache)]
        bundle = struct.pack("<4I1024s", *map(len, fields), command) + b"".join(fields)
        fd = args.fd.read_bytes()
        dtb = abl_dtb(args.dtb, work, args.abl_splash_region)
        watchdog = SimpleNamespace(ramoops_base=config["ramoops_base"], bark=30000, bite=32000,
                                   sequence="none")
        embedded = b"" if args.esp_bundle else bundle
        prefix = tools["shim"](work, len(fd), config, watchdog, main=ROOT / "boot/darwin/shim.c",
                               appended_bytes=len(embedded))
        kernel_size = len(prefix) + len(fd) + len(embedded)
        total = 4096 + (kernel_size + 4095 & ~4095) + (len(dtb) + 4095 & ~4095)
        if total > 240 * 1024 * 1024:
            parser.error(f"{total} bytes exceeds 240 MiB (shim {len(prefix)}, FD {len(fd)}, KC/ADT/seed/trust {list(map(len, fields))}, DTB {len(dtb)})")
        candidate = work / "boot.img"
        tools["write_v2"](candidate, prefix, fd + embedded, dtb)
        tmp_bundle = work / "BOOT.BIN"
        if args.esp_bundle:
            tmp_bundle.write_bytes(bundle)
        if args.trust_inventory:
            payload_path = tmp_bundle if args.esp_bundle else candidate
            try:
                trust_ok = verify_boot_payload_trust(
                    args.trust_inventory,
                    args.root_image,
                    args.data_seed,
                    payload_path,
                    project_image=args.project_image,
                    project_trustcache=args.project_trustcache,
                )
            except (OSError, ValueError, json.JSONDecodeError, KeyError, struct.error) as err:
                parser.error(str(err))
            if not trust_ok:
                raise SystemExit("Final Mach-O trust coverage failed")
        if args.esp_bundle:
            dest_bundle = args.esp_bundle.resolve()
            dest_bundle.parent.mkdir(parents=True, exist_ok=True)
            tmp_bundle.replace(dest_bundle)
            if args.project_image:
                print(f"{dest_bundle}: {len(bundle)} bytes (KC={len(fields[0])}, ADT={len(fields[1])}, seed={len(fields[2])} [data={len(seed_blob)}, project={len(project_blob)}], trust={len(fields[3])})")
            else:
                print(f"{dest_bundle}: {len(bundle)} bytes (KC={len(fields[0])}, ADT={len(fields[1])}, seed={len(fields[2])}, trust={len(fields[3])})")
        candidate.replace(output)
        print(f"{output}: {total} bytes (embedded={len(embedded)}, DTB={len(dtb)})")


if __name__ == "__main__":
    main()
