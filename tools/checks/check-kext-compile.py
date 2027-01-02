#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Fast arm64e compile-only (-c) smoke check for modified kext driver sources."""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
import hashlib
import io
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tarfile
import time
import tomllib
from typing import Iterable, Sequence

ROOT = Path(__file__).resolve().parents[2]
DRIVER_EXTS = frozenset({".c", ".cpp", ".cc", ".cxx", ".h", ".hh", ".hpp", ".inc", ".s", ".S"})
HEADER_EXTS = frozenset({".h", ".hh", ".hpp", ".inc"})
SOURCE_EXTS = frozenset({".c", ".cpp", ".cc", ".cxx"})

COMMON_STAGED_HEADERS = (
    "drivers/common/smmu/Sm8750SmmuLock.h",
    "drivers/common/smmu/DramStage1.h",
    "drivers/common/log/LogLine.h",
    "drivers/soc/frametrace/FrameTrace.h",
    "drivers/soc/gpu/DisplayHold.h",
    "drivers/soc/gpu/GpuFrame.h",
    "drivers/common/include/SurfacePixels.h",
    "drivers/common/include/MuyuGpuUbwc.h",
    "drivers/common/include/MuyuConfig.h",
    "drivers/common/include/MuyuFrameDeadline.h",
)

RECIPE_CPP = "builder/out/x12377/build/xnu/native-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
RECIPE_C = "builder/out/x12377/build/xnu/native-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/bsd_init.o.json"
MAC_SDK_SUBDIR = "driver-inputs/MacOSX26.5.sdk"
IOMFB_ABI_HEADER = "native-kexts/include/IOMobileFramebufferABI.h"


@dataclass(frozen=True)
class KextSpec:
    name: str
    sources: tuple[str, ...]
    includes: tuple[str, ...]
    defines: tuple[str, ...] = ()
    extra_flags: tuple[str, ...] = ()
    match_prefixes: tuple[str, ...] = ()
    exclude_sources: tuple[str, ...] = ()
    spmi_tag: str = ""


