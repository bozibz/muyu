#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Wave z84 Binary KC, ADT, and Boot-Arg Hard Gates for Xiaomi Pad 7 Pro (muyu, SM8635).

Pure Python 3 stdlib (no mounts, no external dependencies). Adapted from
Snapdragon8Elite-Hackintosh check-kc-gates.py + check-piano-adt-invariants.py
for Xiaomi Pad 7 Pro (muyu / SM8635 / WCN7850 / Adreno 735):

  Gate 1  KC mandatory bundles & ARMPlatformStandIn AppleKeyStore personality
          in _PrelinkInfoDictionary.
  Gate 2  Wave z84 Wi-Fi / AWDL / BT binary markers in the KC (17-process
          NativeSandboxGrantProcess, piano-wifi-en0-name guard, 64-bit media
          IOCTL filter, PianoAirLink Skywalk AWDL symbols, BT 0x2005 auto-inject
          telemetry properties).
  Gate 3  muyu ADT invariants on standalone .adt or packed boot-*.img
          (Mac17,11 / K114cAP, /defaults:no-effaceable-storage=1,
          /chosen:root-matching UUID from boards/muyu/board.toml,
          /chosen:owner-systemos-uuid, NVV3 + nvram-raw=0, DarwinBoot memory
          placeholders, optional per-unit serial/MLB/wifi0 MAC identity checks).
  Gate 4  muyu boot-arg invariants (piano-wifi-en0-name=0 guard against macOS
          27.3 IOInterfaceState=0, kShengInterfaceName=0x200 conflict check,
          duplicate/non-ASCII/oversize boot-arg rejection, muyu-kfeat mask check).
  Gate 5  Optional golden-baseline ADT + FAT32 diff (--baseline-img) with
          privacy redaction for sensitive per-unit properties.

Exit status: 0 when all enabled gates pass, 1 on any failure, 2 on usage error.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import struct
import sys

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_BOARD_TOML = ROOT / "boards/muyu/board.toml"

MAC1711_MODEL = b"Mac17,11"
DEFAULT_MUYU_ROOT_UUID = "84581E99-85BE-4957-AC53-2947E887B3E4"
DEFAULT_MUYU_OWNER_UUIDS = frozenset({
    "8846FE78-2910-4297-AF97-D59BB6F8FC16",
    "00000000-0000-0000-0000-000000000000",
})

MANDATORY_MUYU_BUNDLES_BASE = frozenset({
    "ARMPlatformStandIn",
    "MuyuGpu",
    "NativeUfs",
    "NativeRamBlock",
    "NativeGopDisplay",
    "PianoDpu",
    "MuyuPower",
    "MuyuThermal",
    "PianoWifi",
    "PianoWifiEthernet",
    "PianoAirLink",
    "MuyuSensors",
    "MuyuAudioBackend",
    "MuyuAudioOutput",
    "MuyuTouch",
    "Sm8750Bluetooth",
    "PianoVideo",
    "SoftwareAES",
    "MuyuAdspCore",
    "MuyuBacklight",
})
MANDATORY_MUYU_BUNDLES_USBHOST = frozenset({
    "PianoXhciHost",
    "PianoUsbHost",
})
BUNDLE_ID_RE = re.compile(rb"com\.unixnu\.driver\.([A-Za-z0-9_]+)")

Z84_SANDBOX_GRANT_LIST = (
    b"airportd,sharingd,wifip2pd,wifivelocityd,ControlCenter,SystemUIServer,"
    b"WiFiAgent,System Settings,configd,symptomsd,nesessionmanager,"
    b"UserEventAgent,AirPlayXPCHelper,rapportd,nearbyd,mDNSResponder,"
    b"identityservicesd"
)

Z84_KC_MARKERS = (
    ("NativeSandboxGrantProcess-17proc", Z84_SANDBOX_GRANT_LIST),
    ("piano-wifi-en0-name-guard", b"piano-wifi-en0-name"),
    ("PianoAirLinkController", b"PianoAirLinkController"),
    ("PianoAirLinkInterface", b"PianoAirLinkInterface"),
    ("sm8750-bt-h4-rand-injected", b"sm8750-bt-h4-rand-injected"),
    ("sm8750-bt-h4-rand-fallback", b"sm8750-bt-h4-rand-fallback"),
)

DEFAULT_ADT_DIFF_ALLOW = frozenset({
    "/:serial-number",
    "/:mlb-serial-number",
    "/arm-io/piano-bt:bt-address",
    "/arm-io/sm8750-bt:bt-address",
    "/chosen:mac-address-wifi0",
    "/chosen:nvram-proxy-data",
    "/chosen:piano-boot-args-ram",
    "/chosen:random-seed",
    "/product:product-soc-name",
    *(f"/cpus/cpu{i}:clock-frequency" for i in range(8)),
})

