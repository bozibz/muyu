/* SPDX-License-Identifier: BSD-2-Clause-Patent */
ENTRY(_start)
SECTIONS {
    . = 0;
    .head : { KEEP(*(.head)) }
    .text : { *(.text*) }
    .rodata : { *(.rodata*) }
    .data : { *(.data*) }
    .got : { *(.got*) }
    ASSERT(SIZEOF(.got) == 0, "absolute pointers in position-independent shim")
    . = ALIGN(16);
    .scratch : { *(.bss*) . = ALIGN(16); . += 8192; stack_end = .; BYTE(0); }
    . = ALIGN(16);
    payload = .;
    /DISCARD/ : { *(.comment*) *(.eh_frame*) *(.note*) }
}