# Mirrors tools/build-support/drivers.py for compile-only (-c) smoke checks.
# Generated firmware blob .c files (muyu_gpu_fw.c, TouchFirmware.c) are omitted
# because compile-only checks do not link or embed binary payloads.
KEXT_SPECS: dict[str, KextSpec] = {
    "ARMPlatformStandIn": KextSpec(
        name="ARMPlatformStandIn",
        sources=(
            "drivers/common/platform/ARMPlatformStandIn.cpp",
            "drivers/common/platform/UsbCableKeys.cpp",
            "drivers/common/platform/PianoUsbHostStandIn.cpp",
            "drivers/common/smmu/Sm8750SmmuLock.cpp",
            "drivers/common/platform/SepManagerStandIn.cpp",
            "drivers/common/platform/KeyStoreStandIn.cpp",
            "drivers/common/platform/DiagnosticDataReadOnly.cpp",
            "drivers/common/platform/FairPlayIdentity.cpp",
            "drivers/common/platform/MinimalAppleACM.cpp",
            "drivers/common/platform/MinimalAppleACMProbe.cpp",
            "drivers/common/platform/MinimalAppleACMRegistry.c",
            "drivers/common/platform/MinimalAppleSEP.cpp",
            "drivers/common/platform/MinimalAppleSEPProbe.cpp",
            "drivers/common/platform/MinimalAppleSEPRegistry.c",
            "drivers/common/platform/MinimalAppleSEPMuyuBridge.cpp",
            "drivers/common/platform/MuyuAuthBridge.cpp",
            "drivers/common/platform/MuyuAppleSmc.cpp",
        ),
        includes=("out:include", "project:drivers/common/platform"),
        defines=("MINIMAL_SEP_HAVE_PLATFORM_BRIDGE=1", "MINIMAL_SEP_HAVE_QTEE_BRIDGE=1"),
        match_prefixes=("drivers/common/platform/", "drivers/common/smmu/Sm8750SmmuLock.cpp"),
    ),
    "NativeUfs": KextSpec(
        name="NativeUfs",
        sources=("drivers/soc/ufs/NativeUfs.cpp",),
        includes=("out:include", "build:builder/out/x12377/xnu-m/osfmk"),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1", "NATIVE_UFS_SM8635=1", "NATIVE_UFS_UNVERIFIED_ROOT=1"),
        match_prefixes=("drivers/soc/ufs/",),
    ),
    "NativeRamBlock": KextSpec(
        name="NativeRamBlock",
        sources=("drivers/common/ramblock/NativeRamBlock.cpp",),
        includes=("out:include", "build:builder/out/x12377/xnu-m/osfmk"),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1"),
        match_prefixes=("drivers/common/ramblock/",),
    ),
    "PianoDpu": KextSpec(
        name="PianoDpu",
        sources=(
            "drivers/soc/display/PianoDpu/PianoDpu.cpp",
            "drivers/soc/display/PianoDpu/DpuFlip.cpp",
            "drivers/soc/display/PianoDpu/DpuSlices.cpp",
        ),
        includes=("out:include", "project:drivers/soc/display/dpu"),
        defines=("PIANO_DPU_IOSURFACE_CACHE_MODE=1",),
        match_prefixes=("drivers/soc/display/PianoDpu/", "drivers/soc/display/dpu/"),
    ),
    "NativeGopDisplay": KextSpec(
        name="NativeGopDisplay",
        sources=("drivers/soc/display/NativeGopDisplay/NativeGopDisplay.cpp",),
        includes=("out:include", "project:drivers/soc/display", "project:userland/gop-shot"),
        defines=("NATIVE_GOP_IOMFB_ABI=2",),
        match_prefixes=("drivers/soc/display/NativeGopDisplay/",),
    ),
    "PianoNullEthernet": KextSpec(
        name="PianoNullEthernet",
        sources=("drivers/common/network/PianoNullEthernet/PianoNullEthernet.cpp",),
        includes=("out:include",),
        match_prefixes=("drivers/common/network/",),
    ),
    "SoftwareAES": KextSpec(
        name="SoftwareAES",
        sources=("drivers/common/crypto/NativeAES.cpp",),
        includes=("project:drivers/common/crypto",),
        defines=("NATIVE_AES_DARWIN26=1",),
        match_prefixes=("drivers/common/crypto/",),
    ),
    "MuyuTouch": KextSpec(
        name="MuyuTouch",
        sources=(
            "drivers/board/muyu/touch/MuyuTouch.cpp",
            "drivers/board/muyu/touch/GeniSpi.c",
            "drivers/board/muyu/touch/NvtProtocol.c",
            "drivers/board/muyu/touch/NvtTouchCore.c",
        ),
        includes=("out:include", "out:include-shim", "project:drivers/board/muyu/touch"),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1"),
        match_prefixes=("drivers/board/muyu/touch/",),
    ),
    "MuyuKeyboard": KextSpec(
        name="MuyuKeyboard",
        sources=("drivers/board/muyu/keyboard/MuyuKeyboard.cpp",),
        includes=("project:drivers/board/muyu/keyboard", "out:include", "out:include-shim"),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1"),
        match_prefixes=("drivers/board/muyu/keyboard/",),
    ),
    "PianoInput": KextSpec(
        name="PianoInput",
        sources=("drivers/board/muyu/input/PianoInput.cpp",),
        includes=(
            "out:gen/input",
            "project:drivers/board/muyu/input",
            "project:drivers/soc/display/common",
            "out:include",
            "out:include-shim",
        ),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1", "MUYU_INPUT_BOARD=1"),
        match_prefixes=("drivers/board/muyu/input/",),
    ),
    "PianoDp": KextSpec(
        name="PianoDp",
        # Validate the controller separately from the optional framebuffer ABI.
        sources=("drivers/soc/display/PianoDp/PianoDp.cpp",),
        includes=("project:drivers/soc/display/PianoDp", "out:include"),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1"),
        match_prefixes=("drivers/soc/display/PianoDp/PianoDp.cpp", "drivers/soc/display/PianoDp/PianoDp.h",
                        "drivers/soc/display/PianoDp/PianoDpBoard.h", "drivers/soc/display/PianoDp/PianoDpCore.h",
                        "drivers/soc/display/PianoDp/Wcd939xAuxSwitch.h", "drivers/soc/display/PianoDp/DpFake.h"),
    ),
    "MuyuCamera": KextSpec(
        name="MuyuCamera",
        # Native CMIO path. The optional virtual USB controller uses a separate generated ABI.
        sources=("drivers/soc/camera/MuyuCamera.cpp",),
        includes=("project:drivers/soc/camera", "out:include"),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1"),
        match_prefixes=(
            "drivers/soc/camera/MuyuCamera.cpp", "drivers/soc/camera/MuyuCameraABI.h",
            "drivers/soc/camera/MuyuCameraBoard.h", "drivers/soc/camera/MuyuCameraCore.h",
            "drivers/soc/camera/MuyuCameraIsp.h", "drivers/soc/camera/MuyuCameraRing.h",
            "drivers/soc/camera/CciMaster.h", "drivers/soc/camera/MuyuCameraProbe.h",
            "drivers/soc/camera/MuyuRearCamcc.h",
        ),
    ),
    "MuyuBacklight": KextSpec(
        name="MuyuBacklight",
        sources=("drivers/board/muyu/backlight/MuyuBacklight.cpp",),
        includes=("out:gen/backlight", "project:drivers/board/muyu/backlight", "project:drivers/board/muyu/audio", "out:include"),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1"),
        match_prefixes=("drivers/board/muyu/backlight/",),
    ),
    "MuyuSensors": KextSpec(
        name="MuyuSensors",
        sources=("drivers/board/muyu/sensors/MuyuSensors.cpp", "drivers/board/muyu/sensors/SensorsCore.c"),
        includes=("project:drivers/board/muyu/sensors", "project:drivers/common/hid", "out:include", "out:include-shim"),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1"),
        match_prefixes=("drivers/board/muyu/sensors/",),
    ),
    "Sm8750Policy": KextSpec(
        name="Sm8750Policy",
        sources=("drivers/common/policy/Sm8750Policy.cpp",),
        includes=("project:drivers/common/policy", "out:include"),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1"),
        match_prefixes=("drivers/common/policy/",),
    ),
    "MuyuDevProxy": KextSpec(
        name="MuyuDevProxy",
        sources=("drivers/common/MuyuDevProxy/MuyuDevProxy.cpp",),
        includes=("project:drivers/common/MuyuDevProxy", "out:include"),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1"),
        match_prefixes=("drivers/common/MuyuDevProxy/",),
        spmi_tag="DevProxy",
    ),
    "ErhaiBootMailbox": KextSpec(
        name="ErhaiBootMailbox",
        sources=("drivers/common/boot-mailbox/ErhaiBootMailbox.cpp",),
        includes=("project:drivers/common/boot-mailbox", "out:include"),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1"),
        match_prefixes=("drivers/common/boot-mailbox/", "drivers/common/privilege/"),
    ),
    "MuyuThermal": KextSpec(
        name="MuyuThermal",
        sources=("drivers/soc/thermal/MuyuThermal.cpp",),
        includes=("project:drivers/common/hid", "out:include", "out:include-shim", "project:drivers/common/thermal"),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1"),
        match_prefixes=("drivers/soc/thermal/",),
    ),
    "MuyuGpu": KextSpec(
        name="MuyuGpu",
        sources=(
            "drivers/soc/gpu/kits/AdrenoFirmware/AdrenoFirmware.c",
            "drivers/soc/gpu/kits/AdrenoFirmware/AdrenoHfi.c",
            "drivers/soc/gpu/kits/AdrenoFirmware/AdrenoHfiStartup.c",
            "drivers/soc/gpu/kits/AdrenoFirmware/AdrenoHfiVotes.c",
            "drivers/soc/gpu/kits/AdrenoPM4/AdrenoPM4.c",
            "glob:drivers/soc/gpu/kits/ArmSmmu4K/ArmSmmu4K*.c",
            "drivers/soc/gpu/soc/ShengGmu.c",
            "drivers/soc/gpu/soc/ShengGmuCommandDb.c",
            "drivers/soc/gpu/package/ShengGmuVotes.c",
            "drivers/soc/gpu/core/GpuCache.cpp",
            "drivers/soc/gpu/core/GpuDevice.cpp",
            "drivers/soc/gpu/core/GpuMemory.cpp",
            "drivers/soc/gpu/core/GpuResidency.cpp",
            "drivers/soc/gpu/core/GpuScheduler.cpp",
            "drivers/soc/gpu/core/GpuSpace.cpp",
            "drivers/soc/gpu/core/GpuSurfaceCache.cpp",
            "drivers/soc/gpu/core/GpuUserClient.cpp",
            "drivers/soc/gpu/package/MuyuGpuTurnipBridge.cpp",
            "glob:drivers/soc/gpu/drivers/Adreno740/NativeAdreno*.cpp",
            "drivers/soc/gpu/package/GpuPowerProbe.cpp",
            "drivers/soc/gpu/macos/MuyuGpu.cpp",
        ),
        includes=(
            "out:include",
            "out:include-shim",
            "project:drivers/soc/gpu",
            "project:drivers/soc/gpu/core",
            "project:drivers/soc/gpu/macos",
            "project:drivers/soc/gpu/package",
            "project:drivers/soc/gpu/soc",
            "project:drivers/soc/gpu/generated",
            "project:drivers/soc/gpu/drivers/Adreno740",
            "project:drivers/soc/gpu/kits/AdrenoFirmware",
            "project:drivers/soc/gpu/kits/AdrenoPM4",
            "project:drivers/soc/gpu/kits/ArmSmmu4K",
        ),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1", "NATIVE_GPU_BUILD_ID=0ULL"),
        match_prefixes=("drivers/soc/gpu/",),
    ),
    "PianoVideo": KextSpec(
        name="PianoVideo",
        sources=(
            "drivers/soc/video/PianoVideo/PianoVideo.cpp",
            "drivers/soc/video/PianoVideo/vt/PianoVideoVTParavirt.cpp",
            "drivers/soc/video/PianoVideo/vt/PianoVideoVTHost.cpp",
            "drivers/soc/video/PianoVideo/fw/PianoFirmware.cpp",
            "drivers/soc/video/PianoVideo/fw/PianoFirmwareCore.c",
            "drivers/soc/video/PianoVideo/fw/PianoFirmwareZlib.c",
            "drivers/soc/adsp/FatVolume.c",
            "drivers/soc/adsp/QcomMdt.c",
            "drivers/soc/adsp/Sm8750Scm.c",
        ),
        includes=(
            "generated:video",
            "project:drivers/soc/video/PianoVideo",
            "project:drivers/soc/adsp",
            "project:drivers/soc/video/PianoVideo/fw",
            "project:drivers/soc/video/PianoVideo/vt",
            "project:drivers/soc/display/common",
            "project:drivers/common/include",
            "out:include",
            "out:include-shim",
        ),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1"),
        match_prefixes=("drivers/soc/video/",),
    ),
    "MuyuAdspCore": KextSpec(
        name="MuyuAdspCore",
        sources=(
            "drivers/soc/adsp/MuyuAdspGlink.cpp",
            "drivers/soc/adsp/MuyuAdspFirmware.c",
            "drivers/soc/adsp/QcomSmem.c",
            "drivers/soc/adsp/QcomSmp2p.c",
            "drivers/soc/adsp/QcomQmp.c",
            "drivers/soc/adsp/QcomRpmh.c",
            "drivers/soc/adsp/QcomMdt.c",
            "drivers/soc/adsp/QcomGlink.c",
            "drivers/soc/adsp/Sm8750Scm.c",
            "drivers/soc/adsp/FatVolume.c",
            "drivers/soc/adsp/SensorsArena.c",
            "drivers/soc/adsp/SensorsPack.c",
            "drivers/soc/adsp/SensorsLoad.c",
            "drivers/soc/adsp/SensorsRpc.c",
        ),
        includes=(
            "project:drivers/soc/adsp",
            "out:include",
            "project:drivers/common/smmu",
            "project:drivers/soc/wifi/PianoWifi",
        ),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1"),
        extra_flags=("-Wno-unused-variable",),
        match_prefixes=("drivers/soc/adsp/",),
    ),
    "MuyuCdsp": KextSpec(
        name="MuyuCdsp",
        sources=(
            "drivers/soc/cdsp/MuyuCdsp.cpp",
            "drivers/soc/cdsp/MuyuAneServices.cpp",
            "drivers/soc/cdsp/MuyuCdspUserClient.cpp",
            "drivers/soc/cdsp/MuyuCdspCore.c",
            "drivers/soc/adsp/FatVolume.c",
            "drivers/soc/adsp/QcomMdt.c",
            "drivers/soc/adsp/Sm8750Scm.c",
        ),
        includes=(
            "project:drivers/soc/cdsp",
            "project:drivers/soc/adsp",
            "out:include",
            "project:drivers/common/smmu",
        ),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1"),
        extra_flags=("-Wframe-larger-than=2048",),
        match_prefixes=("drivers/soc/cdsp/",),
    ),
    "MuyuAudioBackend": KextSpec(
        name="MuyuAudioBackend",
        sources=(
            "drivers/board/muyu/audio/backend/MuyuAudioBackend.cpp",
            "drivers/board/muyu/audio/reach/AudioSequence.c",
            "drivers/board/muyu/audio/reach/PianoGpr.c",
            "drivers/board/muyu/audio/reach/PianoAudioReach.c",
            "drivers/board/muyu/audio/reach/PcmDma.cpp",
            "drivers/board/muyu/audio/capture/SoundWire.cpp",
            "drivers/board/muyu/audio/capture/CaptureHardware.cpp",
            "drivers/board/muyu/audio/capture/HardwareJobs.cpp",
        ),
        includes=(
            "project:drivers/soc/adsp",
            "out:include",
            "out:gen/audio",
            "project:drivers/board/muyu/audio",
            "project:drivers/board/muyu/audio/reach",
            "project:drivers/board/muyu/audio/capture",
            "project:drivers/board/muyu/audio/output",
        ),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1"),
        match_prefixes=(
            "drivers/board/muyu/audio/backend/",
            "drivers/board/muyu/audio/reach/",
            "drivers/board/muyu/audio/capture/",
        ),
    ),
    "MuyuAudioOutput": KextSpec(
        name="MuyuAudioOutput",
        sources=(
            "drivers/board/muyu/audio/output/MuyuAudioOutput.cpp",
            "drivers/board/muyu/audio/output/PianoAudioDevice.cpp",
        ),
        includes=("project:drivers/board/muyu/audio/output", "out:include"),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1"),
        match_prefixes=("drivers/board/muyu/audio/output/",),
    ),
    "MuyuPower": KextSpec(
        name="MuyuPower",
        sources=(
            "drivers/soc/power/MuyuPower.cpp",
            "drivers/soc/power/protocol/BatteryBattmgr.c",
            "drivers/soc/power/MuyuPowerSource.cpp",
        ),
        includes=(
            "project:drivers/soc/power",
            "project:drivers/soc/power/protocol",
            "project:drivers/soc/adsp",
            "project:drivers/common/hid",
            "out:include",
            "out:include-shim",
            "project:drivers/board/muyu/audio",
        ),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1", "MUYU_POWER_GLINK=1"),
        match_prefixes=("drivers/soc/power/",),
    ),
    "PianoDwc3": KextSpec(
        name="PianoDwc3",
        sources=(
            "drivers/soc/usb/host/PianoDwc3/PianoDwc3.cpp",
            "drivers/soc/usb/host/PianoDwc3/PianoUsbNet.cpp",
        ),
        includes=(
            "project:drivers/soc/usb/host/PianoDwc3",
            "project:drivers/soc/usb/host/PianoUsbHost",
            "project:drivers/soc/usb/host/spmi",
            "project:drivers/soc/adsp",
            "out:include",
        ),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1"),
        match_prefixes=("drivers/soc/usb/host/PianoDwc3/",),
    ),
    "PianoUsbHost": KextSpec(
        name="PianoUsbHost",
        sources=("drivers/soc/usb/host/PianoUsbHost/PianoUsbHost.cpp",),
        includes=(
            "project:drivers/soc/usb/host/PianoUsbHost",
            "project:drivers/soc/usb/host/PianoDwc3",
            "project:drivers/soc/usb/host/spmi",
            "project:drivers/soc/adsp",
            "out:include",
        ),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1"),
        extra_flags=("-Wno-unused-variable",),
        match_prefixes=("drivers/soc/usb/host/PianoUsbHost/",),
    ),
    "PianoXhciHost": KextSpec(
        name="PianoXhciHost",
        sources=("drivers/soc/usb/host/PianoXhciHost/PianoXhciHost.cpp",),
        includes=("build:native-kexts/PianoXhciHost", "out:include"),
        match_prefixes=("drivers/soc/usb/host/PianoXhciHost/",),
    ),
    "PianoWifi": KextSpec(
        name="PianoWifi",
        sources=(
            "drivers/soc/wifi/PianoWifi/PianoWifi.cpp",
            "drivers/soc/wifi/PianoWifi/WifiFirmware.c",
            "drivers/soc/adsp/FatVolume.c",
            "drivers/soc/wifi/PianoWifi/WifiQrtr.c",
            "drivers/soc/wifi/PianoWifi/WifiProfileFile.c",
        ),
        includes=(
            "out:gen/wifi",
            "project:drivers/soc/wifi/PianoWifi",
            "project:drivers/soc/adsp",
            "project:drivers/soc/wifi/include",
            "out:include",
        ),
        match_prefixes=("drivers/soc/wifi/",),
    ),
    "PianoWifiEthernet": KextSpec(
        name="PianoWifiEthernet",
        sources=("drivers/soc/wifi/PianoWifi/PianoWifiEthernet.cpp",),
        includes=(
            "out:gen/wifi",
            "project:drivers/soc/wifi/PianoWifi",
            "project:drivers/soc/adsp",
            "project:drivers/soc/wifi/include",
            "out:include",
        ),
        match_prefixes=("drivers/soc/wifi/PianoWifi/PianoWifiEthernet.cpp",),
    ),
    "Sm8750Bluetooth": KextSpec(
        name="Sm8750Bluetooth",
        sources=(
            "drivers/soc/bluetooth/Sm8750Bluetooth.cpp",
            "drivers/soc/bluetooth/BtFirmware.c",
            "drivers/soc/bluetooth/QbtTty.c",
            "drivers/soc/adsp/FatVolume.c",
        ),
        includes=(
            "out:gen/bluetooth",
            "project:drivers/soc/bluetooth",
            "project:drivers/soc/wifi/include",
            "project:drivers/soc/adsp",
            "project:drivers/soc/usb/host/spmi",
            "project:drivers/common/include",
            "out:include",
        ),
        defines=("U:TARGET_OS_OSX", "TARGET_OS_OSX=1"),
        match_prefixes=("drivers/soc/bluetooth/",),
    ),
}

