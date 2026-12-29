/* SPDX-License-Identifier: GPL-2.0-or-later */
ENTRY(_start)
SECTIONS {
    . = 0;
    .text : { *(.start) *(.text .text.*) *(.rodata .rodata.*) }
    .data : { *(.data .data.*) }
    .got : { *(.got .got.*) }
    .bss : { *(.bss .bss.*) *(COMMON) . = ALIGN(4096); }
    image_memory = ABSOLUTE(.);
    /DISCARD/ : { *(.comment) *(.note.*) *(.eh_frame*) *(.dyn*) *(.hash) *(.gnu.*) *(.interp) }
}
