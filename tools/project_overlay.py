#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline prototype for building and verifying read-only Project Overlay archives.

This tool implements the host-side manifest validation, Mach-O / fat Mach-O
CodeDirectory parsing, page-granularity enforcement, full trustcache coverage
verification, and deterministic tar archive encapsulation described in
clean-room project overlay builder.

It uses only the Python standard library plus lazy imports of existing
repository image/* modules (image/apfs_macos.py, image/build_volumes.py,
image/packed_ramdisk.py, image/trust_gate.py) and never adds third-party
dependencies or runs adb/fastboot. Real read-only APFS volume creation via
--backend dbrdisk requires macOS (hdiutil/newfs_apfs/mount_apfs/fsck_apfs/
diskutil) or the Linux KVM APFS toolchain; missing prerequisites fail closed
while --dry-run validates contracts offline.
"""
from __future__ import annotations

import argparse
import dataclasses
import hashlib
import io
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import tomllib
from typing import Callable, Iterable
import uuid

SCHEMA_VERSION = 1
PROJECT_VOLUME_UUID = "5E1D2B7C-93A4-4F06-8C2E-6B0F4D9A71C3"
PROJECT_MOUNTS_FILE = ".project-mounts"
MAX_MOUNT_PATH_BYTES = 200
MAX_PROJECT_MOUNTS_BYTES = 4000
# kern_exec.c: #define NATIVE_PROJECT_LIST_BYTES 4096; vn_rdwr reads 4095 bytes and returns EFBIG if resid == 0.
KERNEL_PROJECT_LIST_BYTES = 4096
MAX_KERNEL_READABLE_MOUNTS_BYTES = KERNEL_PROJECT_LIST_BYTES - 2
MAX_RAMDISK_FIELD_BYTES = 256 * 1024**2
PROJECT_INVENTORY_PREFIX = "/image/Project/"
TRUSTCACHE_NAMESPACE = "xiaomipad7pro-macos-project-overlay:"
PROTOTYPE_ARCHIVE_FORMAT = "deterministic-ustar-v1"
DBRDISK_BACKEND_FORMAT = "dbrdisk1-apfs-v1"
PROTOTYPE_RUNTIME_STATUS = "host-prototype-unverified-on-device"
SYNTHETIC_DBRDISK_RUNTIME_STATUS = "synthetic-builder-unverified-on-device"
REAL_DBRDISK_RUNTIME_STATUS = "real-apfs-unverified-on-device"
REPO_ROOT = Path(__file__).resolve().parents[1]
IMAGE_DIR = REPO_ROOT / "image"

PAGESIZE_TO_SHIFT = {
    4096: 12,
    16384: 14,
}

# Shared directories stay writable in Data; project overlays must not bindfs over them.
DISALLOWED_SHARED_DIRS = (
    "usr/local/bin",
    "usr/local/libexec",
    "Library/PrivilegedHelperTools",
    "Applications",
    "Library/LaunchDaemons",
    "Library/LaunchAgents",
    "Library/Displays",
    "private/etc",
    "private/var",
)

# Daily-driver userland suite staged into the read-only Project Overlay (mixed16k: 16384 B pages).
# Binaries and LaunchAgents live under Library/Application Support/Muyu (never over
# DISALLOWED_SHARED_DIRS); PianoMicNS.driver mounts directly at Library/Audio/Plug-Ins/HAL,
# and PianoVideoService.bundle union-mounts at System/Library/Video/Plug-Ins (MNT_RDONLY | MNT_UNION).
DAILY_DRIVER_SUPPORT_ROOT = "Library/Application Support/Muyu"
DAILY_DRIVER_HAL_ROOT = "Library/Audio/Plug-Ins/HAL"
DAILY_DRIVER_VIDEO_PLUGINS_ROOT = "System/Library/Video/Plug-Ins"
DAILY_DRIVER_MOUNTS = (
    DAILY_DRIVER_SUPPORT_ROOT,
    DAILY_DRIVER_HAL_ROOT,
    DAILY_DRIVER_VIDEO_PLUGINS_ROOT,
)
DAILY_DRIVER_DEFAULT_PAGESIZE = 16384
DAILY_DRIVER_SUITE_SPECS: tuple[dict[str, object], ...] = (
    {
        "name": "muyu-osk",
        "source_dir": "userland/osk",
        "build_cmd": (
            "python3",
            "userland/osk/build.py",
            "<out>/muyu-osk",
            "macos27",
            "--codesign-pagesize",
            "16384",
        ),
        "signed_macho": True,
        "entries": (
            {
                "artifact": "muyu-osk/install/usr/local/libexec/muyu-osk",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/libexec/muyu-osk",
                "mode": "0755",
                "runtime_link": "/usr/local/libexec/muyu-osk",
            },
            {
                "artifact": "muyu-osk/install/Library/LaunchAgents/org.muyu.osk.plist",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/LaunchAgents/org.muyu.osk.plist",
                "mode": "0644",
                "runtime_link": "/Library/LaunchAgents/org.muyu.osk.plist",
            },
            {
                "artifact": "muyu-osk/install/Library/Input Methods/MuyuTouchKeyboard.app/Contents/Info.plist",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/Input Methods/MuyuTouchKeyboard.app/Contents/Info.plist",
                "mode": "0644",
            },
            {
                "artifact": "muyu-osk/install/Library/Input Methods/MuyuTouchKeyboard.app/Contents/MacOS/MuyuTouchKeyboard",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/Input Methods/MuyuTouchKeyboard.app/Contents/MacOS/MuyuTouchKeyboard",
                "mode": "0755",
                "runtime_link": "/Library/Input Methods/MuyuTouchKeyboard.app",
                "runtime_link_target": f"/{DAILY_DRIVER_SUPPORT_ROOT}/Input Methods/MuyuTouchKeyboard.app",
            },
            {
                "artifact": "muyu-osk/install/Library/Input Methods/MuyuTouchKeyboard.app/Contents/Resources/en.lproj/InfoPlist.strings",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/Input Methods/MuyuTouchKeyboard.app/Contents/Resources/en.lproj/InfoPlist.strings",
                "mode": "0644",
            },
            {
                "artifact": "muyu-osk/install/Library/Input Methods/MuyuTouchKeyboard.app/Contents/Resources/zh-Hans.lproj/InfoPlist.strings",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/Input Methods/MuyuTouchKeyboard.app/Contents/Resources/zh-Hans.lproj/InfoPlist.strings",
                "mode": "0644",
            },
            {
                "artifact": "muyu-osk/install/Library/Input Methods/MuyuTouchKeyboard.app/Contents/Resources/zh-Hant.lproj/InfoPlist.strings",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/Input Methods/MuyuTouchKeyboard.app/Contents/Resources/zh-Hant.lproj/InfoPlist.strings",
                "mode": "0644",
            },
            {
                "artifact": "muyu-osk/install/Library/Input Methods/MuyuTouchKeyboard.app/Contents/_CodeSignature/CodeResources",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/Input Methods/MuyuTouchKeyboard.app/Contents/_CodeSignature/CodeResources",
                "mode": "0644",
            },
        ),
    },
    {
        "name": "MuyuControl",
        "source_dir": "userland/menubar",
        "build_cmd": (
            "python3",
            "userland/menubar/build.py",
            "<out>/MuyuControl",
            "--codesign-pagesize",
            "16384",
        ),
        "signed_macho": True,
        "entries": (
            {
                "artifact": "MuyuControl/install/Applications/MuyuControl.app/Contents/Info.plist",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/Applications/MuyuControl.app/Contents/Info.plist",
                "mode": "0644",
            },
            {
                "artifact": "MuyuControl/install/Applications/MuyuControl.app/Contents/MacOS/MuyuControl",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/Applications/MuyuControl.app/Contents/MacOS/MuyuControl",
                "mode": "0755",
                "runtime_link": "/Applications/MuyuControl.app",
                "runtime_link_target": f"/{DAILY_DRIVER_SUPPORT_ROOT}/Applications/MuyuControl.app",
            },
            {
                "artifact": "MuyuControl/install/Applications/MuyuControl.app/Contents/_CodeSignature/CodeResources",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/Applications/MuyuControl.app/Contents/_CodeSignature/CodeResources",
                "mode": "0644",
            },
            {
                "artifact": "MuyuControl/install/Library/LaunchAgents/org.muyu.control.plist",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/LaunchAgents/org.muyu.control.plist",
                "mode": "0644",
                "runtime_link": "/Library/LaunchAgents/org.muyu.control.plist",
            },
        ),
    },
    {
        "name": "muyu-battery-limit",
        "source_dir": "userland/battery-limit",
        "build_cmd": (
            "python3",
            "userland/battery-limit/build.py",
            "<out>/muyu-battery-limit",
            "macos27",
            "--codesign-pagesize",
            "16384",
        ),
        "signed_macho": True,
        "entries": (
            {
                "artifact": "muyu-battery-limit/usr/local/bin/muyu-battery-limit",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/bin/muyu-battery-limit",
                "mode": "0755",
                "runtime_link": "/usr/local/bin/muyu-battery-limit",
            },
        ),
    },
    {
        "name": "PianoMicNS.driver",
        "source_dir": "userland/audio-mic-ns",
        "build_cmd": (
            "env",
            "PAGESIZE=16384",
            "OUT_DIR=<out>/piano-micns",
            "bash",
            "userland/audio-mic-ns/build.sh",
        ),
        "signed_macho": True,
        "entries": (
            {
                "artifact": "piano-micns/PianoMicNS.driver/Contents/Info.plist",
                "target": f"{DAILY_DRIVER_HAL_ROOT}/PianoMicNS.driver/Contents/Info.plist",
                "mode": "0644",
            },
            {
                "artifact": "piano-micns/PianoMicNS.driver/Contents/MacOS/PianoMicNS",
                "target": f"{DAILY_DRIVER_HAL_ROOT}/PianoMicNS.driver/Contents/MacOS/PianoMicNS",
                "mode": "0755",
            },
            {
                "artifact": "piano-micns/PianoMicNS.driver/Contents/_CodeSignature/CodeResources",
                "target": f"{DAILY_DRIVER_HAL_ROOT}/PianoMicNS.driver/Contents/_CodeSignature/CodeResources",
                "mode": "0644",
            },
        ),
    },
    {
        "name": "airplay-config",
        "source_dir": "userland/airplay-config",
        "build_cmd": (
            "python3",
            "userland/airplay-config/generate.py",
            "--stage-root",
            "<out>/airplay-config",
        ),
        "signed_macho": False,
        "entries": (
            {
                "artifact": "airplay-config/Library/Preferences/com.apple.airplay.plist",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/share/preferences/com.apple.airplay.plist",
                "mode": "0644",
                "runtime_link": "/Library/Preferences/com.apple.airplay.plist",
            },
            {
                "artifact": "airplay-config/Library/Preferences/com.apple.coremedia.plist",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/share/preferences/com.apple.coremedia.plist",
                "mode": "0644",
                "runtime_link": "/Library/Preferences/com.apple.coremedia.plist",
            },
        ),
    },
    {
        "name": "securetoken-disable",
        "source_dir": "userland/launchdaemons",
        "build_cmd": (
            "python3",
            "userland/launchdaemons/generate.py",
            "--stage-root",
            "<out>/securetoken-disable",
        ),
        "signed_macho": False,
        "entries": (
            {
                "artifact": "securetoken-disable/Library/LaunchDaemons/org.unixnu.securetoken-disable.plist",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/LaunchDaemons/org.unixnu.securetoken-disable.plist",
                "mode": "0644",
                "runtime_link": "/Library/LaunchDaemons/org.unixnu.securetoken-disable.plist",
            },
        ),
    },
    {
        "name": "muyu-rotate",
        "source_dir": "userland/rotationsync",
        "build_cmd": (
            "env",
            "PAGESIZE=16384",
            "OUT_DIR=<out>/muyu-rotate",
            "bash",
            "userland/rotationsync/build.sh",
        ),
        "signed_macho": True,
        "entries": (
            {
                "artifact": "muyu-rotate/install/usr/local/libexec/muyu-rotate",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/libexec/muyu-rotate",
                "mode": "0755",
                "runtime_link": "/usr/local/libexec/muyu-rotate",
            },
            {
                "artifact": "muyu-rotate/install/Library/LaunchAgents/org.muyu.rotate.plist",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/LaunchAgents/org.muyu.rotate.plist",
                "mode": "0644",
                "runtime_link": "/Library/LaunchAgents/org.muyu.rotate.plist",
            },
        ),
    },
    {
        "name": "boot-switch",
        "source_dir": "tools/boot-switch",
        "build_cmd": (
            "python3",
            "tools/boot-switch/build.py",
            "<out>/boot-switch",
            "--codesign-pagesize",
            "16384",
        ),
        "signed_macho": True,
        "entries": (
            {
                "artifact": "boot-switch/install/usr/local/bin/boot-switch",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/bin/boot-switch",
                "mode": "0755",
                "runtime_link": "/usr/local/bin/boot-switch",
            },
            {
                "artifact": "boot-switch/install/Library/Application Support/Muyu/bin/boot-healthy.sh",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/bin/boot-healthy.sh",
                "mode": "0755",
                "signed_macho": False,
            },
            {
                "artifact": "boot-switch/install/Library/LaunchDaemons/org.muyu.boot-healthy.plist",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/LaunchDaemons/org.muyu.boot-healthy.plist",
                "mode": "0644",
                "runtime_link": "/Library/LaunchDaemons/org.muyu.boot-healthy.plist",
            },
        ),
    },
    {
        "name": "nvram-persist",
        "source_dir": "image/bringup",
        "signed_macho": False,
        "entries": (
            {
                "artifact": "nvram-persist/Library/Application Support/Muyu/bin/muyu-nvram-persist.sh",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/bin/muyu-nvram-persist.sh",
                "mode": "0755",
            },
            {
                "artifact": "nvram-persist/Library/LaunchDaemons/org.muyu.nvram-persist.plist",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/LaunchDaemons/org.muyu.nvram-persist.plist",
                "mode": "0644",
                "runtime_link": "/Library/LaunchDaemons/org.muyu.nvram-persist.plist",
            },
        ),
    },
    {
        "name": "state-watch",
        "source_dir": "image/bringup",
        "signed_macho": False,
        "entries": (
            {
                "artifact": "state-watch/Library/Application Support/Muyu/bin/muyu-state.sh",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/bin/muyu-state.sh",
                "mode": "0755",
            },
            {
                "artifact": "state-watch/Library/LaunchDaemons/org.muyu.state-watch.plist",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/LaunchDaemons/org.muyu.state-watch.plist",
                "mode": "0644",
                "runtime_link": "/Library/LaunchDaemons/org.muyu.state-watch.plist",
            },
        ),
    },
    {
        "name": "piano-wifi-supplicant",
        "source_dir": "userland/wifi-services/piano-wifi-supplicant",
        "build_cmd": (
            "env",
            "PAGESIZE=16384",
            "OUT_DIR=<out>/piano-wifi-supplicant",
            "bash",
            "userland/wifi-services/piano-wifi-supplicant/build.sh",
        ),
        "signed_macho": True,
        "entries": (
            {
                "artifact": "piano-wifi-supplicant/install/usr/local/libexec/piano-wifi-supplicant",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/libexec/piano-wifi-supplicant",
                "mode": "0755",
                "runtime_link": "/usr/local/libexec/piano-wifi-supplicant",
            },
            {
                "artifact": "piano-wifi-supplicant/install/Library/LaunchDaemons/org.muyu.piano-wifi-supplicant.plist",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/LaunchDaemons/org.muyu.piano-wifi-supplicant.plist",
                "mode": "0644",
                "runtime_link": "/Library/LaunchDaemons/org.muyu.piano-wifi-supplicant.plist",
            },
        ),
    },
    {
        "name": "muyu-cdsp-npu",
        "source_dir": "userland/cdsp-npu",
        "build_cmd": (
            "bash",
            "userland/cdsp-npu/build-macos-arm64e.sh",
            "<out>/muyu-cdsp-npu",
        ),
        "signed_macho": True,
        "entries": (
            {
                "artifact": "muyu-cdsp-npu/libcdsprpc.dylib",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/lib/libcdsprpc.dylib",
                "mode": "0755",
            },
            {
                "artifact": "muyu-cdsp-npu/muyu-npud",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/bin/muyu-npud",
                "mode": "0755",
            },
            {
                "artifact": "muyu-cdsp-npu/muyu-npu-probe",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/bin/muyu-npu-probe",
                "mode": "0755",
            },
            {
                "artifact": "muyu-cdsp-npu/org.muyu.npud.plist",
                "target": f"{DAILY_DRIVER_SUPPORT_ROOT}/LaunchDaemons/org.muyu.npud.plist",
                "mode": "0644",
                "runtime_link": "/Library/LaunchDaemons/org.muyu.npud.plist",
            },
        ),
    },
    {
        "name": "PianoVideoService.bundle",
        "source_dir": "userland/video-service",
        "build_cmd": (
            "python3",
            "userland/video-service/build.py",
            "<out>/piano-video-service",
            "--codesign-pagesize",
            "16384",
        ),
        "signed_macho": True,
        "entries": (
            {
                "artifact": "piano-video-service/install/System/Library/Video/Plug-Ins/PianoVideoService.bundle/Contents/Info.plist",
                "target": f"{DAILY_DRIVER_VIDEO_PLUGINS_ROOT}/PianoVideoService.bundle/Contents/Info.plist",
                "mode": "0644",
            },
            {
                "artifact": "piano-video-service/install/System/Library/Video/Plug-Ins/PianoVideoService.bundle/Contents/MacOS/PianoVideoService",
                "target": f"{DAILY_DRIVER_VIDEO_PLUGINS_ROOT}/PianoVideoService.bundle/Contents/MacOS/PianoVideoService",
                "mode": "0755",
            },
            {
                "artifact": "piano-video-service/install/System/Library/Video/Plug-Ins/PianoVideoService.bundle/Contents/_CodeSignature/CodeResources",
                "target": f"{DAILY_DRIVER_VIDEO_PLUGINS_ROOT}/PianoVideoService.bundle/Contents/_CodeSignature/CodeResources",
                "mode": "0644",
            },
        ),
    },
)

# Mach-O and code-signing constants.
MH_MAGIC = 0xFEEDFACE
MH_CIGAM = 0xCEFAEDFE
MH_MAGIC_64 = 0xFEEDFACF
MH_CIGAM_64 = 0xCFFAEDFE
FAT_MAGIC = 0xCAFEBABE
FAT_CIGAM = 0xBEBAFECA
FAT_MAGIC_64 = 0xCAFEBABF
FAT_CIGAM_64 = 0xBFBAFECA

LC_CODE_SIGNATURE = 0x1D
CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CSMAGIC_CODEDIRECTORY = 0xFADE0C02
CS_ADHOC = 0x00000002

CPU_TYPE_X86 = 7
CPU_TYPE_X86_64 = 0x01000007
CPU_TYPE_ARM64 = 0x0100000C
CPU_TYPE_APPLE_GPU = 0x01000013
MH_GPU_EXECUTE = 13

# (hashlib algorithm name, expected hashSize in CodeDirectory, XNU preference rank)
CD_HASH_SPECS = {
    1: ("sha1", 20, 1),
    2: ("sha256", 32, 3),
    3: ("sha256", 20, 2),
    4: ("sha384", 48, 4),
}

HOST_TOOLS = (
    "hdiutil",
    "newfs_apfs",
    "mount_apfs",
    "fsck_apfs",
    "codesign",
    "mkapfs",
    "apfsck",
)


class OverlayError(ValueError):
    """Fail-closed validation or packaging error for a Project Overlay."""


@dataclasses.dataclass(frozen=True)
class MachOSliceRecord:
    """Parsed metadata and CodeDirectory identity for a single Mach-O slice."""

    path: str
    slice_index: int
    cpu: int
    subtype: int
    filetype: int
    is_adhoc: bool
    cs_version: int
    cs_flags: int
    page_size: int | None
    hash_type: int
    cdhash: str | None
    excluded_reason: str | None = None

    def to_dict(self) -> dict[str, object]:
        return {
            "path": self.path,
            "slice_index": self.slice_index,
            "cpu": self.cpu,
            "subtype": self.subtype,
            "filetype": self.filetype,
            "is_adhoc": self.is_adhoc,
            "cs_version": self.cs_version,
            "cs_flags": self.cs_flags,
            "page_size": self.page_size,
            "hash_type": self.hash_type,
            "cdhash": self.cdhash,
            "excluded_reason": self.excluded_reason,
        }


@dataclasses.dataclass(frozen=True)
class OverlayEntry:
    """Single regular file or symlink staged into a Project Overlay."""

    path: str
    kind: str  # "file" or "symlink"
    mode: int
    uid: int
    gid: int
    size: int
    sha256: str | None
    link_target: str | None
    data: bytes | None = dataclasses.field(default=None, repr=False)

    def to_dict(self) -> dict[str, object]:
        return {
            "path": self.path,
            "kind": self.kind,
            "mode": f"{self.mode:04o}",
            "uid": self.uid,
            "gid": self.gid,
            "size": self.size,
            "sha256": self.sha256,
            "link_target": self.link_target,
        }


@dataclasses.dataclass(frozen=True)
class OverlayBuildResult:
    """In-memory result of validating and optionally packing a Project Overlay."""

    manifest: dict[str, object]
    manifest_bytes: bytes
    manifest_sha256: str
    archive_bytes: bytes
    archive_sha256: str
    trustcache_bytes: bytes
    trustcache_sha256: str
    slices: tuple[MachOSliceRecord, ...]


@dataclasses.dataclass(frozen=True)
class ApfsBuildRequest:
    """Inputs handed to a real or synthetic APFS volume builder callback."""

    overlay_dir: Path
    overlay_tar: Path
    mounts_file: Path
    output_disk: Path
    volume_label: str
    volume_uuid: str
    size_mib: int
    log_path: Path
    mounts: tuple[str, ...]
    recipe: dict[str, object]


@dataclasses.dataclass(frozen=True)
class ProjectDbdiskResult:
    """In-memory result of validating and optionally packing a DBRDISK1(APFS) Project Overlay."""

    manifest: dict[str, object]
    manifest_bytes: bytes
    manifest_sha256: str
    archive_bytes: bytes
    archive_sha256: str
    trustcache_bytes: bytes
    trustcache_sha256: str
    dbdisk_bytes: bytes | None
    dbdisk_sha256: str | None
    budget: dict[str, object]
    budget_bytes: bytes
    slices: tuple[MachOSliceRecord, ...]
    mounts: tuple[str, ...]
    project_inventory_records: tuple[dict[str, object], ...]


SignerCallback = Callable[[str, bytes, int], bytes]
ApfsBuilderCallback = Callable[[ApfsBuildRequest], None]


def _import_image_module(name: str):
    """Lazily import a repository image/* module without third-party dependencies."""
    image_dir = str(IMAGE_DIR)
    if image_dir not in sys.path:
        sys.path.insert(0, image_dir)
    return __import__(name)


def detect_host_tools() -> dict[str, str | None]:
    """Probe availability of APFS and signing tools without executing them."""
    return {name: shutil.which(name) for name in HOST_TOOLS}


def detect_dbdisk_backend() -> dict[str, object]:
    """Probe whether a real APFS volume builder backend is available on this host."""
    if sys.platform == "darwin":
        required = ("hdiutil", "newfs_apfs", "mount_apfs", "fsck_apfs", "diskutil")
        missing = [tool for tool in required if shutil.which(tool) is None]
        requires_sudo = os.geteuid() != 0
        if requires_sudo and shutil.which("sudo") is None:
            missing.append("sudo")
        return {
            "platform": "darwin",
            "backend": "apfs_macos",
            "available": not missing,
            "missing_tools": missing,
            "requires_sudo": requires_sudo,
        }
    if sys.platform == "linux":
        missing = [
            tool
            for tool in ("qemu-system-x86_64", "busybox", "tar", "cpio")
            if shutil.which(tool) is None
        ]
        if not Path("/dev/kvm").exists():
            missing.append("/dev/kvm")
        return {
            "platform": "linux",
            "backend": "build_volumes",
            "available": not missing,
            "missing_tools": missing,
            "requires_sudo": False,
        }
    return {
        "platform": sys.platform,
        "backend": None,
        "available": False,
        "missing_tools": ["darwin-apfs-or-linux-kvm-apfs"],
        "requires_sudo": False,
    }


def _sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _canonical_json(obj: object) -> bytes:
    return (json.dumps(obj, sort_keys=True, indent=2, ensure_ascii=True) + "\n").encode("utf-8")


def validate_pagesize(pagesize: int) -> int:
    """Validate that pagesize is 4096 or 16384 and return its log2 shift."""
    if isinstance(pagesize, bool) or not isinstance(pagesize, int) or pagesize not in PAGESIZE_TO_SHIFT:
        raise OverlayError(f"unsupported pagesize {pagesize!r}; expected 4096 or 16384")
    return PAGESIZE_TO_SHIFT[pagesize]


def normalize_rel_path(raw: object, *, label: str = "path") -> str:
    """Strictly validate a volume-relative POSIX path without normalizing away traversal."""
    if not isinstance(raw, str) or not raw:
        raise OverlayError(f"invalid {label}: must be a non-empty string")
    if "\x00" in raw or "\\" in raw or any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in raw):
        raise OverlayError(f"invalid {label}: contains control characters or backslash: {raw!r}")
    if raw.startswith("/") or raw.endswith("/"):
        raise OverlayError(f"invalid {label}: leading or trailing slash forbidden: {raw!r}")
    if "//" in raw:
        raise OverlayError(f"invalid {label}: empty path segment forbidden: {raw!r}")
    parts = raw.split("/")
    for part in parts:
        if part in ("", ".", ".."):
            raise OverlayError(f"invalid {label}: traversal or dot segment forbidden: {raw!r}")
    normalized = PurePosixPath(*parts).as_posix()
    if normalized != raw:
        raise OverlayError(f"invalid {label}: non-canonical path {raw!r}")
    return normalized


def validate_symlink_target(target: object, entry_path: str) -> str:
    """Validate symlink target string and reject relative escapes past volume root."""
    if not isinstance(target, str) or not target:
        raise OverlayError(f"{entry_path}: symlink target must be a non-empty string")
    if "\x00" in target or any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in target):
        raise OverlayError(f"{entry_path}: symlink target contains control characters")
    if not target.startswith("/"):
        depth = len(entry_path.split("/")) - 1
        for part in target.split("/"):
            if part in ("", "."):
                continue
            if part == "..":
                depth -= 1
                if depth < 0:
                    raise OverlayError(
                        f"{entry_path}: relative symlink target escapes volume root: {target!r}"
                    )
            else:
                depth += 1
    return target


def _parse_int_field(value: object, *, label: str, minimum: int = 0, maximum: int | None = None) -> int:
    if isinstance(value, bool) or not isinstance(value, int):
        raise OverlayError(f"invalid {label}: expected integer, got {value!r}")
    if value < minimum or (maximum is not None and value > maximum):
        raise OverlayError(f"invalid {label}: {value} out of range")
    return value


def _parse_mode(value: object, *, default: int, label: str) -> int:
    if value is None:
        return default
    if isinstance(value, bool):
        raise OverlayError(f"invalid {label}: boolean not allowed")
    if isinstance(value, int):
        mode = value
    elif isinstance(value, str):
        text = value.strip()
        if not text:
            raise OverlayError(f"invalid {label}: empty mode string")
        if text.startswith(("0x", "0X")):
            raise OverlayError(f"invalid {label}: hexadecimal mode not allowed: {value!r}")
        try:
            mode = int(text, 8)
        except ValueError as exc:
            raise OverlayError(f"invalid {label}: {value!r}") from exc
    else:
        raise OverlayError(f"invalid {label}: expected int or octal string, got {value!r}")
    if not 0 <= mode <= 0o7777:
        raise OverlayError(f"invalid {label}: mode {mode:#o} out of range")
    return mode


def _path_is_under(path: str, prefix: str) -> bool:
    return path == prefix or path.startswith(prefix + "/")


def _validate_mount_limit(max_bytes: int) -> int:
    if isinstance(max_bytes, bool) or not isinstance(max_bytes, int) or max_bytes <= 0:
        raise OverlayError(f"invalid max_bytes limit for {PROJECT_MOUNTS_FILE}: {max_bytes!r}")
    if max_bytes > MAX_KERNEL_READABLE_MOUNTS_BYTES:
        raise OverlayError(
            f"max_bytes ({max_bytes}) exceeds kernel readable {PROJECT_MOUNTS_FILE} cap "
            f"{MAX_KERNEL_READABLE_MOUNTS_BYTES} (NATIVE_PROJECT_LIST_BYTES={KERNEL_PROJECT_LIST_BYTES})"
        )
    return max_bytes


def _validate_mount_list(
    mounts: Iterable[object],
    *,
    check_shared: bool = True,
    preserve_order: bool = False,
) -> tuple[str, ...]:
    validated: list[str] = []
    seen: set[str] = set()
    for raw in mounts:
        if not isinstance(raw, str):
            raise OverlayError(f"invalid mount: expected string, got {raw!r}")
        if raw != raw.strip():
            raise OverlayError(f"invalid mount: leading or trailing whitespace forbidden: {raw!r}")
        mount = normalize_rel_path(raw, label="mount")
        if ".." in mount:
            raise OverlayError(f"invalid mount: '..' substring forbidden by kernel: {mount!r}")
        if len(mount.encode("utf-8")) > MAX_MOUNT_PATH_BYTES:
            raise OverlayError(f"mount path exceeds {MAX_MOUNT_PATH_BYTES} bytes: {mount}")
        if mount in seen:
            raise OverlayError(f"duplicate mount path: {mount}")
        if check_shared:
            for shared in DISALLOWED_SHARED_DIRS:
                if _path_is_under(mount, shared) or _path_is_under(shared, mount):
                    raise OverlayError(
                        f"mount overlaps writable shared directory {shared!r}: {mount}"
                    )
        seen.add(mount)
        validated.append(mount)

    if not validated:
        raise OverlayError("project overlay requires at least one mount directory")

    for i, mount in enumerate(validated):
        for j, other in enumerate(validated):
            if i != j and other.startswith(mount + "/"):
                raise OverlayError(f"project mount contains another: {mount!r} contains {other!r}")

    if preserve_order:
        return tuple(validated)
    return tuple(sorted(validated, key=lambda s: s.encode("utf-8")))


def _check_entries_against_mounts(mounts: tuple[str, ...], entry_paths: Iterable[str]) -> None:
    entries = list(entry_paths)
    for mount in mounts:
        if not any(path.startswith(mount + "/") for path in entries):
            raise OverlayError(f"project mount has no entries: {mount}")
    for path in entries:
        if not any(path.startswith(mount + "/") for mount in mounts):
            raise OverlayError(f"entry lies outside declared project mounts: {path}")


def validate_mounts(mounts: Iterable[object], entry_paths: Iterable[str]) -> tuple[str, ...]:
    """Validate project_mounts against kernel native_project_view() and shared-dir rules."""
    ordered = _validate_mount_list(mounts, check_shared=True)
    _check_entries_against_mounts(ordered, entry_paths)
    listing = format_project_mounts(ordered)
    if len(listing) > MAX_PROJECT_MOUNTS_BYTES or len(listing) > MAX_KERNEL_READABLE_MOUNTS_BYTES:
        raise OverlayError(
            f"{PROJECT_MOUNTS_FILE} ({len(listing)} bytes) exceeds {MAX_PROJECT_MOUNTS_BYTES}-byte limit "
            f"(kernel NATIVE_PROJECT_LIST_BYTES={KERNEL_PROJECT_LIST_BYTES}, "
            f"max readable {MAX_KERNEL_READABLE_MOUNTS_BYTES})"
        )
    return ordered


def format_project_mounts(mounts: Iterable[str]) -> bytes:
    """Serialize .project-mounts in the exact format read by kernel native_project_prepare()."""
    ordered = sorted(mounts, key=lambda s: s.encode("utf-8"))
    return "".join(f"{m}\n" for m in ordered).encode("utf-8")


def render_project_mounts(
    mounts: Iterable[object],
    *,
    entry_paths: Iterable[str] | None = None,
    check_shared: bool = True,
    max_bytes: int = MAX_PROJECT_MOUNTS_BYTES,
) -> bytes:
    """Validate mounts and render deterministic /.project-mounts bytes matching kernel/build_volumes rules."""
    limit = _validate_mount_limit(max_bytes)
    ordered = _validate_mount_list(mounts, check_shared=check_shared)
    if entry_paths is not None:
        _check_entries_against_mounts(ordered, entry_paths)
    listing = format_project_mounts(ordered)
    if len(listing) > limit:
        raise OverlayError(
            f"{PROJECT_MOUNTS_FILE} ({len(listing)} bytes) exceeds {limit}-byte limit "
            f"(kernel NATIVE_PROJECT_LIST_BYTES={KERNEL_PROJECT_LIST_BYTES}, "
            f"max readable {MAX_KERNEL_READABLE_MOUNTS_BYTES})"
        )
    return listing


def validate_project_mounts_bytes(
    data: bytes | bytearray,
    *,
    check_shared: bool = True,
    max_bytes: int = MAX_PROJECT_MOUNTS_BYTES,
) -> tuple[str, ...]:
    """Strictly validate raw /.project-mounts file bytes against kernel and builder contracts."""
    if not isinstance(data, (bytes, bytearray)):
        raise OverlayError(f"{PROJECT_MOUNTS_FILE} payload must be bytes")
    raw = bytes(data)
    limit = _validate_mount_limit(max_bytes)
    if not raw:
        raise OverlayError(f"{PROJECT_MOUNTS_FILE} is empty")
    if len(raw) > limit:
        raise OverlayError(
            f"{PROJECT_MOUNTS_FILE} ({len(raw)} bytes) exceeds {limit}-byte limit "
            f"(kernel NATIVE_PROJECT_LIST_BYTES={KERNEL_PROJECT_LIST_BYTES}, "
            f"max readable {MAX_KERNEL_READABLE_MOUNTS_BYTES})"
        )
    if b"\x00" in raw:
        raise OverlayError(f"{PROJECT_MOUNTS_FILE} contains NUL byte")
    try:
        text = raw.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise OverlayError(f"{PROJECT_MOUNTS_FILE} is not valid UTF-8: {exc}") from exc
    if "\r" in text:
        raise OverlayError(f"{PROJECT_MOUNTS_FILE} contains CR line ending")
    if not text.endswith("\n"):
        raise OverlayError(f"{PROJECT_MOUNTS_FILE} must end with a single LF newline")
    lines = text[:-1].split("\n")
    for idx, line in enumerate(lines, start=1):
        if not line:
            raise OverlayError(f"{PROJECT_MOUNTS_FILE} line {idx}: empty line forbidden")
    return _validate_mount_list(lines, check_shared=check_shared, preserve_order=True)


def validate_project_mounts_file(
    path: Path | str,
    *,
    check_shared: bool = True,
    max_bytes: int = MAX_PROJECT_MOUNTS_BYTES,
) -> tuple[str, ...]:
    """Validate an on-disk /.project-mounts regular file without following symlinks."""
    limit = _validate_mount_limit(max_bytes)
    mounts_path = Path(path)
    st = mounts_path.lstat()
    if stat.S_ISLNK(st.st_mode):
        raise OverlayError(f"{mounts_path}: {PROJECT_MOUNTS_FILE} must not be a symlink")
    if not stat.S_ISREG(st.st_mode):
        raise OverlayError(f"{mounts_path}: {PROJECT_MOUNTS_FILE} must be a regular file")
    if st.st_size > limit:
        raise OverlayError(
            f"{mounts_path}: {PROJECT_MOUNTS_FILE} ({st.st_size} bytes) exceeds {limit}-byte limit "
            f"(kernel NATIVE_PROJECT_LIST_BYTES={KERNEL_PROJECT_LIST_BYTES}, "
            f"max readable {MAX_KERNEL_READABLE_MOUNTS_BYTES})"
        )
    return validate_project_mounts_bytes(
        mounts_path.read_bytes(), check_shared=check_shared, max_bytes=limit
    )


def _parse_load_commands(
    blob: bytes,
    off: int,
    size: int,
    *,
    path: str,
    slice_index: int,
) -> tuple[int, int, int, int, int, int]:
    """Return (cpu, subtype, filetype, hdr_end, sig_off, sig_size) for one thin Mach-O slice."""
    if size < 28 or off + size > len(blob):
        raise OverlayError(f"{path}[{slice_index}]: truncated Mach-O slice")
    magic_le = struct.unpack_from("<I", blob, off)[0]
    if magic_le in (MH_MAGIC, MH_MAGIC_64):
        endian = "<"
    elif magic_le in (MH_CIGAM, MH_CIGAM_64):
        endian = ">"
    else:
        raise OverlayError(f"{path}[{slice_index}]: invalid Mach-O magic {magic_le:#x}")
    # Match endian-aware magic check identically to image/macho_inventory.c.
    is_64 = magic_le in (MH_MAGIC_64, MH_CIGAM_64)
    hdr_size = 32 if is_64 else 28
    if size < hdr_size:
        raise OverlayError(f"{path}[{slice_index}]: truncated Mach-O header")
    cpu, subtype, filetype, ncmds, sizeofcmds = struct.unpack_from(f"{endian}5I", blob, off + 4)
    hdr_end = hdr_size + sizeofcmds
    if hdr_end > size:
        raise OverlayError(f"{path}[{slice_index}]: load commands exceed slice size")

    cursor = hdr_size
    sig_off = 0
    sig_size = 0
    seen_sig = False
    for _ in range(ncmds):
        if cursor + 8 > hdr_end:
            raise OverlayError(f"{path}[{slice_index}]: load command header out of bounds")
        cmd, cmdsize = struct.unpack_from(f"{endian}2I", blob, off + cursor)
        if cmdsize < 8 or cursor + cmdsize > hdr_end:
            raise OverlayError(f"{path}[{slice_index}]: load command size {cmdsize} out of bounds")
        if cmd == LC_CODE_SIGNATURE:
            if seen_sig:
                raise OverlayError(f"{path}[{slice_index}]: duplicate LC_CODE_SIGNATURE")
            if cmdsize != 16:
                raise OverlayError(f"{path}[{slice_index}]: invalid LC_CODE_SIGNATURE size {cmdsize}")
            sig_off, sig_size = struct.unpack_from(f"{endian}2I", blob, off + cursor + 8)
            seen_sig = True
        cursor += cmdsize
    return cpu, subtype, filetype, hdr_end, sig_off, sig_size


def _parse_embedded_signature(
    blob: bytes,
    slice_off: int,
    slice_size: int,
    hdr_end: int,
    sig_off: int,
    sig_size: int,
    *,
    path: str,
    slice_index: int,
    expected_pagesize: int,
) -> tuple[int, str, int, int, int]:
    """Validate LC_CODE_SIGNATURE SuperBlob and return best (hash_type, cdhash, page_size, version, flags)."""
    expected_shift = validate_pagesize(expected_pagesize)
    if sig_size == 0:
        raise OverlayError(f"{path}[{slice_index}]: empty LC_CODE_SIGNATURE payload")
    if sig_off < hdr_end or sig_off > slice_size or sig_size > slice_size - sig_off:
        raise OverlayError(f"{path}[{slice_index}]: LC_CODE_SIGNATURE out of bounds")
    sig = memoryview(blob)[slice_off + sig_off : slice_off + sig_off + sig_size]
    if len(sig) < 12:
        raise OverlayError(f"{path}[{slice_index}]: truncated signature SuperBlob")
    sb_magic, sb_len, sb_count = struct.unpack_from(">3I", sig, 0)
    if sb_magic != CSMAGIC_EMBEDDED_SIGNATURE:
        raise OverlayError(f"{path}[{slice_index}]: invalid signature SuperBlob magic {sb_magic:#x}")
    if sb_len < 12 or sb_len > len(sig) or 12 + sb_count * 8 > sb_len:
        raise OverlayError(f"{path}[{slice_index}]: invalid signature SuperBlob bounds")

    candidates: list[tuple[int, int, str, int, int, int]] = []
    for i in range(sb_count):
        _slot_type, slot_off = struct.unpack_from(">2I", sig, 12 + i * 8)
        if slot_off < 12 + sb_count * 8 or slot_off + 8 > sb_len:
            raise OverlayError(f"{path}[{slice_index}]: signature slot {i} out of bounds")
        tag, length = struct.unpack_from(">2I", sig, slot_off)
        if length < 8 or slot_off + length > sb_len:
            raise OverlayError(f"{path}[{slice_index}]: signature blob {i} length out of bounds")
        if tag != CSMAGIC_CODEDIRECTORY:
            continue
        if length < 44:
            raise OverlayError(f"{path}[{slice_index}]: short CodeDirectory ({length} bytes)")
        cd = bytes(sig[slot_off : slot_off + length])
        version, flags, hash_off, ident_off, n_special, n_code, code_limit = struct.unpack_from(
            ">7I", cd, 8
        )
        hash_size, hash_type, _platform, page_shift = struct.unpack_from(">4B", cd, 36)
        if version < 0x20000:
            raise OverlayError(f"{path}[{slice_index}]: unsupported CodeDirectory version {version:#x}")
        if hash_type not in CD_HASH_SPECS:
            raise OverlayError(f"{path}[{slice_index}]: unsupported CodeDirectory hash type {hash_type}")
        algo, expected_hash_size, rank = CD_HASH_SPECS[hash_type]
        if hash_size != expected_hash_size:
            raise OverlayError(
                f"{path}[{slice_index}]: CodeDirectory hashSize {hash_size} does not match "
                f"{algo} ({expected_hash_size})"
            )
        if code_limit > sig_off or code_limit > slice_size:
            raise OverlayError(
                f"{path}[{slice_index}]: CodeDirectory codeLimit {code_limit} exceeds signed payload"
            )
        if ident_off < 44 or ident_off >= length or b"\x00" not in cd[ident_off:]:
            raise OverlayError(f"{path}[{slice_index}]: invalid CodeDirectory identifier offset")
        special_start = hash_off - n_special * hash_size
        code_end = hash_off + n_code * hash_size
        if special_start < 44 or hash_off < 44 or code_end > length:
            raise OverlayError(f"{path}[{slice_index}]: CodeDirectory hash slots out of bounds")
        if page_shift != expected_shift:
            actual_ps = (1 << page_shift) if 0 < page_shift < 31 else 0
            raise OverlayError(
                f"{path}[{slice_index}]: signature page size mismatch: got {actual_ps} "
                f"(shift={page_shift}), expected {expected_pagesize} (shift={expected_shift})"
            )
        expected_slots = (code_limit + expected_pagesize - 1) // expected_pagesize if code_limit else 0
        if n_code != expected_slots:
            raise OverlayError(
                f"{path}[{slice_index}]: CodeDirectory nCodeSlots {n_code} != expected {expected_slots} "
                f"for codeLimit={code_limit} and pagesize={expected_pagesize}"
            )
        digest = hashlib.new(algo, cd).digest()[:20].hex()
        candidates.append((rank, hash_type, digest, expected_pagesize, version, flags))

    if not candidates:
        raise OverlayError(f"{path}[{slice_index}]: LC_CODE_SIGNATURE has no CodeDirectory")
    _rank, hash_type, cdhash, page_size, version, flags = max(candidates, key=lambda c: c[0])
    return hash_type, cdhash, page_size, version, flags


def _apply_narrow_exclusions(records: list[MachOSliceRecord]) -> list[MachOSliceRecord]:
    """Apply the same narrow non-user-executable exclusions as image/trust_gate.py."""
    signed_arm64_paths = {
        rec.path for rec in records if rec.cpu == CPU_TYPE_ARM64 and rec.cdhash is not None
    }
    updated: list[MachOSliceRecord] = []
    for rec in records:
        reason = None
        if rec.cdhash is None:
            if rec.cpu == CPU_TYPE_APPLE_GPU and rec.filetype == MH_GPU_EXECUTE:
                reason = "MH_GPU_EXECUTE shader (GPU ISA)"
            elif rec.cpu in (CPU_TYPE_X86, CPU_TYPE_X86_64) and rec.path in signed_arm64_paths:
                reason = "unselected x86 FAT slice; signed ARM64 slice checked"
        updated.append(dataclasses.replace(rec, excluded_reason=reason) if reason else rec)
    return updated


def parse_macho_bytes(
    data: bytes,
    *,
    path: str,
    expected_pagesize: int,
) -> list[MachOSliceRecord]:
    """Detect and strictly parse thin or fat Mach-O binaries from bytes.

    Returns an empty list for non-Mach-O files. Fails closed on malformed Mach-O
    headers, corrupt fat tables, invalid CodeDirectories, or page-size mismatch.
    """
    validate_pagesize(expected_pagesize)
    if len(data) < 4:
        return []
    magic_be = struct.unpack_from(">I", data, 0)[0]
    magic_le = struct.unpack_from("<I", data, 0)[0]

    slice_specs: list[tuple[int, int]] = []
    if magic_be in (FAT_MAGIC, FAT_CIGAM, FAT_MAGIC_64, FAT_CIGAM_64):
        is_be = magic_be in (FAT_MAGIC, FAT_MAGIC_64)
        is_64 = magic_be in (FAT_MAGIC_64, FAT_CIGAM_64)
        endian = ">" if is_be else "<"
        step = 32 if is_64 else 20
        if len(data) < 8:
            if magic_be == FAT_MAGIC:
                return []
            raise OverlayError(f"{path}: truncated fat Mach-O header")
        count = struct.unpack_from(f"{endian}I", data, 4)[0]
        # CAFEBABE overlaps Java class files; treat as fat Mach-O only when count is plausible.
        if magic_be == FAT_MAGIC and (count == 0 or count > 64 or 8 + count * step > len(data)):
            return []
        if count == 0 or count > 64 or 8 + count * step > len(data):
            raise OverlayError(f"{path}: invalid fat Mach-O table (count={count})")
        seen_ranges: list[tuple[int, int]] = []
        for idx in range(count):
            base = 8 + idx * step
            if is_64:
                _cpu, _sub, off, size = struct.unpack_from(f"{endian}IIQQ", data, base)
            else:
                _cpu, _sub, off, size = struct.unpack_from(f"{endian}IIII", data, base)
            if size < 28 or off < 8 + count * step or off > len(data) or size > len(data) - off:
                raise OverlayError(f"{path}[{idx}]: fat Mach-O slice out of bounds")
            for prev_off, prev_end in seen_ranges:
                if off < prev_end and prev_off < off + size:
                    raise OverlayError(f"{path}[{idx}]: overlapping fat Mach-O slices")
            seen_ranges.append((off, off + size))
            slice_specs.append((off, size))
    elif magic_le in (MH_MAGIC, MH_CIGAM, MH_MAGIC_64, MH_CIGAM_64):
        slice_specs.append((0, len(data)))
    else:
        return []

    records: list[MachOSliceRecord] = []
    for idx, (off, size) in enumerate(slice_specs):
        cpu, subtype, filetype, hdr_end, sig_off, sig_size = _parse_load_commands(
            data, off, size, path=path, slice_index=idx
        )
        if sig_size or sig_off:
            hash_type, cdhash, page_size, cs_version, cs_flags = _parse_embedded_signature(
                data,
                off,
                size,
                hdr_end,
                sig_off,
                sig_size,
                path=path,
                slice_index=idx,
                expected_pagesize=expected_pagesize,
            )
            records.append(
                MachOSliceRecord(
                    path=path,
                    slice_index=idx,
                    cpu=cpu,
                    subtype=subtype,
                    filetype=filetype,
                    is_adhoc=bool(cs_flags & CS_ADHOC),
                    cs_version=cs_version,
                    cs_flags=cs_flags,
                    page_size=page_size,
                    hash_type=hash_type,
                    cdhash=cdhash,
                )
            )
        else:
            records.append(
                MachOSliceRecord(
                    path=path,
                    slice_index=idx,
                    cpu=cpu,
                    subtype=subtype,
                    filetype=filetype,
                    is_adhoc=False,
                    cs_version=0,
                    cs_flags=0,
                    page_size=None,
                    hash_type=0,
                    cdhash=None,
                )
            )
    return _apply_narrow_exclusions(records)


def parse_trustcache_modules(blob: bytes) -> list[bytes]:
    """Parse trustcache module container matching image/trust_gate.py."""
    if len(blob) < 4:
        raise OverlayError("trustcache too short")
    (count,) = struct.unpack_from("<I", blob, 0)
    if count < 1 or 4 + 4 * count > len(blob):
        raise OverlayError("invalid trustcache module table")
    starts = struct.unpack_from(f"<{count}I", blob, 4)
    if starts[0] != 4 + 4 * count or list(starts) != sorted(set(starts)):
        raise OverlayError("invalid trustcache module offsets")
    if starts[-1] >= len(blob):
        raise OverlayError("truncated trustcache module offset")
    return [blob[a:b] for a, b in zip(starts, (*starts[1:], len(blob)))]


def parse_trusted_cdhashes(blob: bytes) -> set[tuple[str, int]]:
    """Extract all (cdhash_hex, hash_type) entries from a version-2 trustcache."""
    hashes: set[tuple[str, int]] = set()
    for module in parse_trustcache_modules(blob):
        if len(module) < 24:
            raise OverlayError("truncated version-2 trustcache module header")
        version, _uuid_bytes, count = struct.unpack_from("<I16sI", module, 0)
        if version != 2 or len(module) != 24 + 24 * count:
            raise OverlayError("expected version-2 trustcache module")
        for idx in range(count):
            at = 24 + 24 * idx
            hashes.add((module[at : at + 20].hex(), module[at + 20]))
    return hashes


def build_trustcache(
    slices: Iterable[MachOSliceRecord],
    *,
    base_trustcache: bytes | None = None,
    namespace: str = TRUSTCACHE_NAMESPACE,
) -> bytes:
    """Build a deterministic version-2 trustcache covering all signable Mach-O slices."""
    existing = parse_trusted_cdhashes(base_trustcache) if base_trustcache is not None else set()
    base_layers = parse_trustcache_modules(base_trustcache) if base_trustcache is not None else []
    needed: set[tuple[str, int]] = set()
    unsigned: list[str] = []
    for rec in slices:
        if rec.excluded_reason is not None:
            continue
        if not rec.cdhash or not rec.hash_type:
            unsigned.append(f"{rec.path}[{rec.slice_index}]")
            continue
        needed.add((rec.cdhash, rec.hash_type))
    if unsigned:
        raise OverlayError("unsigned signable Mach-O slice(s): " + ", ".join(unsigned))

    entries = sorted(needed - existing)
    raw = b"".join(bytes.fromhex(h) + bytes([t, 0, 0, 0]) for h, t in entries)
    module_uuid = uuid.uuid5(uuid.NAMESPACE_URL, namespace + _sha256_hex(raw))
    own = struct.pack("<I16sI", 2, module_uuid.bytes, len(entries)) + raw
    layers = [own, *base_layers] if (entries or not base_layers) else base_layers
    starts: list[int] = []
    cursor = 4 + 4 * len(layers)
    for layer in layers:
        starts.append(cursor)
        cursor += len(layer)
    return struct.pack(f"<{len(layers) + 1}I", len(layers), *starts) + b"".join(layers)


def verify_trustcache_coverage(slices: Iterable[MachOSliceRecord], trustcache_blob: bytes) -> None:
    """Fail closed if any signable Mach-O slice is unsigned or absent from trustcache_blob."""
    trusted = parse_trusted_cdhashes(trustcache_blob)
    unsigned: list[str] = []
    missing: list[str] = []
    for rec in slices:
        if rec.excluded_reason is not None:
            continue
        if not rec.cdhash or not rec.hash_type:
            unsigned.append(f"{rec.path}[{rec.slice_index}]")
            continue
        if (rec.cdhash, rec.hash_type) not in trusted:
            missing.append(f"{rec.path}[{rec.slice_index}] (type={rec.hash_type}, cdhash={rec.cdhash})")
    if unsigned:
        raise OverlayError("unsigned signable Mach-O slice(s): " + ", ".join(unsigned))
    if missing:
        raise OverlayError("Mach-O slice(s) missing from trustcache: " + ", ".join(missing))


def make_subprocess_signer(command_template: list[str]) -> SignerCallback:
    """Construct an external signer hook stub executing command_template on a temp copy.

    Supported placeholders: {file}, {pagesize}, {target_path}. Never mutates original inputs.
    """
    if not command_template:
        raise OverlayError("external signer command must not be empty")

    def _sign(target_path: str, data: bytes, pagesize: int) -> bytes:
        validate_pagesize(pagesize)
        with tempfile.TemporaryDirectory(prefix="muyu-overlay-sign-") as tmp:
            staged = Path(tmp) / Path(target_path).name
            staged.write_bytes(data)
            cmd = [
                part.replace("{file}", str(staged))
                .replace("{pagesize}", str(pagesize))
                .replace("{target_path}", target_path)
                for part in command_template
            ]
            subprocess.run(cmd, check=True)
            return staged.read_bytes()

    return _sign


def load_manifest(path: Path) -> dict[str, object]:
    """Load an overlay manifest from JSON or TOML."""
    raw = path.read_bytes()
    if path.suffix.lower() == ".toml":
        data = tomllib.loads(raw.decode("utf-8"))
    else:
        data = json.loads(raw.decode("utf-8"))
    if not isinstance(data, dict):
        raise OverlayError(f"{path}: manifest root must be a mapping")
    return data


def _read_regular_source(src: Path, *, source_root: Path | None) -> tuple[bytes, int]:
    st = src.lstat()
    if stat.S_ISLNK(st.st_mode):
        raise OverlayError(f"source must not be a symlink: {src}")
    if not stat.S_ISREG(st.st_mode):
        raise OverlayError(f"source must be a regular file: {src}")
    if source_root is not None:
        resolved = src.resolve()
        root_resolved = source_root.resolve()
        if not resolved.is_relative_to(root_resolved):
            raise OverlayError(f"source escapes source_root: {src}")
    return src.read_bytes(), stat.S_IMODE(st.st_mode)


def collect_entries(
    manifest: dict[str, object],
    *,
    base_dir: Path,
    source_root: Path | None = None,
    signer: SignerCallback | None = None,
    pagesize: int,
) -> tuple[list[OverlayEntry], tuple[str, ...], tuple[str, ...]]:
    """Collect and validate overlay entries, mounts, and required markers."""
    raw_entries = manifest.get("entries")
    if not isinstance(raw_entries, list) or not raw_entries:
        raise OverlayError("manifest requires a non-empty 'entries' list")

    entries_by_path: dict[str, OverlayEntry] = {}
    for index, item in enumerate(raw_entries):
        if not isinstance(item, dict):
            raise OverlayError(f"entries[{index}]: expected mapping")
        target = normalize_rel_path(item.get("path"), label=f"entries[{index}].path")
        if target in entries_by_path:
            raise OverlayError(f"duplicate overlay target path: {target}")
        uid = _parse_int_field(item.get("uid", 0), label=f"entries[{index}].uid", minimum=0)
        gid = _parse_int_field(item.get("gid", 0), label=f"entries[{index}].gid", minimum=0)
        has_source = "source" in item
        has_symlink = "symlink" in item
        if has_source == has_symlink:
            raise OverlayError(f"entries[{index}]: specify exactly one of 'source' or 'symlink'")
        if has_symlink:
            link_target = validate_symlink_target(item["symlink"], target)
            mode = _parse_mode(item.get("mode"), default=0o755, label=f"entries[{index}].mode")
            entries_by_path[target] = OverlayEntry(
                path=target,
                kind="symlink",
                mode=mode,
                uid=uid,
                gid=gid,
                size=0,
                sha256=None,
                link_target=link_target,
                data=None,
            )
            continue

        raw_source = item["source"]
        if not isinstance(raw_source, str) or not raw_source or "\x00" in raw_source:
            raise OverlayError(f"entries[{index}].source: invalid path")
        src_path = Path(raw_source)
        if not src_path.is_absolute():
            src_path = base_dir / src_path
        data, src_mode = _read_regular_source(src_path, source_root=source_root)
        if signer is not None and parse_macho_looks_like_binary(data):
            data = signer(target, data, pagesize)
        default_mode = 0o755 if (src_mode & 0o111) else 0o644
        mode = _parse_mode(item.get("mode"), default=default_mode, label=f"entries[{index}].mode")
        entries_by_path[target] = OverlayEntry(
            path=target,
            kind="file",
            mode=mode,
            uid=uid,
            gid=gid,
            size=len(data),
            sha256=_sha256_hex(data),
            link_target=None,
            data=data,
        )

    # Reject file/symlink-vs-parent-directory prefix collisions.
    all_paths = sorted(entries_by_path, key=lambda s: s.encode("utf-8"))
    dir_prefixes: set[str] = set()
    for p in all_paths:
        parts = p.split("/")
        for i in range(1, len(parts)):
            dir_prefixes.add("/".join(parts[:i]))
    collisions = [p for p in all_paths if p in dir_prefixes]
    if collisions:
        raise OverlayError(f"target path collides with directory prefix: {collisions[0]}")

    raw_mounts = manifest.get("mounts")
    if not isinstance(raw_mounts, list):
        raise OverlayError("manifest requires a 'mounts' list")
    mounts = validate_mounts(raw_mounts, all_paths)

    raw_markers = manifest.get("required_markers", [])
    if not isinstance(raw_markers, list):
        raise OverlayError("manifest 'required_markers' must be a list")
    markers: list[str] = []
    seen_markers: set[str] = set()
    for raw_marker in raw_markers:
        marker = normalize_rel_path(raw_marker, label="required_marker")
        if marker in seen_markers:
            raise OverlayError(f"duplicate required_marker: {marker}")
        seen_markers.add(marker)
        entry = entries_by_path.get(marker)
        if entry is None or entry.kind != "file":
            raise OverlayError(f"missing required marker regular file: {marker}")
        markers.append(marker)

    ordered_entries = [entries_by_path[p] for p in all_paths]
    return ordered_entries, mounts, tuple(sorted(markers, key=lambda s: s.encode("utf-8")))


def parse_macho_looks_like_binary(data: bytes) -> bool:
    """Cheap magic pre-check before passing a file to an external signer callback."""
    if len(data) < 4:
        return False
    magic_be = struct.unpack_from(">I", data, 0)[0]
    magic_le = struct.unpack_from("<I", data, 0)[0]
    if magic_be == FAT_MAGIC:
        if len(data) < 8:
            return False
        (count,) = struct.unpack_from(">I", data, 4)
        return 0 < count <= 64 and 8 + count * 20 <= len(data)
    return magic_be in (FAT_CIGAM, FAT_MAGIC_64, FAT_CIGAM_64) or magic_le in (
        MH_MAGIC,
        MH_CIGAM,
        MH_MAGIC_64,
        MH_CIGAM_64,
    )


def _tar_info_base(name: str, *, mode: int, uid: int, gid: int) -> tarfile.TarInfo:
    info = tarfile.TarInfo(name=name)
    info.mode = mode
    info.uid = uid
    info.gid = gid
    info.mtime = 0
    info.uname = "root" if uid == 0 else ""
    info.gname = "wheel" if gid == 0 else ""
    return info


def write_deterministic_tar(entries: Iterable[OverlayEntry], mounts: Iterable[str]) -> bytes:
    """Build a deterministic USTAR archive containing .project-mounts and sorted entries."""
    mounts_bytes = format_project_mounts(mounts)
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.USTAR_FORMAT) as tar:
        mounts_info = _tar_info_base(PROJECT_MOUNTS_FILE, mode=0o644, uid=0, gid=0)
        mounts_info.size = len(mounts_bytes)
        tar.addfile(mounts_info, io.BytesIO(mounts_bytes))
        for entry in sorted(entries, key=lambda e: e.path.encode("utf-8")):
            info = _tar_info_base(entry.path, mode=entry.mode, uid=entry.uid, gid=entry.gid)
            if entry.kind == "symlink":
                info.type = tarfile.SYMTYPE
                info.linkname = entry.link_target or ""
                info.size = 0
                tar.addfile(info)
            else:
                payload = entry.data if entry.data is not None else b""
                info.type = tarfile.REGTYPE
                info.size = len(payload)
                tar.addfile(info, io.BytesIO(payload))
    return buf.getvalue()


def build_overlay(
    manifest: dict[str, object],
    *,
    base_dir: Path,
    pagesize: int | None = None,
    trustcache_blob: bytes | None = None,
    base_trustcache_blob: bytes | None = None,
    source_root: Path | None = None,
    signer: SignerCallback | None = None,
    backend: str = "tar",
) -> OverlayBuildResult:
    """Validate manifest, Mach-O signatures, trustcache coverage, and emit deterministic outputs."""
    if backend != "tar":
        raise OverlayError(
            f"backend {backend!r} is not executed by this unprivileged prototype; "
            "use macOS image/apfs_macos.py:stage_project() or Linux image/build_volumes.py:project() "
            "with image/packed_ramdisk.py:pack() to produce a real DBRDISK1 APFS volume"
        )
    schema = manifest.get("schema_version", SCHEMA_VERSION)
    if schema != SCHEMA_VERSION or isinstance(schema, bool):
        raise OverlayError(f"unsupported schema_version {schema!r}; expected {SCHEMA_VERSION}")

    manifest_pagesize = manifest.get("pagesize")
    if manifest_pagesize is not None and pagesize is not None and manifest_pagesize != pagesize:
        raise OverlayError(
            f"pagesize mismatch: CLI requested {pagesize}, manifest specifies {manifest_pagesize}"
        )
    effective_pagesize = pagesize if pagesize is not None else (
        manifest_pagesize if manifest_pagesize is not None else 4096
    )
    page_shift = validate_pagesize(effective_pagesize)

    volume_uuid = manifest.get("volume_uuid", PROJECT_VOLUME_UUID)
    if volume_uuid != PROJECT_VOLUME_UUID:
        raise OverlayError(
            f"volume_uuid {volume_uuid!r} does not match kernel constant {PROJECT_VOLUME_UUID}"
        )
    build_id = str(manifest.get("build_id", "unversioned"))
    if not build_id or "\x00" in build_id:
        raise OverlayError("invalid build_id")

    entries, mounts, markers = collect_entries(
        manifest,
        base_dir=base_dir,
        source_root=source_root,
        signer=signer,
        pagesize=effective_pagesize,
    )

    slices: list[MachOSliceRecord] = []
    for entry in entries:
        if entry.kind == "file" and entry.data is not None:
            slices.extend(
                parse_macho_bytes(entry.data, path=entry.path, expected_pagesize=effective_pagesize)
            )
    slices.sort(key=lambda r: (r.path.encode("utf-8"), r.slice_index))

    if trustcache_blob is not None:
        verify_trustcache_coverage(slices, trustcache_blob)
        effective_trustcache = trustcache_blob
    else:
        effective_trustcache = build_trustcache(slices, base_trustcache=base_trustcache_blob)
        verify_trustcache_coverage(slices, effective_trustcache)

    archive_bytes = write_deterministic_tar(entries, mounts)
    mounts_bytes = format_project_mounts(mounts)
    manifest_body: dict[str, object] = {
        "schema_version": SCHEMA_VERSION,
        "build_id": build_id,
        "volume_uuid": PROJECT_VOLUME_UUID,
        "pagesize": effective_pagesize,
        "page_shift": page_shift,
        "mounts": list(mounts),
        "required_markers": list(markers),
        "entries": [entry.to_dict() for entry in entries],
        "macho_slices": [rec.to_dict() for rec in slices],
        "project_mounts_sha256": _sha256_hex(mounts_bytes),
        "trustcache_sha256": _sha256_hex(effective_trustcache),
        "archive_format": PROTOTYPE_ARCHIVE_FORMAT,
        "archive_sha256": _sha256_hex(archive_bytes),
        "runtime_status": PROTOTYPE_RUNTIME_STATUS,
    }
    body_bytes = _canonical_json(manifest_body)
    manifest_sha = _sha256_hex(body_bytes)
    full_manifest = dict(manifest_body, manifest_sha256=manifest_sha)
    full_bytes = _canonical_json(full_manifest)

    return OverlayBuildResult(
        manifest=full_manifest,
        manifest_bytes=full_bytes,
        manifest_sha256=manifest_sha,
        archive_bytes=archive_bytes,
        archive_sha256=str(manifest_body["archive_sha256"]),
        trustcache_bytes=effective_trustcache,
        trustcache_sha256=str(manifest_body["trustcache_sha256"]),
        slices=tuple(slices),
    )


def verify_overlay_archive(
    archive_path: Path,
    manifest_path: Path,
    *,
    trustcache_path: Path | None = None,
    pagesize: int | None = None,
) -> dict[str, object]:
    """Verify a packed deterministic tar archive against its manifest, pagesize, and trustcache."""
    archive_bytes = archive_path.read_bytes()
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    if not isinstance(manifest, dict):
        raise OverlayError("manifest JSON must be an object")

    if manifest.get("schema_version") != SCHEMA_VERSION:
        raise OverlayError(f"unsupported manifest schema_version: {manifest.get('schema_version')!r}")
    if manifest.get("volume_uuid") != PROJECT_VOLUME_UUID:
        raise OverlayError(f"unexpected volume_uuid: {manifest.get('volume_uuid')!r}")

    recorded_sha = manifest.get("manifest_sha256")
    body = {k: v for k, v in manifest.items() if k != "manifest_sha256"}
    actual_manifest_sha = _sha256_hex(_canonical_json(body))
    if recorded_sha != actual_manifest_sha:
        raise OverlayError(
            f"manifest_sha256 mismatch: recorded={recorded_sha} actual={actual_manifest_sha}"
        )

    manifest_pagesize = manifest.get("pagesize")
    expected_shift = validate_pagesize(manifest_pagesize)  # type: ignore[arg-type]
    if manifest.get("page_shift") != expected_shift:
        raise OverlayError(
            f"page_shift mismatch: recorded {manifest.get('page_shift')!r}, expected {expected_shift}"
        )
    if pagesize is not None and pagesize != manifest_pagesize:
        raise OverlayError(
            f"pagesize mismatch: requested {pagesize}, manifest specifies {manifest_pagesize}"
        )
    expected_pagesize = int(manifest_pagesize)  # type: ignore[arg-type]

    actual_archive_sha = _sha256_hex(archive_bytes)
    if manifest.get("archive_sha256") != actual_archive_sha:
        raise OverlayError(
            f"archive_sha256 mismatch: recorded={manifest.get('archive_sha256')} actual={actual_archive_sha}"
        )

    expected_entries = manifest.get("entries")
    if not isinstance(expected_entries, list):
        raise OverlayError("manifest 'entries' must be a list")
    expected_by_path: dict[str, dict[str, object]] = {}
    for item in expected_entries:
        rel = normalize_rel_path(item.get("path"), label="manifest.entry.path")
        if rel in expected_by_path:
            raise OverlayError(f"duplicate manifest entry path: {rel}")
        expected_by_path[rel] = item

    mounts = validate_mounts(manifest.get("mounts", []), expected_by_path.keys())
    expected_mounts_bytes = format_project_mounts(mounts)
    if manifest.get("project_mounts_sha256") != _sha256_hex(expected_mounts_bytes):
        raise OverlayError("project_mounts_sha256 mismatch")

    seen_members: set[str] = set()
    parsed_slices: list[MachOSliceRecord] = []
    with tarfile.open(fileobj=io.BytesIO(archive_bytes), mode="r:") as tar:
        for member in tar.getmembers():
            name = member.name
            if name in seen_members:
                raise OverlayError(f"duplicate archive member: {name}")
            seen_members.add(name)
            if name == PROJECT_MOUNTS_FILE:
                if not member.isfile():
                    raise OverlayError(f"{PROJECT_MOUNTS_FILE} must be a regular file")
                stream = tar.extractfile(member)
                assert stream is not None
                actual_mounts = stream.read()
                if actual_mounts != expected_mounts_bytes:
                    raise OverlayError(f"{PROJECT_MOUNTS_FILE} content mismatch")
                continue

            rel = normalize_rel_path(name, label="archive member")
            spec = expected_by_path.get(rel)
            if spec is None:
                raise OverlayError(f"unlisted member in archive: {rel}")
            if member.uid != spec["uid"] or member.gid != spec["gid"]:
                raise OverlayError(f"owner mismatch for {rel}")
            if f"{stat.S_IMODE(member.mode):04o}" != spec["mode"]:
                raise OverlayError(f"mode mismatch for {rel}")
            if spec["kind"] == "symlink":
                if not member.issym():
                    raise OverlayError(f"expected symlink at {rel}")
                if validate_symlink_target(member.linkname, rel) != spec["link_target"]:
                    raise OverlayError(f"symlink target mismatch at {rel}")
            elif spec["kind"] == "file":
                if not member.isfile():
                    raise OverlayError(f"expected regular file at {rel}")
                stream = tar.extractfile(member)
                assert stream is not None
                payload = stream.read()
                if len(payload) != spec["size"] or _sha256_hex(payload) != spec["sha256"]:
                    raise OverlayError(f"content mismatch at {rel}")
                parsed_slices.extend(
                    parse_macho_bytes(payload, path=rel, expected_pagesize=expected_pagesize)
                )
            else:
                raise OverlayError(f"unsupported manifest entry kind {spec['kind']!r} at {rel}")

    if PROJECT_MOUNTS_FILE not in seen_members:
        raise OverlayError(f"archive missing {PROJECT_MOUNTS_FILE}")
    missing_members = set(expected_by_path) - seen_members
    if missing_members:
        raise OverlayError("archive missing manifest entries: " + ", ".join(sorted(missing_members)))

    for raw_marker in manifest.get("required_markers", []):
        marker = normalize_rel_path(raw_marker, label="required_marker")
        spec = expected_by_path.get(marker)
        if spec is None or spec.get("kind") != "file":
            raise OverlayError(f"missing required marker regular file: {marker}")

    parsed_slices.sort(key=lambda r: (r.path.encode("utf-8"), r.slice_index))
    expected_slices = manifest.get("macho_slices")
    if [s.to_dict() for s in parsed_slices] != expected_slices:
        raise OverlayError("archive Mach-O slice inventory differs from manifest")

    if trustcache_path is not None:
        tc_bytes = trustcache_path.read_bytes()
        if _sha256_hex(tc_bytes) != manifest.get("trustcache_sha256"):
            raise OverlayError("trustcache_sha256 mismatch")
        verify_trustcache_coverage(parsed_slices, tc_bytes)

    return {
        "status": "PASS",
        "runtime_status": PROTOTYPE_RUNTIME_STATUS,
        "archive_sha256": actual_archive_sha,
        "manifest_sha256": actual_manifest_sha,
        "pagesize": expected_pagesize,
        "entries": len(expected_by_path),
        "macho_slices": len(parsed_slices),
        "mounts": list(mounts),
    }


def _project_inventory_records(slices: Iterable[MachOSliceRecord]) -> tuple[dict[str, object], ...]:
    return tuple(
        {
            "path": PROJECT_INVENTORY_PREFIX + rec.path,
            "cpu": rec.cpu,
            "subtype": rec.subtype,
            "filetype": rec.filetype,
            "hash_type": rec.hash_type,
            "cdhash": rec.cdhash,
        }
        for rec in slices
    )


def _assert_image_constants_aligned(build_volumes: object, packed_ramdisk: object) -> None:
    vol_uuid = build_volumes.UUID.get("Project")  # type: ignore[attr-defined]
    if vol_uuid != PROJECT_VOLUME_UUID:
        raise OverlayError(
            f"image/build_volumes.py Project UUID {vol_uuid!r} != {PROJECT_VOLUME_UUID!r}"
        )
    if build_volumes.MOUNTS != PROJECT_MOUNTS_FILE:  # type: ignore[attr-defined]
        raise OverlayError(
            f"image/build_volumes.py MOUNTS {build_volumes.MOUNTS!r} != {PROJECT_MOUNTS_FILE!r}"  # type: ignore[attr-defined]
        )
    if packed_ramdisk.MAX_INPUT != MAX_RAMDISK_FIELD_BYTES:  # type: ignore[attr-defined]
        raise OverlayError(
            f"image/packed_ramdisk.py MAX_INPUT {packed_ramdisk.MAX_INPUT} != {MAX_RAMDISK_FIELD_BYTES}"  # type: ignore[attr-defined]
        )


def _default_apfs_builder(
    request: ApfsBuildRequest,
    *,
    release: str | None = None,
    kernel: Path | None = None,
) -> None:
    """Invoke the repository's real macOS (apfs_macos.py) or Linux KVM (build_volumes.py) APFS builder."""
    probe = detect_dbdisk_backend()
    if not probe["available"]:
        missing = ", ".join(str(item) for item in probe["missing_tools"])  # type: ignore[union-attr]
        raise OverlayError(
            f"missing APFS build prerequisite(s) on {probe['platform']}: {missing}; "
            "real DBRDISK1(APFS) creation requires macOS (hdiutil/newfs_apfs/mount_apfs/fsck_apfs/diskutil) "
            "or Linux KVM APFS toolchain (image/build_volumes.py:project()); "
            "pass --dry-run to validate contracts offline"
        )
    if request.volume_uuid != PROJECT_VOLUME_UUID:
        raise OverlayError(
            f"volume_uuid {request.volume_uuid!r} does not match kernel constant {PROJECT_VOLUME_UUID}"
        )
    build_volumes = _import_image_module("build_volumes")
    build_volumes.project_mounts(request.recipe)
    build_volumes.empty(request.output_disk, request.size_mib << 20)
    if sys.platform == "darwin":
        apfs_macos = _import_image_module("apfs_macos")
        apfs_macos.format_volume(request.output_disk, request.volume_label, request.volume_uuid)
        apfs_macos.stage_project(
            request.output_disk, request.overlay_tar, PROJECT_MOUNTS_FILE, request.log_path
        )
        return
    if sys.platform == "linux":
        apfs_vm = _import_image_module("apfs_vm")
        work = request.log_path.parent
        tools = apfs_vm.Tools(work, release, kernel)
        apfs_vm.run(
            [tools.mkapfs(), "-L", request.volume_label, "-u", request.volume_uuid, request.output_disk]
        )
        with tempfile.TemporaryDirectory(dir=work) as tmpdir:
            build_volumes.project(tools, request.output_disk, Path(tmpdir), request.recipe)
        return
    raise OverlayError(f"unsupported platform for real APFS volume creation: {sys.platform}")


def _verify_raw_apfs_container(disk: Path, expected_uuid: str, packed_ramdisk: object) -> None:
    """Confirm disk is a page-aligned raw APFS container (NXSB) whose APSB UUID matches expected_uuid."""
    apfs_macos = _import_image_module("apfs_macos")
    page = int(packed_ramdisk.PAGE)  # type: ignore[attr-defined]
    logical = disk.stat().st_size
    if logical < page * 2 or logical % page != 0:
        raise OverlayError(
            f"{disk}: raw APFS image size ({logical} bytes) must be at least {page * 2} and {page}-byte aligned"
        )
    expected_raw_uuid = uuid.UUID(expected_uuid).bytes
    matched_apsb = 0
    with disk.open("rb") as stream:
        block0 = stream.read(page)
        if len(block0) != page or block0[32:36] != b"NXSB":
            raise OverlayError(f"{disk}: expected raw APFS container superblock (NXSB) at offset 32")
        if apfs_macos.fletcher64(block0) != block0[:8]:
            raise OverlayError(f"{disk}: APFS container superblock (NXSB) Fletcher-64 checksum mismatch")
        fd = stream.fileno()
        ranges = list(packed_ramdisk.data_ranges(stream, logical))  # type: ignore[attr-defined]
        if not ranges:
            ranges = [(0, logical)]
        for start, end in ranges:
            block_off = (start // page) * page
            while block_off < end:
                raw = os.pread(fd, page, block_off)
                if len(raw) == page and raw[32:36] == b"APSB" and apfs_macos.fletcher64(raw) == raw[:8]:
                    actual_raw_uuid = raw[0xF0:0x100]
                    if actual_raw_uuid != expected_raw_uuid:
                        actual_str = str(uuid.UUID(bytes=actual_raw_uuid)).upper()
                        raise OverlayError(
                            f"{disk}: APSB volume UUID {actual_str} does not match expected {expected_uuid}"
                        )
                    matched_apsb += 1
                block_off += page
    if matched_apsb < 1:
        raise OverlayError(
            f"{disk}: no valid APFS volume superblock (APSB) with UUID {expected_uuid} found"
        )


def _collect_overlay_dir_entries(
    overlay_dir: Path,
    *,
    pagesize: int,
    signer: SignerCallback | None = None,
) -> tuple[list[OverlayEntry], tuple[str, ...] | None]:
    """Walk a validated overlay directory without following symlinks and return (entries, existing_mounts)."""
    root = Path(overlay_dir)
    root_st = root.lstat()
    if stat.S_ISLNK(root_st.st_mode) or not stat.S_ISDIR(root_st.st_mode):
        raise OverlayError(f"{root}: overlay directory must be a real directory (not a symlink)")

    entries_by_path: dict[str, OverlayEntry] = {}
    existing_mounts: tuple[str, ...] | None = None
    stack: list[tuple[Path, str]] = [(root, "")]
    while stack:
        current, prefix = stack.pop()
        with os.scandir(current) as it:
            children = sorted(it, key=lambda e: os.fsencode(e.name))
        for child in children:
            rel = f"{prefix}/{child.name}" if prefix else child.name
            child_path = Path(child.path)
            st = child_path.lstat()
            if rel == PROJECT_MOUNTS_FILE:
                existing_mounts = validate_project_mounts_file(child_path)
                continue
            rel = normalize_rel_path(rel, label="overlay entry")
            if rel in entries_by_path:
                raise OverlayError(f"duplicate overlay target path: {rel}")
            if stat.S_ISDIR(st.st_mode):
                stack.append((child_path, rel))
            elif stat.S_ISLNK(st.st_mode):
                target = validate_symlink_target(os.readlink(child_path), rel)
                entries_by_path[rel] = OverlayEntry(
                    path=rel,
                    kind="symlink",
                    mode=stat.S_IMODE(st.st_mode),
                    uid=st.st_uid,
                    gid=st.st_gid,
                    size=0,
                    sha256=None,
                    link_target=target,
                    data=None,
                )
            elif stat.S_ISREG(st.st_mode):
                data = child_path.read_bytes()
                if signer is not None and parse_macho_looks_like_binary(data):
                    data = signer(rel, data, pagesize)
                entries_by_path[rel] = OverlayEntry(
                    path=rel,
                    kind="file",
                    mode=stat.S_IMODE(st.st_mode),
                    uid=st.st_uid,
                    gid=st.st_gid,
                    size=len(data),
                    sha256=_sha256_hex(data),
                    link_target=None,
                    data=data,
                )
            else:
                raise OverlayError(f"{rel}: unsupported special file in overlay directory")

    if not entries_by_path:
        raise OverlayError(f"{root}: overlay directory contains no files or symlinks")
    ordered_entries = [entries_by_path[p] for p in sorted(entries_by_path, key=lambda s: s.encode("utf-8"))]
    return ordered_entries, existing_mounts


def _stage_entries_to_dir(
    staged_dir: Path,
    entries: Iterable[OverlayEntry],
    mounts_bytes: bytes,
) -> tuple[Path, list[dict[str, object]]]:
    """Materialize validated entries and /.project-mounts inside staged_dir and build build_volumes recipe files."""
    recipe_files: list[dict[str, object]] = []
    mounts_path = staged_dir / PROJECT_MOUNTS_FILE
    mounts_path.write_bytes(mounts_bytes)
    os.chmod(mounts_path, 0o644)
    for entry in sorted(entries, key=lambda e: e.path.encode("utf-8")):
        dest = staged_dir / entry.path
        dest.parent.mkdir(parents=True, exist_ok=True)
        if entry.kind == "symlink":
            if dest.exists() or dest.is_symlink():
                dest.unlink()
            os.symlink(entry.link_target or "", dest)
            recipe_files.append(
                {
                    "volume": "Project",
                    "path": entry.path,
                    "link": entry.link_target or "",
                    "uid": entry.uid,
                    "gid": entry.gid,
                    "mode": entry.mode,
                }
            )
        else:
            payload = entry.data if entry.data is not None else b""
            dest.write_bytes(payload)
            os.chmod(dest, entry.mode)
            recipe_files.append(
                {
                    "volume": "Project",
                    "path": entry.path,
                    "source": entry.path,
                    "uid": entry.uid,
                    "gid": entry.gid,
                    "mode": entry.mode,
                }
            )
    return mounts_path, recipe_files


def _validate_data_seed(data_seed_path: Path, packed_ramdisk: object) -> tuple[int, str]:
    """Read and verify data_seed is a single valid DBRDISK1 image without modifying it."""
    if not data_seed_path.is_file():
        raise OverlayError(f"data_seed not found or not a regular file: {data_seed_path}")
    seed_bytes = data_seed_path.read_bytes()
    seed_sha = _sha256_hex(seed_bytes)
    try:
        parts = packed_ramdisk.split(seed_bytes)  # type: ignore[attr-defined]
    except ValueError as exc:
        raise OverlayError(f"{data_seed_path}: invalid DBRDISK1 Data seed: {exc}") from exc
    if len(parts) != 1:
        raise OverlayError(
            f"{data_seed_path}: expected exactly 1 DBRDISK1 image in --data-seed, got {len(parts)}"
        )
    if len(seed_bytes) > MAX_RAMDISK_FIELD_BYTES:
        raise OverlayError(
            f"{data_seed_path}: Data seed ({len(seed_bytes)} bytes) exceeds {MAX_RAMDISK_FIELD_BYTES}-byte bound"
        )
    return len(seed_bytes), seed_sha


def _build_project_trustcache(
    slices: list[MachOSliceRecord],
    project_records: tuple[dict[str, object], ...],
    *,
    trustcache_blob: bytes | None,
    base_trustcache_blob: bytes | None,
    trust_gate: object,
) -> bytes:
    if trustcache_blob is not None and base_trustcache_blob is not None:
        raise OverlayError("trustcache_blob and base_trustcache_blob are mutually exclusive")
    if trustcache_blob is not None:
        try:
            trust_gate.trusted(trustcache_blob)  # type: ignore[attr-defined]
        except (ValueError, struct.error) as exc:
            raise OverlayError(f"invalid v2 trustcache: {exc}") from exc
        verify_trustcache_coverage(slices, trustcache_blob)
        return trustcache_blob
    if base_trustcache_blob is not None:
        try:
            tc_bytes = trust_gate.make_trust(list(project_records), base_trustcache_blob)  # type: ignore[attr-defined]
        except (ValueError, struct.error) as exc:
            raise OverlayError(f"failed to build v2 trustcache via image/trust_gate.py: {exc}") from exc
    else:
        tc_bytes = build_trustcache(slices)
    try:
        trust_gate.trusted(tc_bytes)  # type: ignore[attr-defined]
    except (ValueError, struct.error) as exc:
        raise OverlayError(f"generated trustcache failed image/trust_gate.py parsing: {exc}") from exc
    verify_trustcache_coverage(slices, tc_bytes)
    return tc_bytes


def _pack_entries_dbdisk(
    entries: list[OverlayEntry],
    mounts: Iterable[object],
    markers: Iterable[object],
    *,
    pagesize: int = 4096,
    build_id: str = "unversioned",
    base_trustcache_blob: bytes | None = None,
    trustcache_blob: bytes | None = None,
    data_seed_path: Path | None = None,
    size_mib: int | None = None,
    apfs_builder: ApfsBuilderCallback | None = None,
    dry_run: bool = False,
    release: str | None = None,
    kernel: Path | None = None,
    log_path: Path | None = None,
    source_dir_for_mounts_write: Path | None = None,
) -> ProjectDbdiskResult:
    page_shift = validate_pagesize(pagesize)
    if not build_id or "\x00" in build_id:
        raise OverlayError("invalid build_id")

    build_volumes = _import_image_module("build_volumes")
    packed_ramdisk = _import_image_module("packed_ramdisk")
    trust_gate = _import_image_module("trust_gate")
    _assert_image_constants_aligned(build_volumes, packed_ramdisk)

    ordered_entries = sorted(entries, key=lambda e: e.path.encode("utf-8"))
    all_paths = [e.path for e in ordered_entries]
    entries_by_path = {e.path: e for e in ordered_entries}

    validated_mounts = validate_mounts(mounts, all_paths)
    mounts_bytes = render_project_mounts(validated_mounts, entry_paths=all_paths)
    validate_project_mounts_bytes(mounts_bytes)

    validated_markers: list[str] = []
    seen_markers: set[str] = set()
    for raw_marker in markers:
        marker = normalize_rel_path(raw_marker, label="required_marker")
        if marker in seen_markers:
            raise OverlayError(f"duplicate required_marker: {marker}")
        seen_markers.add(marker)
        entry = entries_by_path.get(marker)
        if entry is None or entry.kind != "file":
            raise OverlayError(f"missing required marker regular file: {marker}")
        validated_markers.append(marker)
    ordered_markers = tuple(sorted(validated_markers, key=lambda s: s.encode("utf-8")))

    slices: list[MachOSliceRecord] = []
    for entry in ordered_entries:
        if entry.kind == "file" and entry.data is not None:
            slices.extend(
                parse_macho_bytes(entry.data, path=entry.path, expected_pagesize=pagesize)
            )
    slices.sort(key=lambda r: (r.path.encode("utf-8"), r.slice_index))
    project_records = _project_inventory_records(slices)

    effective_trustcache = _build_project_trustcache(
        slices,
        project_records,
        trustcache_blob=trustcache_blob,
        base_trustcache_blob=base_trustcache_blob,
        trust_gate=trust_gate,
    )

    seed_len: int | None = None
    seed_sha_before: str | None = None
    if data_seed_path is not None:
        seed_len, seed_sha_before = _validate_data_seed(Path(data_seed_path), packed_ramdisk)

    raw_content_bytes = sum(e.size for e in ordered_entries if e.kind == "file")
    if size_mib is None:
        effective_size_mib = max(64, (raw_content_bytes * 4 // 3 >> 20) + 32)
    else:
        effective_size_mib = _parse_int_field(size_mib, label="size_mib", minimum=1)

    archive_bytes = write_deterministic_tar(ordered_entries, validated_mounts)
    host_probe = detect_dbdisk_backend()

    dbdisk_bytes: bytes | None = None
    dbdisk_sha: str | None = None
    packed_metadata: dict[str, object] | None = None
    seed_unchanged: bool | None = None
    combined_bytes: int | None = None
    remaining_bytes: int | None = None

    if dry_run:
        runtime_status = PROTOTYPE_RUNTIME_STATUS
        apfs_backend_name: str | None = (
            "injected-callback" if apfs_builder is not None else host_probe["backend"]  # type: ignore[assignment]
        )
    else:
        if apfs_builder is None and not host_probe["available"]:
            missing = ", ".join(str(item) for item in host_probe["missing_tools"])  # type: ignore[union-attr]
            raise OverlayError(
                f"missing APFS build prerequisite(s) on {host_probe['platform']}: {missing}; "
                "real DBRDISK1(APFS) creation requires macOS (hdiutil/newfs_apfs/mount_apfs/fsck_apfs/diskutil) "
                "or Linux KVM APFS toolchain (image/build_volumes.py:project()); "
                "pass --dry-run to validate contracts offline"
            )
        runtime_status = (
            SYNTHETIC_DBRDISK_RUNTIME_STATUS if apfs_builder is not None else REAL_DBRDISK_RUNTIME_STATUS
        )
        apfs_backend_name = (
            "injected-callback" if apfs_builder is not None else str(host_probe["backend"])
        )
        with tempfile.TemporaryDirectory(prefix="muyu-project-dbdisk-") as tmp:
            work = Path(tmp)
            staged_dir = work / "staged"
            staged_dir.mkdir()
            mounts_path, recipe_files = _stage_entries_to_dir(staged_dir, ordered_entries, mounts_bytes)
            validate_project_mounts_file(mounts_path)
            overlay_tar_path = work / "overlay.tar"
            overlay_tar_path.write_bytes(archive_bytes)
            recipe: dict[str, object] = {
                "base": staged_dir,
                "project_mounts": list(validated_mounts),
                "file": recipe_files,
            }
            build_volumes.project_mounts(recipe)
            raw_disk_path = work / "project.img"
            effective_log = Path(log_path) if log_path is not None else (work / "Project.log")
            request = ApfsBuildRequest(
                overlay_dir=staged_dir,
                overlay_tar=overlay_tar_path,
                mounts_file=mounts_path,
                output_disk=raw_disk_path,
                volume_label="Project",
                volume_uuid=PROJECT_VOLUME_UUID,
                size_mib=effective_size_mib,
                log_path=effective_log,
                mounts=validated_mounts,
                recipe=recipe,
            )
            if apfs_builder is not None:
                apfs_builder(request)
            else:
                _default_apfs_builder(request, release=release, kernel=kernel)
            if not raw_disk_path.is_file():
                raise OverlayError(f"APFS builder did not produce raw disk image: {raw_disk_path}")
            _verify_raw_apfs_container(raw_disk_path, PROJECT_VOLUME_UUID, packed_ramdisk)
            packed_path = work / "scratch-project.img"
            try:
                packed_metadata = packed_ramdisk.pack(raw_disk_path, packed_path)
            except ValueError as exc:
                raise OverlayError(f"packed_ramdisk.pack() failed: {exc}") from exc
            dbdisk_bytes = packed_path.read_bytes()
            dbdisk_parts = packed_ramdisk.split(dbdisk_bytes)
            if len(dbdisk_parts) != 1:
                raise OverlayError(
                    f"expected exactly 1 DBRDISK1 image from packed_ramdisk.pack(), got {len(dbdisk_parts)}"
                )
            dbdisk_sha = _sha256_hex(dbdisk_bytes)
            if data_seed_path is not None and seed_len is not None and seed_sha_before is not None:
                seed_sha_after = _sha256_hex(Path(data_seed_path).read_bytes())
                if seed_sha_after != seed_sha_before:
                    raise OverlayError(
                        f"{data_seed_path}: Data seed SHA-256 changed during project packing"
                    )
                seed_unchanged = True
                combined_bytes = seed_len + len(dbdisk_bytes)
                if combined_bytes > MAX_RAMDISK_FIELD_BYTES:
                    raise OverlayError(
                        f"Data seed ({seed_len} bytes) + project DBRDISK1 ({len(dbdisk_bytes)} bytes) "
                        f"= {combined_bytes} bytes exceeds 256 MiB ({MAX_RAMDISK_FIELD_BYTES} bytes) "
                        "RAM disk field limit"
                    )
                remaining_bytes = MAX_RAMDISK_FIELD_BYTES - combined_bytes
        if source_dir_for_mounts_write is not None:
            target_mounts = source_dir_for_mounts_write / PROJECT_MOUNTS_FILE
            with tempfile.NamedTemporaryFile(dir=source_dir_for_mounts_write, delete=False) as tf:
                staged_mounts = Path(tf.name)
                try:
                    tf.write(mounts_bytes)
                    tf.close()
                    os.chmod(staged_mounts, 0o644)
                    staged_mounts.replace(target_mounts)
                finally:
                    staged_mounts.unlink(missing_ok=True)
            validate_project_mounts_file(target_mounts)

    manifest_body: dict[str, object] = {
        "schema_version": SCHEMA_VERSION,
        "build_id": build_id,
        "volume_uuid": PROJECT_VOLUME_UUID,
        "pagesize": pagesize,
        "page_shift": page_shift,
        "mounts": list(validated_mounts),
        "required_markers": list(ordered_markers),
        "entries": [entry.to_dict() for entry in ordered_entries],
        "macho_slices": [rec.to_dict() for rec in slices],
        "project_mounts_sha256": _sha256_hex(mounts_bytes),
        "trustcache_sha256": _sha256_hex(effective_trustcache),
        "archive_format": DBRDISK_BACKEND_FORMAT if not dry_run else PROTOTYPE_ARCHIVE_FORMAT,
        "archive_sha256": _sha256_hex(archive_bytes),
        "dbdisk_bytes": len(dbdisk_bytes) if dbdisk_bytes is not None else None,
        "dbdisk_logical_bytes": packed_metadata["bytes"] if packed_metadata else None,
        "dbdisk_sha256": dbdisk_sha,
        "runtime_status": runtime_status,
    }
    manifest_sha = _sha256_hex(_canonical_json(manifest_body))
    full_manifest = dict(manifest_body, manifest_sha256=manifest_sha)
    manifest_bytes = _canonical_json(full_manifest)

    budget: dict[str, object] = {
        "schema_version": SCHEMA_VERSION,
        "status": "DRY-RUN" if dry_run else "OK",
        "runtime_status": runtime_status,
        "volume_uuid": PROJECT_VOLUME_UUID,
        "mounts_file": PROJECT_MOUNTS_FILE,
        "mounts": list(validated_mounts),
        "project_mounts_bytes": len(mounts_bytes),
        "project_mounts_limit_bytes": MAX_PROJECT_MOUNTS_BYTES,
        "kernel_project_list_bytes": KERNEL_PROJECT_LIST_BYTES,
        "kernel_max_readable_mounts_bytes": MAX_KERNEL_READABLE_MOUNTS_BYTES,
        "pagesize": pagesize,
        "entries": len(ordered_entries),
        "macho_slices": len(slices),
        "raw_content_bytes": raw_content_bytes,
        "apfs_volume_size_mib": effective_size_mib,
        "apfs_backend": apfs_backend_name,
        "host_apfs_available": bool(host_probe["available"]),
        "host_missing_tools": list(host_probe["missing_tools"]),  # type: ignore[arg-type]
        "dbdisk_bytes": len(dbdisk_bytes) if dbdisk_bytes is not None else None,
        "dbdisk_logical_bytes": packed_metadata["bytes"] if packed_metadata else None,
        "dbdisk_sha256": dbdisk_sha,
        "data_seed_bytes": seed_len,
        "data_seed_sha256": seed_sha_before,
        "data_seed_unchanged": seed_unchanged,
        "combined_ramdisk_bytes": combined_bytes,
        "max_ramdisk_field_bytes": MAX_RAMDISK_FIELD_BYTES,
        "remaining_ramdisk_bytes": remaining_bytes,
        "archive_sha256": str(manifest_body["archive_sha256"]),
        "trustcache_bytes": len(effective_trustcache),
        "trustcache_sha256": str(manifest_body["trustcache_sha256"]),
        "manifest_sha256": manifest_sha,
        "project_inventory_records": list(project_records),
    }
    budget_bytes = _canonical_json(budget)

    return ProjectDbdiskResult(
        manifest=full_manifest,
        manifest_bytes=manifest_bytes,
        manifest_sha256=manifest_sha,
        archive_bytes=archive_bytes,
        archive_sha256=str(manifest_body["archive_sha256"]),
        trustcache_bytes=effective_trustcache,
        trustcache_sha256=str(manifest_body["trustcache_sha256"]),
        dbdisk_bytes=dbdisk_bytes,
        dbdisk_sha256=dbdisk_sha,
        budget=budget,
        budget_bytes=budget_bytes,
        slices=tuple(slices),
        mounts=validated_mounts,
        project_inventory_records=project_records,
    )


def pack_project_dbdisk(
    overlay_dir: Path,
    *,
    mounts: Iterable[object] | None = None,
    required_markers: Iterable[object] = (),
    pagesize: int = 4096,
    build_id: str = "unversioned",
    base_trustcache_blob: bytes | None = None,
    trustcache_blob: bytes | None = None,
    data_seed_path: Path | None = None,
    size_mib: int | None = None,
    apfs_builder: ApfsBuilderCallback | None = None,
    dry_run: bool = False,
    signer: SignerCallback | None = None,
    release: str | None = None,
    kernel: Path | None = None,
    write_mounts_to_source: bool = False,
    log_path: Path | None = None,
) -> ProjectDbdiskResult:
    """Validate an overlay directory, write/check /.project-mounts, pack APFS into DBRDISK1, and emit v2 trustcache."""
    if signer is not None and dry_run:
        raise OverlayError("signer must not be used with dry_run")
    root = Path(overlay_dir)
    entries, existing_mounts = _collect_overlay_dir_entries(
        root, pagesize=pagesize, signer=signer
    )
    if mounts is None:
        if existing_mounts is None:
            raise OverlayError(
                f"{root}: missing {PROJECT_MOUNTS_FILE}; supply mounts explicitly or include {PROJECT_MOUNTS_FILE}"
            )
        effective_mounts: Iterable[object] = existing_mounts
    else:
        effective_mounts = list(mounts)
        if existing_mounts is not None:
            if render_project_mounts(existing_mounts) != render_project_mounts(effective_mounts):
                raise OverlayError(
                    f"{root / PROJECT_MOUNTS_FILE} disagrees with explicitly requested mounts"
                )
    return _pack_entries_dbdisk(
        entries,
        effective_mounts,
        required_markers,
        pagesize=pagesize,
        build_id=build_id,
        base_trustcache_blob=base_trustcache_blob,
        trustcache_blob=trustcache_blob,
        data_seed_path=data_seed_path,
        size_mib=size_mib,
        apfs_builder=apfs_builder,
        dry_run=dry_run,
        release=release,
        kernel=kernel,
        log_path=log_path,
        source_dir_for_mounts_write=(root if (write_mounts_to_source and not dry_run) else None),
    )


def build_daily_driver_overlay_manifest(
    artifact_root: Path | str,
    *,
    pagesize: int = DAILY_DRIVER_DEFAULT_PAGESIZE,
    build_id: str = "daily-driver-16k",
    extra_entries: Iterable[dict[str, object]] = (),
    extra_mounts: Iterable[str] = (),
) -> dict[str, object]:
    """Build a validated Project Overlay manifest for the daily-driver suite.

    All Mach-O components are required to be signed with ``pagesize`` (default 16384 for
    mixed16k). Target paths respect DISALLOWED_SHARED_DIRS: executables, LaunchAgents,
    LaunchDaemons, and AirPlay preferences stage under Library/Application Support/Muyu,
    while PianoMicNS.driver mounts directly under Library/Audio/Plug-Ins/HAL and
    PianoVideoService.bundle union-mounts under System/Library/Video/Plug-Ins.
    """
    validate_pagesize(pagesize)
    root = Path(artifact_root)
    entries: list[dict[str, object]] = []
    runtime_links: dict[str, str] = {}
    for spec in DAILY_DRIVER_SUITE_SPECS:
        for item in spec["entries"]:  # type: ignore[union-attr]
            rel_artifact = str(item["artifact"])
            target = normalize_rel_path(str(item["target"]), label="daily-driver target")
            entry: dict[str, object] = {
                "path": target,
                "source": str(root / rel_artifact),
                "mode": str(item["mode"]),
                "component": str(spec["name"]),
            }
            item_signed = item.get("signed_macho")
            is_signed_macho = (
                bool(item_signed)
                if item_signed is not None
                else bool(spec.get("signed_macho") and str(item["mode"]) == "0755")
            )
            if is_signed_macho:
                entry["codesign_pagesize"] = pagesize
            entries.append(entry)
            if "runtime_link" in item:
                link_dest = str(item["runtime_link_target"]) if "runtime_link_target" in item else "/" + target
                runtime_links[str(item["runtime_link"])] = link_dest
    for extra in extra_entries:
        entries.append(dict(extra))
    mounts = list(DAILY_DRIVER_MOUNTS)
    for m in extra_mounts:
        if m not in mounts:
            mounts.append(m)
    entry_paths = [str(e["path"]) for e in entries]
    ordered_mounts = list(validate_mounts(mounts, entry_paths))
    return {
        "schema_version": SCHEMA_VERSION,
        "volume_uuid": PROJECT_VOLUME_UUID,
        "build_id": build_id,
        "pagesize": pagesize,
        "mounts": ordered_mounts,
        "entries": sorted(entries, key=lambda e: str(e["path"]).encode("utf-8")),
        "runtime_links": runtime_links,
        "components": [str(s["name"]) for s in DAILY_DRIVER_SUITE_SPECS],
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--manifest", type=Path, help="Input overlay manifest (JSON or TOML)")
    mode.add_argument("--source-dir", type=Path, help="Validated overlay directory for --backend dbrdisk")
    mode.add_argument("--verify", type=Path, help="Verify an existing deterministic overlay archive")
    mode.add_argument("--probe-tools", action="store_true", help="Report available host APFS/sign tools")
    mode.add_argument(
        "--emit-daily-driver-manifest",
        type=Path,
        metavar="ARTIFACT_ROOT",
        help="Emit validated 16K daily-driver Project Overlay manifest JSON for userland/*",
    )

    parser.add_argument("--expected-manifest", type=Path, help="Canonical manifest JSON for --verify")
    parser.add_argument("--source-root", type=Path, help="Optional root directory bounding source paths")
    parser.add_argument("--mounts", action="append", default=None, help="Project mount directory (repeatable for --source-dir)")
    parser.add_argument("--required-marker", action="append", default=[], help="Required regular marker file (repeatable)")
    parser.add_argument("--build-id", default="unversioned", help="Build identifier for --source-dir")
    parser.add_argument("--pagesize", type=int, choices=(4096, 16384), help="Enforced signing page size")
    parser.add_argument("--trustcache", type=Path, help="Existing v2 trustcache to verify coverage against")
    parser.add_argument("--base-trustcache", type=Path, help="Base v2 trustcache to stack generated layer onto")
    parser.add_argument("--data-seed", type=Path, help="Existing DBRDISK1 Data seed to verify combined 256 MiB budget")
    parser.add_argument("--size-mib", type=int, help="Explicit APFS container size in MiB for --backend dbrdisk")
    parser.add_argument("--guest-release", help="Installed Linux guest kernel release for build_volumes.py")
    parser.add_argument("--guest-kernel", type=Path, help="Readable Linux guest kernel image for build_volumes.py")
    parser.add_argument("--out-archive", type=Path, help="Write deterministic tar archive")
    parser.add_argument("--out-manifest", type=Path, help="Write canonical manifest JSON")
    parser.add_argument("--out-trustcache", type=Path, help="Write generated v2 trustcache")
    parser.add_argument("--out-dbdisk", type=Path, help="Write packed DBRDISK1(APFS) project image (--backend dbrdisk)")
    parser.add_argument("--out-budget", type=Path, help="Write DBRDISK1 budget and inventory summary JSON (--backend dbrdisk)")
    parser.add_argument("--backend", choices=("tar", "apfs", "dbrdisk"), default="tar", help="Packaging backend")
    parser.add_argument("--signer-cmd", nargs="+", metavar="ARG", help="External signer command template stub")
    parser.add_argument("--dry-run", action="store_true", help="Validate and print summary without writing files")
    args = parser.parse_args(argv)

    try:
        if args.probe_tools:
            print(json.dumps(detect_host_tools(), sort_keys=True, indent=2))
            return 0

        if args.emit_daily_driver_manifest is not None:
            dd_manifest = build_daily_driver_overlay_manifest(
                args.emit_daily_driver_manifest,
                pagesize=args.pagesize or DAILY_DRIVER_DEFAULT_PAGESIZE,
                build_id=args.build_id,
            )
            payload = _canonical_json(dd_manifest)
            if args.out_manifest is not None:
                args.out_manifest.parent.mkdir(parents=True, exist_ok=True)
                args.out_manifest.write_bytes(payload)
            else:
                sys.stdout.buffer.write(payload)
            return 0

        if args.verify is not None:
            if args.expected_manifest is None:
                parser.error("--verify requires --expected-manifest")
            report = verify_overlay_archive(
                args.verify,
                args.expected_manifest,
                trustcache_path=args.trustcache,
                pagesize=args.pagesize,
            )
            print(json.dumps(report, sort_keys=True, indent=2))
            return 0

        if args.dry_run and (
            args.out_archive
            or args.out_manifest
            or args.out_trustcache
            or args.out_dbdisk
            or args.out_budget
        ):
            parser.error("--dry-run must not be combined with --out-* output paths")
        if args.trustcache and args.base_trustcache:
            parser.error("--trustcache and --base-trustcache are mutually exclusive")
        if args.signer_cmd and args.dry_run:
            parser.error("--signer-cmd must not be used with --dry-run")
        if args.backend != "dbrdisk" and (args.out_dbdisk or args.out_budget or args.data_seed):
            parser.error("--out-dbdisk, --out-budget, and --data-seed require --backend dbrdisk")
        if args.source_dir is not None and args.backend != "dbrdisk":
            parser.error("--source-dir requires --backend dbrdisk")

        signer = make_subprocess_signer(args.signer_cmd) if args.signer_cmd else None
        trustcache_blob = args.trustcache.read_bytes() if args.trustcache else None
        base_trustcache_blob = args.base_trustcache.read_bytes() if args.base_trustcache else None

        if args.backend == "dbrdisk":
            if args.source_dir is not None:
                result = pack_project_dbdisk(
                    args.source_dir,
                    mounts=args.mounts,
                    required_markers=args.required_marker,
                    pagesize=args.pagesize or 4096,
                    build_id=args.build_id,
                    base_trustcache_blob=base_trustcache_blob,
                    trustcache_blob=trustcache_blob,
                    data_seed_path=args.data_seed,
                    size_mib=args.size_mib,
                    dry_run=args.dry_run,
                    signer=signer,
                    release=args.guest_release,
                    kernel=args.guest_kernel,
                )
            else:
                manifest = load_manifest(args.manifest)
                schema = manifest.get("schema_version", SCHEMA_VERSION)
                if schema != SCHEMA_VERSION or isinstance(schema, bool):
                    raise OverlayError(
                        f"unsupported schema_version {schema!r}; expected {SCHEMA_VERSION}"
                    )
                manifest_pagesize = manifest.get("pagesize")
                if (
                    manifest_pagesize is not None
                    and args.pagesize is not None
                    and manifest_pagesize != args.pagesize
                ):
                    raise OverlayError(
                        f"pagesize mismatch: CLI requested {args.pagesize}, "
                        f"manifest specifies {manifest_pagesize}"
                    )
                effective_pagesize = (
                    args.pagesize
                    if args.pagesize is not None
                    else (manifest_pagesize if manifest_pagesize is not None else 4096)
                )
                volume_uuid = manifest.get("volume_uuid", PROJECT_VOLUME_UUID)
                if volume_uuid != PROJECT_VOLUME_UUID:
                    raise OverlayError(
                        f"volume_uuid {volume_uuid!r} does not match kernel constant {PROJECT_VOLUME_UUID}"
                    )
                build_id = str(manifest.get("build_id", args.build_id))
                entries, mounts, markers = collect_entries(
                    manifest,
                    base_dir=args.manifest.resolve().parent,
                    source_root=args.source_root,
                    signer=signer,
                    pagesize=int(effective_pagesize),  # type: ignore[arg-type]
                )
                result = _pack_entries_dbdisk(
                    entries,
                    mounts,
                    markers,
                    pagesize=int(effective_pagesize),  # type: ignore[arg-type]
                    build_id=build_id,
                    base_trustcache_blob=base_trustcache_blob,
                    trustcache_blob=trustcache_blob,
                    data_seed_path=args.data_seed,
                    size_mib=args.size_mib,
                    dry_run=args.dry_run,
                    release=args.guest_release,
                    kernel=args.guest_kernel,
                )
            if not args.dry_run:
                if args.out_archive:
                    args.out_archive.parent.mkdir(parents=True, exist_ok=True)
                    args.out_archive.write_bytes(result.archive_bytes)
                if args.out_manifest:
                    args.out_manifest.parent.mkdir(parents=True, exist_ok=True)
                    args.out_manifest.write_bytes(result.manifest_bytes)
                if args.out_trustcache:
                    args.out_trustcache.parent.mkdir(parents=True, exist_ok=True)
                    args.out_trustcache.write_bytes(result.trustcache_bytes)
                if args.out_dbdisk and result.dbdisk_bytes is not None:
                    args.out_dbdisk.parent.mkdir(parents=True, exist_ok=True)
                    args.out_dbdisk.write_bytes(result.dbdisk_bytes)
                    args.out_dbdisk.chmod(0o600)
                if args.out_budget:
                    args.out_budget.parent.mkdir(parents=True, exist_ok=True)
                    args.out_budget.write_bytes(result.budget_bytes)
            summary = dict(result.budget)
            summary["backend"] = args.backend
            print(json.dumps(summary, sort_keys=True, indent=2))
            return 0

        manifest = load_manifest(args.manifest)
        result_tar = build_overlay(
            manifest,
            base_dir=args.manifest.resolve().parent,
            pagesize=args.pagesize,
            trustcache_blob=trustcache_blob,
            base_trustcache_blob=base_trustcache_blob,
            source_root=args.source_root,
            signer=signer,
            backend=args.backend,
        )
        if not args.dry_run:
            if args.out_archive:
                args.out_archive.parent.mkdir(parents=True, exist_ok=True)
                args.out_archive.write_bytes(result_tar.archive_bytes)
            if args.out_manifest:
                args.out_manifest.parent.mkdir(parents=True, exist_ok=True)
                args.out_manifest.write_bytes(result_tar.manifest_bytes)
            if args.out_trustcache:
                args.out_trustcache.parent.mkdir(parents=True, exist_ok=True)
                args.out_trustcache.write_bytes(result_tar.trustcache_bytes)

        summary = {
            "status": "DRY-RUN" if args.dry_run else "OK",
            "runtime_status": PROTOTYPE_RUNTIME_STATUS,
            "backend": args.backend,
            "pagesize": result_tar.manifest["pagesize"],
            "mounts": result_tar.manifest["mounts"],
            "entries": len(result_tar.manifest["entries"]),  # type: ignore[arg-type]
            "macho_slices": len(result_tar.slices),
            "archive_sha256": result_tar.archive_sha256,
            "manifest_sha256": result_tar.manifest_sha256,
            "trustcache_sha256": result_tar.trustcache_sha256,
        }
        print(json.dumps(summary, sort_keys=True, indent=2))
        return 0
    except (OverlayError, OSError, json.JSONDecodeError, tomllib.TOMLDecodeError, subprocess.CalledProcessError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