# Shared files/directories whose modification should compile every consumer kext.
SHARED_PATH_MAP: tuple[tuple[str, tuple[str, ...]], ...] = (
    ("drivers/common/hid/", ("MuyuSensors", "MuyuThermal", "MuyuPower")),
    ("drivers/soc/display/common/", ("NativeGopDisplay", "PianoDpu", "PianoInput", "PianoVideo")),
    ("drivers/soc/display/SwapChainTimeline.h", ("NativeGopDisplay", "PianoDpu")),
    ("drivers/soc/adsp/FatVolume.c", ("MuyuAdspCore", "MuyuCdsp", "PianoVideo", "PianoWifi", "Sm8750Bluetooth")),
    ("drivers/soc/adsp/QcomMdt.c", ("MuyuAdspCore", "MuyuCdsp", "PianoVideo")),
    ("drivers/soc/adsp/Sm8750Scm.c", ("MuyuAdspCore", "MuyuCdsp", "PianoVideo")),
    ("drivers/soc/usb/host/spmi/", ("PianoDwc3", "PianoUsbHost", "Sm8750Bluetooth")),
    ("drivers/soc/wifi/include/", ("PianoWifi", "PianoWifiEthernet", "Sm8750Bluetooth")),
    ("drivers/soc/wifi/PianoWifi/SmmuStream.h", ("PianoWifi", "MuyuAdspCore")),
    ("drivers/common/include/PianoPerfInput.h", ("MuyuTouch", "PianoInput", "MuyuKeyboard", "NativeGopDisplay")),
    ("drivers/common/include/MuyuGpuUbwc.h", ("MuyuGpu", "NativeGopDisplay")),
    ("drivers/common/include/SurfacePixels.h", ("MuyuGpu", "NativeGopDisplay", "PianoDpu")),
    ("drivers/common/include/MuyuConfig.h", (
        "MuyuDevProxy", "Sm8750Policy", "PianoInput", "MuyuBacklight", "PianoDpu", "NativeUfs",
    )),
    ("drivers/common/include/MuyuFrameDeadline.h", ("MuyuThermal", "MuyuGpu")),
    ("drivers/soc/gpu/DisplayHold.h", ("MuyuGpu", "NativeGopDisplay")),
    ("drivers/soc/gpu/GpuFrame.h", ("MuyuGpu", "NativeGopDisplay")),
    ("drivers/common/platform/SmcChargeLimit.h", ("ARMPlatformStandIn", "MuyuPower")),
    ("drivers/common/smmu/Sm8750SmmuLock.h", (
        "ARMPlatformStandIn", "NativeUfs", "PianoDpu", "MuyuTouch", "PianoVideo",
        "MuyuAdspCore", "MuyuCdsp", "MuyuAudioBackend", "PianoDwc3", "PianoUsbHost", "PianoWifi",
    )),
    ("drivers/common/smmu/DramStage1.h", ("PianoDwc3", "PianoUsbHost")),
    ("drivers/common/log/LogLine.h", (
        "NativeUfs", "PianoInput", "MuyuBacklight", "MuyuAudioBackend",
        "MuyuPower", "PianoUsbHost", "PianoWifi", "PianoWifiEthernet",
    )),
    ("drivers/soc/frametrace/FrameTrace.h", ("MuyuGpu", "NativeGopDisplay", "MuyuTouch")),
    ("drivers/board/muyu/audio/", ("MuyuAudioBackend", "MuyuBacklight", "MuyuPower")),
)


