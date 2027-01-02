/* SPDX-License-Identifier: BSD-2-Clause-Patent */
PHDRS {
    image PT_LOAD FILEHDR PHDRS FLAGS(5);
    writable PT_LOAD FLAGS(6);
    metadata PT_DYNAMIC FLAGS(6);
}
SECTIONS {
    . = SIZEOF_HEADERS;
    .dynsym : { *(.dynsym) } :image
    .hash : { *(.hash) } :image
    .dynstr : { *(.dynstr) } :image
    .rela.dyn : { *(.rela.dyn) } :image
    .rela.plt : { *(.rela.plt) } :image
    .text : { *(.text*) } :image
    .plt : { *(.plt) } :image
    .rodata : { *(.rodata*) } :image
    . = ALIGN(4096);
    .dynamic : { *(.dynamic) } :writable :metadata
    .got : { *(.got*) } :writable
    .data : { *(.data* .sdata*) } :writable
    .bss : { *(.bss* .sbss* COMMON) } :writable
    ASSERT(. <= 8192, "DSP module exceeds the 8 KiB UserPD heap lease")
    /DISCARD/ : { *(.comment .eh_frame* .note*) }
}
