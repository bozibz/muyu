// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "Transport.h"
#include <Protocol/SimpleFileSystem.h>

typedef struct {
    EFI_HANDLE Handle;
    EFI_FILE_PROTOCOL *Root;
    EFI_STATUS FsStatus;
    UINT64 First, Last;
    UINT32 BlockBytes;
    const CHAR8 *Stage;
} ESP_VOLUME;

EFI_STATUS UfsOpenEsp(struct mailbox *Box, ESP_VOLUME *Volume);
EFI_STATUS UfsCloseEsp(struct mailbox *Box, ESP_VOLUME *Volume);
VOID UfsRecord(struct mailbox *Box, CONST CHAR8 *Text);
