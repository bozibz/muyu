// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Checkpoint.h"

extern void enter_fd(struct mailbox *) __attribute__((noreturn));
static struct mailbox box = {.base = CONSOLE_BASE, .size = CONSOLE_SIZE};

void diagnostic(diag_u64 armed_at, const void *fdt)
{
    (void)fdt;
    box.armed_at = armed_at;
    checkpoint(&box, "UEFI SHIM armed\nFD enter\n");
    enter_fd(&box);
}
