// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Handoff.h"

extern void enter_fd(struct handoff *) __attribute__((noreturn));
__attribute__((visibility("hidden"))) extern const diag_u8 payload[];
__attribute__((visibility("hidden"))) extern const diag_u8 _start[];
static struct handoff handoff = {
    .console = {.base = CONSOLE_BASE, .size = CONSOLE_SIZE},
    .magic = HANDOFF_MAGIC,
    .size = sizeof(struct handoff),
};

void diagnostic(diag_u64 armed_at, const void *fdt)
{
    handoff.console.armed_at = armed_at;
    handoff.fdt = fdt;
    // The arm64 Image size covers the shim, FD and any embedded payload.
    const diag_u64 image_bytes = *(const diag_u64 *)(_start + 16);
    const diag_u64 preamble = (diag_u64)(payload + FD_BYTES) - (diag_u64)_start;
    handoff.bundle = image_bytes > preamble ? payload + FD_BYTES : 0;
    handoff.panel_gpio = 0;
    checkpoint(&handoff.console, "UEFI SHIM armed\n");
    checkpoint(&handoff.console, "FD enter\n");
    enter_fd(&handoff);
}
