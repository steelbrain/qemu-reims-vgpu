/* The stand-in monitor's header and first instructions. See monitor.c.
   SPDX-License-Identifier: GPL-2.0-or-later */
        .section .start, "ax"
        .globl  _start
_start: jmp     1f
        .org    8
        .quad   0x00726f74696e6f6d
        .long   8
        /* It has a use for a vCPU of its own, and the kernel's code 96 MiB
           before the end of its memory. */
        .long   1 + 0x100 * FINDS_KVM + 0x200 * LOOKS + 0x400 * NUMBERS + 0x1000 * NAMES + 96 * 0x10000
        .quad   image_memory
1:      cli
        lea     stacks(%rip), %rax
        lea     1(%rsi), %rcx
        shl     $14, %rcx
        lea     (%rax, %rcx), %rsp
        xor     %ebp, %ebp
        call    start
2:      hlt
        jmp     2b
        .section .note.GNU-stack, "", @progbits