def is_driver_source_path(rel_path: str) -> bool:
    """Return True if `rel_path` is a non-test C/C++/header/asm file under drivers/."""
    norm = rel_path.replace("\\", "/").lstrip("./")
    if not norm.startswith("drivers/"):
        return False
    parts = norm.split("/")
    if any(p in ("tests", "test") for p in parts):
        return False
    p = Path(norm)
    if p.suffix not in DRIVER_EXTS:
        return False
    if p.stem.endswith(("_host", "_test")):
        return False
    return True


def _longest_prefix_kext(norm: str) -> str | None:
    best_len = -1
    best_name: str | None = None
    for spec in KEXT_SPECS.values():
        for prefix in spec.match_prefixes:
            if norm == prefix or (prefix.endswith("/") and norm.startswith(prefix)):
                if len(prefix) > best_len:
                    best_len = len(prefix)
                    best_name = spec.name
    return best_name


def map_paths_to_kexts(paths: Iterable[str]) -> dict[str, set[str] | None]:
    """Map changed repo-relative paths to `{kext_name: specific_sources_or_None}`.

    A value of `None` means compile all sources of that kext (e.g. a header or
    shared file changed). A non-empty `set[str]` means only those repo-relative
    `.c`/`.cpp` files changed directly.
    """
    result: dict[str, set[str] | None] = {}

    def mark_full(name: str) -> None:
        result[name] = None

    def mark_file(name: str, rel: str) -> None:
        existing = result.get(name)
        if existing is None and name in result:
            return
        if existing is None:
            result[name] = {rel}
        else:
            existing.add(rel)

    for raw in paths:
        norm = raw.replace("\\", "/").lstrip("./")
        if not is_driver_source_path(norm):
            continue
        suffix = Path(norm).suffix
        matched_shared = False
        # Check exact shared matches first.
        for prefix, consumers in SHARED_PATH_MAP:
            if norm == prefix:
                for name in consumers:
                    mark_full(name)
                matched_shared = True
                break
            if prefix.endswith("/") and norm.startswith(prefix):
                # More specific owned subdirs (e.g. audio/backend/, audio/output/) take priority.
                if prefix == "drivers/board/muyu/audio/" and _longest_prefix_kext(norm) is not None:
                    continue
                for name in consumers:
                    mark_full(name)
                matched_shared = True
                break
        if matched_shared:
            continue

        # Special case: drivers/soc/adsp/ headers may be included by several kexts.
        if norm.startswith("drivers/soc/adsp/") and suffix in HEADER_EXTS:
            for name in ("MuyuAdspCore", "MuyuCdsp", "PianoVideo", "PianoWifi", "Sm8750Bluetooth",
                         "MuyuAudioBackend", "MuyuPower", "PianoDwc3", "PianoUsbHost"):
                mark_full(name)
            continue

        owner = _longest_prefix_kext(norm)
        if owner is None:
            if norm.startswith("drivers/common/include/") and suffix in HEADER_EXTS:
                for name in ("MuyuGpu", "PianoDpu", "NativeGopDisplay", "PianoVideo",
                             "MuyuAdspCore", "MuyuCdsp", "MuyuAudioBackend", "MuyuPower", "PianoDwc3",
                             "PianoUsbHost", "PianoWifi", "Sm8750Bluetooth"):
                    mark_full(name)
            continue
        if suffix in SOURCE_EXTS:
            mark_file(owner, norm)
        else:
            mark_full(owner)
    return result


def parse_kext_names(values: Sequence[str] | None) -> list[str]:
    names: list[str] = []
    if not values:
        return names
    for item in values:
        for part in item.split(","):
            name = part.strip()
            if not name:
                continue
            if name not in KEXT_SPECS:
                known = ", ".join(sorted(KEXT_SPECS))
                raise ValueError(f"unknown kext name {name!r}; known: {known}")
            if name not in names:
                names.append(name)
    return names


