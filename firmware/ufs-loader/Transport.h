// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <Uefi.h>
#include "Checkpoint.h"

const CHAR8 *UfsStage(VOID);
EFI_STATUS UfsStart(struct mailbox *Box, UINT64 *Last, UINT32 *BlockBytes);
EFI_STATUS UfsRead(UINT32 Lba, UINT16 Blocks, VOID *Buffer);
// WRITE(10) with forced unit access; only the bounded macos_nvram window calls it (EspVolume.c).
EFI_STATUS UfsWrite(UINT32 Lba, UINT16 Blocks, CONST VOID *Buffer);
EFI_STATUS UfsStop(struct mailbox *box);
#define UFS_DATA_BYTES 0x100000U
#define UFS_IOVA_BASE 0x40000000U
