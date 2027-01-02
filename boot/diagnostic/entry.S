// SPDX-License-Identifier: BSD-2-Clause-Patent
.section .head,"ax"
.global _start
_start:
    b arm_watchdog
    .long 0
    .quad 0                    // arm64 Image text offset
    .quad IMAGE_BYTES
    .quad 8                    // image may be placed anywhere at 2 MiB alignment
    .space 24
    .ascii "ARM\x64"
    .long 0

.macro watchdog op, arg1, arg2
    mov w0, #\op
    movk w0, #0x8600, lsl #16
    mov w1, #\arg1
    mov w2, #\arg2
    smc #0
    cbnz w0, arm_failed
.endm

arm_watchdog:
    mov x20, x0
    msr daifset, #0xf
#include "sequence.inc"
    mrs x19, cntvct_el0
    adr x9, stack_end
    mov sp, x9
    mov x0, x19
    mov x1, x20
    bl diagnostic
arm_failed:
    mov w0, #9
    movk w0, #0x8400, lsl #16
    smc #0
1:  wfi
    b 1b

// Only banner enters the FD. Publish the entire copied instruction range.
.global enter_fd
enter_fd:
    adrp x1, payload
    add x1, x1, :lo12:payload
    ldr x2, =FD_BASE
    mov x5, x2
    ldr x3, =FD_BYTES
    cbz x3, 4f
    ands x4, x3, #15
    b.ne arm_failed
2:  ldp x6, x7, [x1], #16
    stp x6, x7, [x2], #16
    subs x3, x3, #16
    b.ne 2b
    mrs x3, ctr_el0
    ubfx x3, x3, #16, #4
    mov x4, #4
    lsl x4, x4, x3
    mov x1, x5
3:  dc cvac, x1
    add x1, x1, x4
    cmp x1, x2
    b.lo 3b
    dsb sy
    ic iallu
    dsb sy
    isb
    br x5
4:  b arm_failed