def build_profile(build: Path) -> tuple[Path, Path, Path] | None:
    """Choose a coherent recipe/header set. Never combine a 4K recipe and mixed16k headers."""
    for suffix in ('-16k', ''):
        cpp = build / RECIPE_CPP.replace('/native-obj/', f'/native{suffix}-obj/')
        c = build / RECIPE_C.replace('/native-obj/', f'/native{suffix}-obj/')
        native = build / f'native-kexts{suffix}'
        if cpp.is_file() and c.is_file() and (native / 'include/IOMobileFramebufferABI.h').is_file():
            return cpp, c, native
    return None


def native_dir(build: Path) -> Path:
    profile = build_profile(build)
    if profile is None:
        raise ValueError("missing matching native kernel outputs")
    return profile[2]


def generated_path(build: Path, directory: str, filename: str) -> Path:
    suffix = "-16k" if native_dir(build).name.endswith("-16k") else ""
    return build / (directory + suffix) / filename


def is_valid_build_dir(path: Path) -> bool:
    return (path.is_dir() and (path / MAC_SDK_SUBDIR / "SDKSettings.json").is_file()
            and build_profile(path) is not None)


def find_build_dir(explicit: Path | None = None) -> Path | None:
    if explicit is not None:
        candidate = explicit.expanduser().resolve()
        return candidate if is_valid_build_dir(candidate) else None
    env_dir = os.environ.get("MUYU_KEXT_BUILD_DIR")
    if env_dir:
        candidate = Path(env_dir).expanduser().resolve()
        return candidate if is_valid_build_dir(candidate) else None
    base = Path.home() / "muyu-build"
    if not base.is_dir():
        return None
    candidates = [p for p in base.iterdir() if p.is_dir() and is_valid_build_dir(p)]
    if not candidates:
        return None
    candidates.sort(key=lambda p: (native_dir(p) / 'include/IOMobileFramebufferABI.h').stat().st_mtime, reverse=True)
    return candidates[0].resolve()


def _container_image(root: Path) -> str:
    lock = root / "pins/kernel-build.lock.toml"
    if lock.is_file():
        data = tomllib.loads(lock.read_text(encoding="utf-8"))
        img = data.get("container", {}).get("image")
        if isinstance(img, str) and img:
            return img
    return "gunyahvm-macos-kit-build:97028a05676ac1f6"


def _git_lines(repo: Path, args: Sequence[str]) -> list[str]:
    proc = subprocess.run(
        ["git", *args],
        cwd=str(repo),
        capture_output=True,
        text=True,
        check=True,
    )
    return [line.strip() for line in proc.stdout.splitlines() if line.strip()]


def collect_changed_paths(
    repo: Path,
    *,
    kext_base: str | None = None,
    kext_ref: str | None = None,
) -> tuple[list[str], str]:
    if kext_ref:
        if kext_base:
            files = _git_lines(repo, ("diff", "--name-only", f"{kext_base}..{kext_ref}"))
            return files, f"{kext_base}..{kext_ref}"
        # Inspect files changed by the single commit/ref.
        parents = _git_lines(repo, ("rev-list", "--parents", "-n", "1", kext_ref))
        tokens = parents[0].split() if parents else []
        if len(tokens) >= 2:
            files = _git_lines(repo, ("diff", "--name-only", f"{tokens[1]}..{kext_ref}"))
        else:
            files = _git_lines(repo, ("show", "--pretty=", "--name-only", kext_ref))
        return files, f"ref {kext_ref}"
    if kext_base:
        files = _git_lines(repo, ("diff", "--name-only", f"{kext_base}..HEAD"))
        return files, f"{kext_base}..HEAD"
    tracked = _git_lines(repo, ("diff", "--name-only", "HEAD"))
    untracked = _git_lines(repo, ("ls-files", "--others", "--exclude-standard", "--", "drivers/"))
    return sorted(set(tracked) | set(untracked)), "working tree vs HEAD"


def _build_source_tar(repo: Path, kext_ref: str | None, this_script: Path, plan_items: list[dict]) -> bytes:
    """Build an in-memory tar containing driver sources plus the runner script and plan."""
    buf = io.BytesIO()
    wanted = ("drivers", "boards", "pins", "boot/guard", "boot/stage0", "userland/gop-shot", "tools/build-support/dpu_board.py")
    with tarfile.open(fileobj=buf, mode="w:") as out_tf:
        if kext_ref:
            available = []
            for top in wanted:
                chk = subprocess.run(
                    ["git", "cat-file", "-e", f"{kext_ref}:{top}"],
                    cwd=str(repo),
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                )
                if chk.returncode == 0:
                    available.append(top)
            if not available:
                raise RuntimeError(f"git ref {kext_ref!r} contains none of the driver build directories")
            proc = subprocess.run(
                ["git", "archive", "--format=tar", kext_ref, *available],
                cwd=str(repo),
                capture_output=True,
                check=True,
            )
            with tarfile.open(fileobj=io.BytesIO(proc.stdout), mode="r:") as src_tf:
                for member in src_tf.getmembers():
                    if member.isfile():
                        fobj = src_tf.extractfile(member)
                        out_tf.addfile(member, fobj)
                    elif member.isdir() or member.issym():
                        out_tf.addfile(member)
        else:
            for top in wanted:
                src = repo / top
                if src.is_file():
                    out_tf.add(src, arcname=top)
                elif src.is_dir():
                    for root_str, dirnames, filenames in os.walk(src):
                        dirnames[:] = [d for d in dirnames if d != "__pycache__"]
                        root_p = Path(root_str)
                        for fname in filenames:
                            fpath = root_p / fname
                            if fpath.is_symlink() or fpath.is_file():
                                rel = fpath.relative_to(repo).as_posix()
                                out_tf.add(fpath, arcname=rel, recursive=False)
        runner_bytes = this_script.read_bytes()
        info = tarfile.TarInfo(".muyu_runner/check-kext-compile.py")
        info.size = len(runner_bytes)
        info.mode = 0o644
        out_tf.addfile(info, io.BytesIO(runner_bytes))
        plan_bytes = json.dumps({"kexts": plan_items}).encode("utf-8")
        pinfo = tarfile.TarInfo(".muyu_runner/plan.json")
        pinfo.size = len(plan_bytes)
        pinfo.mode = 0o644
        out_tf.addfile(pinfo, io.BytesIO(plan_bytes))
    return buf.getvalue()


# --- Container worker ---------------------------------------------------------

def _ensure_link(dst: Path, src: Path) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.is_symlink() and os.readlink(dst) == str(src):
        return
    if dst.exists() or dst.is_symlink():
        dst.unlink()
    dst.symlink_to(src)


def _stage_container_headers(project: Path, build: Path, out: Path) -> None:
    inc = out / "include"
    inc.mkdir(parents=True, exist_ok=True)
    for rel in COMMON_STAGED_HEADERS:
        src = project / rel
        if not src.is_file():
            src = native_dir(build) / "include" / Path(rel).name
        if src.is_file():
            dst = inc / Path(rel).name
            dst.write_bytes(src.read_bytes())

    build_inc = native_dir(build) / "include"
    abi_header = build_inc / "IOMobileFramebufferABI.h"
    if abi_header.is_file():
        _ensure_link(inc / "IOMobileFramebufferABI.h", abi_header)

    sdk = build / MAC_SDK_SUBDIR
    headers = sdk / "System/Library/Frameworks/Kernel.framework/Headers"
    (inc / "IOKit").mkdir(parents=True, exist_ok=True)
    for group in ("storage", "graphics", "hidsystem", "hid", "hidevent"):
        _ensure_link(inc / "IOKit" / group, headers / "IOKit" / group)
    net_inc = project / "drivers/common/network/include"
    if net_inc.is_dir():
        _ensure_link(inc / "IOKit/network", net_inc)
    _ensure_link(inc / "HIDDriverKit", headers / "HIDDriverKit")
    _ensure_link(inc / "TargetConditionals.h", sdk / "usr/include/TargetConditionals.h")

    shim = out / "include-shim/IOKit/hid"
    shim.mkdir(parents=True, exist_ok=True)
    (shim / "IOHIDPrivateKeys.h").write_text(
        "/* MacOSX26.5.sdk IOHIDDevice.h includes this omitted private header */\n#pragma once\n"
    )
    if not (headers / "IOKit/hid/IOHIDEvent.h").exists():
        (shim / "IOHIDEvent.h").write_text("#pragma once\nclass IOHIDEvent;\n")


