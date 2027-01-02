#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -eu
export WORKSPACE=$PWD EDK_TOOLS_PATH=$PWD/Mu_Basecore/BaseTools
EXTRA_PKG=""
for d in package Features; do
  if [ -d "$PWD/$d" ]; then
    EXTRA_PKG="$EXTRA_PKG:$PWD/$d"
  fi
done
export PACKAGES_PATH=$PWD/Platforms/Xiaomi:$PWD/Mu_Basecore:$PWD/Common/Mu:$PWD/Common/Mu_OEM_Sample:$PWD/Silicon/Qualcomm:$PWD/Silicon/Silicium$EXTRA_PKG
export PYTHON_COMMAND=python3 SOURCE_DATE_EPOCH=1790000000 PYTHONHASHSEED=0
export PATH=$EDK_TOOLS_PATH/Source/C/bin:$EDK_TOOLS_PATH/BinWrappers/PosixLike:$PATH
NJOBS=${JOBS:-6}
make -j"$NJOBS" -C "$EDK_TOOLS_PATH/Source/C" GenFw GenFv GenSec GenFfs LzmaCompress GenCrc32 VfrCompile
mkdir -p Conf
for f in tools_def build_rule target; do cp "$EDK_TOOLS_PATH/Conf/$f.template" "Conf/$f.txt"; done
read -r base size blocks < <(python3 - <<'PYTHON'
import tomllib
from pathlib import Path
config = tomllib.loads(Path("Resources/Configs/muyu.toml").read_text())["uefi_fd"]
print(hex(config["base"]), hex(config["size"]), hex(config["size"] // 4096))
PYTHON
)
# Upstream SiliciumPkg/Sec/Sec.c calls BaseDebugLibSerialPortConstructor()
# without the MDEPKG_NDEBUG guard that wraps SerialPortInitialize(), which fails
# to link in RELEASE builds (where DebugLib maps to BaseDebugLibNull).
python3 - <<'PYTHON'
from pathlib import Path

sec = Path("Silicon/Silicium/SiliciumPkg/Sec/Sec.c")
text = sec.read_text(encoding="utf-8")
nl = "\r\n" if "\r\n" in text else "\n"
updated = text
for target in (
    "extern RETURN_STATUS EFIAPI BaseDebugLibSerialPortConstructor (VOID);",
    "  BaseDebugLibSerialPortConstructor ();",
):
    guarded = f"#ifndef MDEPKG_NDEBUG{nl}{target}{nl}#endif"
    if target in updated and guarded not in updated:
        updated = updated.replace(target, guarded, 1)
if updated != text:
    sec.write_text(updated, encoding="utf-8")
PYTHON
build -p muyuPkg/muyu.dsc -a AARCH64 -b RELEASE -t CLANGPDB -n "$NJOBS" -D FD_BASE="$base" -D FD_SIZE="$size" -D FD_BLOCKS="$blocks" -D ENABLE_SECUREBOOT=0 -D MEMORY_PROTECTION=TRUE -D SHIP_MODE=FALSE -y $WORKSPACE/build-report.txt
