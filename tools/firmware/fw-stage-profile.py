# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Apply the storage-free diagnostic profile to a staged Xiaomi Pad 7 Pro (muyu) firmware tree."""
from pathlib import Path
import shutil
import sys

root, diag = map(Path, sys.argv[1:])
board = root / "Platforms/Xiaomi/muyuPkg"
sil = root / "Silicon/Silicium/SiliciumPkg"
qcom = root / "Silicon/Qualcomm"


def edit(path, old, new):
    text = path.read_text()
    if text.count(old) != 1:
        raise ValueError(f"Unexpected source in {path} (expected 1 match for {old!r})")
    path.write_text(text.replace(old, new))


def trim(path, marker, end=""):
    text = path.read_text()
    if marker not in text:
        raise ValueError(f"Marker {marker!r} not found in {path}")
    start, _ = text.split(marker, 1)
    path.write_text(start + end)


# Use an explicit component list in the diagnostic DSC and FV (no closed-source Qualcomm DXEs).
for path in [sil / "SiliciumPkg.dsc.inc", qcom / "QcomPkg/QcomPkg.dsc.inc",
             qcom / "PalawanPkg/PalawanPkg.dsc.inc"]:
    trim(path, "[Components]")

dsc = board / "muyu.dsc"
edit(
    dsc,
    "  gArmTokenSpaceGuid.PcdSystemMemoryBase|0x80000000",
    "  gArmTokenSpaceGuid.PcdSystemMemoryBase|0x80000000\n"
    "  gQcomPkgTokenSpaceGuid.PcdBuildXblHobs|FALSE\n"
    "  gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0x0E\n"
    "  gEfiMdePkgTokenSpaceGuid.PcdDebugPrintErrorLevel|0x80000003",
)
trim(dsc, "[Components]", """[Components]
  SiliciumPkg/Sec/Sec.inf {
    <LibraryClasses>
      NULL|MdeModulePkg/Library/LzmaCustomDecompressLib/LzmaCustomDecompressLib.inf
  }
  MdeModulePkg/Core/Dxe/DxeMain.inf
  muyuPkg/Diagnostic/Banner.inf
""")

fdf = board / "muyu.fdf"
text = fdf.read_text()
fdf.write_text(text.split("  !include Include/APRIORI.inc")[0] + """  APRIORI DXE {
    INF muyuPkg/Diagnostic/Banner.inf
  }
  INF MdeModulePkg/Core/Dxe/DxeMain.inf
  INF muyuPkg/Diagnostic/Banner.inf

[FV.FVMAIN_COMPACT]""" + text.split("[FV.FVMAIN_COMPACT]")[1])

memory = board / "Library/MemoryMapLib/MemoryMapLib.c"
# ABL loads our boot.img (shim + FD + embedded KC/ADT bundle) at 0xA8000000 on muyu.
# Reserve 0xA8000000..0xC0000000 (384 MiB) as Kernel (turned into BsData by muyu-memory.py)
# and place DXE_Heap at 0xC0000000..0xD3A00000 (314 MiB) so DXE never clobbers the bundle.
edit(
    memory,
    '  {"FD_Reserved",         0xA7000000, 0x00100000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK},',
    '  {"FD_Reserved",         0xA7000000, 0x00100000, AddMem, MEM_RES, UNCACHEABLE, Reserv, UNCACHED_UNBUFFERED_XN},',
)
edit(
    memory,
    '  {"Info_Blk",            0xA7601000,',
    '  {"CPU_Vectors",         0xA7600000, 0x00001000, AddMem, SYS_MEM, SYS_MEM_CAP, Reserv, WRITE_BACK},\n'
    '  {"Info_Blk",            0xA7601000,',
)
edit(
    memory,
    '  {"DXE_Heap",            0xA8000000, 0x1BA00000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},',
    '  {"Kernel",              0xA8000000, 0x18000000, AddMem, SYS_MEM, SYS_MEM_CAP, Reserv, WRITE_BACK_XN},\n'
    '  {"DXE_Heap",            0xC0000000, 0x13A00000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},',
)
# The driver's HobLib reads the same physical handoff after SEC enables the MMU.
edit(memory, "NS_DEVICE}\n};", 'NS_DEVICE},\n  {0}\n};\n#include "DiagnosticMemory.c.inc"')
edit(memory, '*MemoryDescriptorCount = ARRAY_SIZE (gMemoryDescriptor);', '*MemoryDescriptorCount = mRegionCount;')
shutil.copyfile(diag.parent / "muyu/DiagnosticMemory.c.inc", memory.with_name("DiagnosticMemory.c.inc"))

sec = qcom / "PalawanPkg/Library/PlatformSecLib/PlatformSec.c"
inf = sec.with_name("PlatformSecLib.inf")
edit(inf, "  ArmSmmuDetachLib", "  MemoryMapLib")
trim(sec, "#include <Library/ArmSmmuDetachLib.h>", """#include "Checkpoint.h"
extern UINT64 gSecEntryArg0;
BOOLEAN MapDiagnosticMailbox(UINT64 Base, UINT32 Bytes);

VOID
PlatformInitialize (VOID)
{
  // Preserve the scanout and stream configuration installed by the bootloader.
  struct mailbox *box = (struct mailbox *)(UINTN)gSecEntryArg0;
  if (!MapDiagnosticMailbox(box->base, box->size))
    system_reset();
}
""")
shutil.copyfile(diag / "Checkpoint.h", sec.with_name("Checkpoint.h"))
shutil.copytree(diag, board / "Diagnostic")