def _stage_kext_gen_headers(kext_name: str, project: Path, build: Path, out: Path) -> None:
    board = project / "boards/muyu/board.toml"
    if kext_name in ("PianoDpu", "NativeGopDisplay"):
        dst = out / "include/ErhaiDpuBoard.h"
        dst.unlink(missing_ok=True)
        dpu_board_py = project / "tools/build-support/dpu_board.py"
        if dpu_board_py.is_file() and board.is_file():
            sys.path.insert(0, str(dpu_board_py.parent))
            import dpu_board  # type: ignore[import-not-found]
            dpu_board.write_header(project, out / "include")
        elif (native_dir(build) / "include/ErhaiDpuBoard.h").is_file():
            _ensure_link(dst, native_dir(build) / "include/ErhaiDpuBoard.h")
    elif kext_name == "PianoInput":
        gen = out / "gen/input"
        gen.mkdir(parents=True, exist_ok=True)
        script = project / "drivers/board/muyu/input/board-header.py"
        if script.is_file() and board.is_file():
            subprocess.run([sys.executable, str(script), str(board), str(gen / "MuyuInputBoard.h")], check=True)
        elif (generated_path(build, "input", "MuyuInputBoard.h")).is_file():
            _ensure_link(gen / "MuyuInputBoard.h", generated_path(build, "input", "MuyuInputBoard.h"))
    elif kext_name == "MuyuBacklight":
        gen = out / "gen/backlight"
        gen.mkdir(parents=True, exist_ok=True)
        script = project / "drivers/board/muyu/backlight/board-header.py"
        if script.is_file() and board.is_file():
            subprocess.run([sys.executable, str(script), str(board), str(gen / "MuyuBacklightBoard.h")], check=True)
        elif (generated_path(build, "backlight", "MuyuBacklightBoard.h")).is_file():
            _ensure_link(gen / "MuyuBacklightBoard.h", generated_path(build, "backlight", "MuyuBacklightBoard.h"))
    elif kext_name in ("PianoWifi", "PianoWifiEthernet"):
        gen = out / "gen/wifi"
        gen.mkdir(parents=True, exist_ok=True)
        script = project / "drivers/soc/wifi/board-header.py"
        if script.is_file() and board.is_file():
            subprocess.run([sys.executable, str(script), str(board), str(gen / "MuyuWifiBoard.h")], check=True)
        elif (generated_path(build, "wifi", "MuyuWifiBoard.h")).is_file():
            _ensure_link(gen / "MuyuWifiBoard.h", generated_path(build, "wifi", "MuyuWifiBoard.h"))
    elif kext_name == "Sm8750Bluetooth":
        gen = out / "gen/bluetooth"
        gen.mkdir(parents=True, exist_ok=True)
        script = project / "drivers/soc/wifi/board-header.py"
        if script.is_file() and board.is_file():
            subprocess.run([sys.executable, str(script), str(board), str(gen / "MuyuWifiBoard.h")], check=True)
        elif (generated_path(build, "bluetooth", "MuyuWifiBoard.h")).is_file():
            _ensure_link(gen / "MuyuWifiBoard.h", generated_path(build, "bluetooth", "MuyuWifiBoard.h"))
    elif kext_name == "MuyuAudioBackend":
        gen = out / "gen/audio"
        gen.mkdir(parents=True, exist_ok=True)
        wifi_script = project / "drivers/soc/wifi/board-header.py"
        mic_script = project / "drivers/board/muyu/audio/capture/board-header.py"
        if wifi_script.is_file() and board.is_file():
            subprocess.run([sys.executable, str(wifi_script), str(board), str(gen / "MuyuWifiBoard.h")], check=True)
        elif (native_dir(build) / "audio-include/MuyuWifiBoard.h").is_file():
            _ensure_link(gen / "MuyuWifiBoard.h", native_dir(build) / "audio-include/MuyuWifiBoard.h")
        if mic_script.is_file() and board.is_file():
            subprocess.run([sys.executable, str(mic_script), str(board), str(gen / "MuyuMicBoard.h")], check=True)
        elif (native_dir(build) / "audio-include/MuyuMicBoard.h").is_file():
            _ensure_link(gen / "MuyuMicBoard.h", native_dir(build) / "audio-include/MuyuMicBoard.h")
        bank = native_dir(build) / "audio-include/MuyuAudioBank.h"
        if bank.is_file():
            _ensure_link(gen / "MuyuAudioBank.h", bank)
    elif kext_name in ("PianoDwc3", "PianoUsbHost"):
        dst = out / "include/MuyuUsbHostBoard.h"
        dst.unlink(missing_ok=True)
        script = project / "drivers/soc/usb/host/board-header.py"
        if script.is_file() and board.is_file():
            subprocess.run([sys.executable, str(script), str(board), str(dst)], check=True)
        elif (native_dir(build) / "include/MuyuUsbHostBoard.h").is_file():
            _ensure_link(dst, native_dir(build) / "include/MuyuUsbHostBoard.h")


def _resolve_include(token: str, project: Path, build: Path, out: Path) -> Path:
    kind, rel = token.split(":", 1)
    if kind == "project":
        return project / rel
    if kind == "generated":
        return generated_path(build, rel, "")
    if kind == "build":
        if rel.startswith("native-kexts/"):
            return native_dir(build) / rel.removeprefix("native-kexts/")
        return build / rel
    if kind == "out":
        return out / rel
    raise ValueError(f"unknown include token: {token!r}")


def _expand_sources(spec: KextSpec, project: Path) -> list[str]:
    excluded = set(spec.exclude_sources)
    sources: list[str] = []
    for entry in spec.sources:
        if entry.startswith("glob:"):
            pattern = entry[5:]
            for p in sorted(project.glob(pattern)):
                rel = p.relative_to(project).as_posix()
                if p.is_file() and rel not in excluded and rel not in sources:
                    sources.append(rel)
        else:
            if entry not in excluded and entry not in sources and (project / entry).is_file():
                sources.append(entry)
    return sources