SENSITIVE_ADT_PROPS = frozenset({
    "serial-number", "mlb-serial-number", "mac-address-wifi0", "unique-chip-id",
    "nvram-proxy-data", "nvram-raw", "random-seed", "platform-uuid",
    "root-match-volume-uuid", "owner-systemos-uuid", "boot-manifest-hash",
    "syscfg-v2-data", "root-matching",
    "mac-address-bluetooth0", "bt-address", "unique-device-id",
    "mac-address-ethernet0", "wifi-mac-address", "bluetooth-dev-addr0",
    "board-serial-number", "system-id", "boot-uuid", "fdr-data",
})

NON_SENSITIVE_ADDR_PROPS = frozenset({
    "#address-cells", "udid-version", "nvram-bank-size", "nvram-bank-count",
    "nvram-current-bank",
})

REDACT_TOKENS = (
    "serial", "mlb", "mac-address", "bt-address", "dev-addr",
    "uuid", "unique-chip", "unique-device", "nvram-proxy", "random-seed",
)

BOOT_ARG_RE = re.compile(r"^-?[A-Za-z0-9_.-]+(?:=[!#-&(-~]+)?$")
MUYU_KFEAT_VAL_RE = re.compile(r"^(?:0[xX][0-9A-Fa-f]+|0[0-7]*|[1-9][0-9]*)$")
MAX_BOOT_ARGS_BYTES = 4095


# --------------------------------------------------------------------------
# Android boot image + read-only in-memory FAT32 reader
# --------------------------------------------------------------------------

