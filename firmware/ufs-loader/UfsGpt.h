// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <Uefi.h>
#define UFS_GPT_MAX_ARRAY_BYTES 65536U
typedef struct {
  UINT64 FirstUsable,LastUsable,EntryLba;
  UINT32 Entries,EntryBytes,ArrayBytes,HeaderCrc,ArrayCrc;
} UFS_GPT_HEADER;
UINT32 UfsGptCrc32(CONST VOID *Data,UINTN Bytes);
EFI_STATUS UfsGptParseHeader(CONST VOID *Data,UINTN Bytes,UINT64 LastLba,UINT32 BlockBytes,UFS_GPT_HEADER *Header);
EFI_STATUS UfsGptCheckEntries(CONST VOID *Data,UINTN Bytes,CONST UFS_GPT_HEADER *Header,UINTN *ActiveEntries);