def _container_worker(plan_arg: str) -> int:
    plan_path = Path(plan_arg)
    if plan_path.is_file():
        plan = json.loads(plan_path.read_text(encoding="utf-8"))
    else:
        plan = json.loads(plan_arg)
    project = Path("/project")
    build = Path("/build")
    out = Path("/out")
    jobs = max(1, int(os.environ.get("JOBS", "4")))

    paths = build_profile(build)
    if paths is None:
        raise ValueError("missing matching native kernel recipes")
    recipes = {
        ".cpp": json.JSONDecoder().raw_decode(paths[0].read_text())[0],
        ".c": json.JSONDecoder().raw_decode(paths[1].read_text())[0],
    }
    _stage_container_headers(project, build, out)

    env = dict(os.environ, CCC_OVERRIDE_OPTIONS="+-Wno-error=missing-designated-field-initializers")
    env.pop("SDKROOT", None)

    tasks: list[tuple[str, str, list[str], str]] = []
    for item in plan["kexts"]:
        kext_name = item["name"]
        spec = KEXT_SPECS[kext_name]
        _stage_kext_gen_headers(kext_name, project, build, out)
        selected = item["sources"]
        if selected is None:
            selected = _expand_sources(spec, project)
        else:
            selected = [s for s in selected if (project / s).is_file()]
        obj_dir = out / "obj" / kext_name
        obj_dir.mkdir(parents=True, exist_ok=True)
        includes = [_resolve_include(tok, project, build, out) for tok in spec.includes]
        tag_name = spec.spmi_tag or re.sub(r"^(Sm8750|Sm8635|Adreno830|Erhai|Muyu)", "", kext_name) or kext_name

        for rel_src in selected:
            source = (project / rel_src).resolve()
            dest_name = hashlib.sha1(rel_src.encode()).hexdigest()[:8] + "_" + source.stem + ".o"
            destination = obj_dir / dest_name
            record = recipes[".c" if source.suffix == ".c" else ".cpp"]
            command: list[str] = []
            arguments = record["arguments"]
            index = 0
            while index < len(arguments):
                value = arguments[index]
                if value == record["file"]:
                    command.append(str(source))
                elif value == "-o":
                    command += ["-o", str(destination)]
                    index += 1
                elif value in ("-MF", "-MJ", "-MT", "-MQ"):
                    index += 1
                elif value == "-Xclang" and index + 1 < len(arguments) and arguments[index + 1].startswith("-W"):
                    index += 1
                elif value not in ("-MD", "-MMD", "-MP", "-g") and not value.startswith("-W"):
                    command.append(value)
                index += 1
            for inc in includes:
                command += ["-I", str(inc)]
            command += [
                "-I", str(project / "drivers/common/include"),
                f'-DSM8750_KEXT_NAME="{tag_name}"',
            ]
            for define in spec.defines:
                command += ["-U", define[2:]] if define.startswith("U:") else ["-D", define]
            if kext_name == "MuyuSensors":
                command.append("-DMUYU_SENSORS_DEFAULT=" + ("1" if paths[2].name == "native-kexts-16k" else "0"))
            command += [
                "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter",
                "-Wno-c99-designator",
                "-Wno-reorder-init-list",
                "-Wno-deprecated-enum-enum-conversion",
                "-Wno-unnecessary-virtual-specifier",
                "-Wno-missing-designated-field-initializers",
                *spec.extra_flags,
            ]
            tasks.append((kext_name, rel_src, command, record["directory"]))

    if not tasks:
        print("SKIP kext-compile: 0 existing driver source files to compile")
        return 0

    def compile_one(task: tuple[str, str, list[str], str]) -> tuple[str, str, int, str]:
        kext_name, rel_src, cmd, cwd = task
        res = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, env=env)
        output = (res.stdout + res.stderr).strip()
        return kext_name, rel_src, res.returncode, output

    failures: list[tuple[str, str, str]] = []
    with ThreadPoolExecutor(max_workers=min(jobs, len(tasks))) as pool:
        for kext_name, rel_src, rc, output in pool.map(compile_one, tasks):
            if rc != 0:
                failures.append((kext_name, rel_src, output))
                print(f"FAIL [{kext_name}] {rel_src}", flush=True)
                if output:
                    print(output, flush=True)
            else:
                print(f"PASS [{kext_name}] {rel_src}", flush=True)

    print(
        f"kext-compile worker: {len(tasks) - len(failures)}/{len(tasks)} object(s) compiled",
        flush=True,
    )
    return 1 if failures else 0


def _docker_jobs() -> int:
    requested = max(1, int(os.environ.get("MUYU_BUILD_JOBS") or os.cpu_count() or 4))
    proc = subprocess.run(
        ["docker", "info", "--format", "{{.NCPU}}"],
        capture_output=True,
        text=True,
    )
    if proc.returncode == 0 and proc.stdout.strip().isdigit():
        return min(requested, max(1, int(proc.stdout.strip())))
    return requested