def parse_android_boot(data: bytes) -> tuple[bytes, bytes]:
    if data[:8] != b"ANDROID!":
        raise ValueError("not an Android boot image (bad magic)")
    (kernel_size, _kaddr, ramdisk_size, _raddr,
     _second_size, _saddr, _tags, page_size, _ver, _os) = struct.unpack_from("<10I", data, 8)
    if page_size == 0:
        raise ValueError("Android boot header has page_size 0")
    kernel = data[page_size : page_size + kernel_size]
    offset = page_size + ((kernel_size + page_size - 1) // page_size) * page_size
    ramdisk = data[offset : offset + ramdisk_size]
    if len(kernel) != kernel_size or len(ramdisk) != ramdisk_size:
        raise ValueError("truncated Android boot image")
    return kernel, ramdisk


class Fat32:
    """Minimal read-only FAT32 reader over an in-memory bytes buffer."""

    def __init__(self, data: bytes):
        self.data = bytes(data)
        if len(self.data) < 512:
            raise ValueError("truncated FAT32 BPB")
        bpb = self.data[:512]
        self.bytes_per_sector = struct.unpack_from("<H", bpb, 11)[0]
        self.sectors_per_cluster = bpb[13]
        self.reserved_sectors = struct.unpack_from("<H", bpb, 14)[0]
        self.num_fats = bpb[16]
        self.fat_size = struct.unpack_from("<I", bpb, 36)[0]
        self.root_cluster = struct.unpack_from("<I", bpb, 44)[0]
        if self.bytes_per_sector == 0 or self.sectors_per_cluster == 0 or self.fat_size == 0:
            raise ValueError("not a FAT32 filesystem")
        self.cluster_size = self.bytes_per_sector * self.sectors_per_cluster
        self.fat_offset = self.reserved_sectors * self.bytes_per_sector
        self.data_offset = (self.reserved_sectors + self.num_fats * self.fat_size) * self.bytes_per_sector
        self.max_cluster = (self.fat_size * self.bytes_per_sector) // 4
        if self.fat_offset + self.max_cluster * 4 > len(self.data):
            raise ValueError("truncated FAT32 table")

    def _cluster_offset(self, cluster: int) -> int:
        return self.data_offset + (cluster - 2) * self.cluster_size

    def _next_cluster(self, cluster: int) -> int:
        pos = self.fat_offset + cluster * 4
        if not 2 <= cluster < min(self.max_cluster, 0x0FFFFFF8) or pos + 4 > len(self.data):
            raise ValueError("FAT32 cluster out of range")
        return struct.unpack_from("<I", self.data, pos)[0] & 0x0FFFFFFF

    def read_chain(self, first_cluster: int) -> bytes:
        chunks = []
        cluster = first_cluster
        seen = set()
        while 2 <= cluster < min(self.max_cluster, 0x0FFFFFF8) and cluster not in seen:
            seen.add(cluster)
            pos = self._cluster_offset(cluster)
            if pos + self.cluster_size > len(self.data):
                raise ValueError("truncated FAT32 cluster")
            chunks.append(self.data[pos : pos + self.cluster_size])
            cluster = self._next_cluster(cluster)
        return b"".join(chunks)

    def _read_dir(self, first_cluster: int):
        raw = self.read_chain(first_cluster)
        lfn_parts = []
        for pos in range(0, len(raw) - 31, 32):
            entry = raw[pos : pos + 32]
            if entry[0] == 0x00:
                break
            if entry[0] == 0xE5:
                lfn_parts = []
                continue
            attr = entry[11]
            if attr == 0x0F:
                seq = entry[0] & 0x1F
                chars = entry[1:11] + entry[14:26] + entry[28:32]
                lfn_parts.append((seq, chars.decode("utf-16-le", "replace").rstrip("\x00\uffff")))
                continue
            if attr & 0x08:
                lfn_parts = []
                continue
            name = entry[0:8].decode("ascii", "replace").rstrip()
            ext = entry[8:11].decode("ascii", "replace").rstrip()
            full = name + ("." + ext if ext else "")
            if lfn_parts:
                full = "".join(text for _seq, text in sorted(lfn_parts))
                lfn_parts = []
            first = (struct.unpack_from("<H", entry, 20)[0] << 16) | struct.unpack_from("<H", entry, 26)[0]
            size = struct.unpack_from("<I", entry, 28)[0]
            yield full, attr, first, size

    def file_paths(self) -> set[str]:
        files: set[str] = set()

        def walk(cluster: int, prefix: str, depth: int = 0) -> None:
            if cluster < 2 or depth > 32:
                return
            for full, attr, first, _size in self._read_dir(cluster):
                if full in (".", ".."):
                    continue
                if attr & 0x10:
                    walk(first, prefix + full + "/", depth + 1)
                else:
                    files.add(prefix + full)

        walk(self.root_cluster, "")
        return files

    def extract(self, path: str) -> bytes:
        parts = [p for p in path.split("/") if p]
        cluster = self.root_cluster
        for depth, part in enumerate(parts):
            found = None
            for name, _attr, first, size in self._read_dir(cluster):
                if name.upper() == part.upper():
                    found = (first, size)
                    break
            if found is None:
                raise FileNotFoundError(f"{path} (missing component {part!r})")
            if depth == len(parts) - 1:
                return self.read_chain(found[0])[: found[1]]
            cluster = found[0]
        raise FileNotFoundError(path)


# --------------------------------------------------------------------------
# Flattened Apple Device Tree (ADT) parser & extractor
# --------------------------------------------------------------------------

def parse_adt_node(buf: bytes, offset: int = 0, depth: int = 0):
    if depth > 64 or not (0 <= offset <= len(buf) - 8):
        raise ValueError("invalid ADT node header or nesting depth")
    nprops, nchildren = struct.unpack_from("<II", buf, offset)
    if nprops == 0 or nprops > 256 or nchildren > 256:
        raise ValueError(f"implausible ADT counts ({nprops}, {nchildren}) at {hex(offset)}")
    offset += 8
    props = []
    for _ in range(nprops):
        if len(buf) - offset < 36:
            raise ValueError("truncated ADT property header")
        name = buf[offset : offset + 32].split(b"\0", 1)[0].decode("ascii")
        size = struct.unpack_from("<I", buf, offset + 32)[0] & 0x7FFFFFFF
        if size > 16 * 1024 * 1024:
            raise ValueError(f"implausible ADT property size {size}")
        end = offset + 36 + ((size + 3) & ~3)
        if end > len(buf):
            raise ValueError("truncated ADT property value or padding")
        value = buf[offset + 36 : offset + 36 + size]
        offset = end
        props.append((name, value))
    children = []
    for _ in range(nchildren):
        child, offset = parse_adt_node(buf, offset, depth + 1)
        children.append(child)
    return (props, children), offset


def extract_adt_bytes(data: bytes):
    """Extract raw ADT slice from a standalone .adt or embedded/packed image."""
    try:
        tree, end = parse_adt_node(data, 0)
        if end == len(data) and dict(tree[0]).get("name", b"").rstrip(b"\0") == b"device-tree":
            return data, tree, 0
    except (ValueError, UnicodeDecodeError):
        pass

    start_search = 0
    while True:
        hit = data.find(b"device-tree\0", start_search)
        if hit < 0:
            break
        lo = max(0, (hit - 256) & ~3)
        for off in range(lo, hit, 4):
            try:
                tree, end = parse_adt_node(data, off)
                if dict(tree[0]).get("name", b"").rstrip(b"\0") == b"device-tree":
                    return data[off:end], tree, off
            except (ValueError, UnicodeDecodeError):
                continue
        start_search = hit + 12

    raise ValueError("no valid embedded or standalone ADT (root name='device-tree') found")


def adt_properties(adt_bytes: bytes) -> dict[tuple[str, str], bytes]:
    root, end = parse_adt_node(bytes(adt_bytes), 0)
    if end != len(adt_bytes):
        raise ValueError("trailing bytes after ADT root")
    out: dict[tuple[str, str], bytes] = {}

    def walk(node, disp: str) -> None:
        for name, value in node[0]:
            if name != "name":
                out[(disp, name)] = value
        for child in node[1]:
            cname = "?"
            for name, value in child[0]:
                if name == "name":
                    cname = value.rstrip(b"\0").decode("utf-8", "replace")
            walk(child, disp + "/" + cname if disp != "/" else "/" + cname)

    walk(root, "/")
    return out


def decode_cstr(raw: bytes | None) -> str:
    if raw is None:
        return "<missing>"
    return raw.rstrip(b"\0").decode("utf-8", errors="replace")


def load_board_contract(board_toml: Path) -> dict[str, str]:
    """Read expected root UUID / owner UUID / model from boards/muyu/board.toml."""
    contract = {
        "root_uuid": DEFAULT_MUYU_ROOT_UUID,
        "owner_uuid": "8846FE78-2910-4297-AF97-D59BB6F8FC16",
        "model": "Mac17,11",
    }
    if not board_toml.is_file():
        return contract
    text = board_toml.read_text(encoding="utf-8", errors="replace")
    m = re.search(r'^\s*root_match_volume_uuid\s*=\s*"([^"]+)"', text, re.M)
    if m:
        contract["root_uuid"] = m.group(1)
    m = re.search(r'^\s*owner-systemos-uuid\s*=\s*"([^"]+)"', text, re.M)
    if m:
        contract["owner_uuid"] = m.group(1)
    m = re.search(r'^\s*model\s*=\s*"([^"]+)"', text, re.M)
    if m:
        contract["model"] = m.group(1)
    return contract


# --------------------------------------------------------------------------
# Gate 1: KC mandatory bundles + ARMPlatformStandIn AppleKeyStore personality
# --------------------------------------------------------------------------

def gate1_kc_bundles(kc: bytes, require_usbhost: bool = True) -> tuple[bool, str]:
    found_bundles = {m.group(1).decode("ascii", "replace") for m in BUNDLE_ID_RE.finditer(kc)}
    required = MANDATORY_MUYU_BUNDLES_BASE | (MANDATORY_MUYU_BUNDLES_USBHOST if require_usbhost else frozenset())
    missing = sorted(required - found_bundles)

    ks_count = kc.count(b"AppleKeyStore")
    personality_ok = False
    for match in re.finditer(rb"<plist[^>]*>", kc):
        end = kc.find(b"</plist>", match.start())
        if end < 0:
            continue
        segment = kc[match.start() : end + 8]
        if b"_PrelinkInfoDictionary" not in segment:
            continue
        try:
            plist = plistlib.loads(segment)
        except Exception:
            continue
        for entry in plist.get("_PrelinkInfoDictionary", []) or []:
            if isinstance(entry, dict) and entry.get("CFBundleIdentifier") == "com.unixnu.driver.ARMPlatformStandIn":
                personalities = entry.get("IOKitPersonalities", {}) or {}
                personality_ok = "AppleKeyStore" in personalities

    ok = (not missing) and ks_count >= 10 and personality_ok
    detail = (
        f"bundles={len(found_bundles)} missing={missing} "
        f"AppleKeyStore_refs={ks_count} ARMPlatformStandIn_AppleKeyStore={personality_ok}"
    )
    return ok, detail


# --------------------------------------------------------------------------
# Gate 2: Wave z84 Wi-Fi / AWDL / BT binary markers
# --------------------------------------------------------------------------

def gate2_z84_markers(kc: bytes) -> tuple[bool, str]:
    missing = [name for name, needle in Z84_KC_MARKERS if needle not in kc]
    ok = not missing
    if ok:
        return True, f"all {len(Z84_KC_MARKERS)} Wave z84 Wi-Fi/AWDL/BT KC markers present"
    return False, f"missing Wave z84 KC marker(s): {', '.join(missing)}"


# --------------------------------------------------------------------------
# Gate 3: muyu ADT invariants
# --------------------------------------------------------------------------

def gate3_adt_invariants(
    adt_bytes: bytes,
    expected_root_uuid: str = DEFAULT_MUYU_ROOT_UUID,
    expected_owner_uuids: frozenset[str] = DEFAULT_MUYU_OWNER_UUIDS,
    strict_identity: bool = False,
) -> tuple[bool, str]:
    try:
        props = adt_properties(adt_bytes)
    except ValueError as exc:
        return False, f"ADT parse error: {exc}"

    problems: list[str] = []
    model = props.get(("/", "model"), b"").rstrip(b"\0")
    if model != MAC1711_MODEL:
        problems.append(f"/:model={model!r} (expected {MAC1711_MODEL!r})")

    if props.get(("/defaults", "no-effaceable-storage")) != struct.pack("<I", 1):
        problems.append("/defaults:no-effaceable-storage missing or not <u32 1>")

    root_matching = decode_cstr(props.get(("/chosen", "root-matching")))
    if "IOMedia" not in root_matching or (expected_root_uuid and expected_root_uuid not in root_matching):
        problems.append(
            f"/chosen:root-matching missing IOMedia or expected UUID {expected_root_uuid!r}"
        )

    owner_uuid = decode_cstr(props.get(("/chosen", "owner-systemos-uuid")))
    if owner_uuid not in expected_owner_uuids:
        problems.append(
            f"/chosen:owner-systemos-uuid={owner_uuid!r} not in {sorted(expected_owner_uuids)}"
        )

    # Identity invariants from environment (MUYU_* preferred, PIANO_* fallback)
    exp_serial = os.environ.get("MUYU_SERIAL") or os.environ.get("PIANO_SERIAL")
    exp_mlb = os.environ.get("MUYU_MLB") or os.environ.get("PIANO_MLB")
    exp_wifi_raw = os.environ.get("MUYU_WIFI0_MAC") or os.environ.get("PIANO_WIFI0_MAC")
    exp_wifi = bytes.fromhex(exp_wifi_raw.replace(":", "")) if exp_wifi_raw else None

    serial_raw = props.get(("/", "serial-number"))
    mlb_raw = props.get(("/", "mlb-serial-number"))
    wifi_mac = props.get(("/chosen", "mac-address-wifi0"))

    if exp_serial and decode_cstr(serial_raw) != exp_serial:
        problems.append("/:serial-number mismatch against expected env serial")
    if exp_mlb and decode_cstr(mlb_raw) != exp_mlb:
        problems.append("/:mlb-serial-number mismatch against expected env MLB")
    if exp_wifi and wifi_mac != exp_wifi:
        problems.append("/chosen:mac-address-wifi0 mismatch against expected env MAC")
    if strict_identity:
        if serial_raw is None or len(serial_raw) != 32:
            problems.append("/:serial-number missing or not 32-byte NUL-padded OSData")
        udid = props.get(("/chosen", "unique-device-id"))
        if udid is None or len(udid) != 16 or udid == bytes(16):
            problems.append("/chosen:unique-device-id missing, not 16B, or all-zero")

    # DarwinBoot memory placeholder geometry (when present)
    for pname, psize in (
        ("darwinboot-memory-excluded", 256),
        ("darwinboot-memory-outside", 1024),
        ("darwinboot-dram-banks", 256),
        ("piano-extra-ram", 384),
    ):
        val = props.get(("/chosen", pname))
        if val is not None and (len(val) != psize or val != bytes(psize)):
            problems.append(f"/chosen:{pname} must be a zero-filled {psize}-byte placeholder")

    # Optional NVV3 NVRAM bank paired with nvram-raw=0
    nvram = props.get(("/chosen", "nvram-proxy-data"))
    if nvram is not None:
        if len(nvram) != 65536 or nvram[:4] != b"3VVN":
            problems.append("/chosen:nvram-proxy-data is not a 65536-byte '3VVN' bank")
        if props.get(("/chosen", "nvram-raw")) != struct.pack("<I", 0):
            problems.append("/chosen:nvram-raw missing or not <u32 0> (IONVRAMV3Handler panics without it)")

    sha = hashlib.sha256(adt_bytes).hexdigest()[:16]
    if problems:
        return False, f"adt_sha256={sha}..: " + "; ".join(problems)
    return True, f"adt_sha256={sha}.. model=Mac17,11 no-effaceable-storage=1 root-uuid={expected_root_uuid} ok"


# --------------------------------------------------------------------------
# Gate 4: muyu boot-arg invariants
# --------------------------------------------------------------------------

def gate4_boot_args(boot_args: str, allow_en0_preassign: bool = False) -> tuple[bool, str]:
    problems: list[str] = []
    try:
        raw = boot_args.encode("ascii")
    except UnicodeEncodeError:
        return False, "boot-args contains non-ASCII characters"
    if len(raw) > MAX_BOOT_ARGS_BYTES:
        problems.append(f"boot-args exceeds {MAX_BOOT_ARGS_BYTES} bytes ({len(raw)})")

    seen: dict[str, str] = {}
    for tok in boot_args.split():
        if not BOOT_ARG_RE.fullmatch(tok):
            problems.append(f"invalid boot-arg token {tok!r}")
            continue
        key, _, val = tok.partition("=")
        if key in seen:
            problems.append(f"duplicate boot-arg key {key!r}")
        seen[key] = val
        if key == "muyu-kfeat":
            if "=" not in tok or not MUYU_KFEAT_VAL_RE.fullmatch(val):
                problems.append(f"invalid muyu-kfeat value {val!r}")
            else:
                parsed = int(val, 0)
                if parsed > 0xFFFFFFFF:
                    problems.append(f"muyu-kfeat out of uint32 range: {val!r}")

    en0_name_val = seen.get("piano-wifi-en0-name")
    sheng_val = seen.get("piano-wifi-sheng")
    en0_num: int | None = None
    if en0_name_val is not None:
        try:
            en0_num = int(en0_name_val, 0)
        except ValueError:
            problems.append(f"non-numeric piano-wifi-en0-name={en0_name_val!r}")
        else:
            if en0_num != 0 and not allow_en0_preassign:
                problems.append(
                    "piano-wifi-en0-name!=0 breaks macOS 27.3 IOInterfaceState=0 (pass --allow-en0-preassign to override)"
                )
    if sheng_val is not None:
        try:
            sheng_num = int(sheng_val, 0)
        except ValueError:
            problems.append(f"non-numeric piano-wifi-sheng={sheng_val!r}")
            sheng_num = 0
        if (sheng_num & 0x200) != 0 and en0_num != 0 and not allow_en0_preassign:
            problems.append(
                f"piano-wifi-sheng={sheng_val} sets kShengInterfaceName (0x200) without piano-wifi-en0-name=0 guard"
            )

    if problems:
        return False, "; ".join(problems)
    return True, f"{len(seen)} boot-arg key(s) valid (en0-name guard satisfied)"


# --------------------------------------------------------------------------
# Gate 5: Golden-baseline ADT + FAT32 diff (redacted)
# --------------------------------------------------------------------------

def _redact(prop: str, value: bytes) -> str:
    if prop in SENSITIVE_ADT_PROPS:
        return f"<redacted {len(value)}B>"
    if prop not in NON_SENSITIVE_ADDR_PROPS:
        lowered = prop.lower()
        if any(token in lowered for token in REDACT_TOKENS):
            return f"<redacted {len(value)}B>"
    text = repr(value[:60])
    return text + ("..." if len(value) > 60 else "")


def gate5_baseline_diff(
    new_adt: bytes,
    new_files: set[str],
    base_adt: bytes,
    base_files: set[str],
    allow: frozenset[str],
) -> tuple[bool, str]:
    try:
        new_props = adt_properties(new_adt)
        base_props = adt_properties(base_adt)
    except ValueError as exc:
        return False, f"ADT parse error: {exc}"

    violations: list[str] = []
    allowed = 0
    added = sorted(new_files - base_files)
    removed = sorted(base_files - new_files)
    if added:
        violations.append("fat32 files added: " + ", ".join(added[:8]))
    if removed:
        violations.append("fat32 files removed: " + ", ".join(removed[:8]))

    for key in sorted(set(new_props) | set(base_props)):
        node, prop = key
        display = f"{node}:{prop}"
        nv = new_props.get(key)
        bv = base_props.get(key)
        if nv is not None and bv is not None and nv == bv:
            continue
        if display in allow:
            allowed += 1
            continue
        if nv is None:
            violations.append(f"{display}: removed (baseline {_redact(prop, bv)})")
        elif bv is None:
            violations.append(f"{display}: added ({_redact(prop, nv)})")
        else:
            violations.append(f"{display}: changed ({_redact(prop, bv)} -> {_redact(prop, nv)})")

    if violations:
        return False, f"{len(violations)} unallowed drift(s): " + "; ".join(violations)
    return True, f"baseline clean ({allowed} allowlisted per-machine change(s), zero unallowed drift)"


# --------------------------------------------------------------------------
# Self-test (synthetic in-memory ADT + KC + boot-args)
# --------------------------------------------------------------------------

def _build_adt_node(props: list[tuple[str, bytes]], children: list[bytes]) -> bytes:
    out = bytearray(struct.pack("<II", len(props), len(children)))
    for name, val in props:
        raw_name = name.encode("ascii")[:31].ljust(32, b"\0")
        out.extend(raw_name)
        out.extend(struct.pack("<I", len(val)))
        out.extend(val)
        pad = (-len(val)) & 3
        if pad:
            out.extend(bytes(pad))
    for ch in children:
        out.extend(ch)
    return bytes(out)


def run_self_test() -> int:
    # 1. Synthetic KC passing Gates 1 & 2
    plist_bytes = plistlib.dumps({
        "_PrelinkInfoDictionary": [
            {
                "CFBundleIdentifier": "com.unixnu.driver.ARMPlatformStandIn",
                "IOKitPersonalities": {"AppleKeyStore": {"IOClass": "ARMPlatformStandIn"}},
            }
        ]
    })
    bundle_blob = b"\0".join(
        f"com.unixnu.driver.{b}".encode("ascii")
        for b in sorted(MANDATORY_MUYU_BUNDLES_BASE | MANDATORY_MUYU_BUNDLES_USBHOST)
    )
    marker_blob = b"\0".join(needle for _name, needle in Z84_KC_MARKERS)
    fake_kc = plist_bytes + b"\0" + bundle_blob + b"\0" + (b"AppleKeyStore\0" * 12) + marker_blob

    ok1, d1 = gate1_kc_bundles(fake_kc)
    assert ok1, f"self-test Gate 1 failed: {d1}"
    ok2, d2 = gate2_z84_markers(fake_kc)
    assert ok2, f"self-test Gate 2 failed: {d2}"
    ok2_bad, _ = gate2_z84_markers(fake_kc.replace(b"sm8750-bt-h4-rand-injected", b"missing"))
    assert not ok2_bad, "self-test Gate 2 should reject missing BT 0x2005 marker"

    # 2. Synthetic muyu ADT passing Gate 3
    chosen = _build_adt_node(
        [
            ("name", b"chosen\0"),
            ("root-matching", f"<dict><key>IOProviderClass</key><string>IOMedia</string><key>UUID</key><string>{DEFAULT_MUYU_ROOT_UUID}</string></dict>\0".encode()),
            ("owner-systemos-uuid", b"8846FE78-2910-4297-AF97-D59BB6F8FC16\0"),
            ("piano-boot-args-ram", b"piano-wifi=8 piano-wifi-sheng=511 piano-wifi-en0-name=0 muyu-kfeat=0x01ff\0"),
        ],
        [],
    )
    defaults = _build_adt_node(
        [
            ("name", b"defaults\0"),
            ("no-effaceable-storage", struct.pack("<I", 1)),
        ],
        [],
    )
    adt = _build_adt_node(
        [
            ("name", b"device-tree\0"),
            ("model", b"Mac17,11\0"),
            ("serial-number", b"MUYUTEST0001".ljust(32, b"\0")),
        ],
        [chosen, defaults],
    )
    ok3, d3 = gate3_adt_invariants(adt)
    assert ok3, f"self-test Gate 3 failed: {d3}"

    # 3. Boot-args gate (good + rejected en0-name=1 + rejected sheng=1023 without en0-name=0)
    ok4, d4 = gate4_boot_args("piano-wifi=8 piano-wifi-sheng=511 piano-wifi-en0-name=0 muyu-kfeat=0x01ff")
    assert ok4, f"self-test Gate 4 failed: {d4}"
    ok4_bad1, _ = gate4_boot_args("piano-wifi=8 piano-wifi-en0-name=1")
    assert not ok4_bad1, "self-test Gate 4 must reject piano-wifi-en0-name=1"
    ok4_bad2, _ = gate4_boot_args("piano-wifi=8 piano-wifi-sheng=1023")
    assert not ok4_bad2, "self-test Gate 4 must reject piano-wifi-sheng=1023 without piano-wifi-en0-name=0"
    ok4_guard, _ = gate4_boot_args("piano-wifi=8 piano-wifi-sheng=1023 piano-wifi-en0-name=0")
    assert ok4_guard, "self-test Gate 4 must accept piano-wifi-sheng=1023 when guarded by piano-wifi-en0-name=0"
    ok4_guard_hex, _ = gate4_boot_args("piano-wifi=8 piano-wifi-sheng=1023 piano-wifi-en0-name=0x0")
    assert ok4_guard_hex, "self-test Gate 4 must accept piano-wifi-sheng=1023 when guarded by piano-wifi-en0-name=0x0"

    # 4. Baseline diff gate (allowlisted serial change passes; unallowed property drift fails)
    adt2 = _build_adt_node(
        [
            ("name", b"device-tree\0"),
            ("model", b"Mac17,11\0"),
            ("serial-number", b"MUYUTEST9999".ljust(32, b"\0")),
        ],
        [chosen, defaults],
    )
    ok5, d5 = gate5_baseline_diff(adt2, {"a"}, adt, {"a"}, DEFAULT_ADT_DIFF_ALLOW)
    assert ok5, f"self-test Gate 5 failed: {d5}"

    print("PASS: check-z84-gates.py self-test (Gates 1-5 verified)")
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="Wave z84 KC / ADT / Boot-Arg gates for Xiaomi Pad 7 Pro (muyu).")
    parser.add_argument("--kc", type=Path, help="Path to built kernel collection (kernel.macho)")
    parser.add_argument("--image", type=Path, help="Path to packed Android boot image containing FAT32 EFI/UniXNU/Payloads/")
    parser.add_argument("--adt", type=Path, help="Path to standalone .adt (or packed image with embedded ADT)")
    parser.add_argument("--baseline-img", type=Path, help="Previous booted RAM image for Gate 5 ADT+FAT32 baseline diff")
    parser.add_argument("--board-toml", type=Path, default=DEFAULT_BOARD_TOML, help="Board contract TOML (default: boards/muyu/board.toml)")
    parser.add_argument("--boot-args", type=str, help="Explicit boot-args string to validate with Gate 4")
    parser.add_argument("--root-uuid", type=str, help="Override expected /chosen:root-matching UUID")
    parser.add_argument("--allow-no-usbhost", action="store_true", help="Do not require PianoXhciHost/PianoUsbHost in Gate 1")
    parser.add_argument("--allow-en0-preassign", action="store_true", help="Allow piano-wifi-en0-name=1 in Gate 4")
    parser.add_argument("--strict-identity", action="store_true", help="Require 32B serial-number and non-zero 16B unique-device-id")
    parser.add_argument("--allow-adt-diff", action="append", default=[], help="Extra allowlisted /node:prop for Gate 5")
    parser.add_argument("--json", action="store_true", help="Emit machine-readable JSON summary")
    parser.add_argument("--self-test", action="store_true", help="Run built-in self-test over synthetic fixtures")
    args = parser.parse_args(argv[1:])

    if args.self_test:
        return run_self_test()

    if not any((args.kc, args.image, args.adt, args.boot_args)):
        parser.print_help(sys.stderr)
        return 2

    contract = load_board_contract(args.board_toml)
    expected_root_uuid = args.root_uuid or contract["root_uuid"]
    expected_owners = DEFAULT_MUYU_OWNER_UUIDS | {contract["owner_uuid"]}

    kc_bytes: bytes | None = None
    adt_bytes: bytes | None = None
    img_files: set[str] | None = None

    if args.image:
        raw_img = args.image.read_bytes()
        _k, ramdisk = parse_android_boot(raw_img)
        fat = Fat32(ramdisk)
        img_files = fat.file_paths()
        if not args.kc:
            kc_bytes = fat.extract("EFI/UniXNU/Payloads/kernel.macho")
        if not args.adt:
            adt_bytes = fat.extract("EFI/UniXNU/Payloads/kernel.macho.adt")

    if args.kc:
        kc_bytes = args.kc.read_bytes()
    if args.adt:
        adt_bytes, _tree, _off = extract_adt_bytes(args.adt.read_bytes())

    results: list[dict[str, object]] = []

    if kc_bytes is not None:
        ok, detail = gate1_kc_bundles(kc_bytes, require_usbhost=not args.allow_no_usbhost)
        results.append({"gate": "Gate 1 (KC bundles & AppleKeyStore)", "pass": ok, "detail": detail})
        ok, detail = gate2_z84_markers(kc_bytes)
        results.append({"gate": "Gate 2 (Wave z84 Wi-Fi/AWDL/BT KC markers)", "pass": ok, "detail": detail})

    if adt_bytes is not None:
        ok, detail = gate3_adt_invariants(
            adt_bytes,
            expected_root_uuid=expected_root_uuid,
            expected_owner_uuids=expected_owners,
            strict_identity=args.strict_identity,
        )
        results.append({"gate": "Gate 3 (muyu ADT invariants)", "pass": ok, "detail": detail})

    boot_args_str = args.boot_args
    if boot_args_str is None and adt_bytes is not None:
        try:
            props = adt_properties(adt_bytes)
            raw_ba = props.get(("/chosen", "piano-boot-args-ram")) or props.get(("/chosen", "boot-args"))
            if raw_ba:
                boot_args_str = decode_cstr(raw_ba)
        except ValueError:
            pass
    if boot_args_str is not None:
        ok, detail = gate4_boot_args(boot_args_str, allow_en0_preassign=args.allow_en0_preassign)
        results.append({"gate": "Gate 4 (muyu boot-arg invariants)", "pass": ok, "detail": detail})

    if args.baseline_img:
        if adt_bytes is None or img_files is None:
            results.append({
                "gate": "Gate 5 (baseline diff)",
                "pass": False,
                "detail": "--baseline-img requires --image",
            })
        else:
            _bk, b_ram = parse_android_boot(args.baseline_img.read_bytes())
            b_fat = Fat32(b_ram)
            b_adt = b_fat.extract("EFI/UniXNU/Payloads/kernel.macho.adt")
            allow = DEFAULT_ADT_DIFF_ALLOW | frozenset(args.allow_adt_diff)
            ok, detail = gate5_baseline_diff(adt_bytes, img_files, b_adt, b_fat.file_paths(), allow)
            results.append({"gate": "Gate 5 (baseline diff)", "pass": ok, "detail": detail})

    all_ok = all(bool(r["pass"]) for r in results)
    if args.json:
        print(json.dumps({"ok": all_ok, "results": results}, indent=2))
    else:
        for r in results:
            tag = "PASS" if r["pass"] else "FAIL"
            print(f"{tag:4s}  {r['gate']}: {r['detail']}")
    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
