// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef DARWIN_HANDOFF_H
#define DARWIN_HANDOFF_H
#include "Checkpoint.h"

#define HANDOFF_MAGIC 0x464f4448U  // "HDOF"

// ABI between the boot_a shim and UEFI applications on macos_esp.
// Keep existing field offsets fixed; append any future fields after fdt and
// guard reads with HANDOFF_HAS(h, field) so boot_a never needs reflashing.
struct handoff {
    struct mailbox console;  // SEC consumes this common prefix (+0x00).
    diag_u32 magic;          // HANDOFF_MAGIC (+0x18).
    diag_u32 size;           // sizeof(struct handoff) written by shim (+0x1c).
    const void *bundle;      // +0x20
    const volatile diag_u32 *panel_gpio;  // +0x28
    const void *fdt;         // +0x30
};

_Static_assert(__builtin_offsetof(struct handoff, console) == 0 &&
               __builtin_offsetof(struct handoff, magic) == 24 &&
               __builtin_offsetof(struct handoff, size) == 28 &&
               __builtin_offsetof(struct handoff, bundle) == 32 &&
               __builtin_offsetof(struct handoff, panel_gpio) == 40 &&
               __builtin_offsetof(struct handoff, fdt) == 48,
               "struct handoff ABI offsets changed");

#define HANDOFF_HAS(h, field) \
    ((h) != 0 && (h)->magic == HANDOFF_MAGIC && \
     (h)->size >= __builtin_offsetof(struct handoff, field) + sizeof((h)->field))

struct boot_bundle {
    diag_u32 kernel_bytes;
    diag_u32 tree_bytes;
    diag_u32 seed_bytes;
    diag_u32 trust_bytes;
    char command_line[1024];
    diag_u8 data[];
};

// TLMM CFG and IN_OUT are adjacent 32-bit registers. Bit 0 of IN_OUT is
// the sampled input, bit 1 the output latch; GPIO output enable is CFG[9].
static inline void panel_reset_checkpoint(struct handoff *handoff)
{
    if (!HANDOFF_HAS(handoff, panel_gpio) || !handoff->panel_gpio) {
        return;
    }
    diag_u32 cfg = handoff->panel_gpio[0];
    diag_u32 io = handoff->panel_gpio[1];
    static char record[] = "GPIO98 cfg=00000000 io=00000000\n";
    static const char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < 8; ++i) {
        unsigned shift = (7 - i) * 4;
        record[11 + i] = digits[(cfg >> shift) & 15];
        record[23 + i] = digits[(io >> shift) & 15];
    }
    checkpoint(&handoff->console, record);
}
#endif