def run_kext_compile(
    repo: Path,
    *,
    kext_base: str | None = None,
    kext_ref: str | None = None,
    kext_names: Sequence[str] | None = None,
    build_dir: Path | None = None,
    full_sources: bool = False,
) -> int:
    started = time.monotonic()
    explicit_names = parse_kext_names(kext_names)
    if explicit_names:
        plan_map: dict[str, set[str] | None] = {name: None for name in explicit_names}
        scope_desc = f"explicit kext(s): {', '.join(explicit_names)}"
        if kext_ref:
            scope_desc += f" at {kext_ref}"
    else:
        changed, scope_desc = collect_changed_paths(repo, kext_base=kext_base, kext_ref=kext_ref)
        plan_map = map_paths_to_kexts(changed)
        if full_sources:
            plan_map = {name: None for name in plan_map}

    if not plan_map:
        print(
            f"SKIP kext-compile: 0 kexts affected ({scope_desc}; "
            "hint: pass --kext-base <rev>, --kext-ref <commit>, or --kext-name <name>)",
            flush=True,
        )
        return 0

    resolved_build = find_build_dir(build_dir)
    if resolved_build is None:
        print(
            "FAIL kext-compile: no valid external build directory found "
            "(need builder/out/x12377/.../{IOPlatformExpert.cpo,bsd_init.o}.json, "
            "driver-inputs/MacOSX26.5.sdk, and matching native-kexts[-16k]/include/IOMobileFramebufferABI.h). "
            "Set MUYU_KEXT_BUILD_DIR or pass --build-dir.",
            file=sys.stderr,
        )
        return 1

    image = _container_image(repo)
    img_check = subprocess.run(
        ["docker", "image", "inspect", image],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    if img_check.returncode != 0:
        print(
            f"FAIL kext-compile: Docker image not found: {image}",
            file=sys.stderr,
        )
        return 1

    plan_items = [
        {"name": name, "sources": None if srcs is None else sorted(srcs)}
        for name, srcs in sorted(plan_map.items())
    ]
    print(
        f"kext-compile: {len(plan_items)} kext(s) affected ({scope_desc}): "
        + ", ".join(
            f"{item['name']}(all)" if item["sources"] is None else f"{item['name']}({len(item['sources'])} file(s))"
            for item in plan_items
        ),
        flush=True,
    )
    print(f"kext-compile: build-dir={resolved_build} (ro), image={image}", flush=True)

    this_script = Path(__file__).resolve()
    payload = _build_source_tar(repo, kext_ref, this_script, plan_items)
    jobs = _docker_jobs()
    docker_cmd = [
        "docker", "run", "--rm", "-i",
        "--platform", "linux/amd64",
        "--network", "none",
        "--user", f"{os.getuid()}:{os.getgid()}",
        "--memory", "8g",
        "--cpus", str(jobs),
        "-v", f"{resolved_build}:/build:ro",
        "--tmpfs", "/project:rw,size=512m,mode=1777",
        "--tmpfs", "/out:rw,size=1g,mode=1777",
        "-w", "/build/builder",
        "-e", "HOME=/out",
        "-e", "PYTHONDONTWRITEBYTECODE=1",
        "-e", f"JOBS={jobs}",
        image,
        "python3", "-c",
        (
            "import runpy, sys, tarfile; "
            "tf = tarfile.open(fileobj=sys.stdin.buffer, mode='r|'); "
            "tf.extractall('/project', filter='data'); "
            "tf.close(); "
            "sys.argv = ['/project/.muyu_runner/check-kext-compile.py', '--container-worker', '/project/.muyu_runner/plan.json']; "
            "runpy.run_path(sys.argv[0], run_name='__main__')"
        ),
    ]
    proc = subprocess.run(docker_cmd, input=payload)
    elapsed = time.monotonic() - started
    status = "PASS" if proc.returncode == 0 else "FAIL"
    print(f"{status} kext-compile ({elapsed:.2f}s)", flush=True)
    return proc.returncode


def self_test() -> None:
    import tempfile
    with tempfile.TemporaryDirectory() as d:
        f = Path(d)
        def touch(path: str) -> None:
            target = f / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.touch()
        touch(MAC_SDK_SUBDIR + '/SDKSettings.json')
        touch(IOMFB_ABI_HEADER)
        touch(RECIPE_CPP)
        touch(RECIPE_C.replace('native-obj', 'native-16k-obj'))
        assert not is_valid_build_dir(f)
        touch(RECIPE_C)
        assert is_valid_build_dir(f) and native_dir(f).name == 'native-kexts'
        video = KEXT_SPECS['PianoVideo'].includes[0]
        assert _resolve_include(video, f, f, f) == f / 'video'
        touch(RECIPE_CPP.replace('native-obj', 'native-16k-obj'))
        assert native_dir(f).name == 'native-kexts'
        touch(IOMFB_ABI_HEADER.replace('native-kexts', 'native-kexts-16k'))
        assert is_valid_build_dir(f) and native_dir(f).name == 'native-kexts-16k'
        assert _resolve_include(video, f, f, f) == f / 'video-16k'
        assert generated_path(f, 'wifi', 'Board.h') == f / 'wifi-16k/Board.h'
    assert map_paths_to_kexts(["drivers/soc/display/PianoDp/PianoDpCore.h"]) == {"PianoDp": None}
    assert map_paths_to_kexts(["drivers/board/muyu/sensors/MuyuAlsHidCore.h"]) == {"MuyuSensors": None}
    assert map_paths_to_kexts(["drivers/common/hid/IOKit/hid/IOHIDEvent.h"]) == dict.fromkeys(
        ("MuyuSensors", "MuyuThermal", "MuyuPower"))
    assert is_driver_source_path("drivers/soc/gpu/drivers/Adreno740/NativeAdrenoPublish.cpp")
    assert is_driver_source_path("drivers/soc/display/PianoDpu/DpuFlip.h")
    assert not is_driver_source_path("drivers/soc/gpu/macos/tests/muyu_mailbox_backoff_host.cpp")
    assert not is_driver_source_path("tools/pr-check")
    assert not is_driver_source_path("docs/BUILDING.md")

    m1 = map_paths_to_kexts([
        "drivers/soc/gpu/drivers/Adreno740/NativeAdrenoPublish.cpp",
        "drivers/soc/gpu/macos/tests/muyu_mailbox_backoff_host.cpp",
        "README.md",
    ])
    assert m1 == {"MuyuGpu": {"drivers/soc/gpu/drivers/Adreno740/NativeAdrenoPublish.cpp"}}, m1

    m2 = map_paths_to_kexts(["drivers/soc/gpu/drivers/Adreno740/NativeAdrenoMailbox.h"])
    assert m2 == {"MuyuGpu": None}, m2

    m3 = map_paths_to_kexts(["drivers/soc/display/PianoDpu/DpuFlip.h"])
    assert m3 == {"PianoDpu": None}, m3

    hid = map_paths_to_kexts(["drivers/common/include/PianoPerfInput.h"])
    assert hid == dict.fromkeys(("MuyuTouch", "PianoInput", "MuyuKeyboard", "NativeGopDisplay")), hid

    m4 = map_paths_to_kexts(["drivers/soc/wifi/PianoWifi/PianoWifiEthernet.cpp"])
    assert m4 == {"PianoWifiEthernet": {"drivers/soc/wifi/PianoWifi/PianoWifiEthernet.cpp"}}, m4

    m5 = map_paths_to_kexts(["drivers/soc/adsp/FatVolume.c"])
    assert set(m5) == {"MuyuAdspCore", "MuyuCdsp", "PianoVideo", "PianoWifi", "Sm8750Bluetooth"}, m5
    assert all(v is None for v in m5.values()), m5
    adsp = KEXT_SPECS["MuyuAdspCore"]
    assert "project:drivers/soc/wifi/PianoWifi" in adsp.includes
    assert "project:drivers/common/smmu" in adsp.includes
    for unit in ("SensorsArena", "SensorsPack", "SensorsLoad", "SensorsRpc"):
        assert f"drivers/soc/adsp/{unit}.c" in adsp.sources
    for header in ("drivers/soc/wifi/PianoWifi/SmmuStream.h", "drivers/common/smmu/Sm8750SmmuLock.h"):
        selected = map_paths_to_kexts([header])
        assert "MuyuAdspCore" in selected and selected["MuyuAdspCore"] is None, selected

    m6 = map_paths_to_kexts([
        "drivers/soc/gpu/core/GpuDevice.cpp",
        "drivers/soc/gpu/package/MuyuGpuTurnipBridge.cpp",
    ])
    assert m6 == {
        "MuyuGpu": {
            "drivers/soc/gpu/core/GpuDevice.cpp",
            "drivers/soc/gpu/package/MuyuGpuTurnipBridge.cpp",
        }
    }, m6
    assert map_paths_to_kexts(["drivers/soc/gpu/GpuFrame.h"]) == {
        "MuyuGpu": None,
        "NativeGopDisplay": None,
    }
    assert map_paths_to_kexts(["drivers/common/include/SurfacePixels.h"]) == {
        "MuyuGpu": None,
        "NativeGopDisplay": None,
        "PianoDpu": None,
    }

    assert map_paths_to_kexts(["drivers/soc/cdsp/MuyuCdsp.cpp"]) == {
        "MuyuCdsp": {"drivers/soc/cdsp/MuyuCdsp.cpp"},
    }
    assert map_paths_to_kexts(["drivers/soc/cdsp/MuyuCdspAbi.h"]) == {
        "MuyuCdsp": None,
    }
    assert map_paths_to_kexts(["drivers/soc/cdsp/tests/cdsp_core_host.cpp"]) == {}
    assert map_paths_to_kexts(["docs/foo.md", "tools/foo.py"]) == {}
    assert parse_kext_names(["MuyuGpu,PianoDpu,MuyuCdsp", "MuyuGpu"]) == ["MuyuGpu", "PianoDpu", "MuyuCdsp"]
    print("check-kext-compile self-test passed")


def parse_args(argv: Sequence[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true", help="Run offline mapping self-tests.")
    parser.add_argument("--repo", type=Path, default=ROOT, help="Repository or worktree root.")
    parser.add_argument("--kext-base", metavar="REV", default=None, help="Compare REV..HEAD for affected kexts.")
    parser.add_argument("--kext-ref", metavar="REV", default=None, help="Compile-check changes at git ref REV.")
    parser.add_argument(
        "--kext-name",
        action="append",
        default=None,
        help="Explicitly compile named kext(s) (repeatable or comma-separated).",
    )
    parser.add_argument("--build-dir", type=Path, default=None, help="External build dir (default: $MUYU_KEXT_BUILD_DIR or newest under ~/muyu-build).")
    parser.add_argument("--full-sources", action="store_true", help="Compile all sources of each affected kext.")
    parser.add_argument("--container-worker", default=None, help=argparse.SUPPRESS)
    return parser.parse_args(argv)


def main(argv: Sequence[str] | None = None) -> int:
    args = parse_args(argv)
    if args.container_worker is not None:
        return _container_worker(args.container_worker)
    if args.self_test:
        self_test()
        return 0
    try:
        return run_kext_compile(
            args.repo.resolve(),
            kext_base=args.kext_base,
            kext_ref=args.kext_ref,
            kext_names=args.kext_name,
            build_dir=args.build_dir,
            full_sources=args.full_sources,
        )
    except (ValueError, RuntimeError, subprocess.CalledProcessError) as exc:
        print(f"FAIL kext-compile: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
