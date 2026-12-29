/*
 * WHPX's short paths for aligned MMIO stores and loads of 4 and 8 bytes
 * (target/i386/whpx/whpx-mmio.h): their decoder of a MOV, their check of its
 * address and what a load gets, which whpx-all.c builds with on Windows
 * alone, held on any host.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "target/i386/whpx/whpx-mmio.h"

typedef struct DecodeCase {
    const char *insn;
    uint8_t bytes[17];
    unsigned int available;
    unsigned int exit_len;
    bool decodes;
    WhpxMov want;
} DecodeCase;

#define RAX 0
#define RCX 1
#define RSP 4
#define RBP 5
#define RSI 6
#define RDI 7
#define R9 9
#define R12 12
#define R13 13
#define R15 15

/*
 * The stores the fast path takes: MOV r/m32, r32 (0x89) and MOV r/m32, imm32
 * (0xc7 /0) in 64-bit mode, with a REX prefix or none, to memory through a
 * base, a SIB or RIP. A field that does not apply (the base without one, the
 * index and scale without one, the value of a register's store) is not
 * compared.
 */
static const DecodeCase stores[] = {
    { "mov [rdi], eax", { 0x89, 0x07 }, 2, 2, true,
      { .len = 2, .size = 4, .reg = RAX, .has_base = true, .base_reg = RDI } },
    { "mov [rdi+0x10], eax", { 0x89, 0x47, 0x10 }, 3, 3, true,
      { .len = 3, .size = 4, .reg = RAX, .has_base = true, .base_reg = RDI,
        .disp = 0x10 } },
    { "mov [rdi-0x10], eax", { 0x89, 0x47, 0xf0 }, 3, 3, true,
      { .len = 3, .size = 4, .reg = RAX, .has_base = true, .base_reg = RDI,
        .disp = -0x10 } },
    { "mov [rdi+0x100], eax", { 0x89, 0x87, 0x00, 0x01, 0x00, 0x00 }, 6, 6,
      true,
      { .len = 6, .size = 4, .reg = RAX, .has_base = true, .base_reg = RDI,
        .disp = 0x100 } },
    { "mov [rdi-0x80000000], eax", { 0x89, 0x87, 0x00, 0x00, 0x00, 0x80 },
      6, 6, true,
      { .len = 6, .size = 4, .reg = RAX, .has_base = true, .base_reg = RDI,
        .disp = INT32_MIN } },
    /* A REX prefix with no bits set changes nothing. */
    { "rex mov [rdi], eax", { 0x40, 0x89, 0x07 }, 3, 3, true,
      { .len = 3, .size = 4, .reg = RAX, .has_base = true, .base_reg = RDI } },
    /* REX.R: the source is r8d to r15d. */
    { "mov [rdi], r15d", { 0x44, 0x89, 0x3f }, 3, 3, true,
      { .len = 3, .size = 4, .reg = R15, .has_base = true, .base_reg = RDI } },
    /* rm 4 is a SIB; base 4 with no index is rsp, with REX.B r12. */
    { "mov [rsp], eax", { 0x89, 0x04, 0x24 }, 3, 3, true,
      { .len = 3, .size = 4, .reg = RAX, .has_base = true, .base_reg = RSP } },
    { "mov [r12], eax", { 0x41, 0x89, 0x04, 0x24 }, 4, 4, true,
      { .len = 4, .size = 4, .reg = RAX, .has_base = true, .base_reg = R12 } },
    { "mov [r12+8], r15d", { 0x45, 0x89, 0x7c, 0x24, 0x08 }, 5, 5, true,
      { .len = 5, .size = 4, .reg = R15, .has_base = true, .base_reg = R12,
        .disp = 8 } },
    /* A SIB whose index is 4 has no index, whatever its scale. */
    { "mov [rax], eax (sib)", { 0x89, 0x04, 0x20 }, 3, 3, true,
      { .len = 3, .size = 4, .reg = RAX, .has_base = true, .base_reg = RAX } },
    { "mov [rax], eax (sib, scale 2)", { 0x89, 0x04, 0x60 }, 3, 3, true,
      { .len = 3, .size = 4, .reg = RAX, .has_base = true, .base_reg = RAX } },
    /* With REX.X, index 4 is r12. */
    { "mov [rax+r12*4], eax", { 0x42, 0x89, 0x04, 0xa0 }, 4, 4, true,
      { .len = 4, .size = 4, .reg = RAX, .has_base = true, .base_reg = RAX,
        .has_index = true, .index_reg = R12, .scale = 4 } },
    { "mov [r13+r9*4+0x10], eax", { 0x43, 0x89, 0x44, 0x8d, 0x10 }, 5, 5,
      true,
      { .len = 5, .size = 4, .reg = RAX, .has_base = true, .base_reg = R13,
        .has_index = true, .index_reg = R9, .scale = 4, .disp = 0x10 } },
    { "mov [rax+rcx*8], eax", { 0x89, 0x04, 0xc8 }, 3, 3, true,
      { .len = 3, .size = 4, .reg = RAX, .has_base = true, .base_reg = RAX,
        .has_index = true, .index_reg = RCX, .scale = 8 } },
    /* rm 5 with mod 1 or 2 is rbp, with REX.B r13, and a displacement. */
    { "mov [rbp+0], eax", { 0x89, 0x45, 0x00 }, 3, 3, true,
      { .len = 3, .size = 4, .reg = RAX, .has_base = true, .base_reg = RBP } },
    { "mov [r13+0], eax", { 0x41, 0x89, 0x45, 0x00 }, 4, 4, true,
      { .len = 4, .size = 4, .reg = RAX, .has_base = true, .base_reg = R13 } },
    /* rm 5 with mod 0 is RIP-relative, with REX.B too. */
    { "mov [rip+0x12345678], eax", { 0x89, 0x05, 0x78, 0x56, 0x34, 0x12 },
      6, 6, true,
      { .len = 6, .size = 4, .reg = RAX, .rip_relative = true,
        .disp = 0x12345678 } },
    { "rex.b mov [rip-4], eax", { 0x41, 0x89, 0x05, 0xfc, 0xff, 0xff, 0xff },
      7, 7, true,
      { .len = 7, .size = 4, .reg = RAX, .rip_relative = true, .disp = -4 } },
    /* A SIB's base 5 with mod 0 is a disp32 alone, not RIP-relative. */
    { "mov [0x1000], eax", { 0x89, 0x04, 0x25, 0x00, 0x10, 0x00, 0x00 }, 7, 7,
      true,
      { .len = 7, .size = 4, .reg = RAX, .disp = 0x1000 } },
    { "mov [rcx*4+0x1000], eax", { 0x89, 0x04, 0x8d, 0x00, 0x10, 0x00, 0x00 },
      7, 7, true,
      { .len = 7, .size = 4, .reg = RAX, .has_index = true, .index_reg = RCX,
        .scale = 4, .disp = 0x1000 } },
    { "rex.b mov [0x1000], eax",
      { 0x41, 0x89, 0x04, 0x25, 0x00, 0x10, 0x00, 0x00 }, 8, 8, true,
      { .len = 8, .size = 4, .reg = RAX, .disp = 0x1000 } },
    /* The immediate's form, C7 /0, with its value after the address. */
    { "mov dword [rdi], 0x12345678",
      { 0xc7, 0x07, 0x78, 0x56, 0x34, 0x12 }, 6, 6, true,
      { .len = 6, .size = 4, .immediate = true, .value = 0x12345678,
        .has_base = true, .base_reg = RDI } },
    { "mov dword [rdi+8], 1",
      { 0xc7, 0x47, 0x08, 0x01, 0x00, 0x00, 0x00 }, 7, 7, true,
      { .len = 7, .size = 4, .immediate = true, .value = 1, .has_base = true,
        .base_reg = RDI, .disp = 8 } },
    { "mov dword [r12+0x200], 0xdeadbeef",
      { 0x41, 0xc7, 0x84, 0x24, 0x00, 0x02, 0x00, 0x00,
        0xef, 0xbe, 0xad, 0xde }, 12, 12, true,
      { .len = 12, .size = 4, .immediate = true, .value = 0xdeadbeef,
        .has_base = true, .base_reg = R12, .disp = 0x200 } },
    { "mov dword [rip+0x10], 42",
      { 0xc7, 0x05, 0x10, 0x00, 0x00, 0x00, 0x2a, 0x00, 0x00, 0x00 }, 10, 10,
      true,
      { .len = 10, .size = 4, .immediate = true, .value = 42,
        .rip_relative = true, .disp = 0x10 } },
    { "mov dword [0xfffffffffee00000], 0",
      { 0xc7, 0x04, 0x25, 0x00, 0x00, 0xe0, 0xfe, 0x00, 0x00, 0x00, 0x00 },
      11, 11, true,
      { .len = 11, .size = 4, .immediate = true, .value = 0,
        .disp = (int32_t)0xfee00000 } },
    /* An exit length of 0 takes the decoded length; bytes past it are left. */
    { "mov [rdi], eax; nop; nop", { 0x89, 0x07, 0x90, 0x90 }, 4, 0, true,
      { .len = 2, .size = 4, .reg = RAX, .has_base = true, .base_reg = RDI } },
    { "mov [rdi], eax; nop; nop (exit length 2)", { 0x89, 0x07, 0x90, 0x90 },
      4, 2, true,
      { .len = 2, .size = 4, .reg = RAX, .has_base = true, .base_reg = RDI } },
    /* With REX.W MOV r/m64, r64, its other bits as without. */
    { "mov [rdi], rsi", { 0x48, 0x89, 0x37 }, 3, 3, true,
      { .len = 3, .size = 8, .reg = RSI, .has_base = true, .base_reg = RDI } },
    { "mov [r12+8], r15", { 0x4d, 0x89, 0x7c, 0x24, 0x08 }, 5, 5, true,
      { .len = 5, .size = 8, .reg = R15, .has_base = true, .base_reg = R12,
        .disp = 8 } },
    { "mov [r13+r9*4+0x10], rax", { 0x4b, 0x89, 0x44, 0x8d, 0x10 }, 5, 5,
      true,
      { .len = 5, .size = 8, .reg = RAX, .has_base = true, .base_reg = R13,
        .has_index = true, .index_reg = R9, .scale = 4, .disp = 0x10 } },
    { "mov [rip+0x12345678], rax",
      { 0x48, 0x89, 0x05, 0x78, 0x56, 0x34, 0x12 }, 7, 7, true,
      { .len = 7, .size = 8, .reg = RAX, .rip_relative = true,
        .disp = 0x12345678 } },
};

/*
 * The loads it takes: MOV r32, r/m32 (0x8b), its memory operand as a
 * store's.
 */
static const DecodeCase loads[] = {
    { "mov eax, [rdi]", { 0x8b, 0x07 }, 2, 2, true,
      { .len = 2, .size = 4, .reg = RAX, .has_base = true, .base_reg = RDI } },
    /* The base is the destination too. */
    { "mov edi, [rdi+0x10]", { 0x8b, 0x7f, 0x10 }, 3, 3, true,
      { .len = 3, .size = 4, .reg = RDI, .has_base = true, .base_reg = RDI,
        .disp = 0x10 } },
    { "mov ecx, [rdi-0x80000000]", { 0x8b, 0x8f, 0x00, 0x00, 0x00, 0x80 },
      6, 6, true,
      { .len = 6, .size = 4, .reg = RCX, .has_base = true, .base_reg = RDI,
        .disp = INT32_MIN } },
    { "mov r15d, [r12+8]", { 0x45, 0x8b, 0x7c, 0x24, 0x08 }, 5, 5, true,
      { .len = 5, .size = 4, .reg = R15, .has_base = true, .base_reg = R12,
        .disp = 8 } },
    { "mov eax, [r13+r9*4+0x10]", { 0x43, 0x8b, 0x44, 0x8d, 0x10 }, 5, 5,
      true,
      { .len = 5, .size = 4, .reg = RAX, .has_base = true, .base_reg = R13,
        .has_index = true, .index_reg = R9, .scale = 4, .disp = 0x10 } },
    { "mov eax, [rip+0x12345678]", { 0x8b, 0x05, 0x78, 0x56, 0x34, 0x12 },
      6, 6, true,
      { .len = 6, .size = 4, .reg = RAX, .rip_relative = true,
        .disp = 0x12345678 } },
    { "mov eax, [0xfffffffffee00000]",
      { 0x8b, 0x04, 0x25, 0x00, 0x00, 0xe0, 0xfe }, 7, 7, true,
      { .len = 7, .size = 4, .reg = RAX, .disp = (int32_t)0xfee00000 } },
    { "mov eax, [rdi]; nop; nop", { 0x8b, 0x07, 0x90, 0x90 }, 4, 0, true,
      { .len = 2, .size = 4, .reg = RAX, .has_base = true, .base_reg = RDI } },
    { "mov rax, [rdi]", { 0x48, 0x8b, 0x07 }, 3, 3, true,
      { .len = 3, .size = 8, .reg = RAX, .has_base = true, .base_reg = RDI } },
    { "mov r15, [r12+8]", { 0x4d, 0x8b, 0x7c, 0x24, 0x08 }, 5, 5, true,
      { .len = 5, .size = 8, .reg = R15, .has_base = true, .base_reg = R12,
        .disp = 8 } },
    { "mov rcx, [rip-4]", { 0x48, 0x8b, 0x0d, 0xfc, 0xff, 0xff, 0xff }, 7, 7,
      true,
      { .len = 7, .size = 8, .reg = RCX, .rip_relative = true, .disp = -4 } },
};

/* What they leave to the emulator: every other instruction. */
static const DecodeCase refused[] = {
    /*
     * A 64-bit store of an immediate, which is sign-extended; register
     * destinations; C7 with reg 1.
     */
    { "mov qword [rdi], 1", { 0x48, 0xc7, 0x07, 0x01, 0x00, 0x00, 0x00 },
      7, 7 },
    { "mov eax, eax", { 0x89, 0xc0 }, 2, 2 },
    { "mov eax, 1", { 0xc7, 0xc0, 0x01, 0x00, 0x00, 0x00 }, 6, 6 },
    { "c7 /1", { 0xc7, 0x4f, 0x08, 0x01, 0x00, 0x00, 0x00 }, 7, 7 },
    { "mov qword [r12+8], 1",
      { 0x49, 0xc7, 0x44, 0x24, 0x08, 0x01, 0x00, 0x00, 0x00 }, 9, 9 },
    { "mov rax, rax", { 0x48, 0x89, 0xc0 }, 3, 3 },
    { "mov eax, eax (8b)", { 0x8b, 0xc0 }, 2, 2 },
    { "mov rax, rax (8b)", { 0x48, 0x8b, 0xc0 }, 3, 3 },
    /* Other opcodes: other widths, extending loads, vector stores, tests. */
    { "mov byte [rdi], al", { 0x88, 0x07 }, 2, 2 },
    { "mov byte [rdi], 1", { 0xc6, 0x07, 0x01 }, 3, 3 },
    { "mov al, [rdi]", { 0x8a, 0x07 }, 2, 2 },
    { "movzx eax, byte [rdi]", { 0x0f, 0xb6, 0x07 }, 3, 3 },
    { "movsxd rax, [rdi]", { 0x48, 0x63, 0x07 }, 3, 3 },
    { "mov eax, [abs64]",
      { 0xa1, 0x00, 0x00, 0xe0, 0xfe, 0x00, 0x00, 0x00, 0x00 }, 9, 9 },
    { "test [rdi], eax", { 0x85, 0x07 }, 2, 2 },
    { "or eax, [rdi]", { 0x0b, 0x07 }, 2, 2 },
    { "movups [rdi], xmm0", { 0x0f, 0x11, 0x07 }, 3, 3 },
    { "movnti [rdi], eax", { 0x0f, 0xc3, 0x07 }, 3, 3 },
    { "rex.w mov byte [rdi], al", { 0x48, 0x88, 0x07 }, 3, 3 },
    { "rex.w mov al, [rdi]", { 0x48, 0x8a, 0x07 }, 3, 3 },
    { "movzx rax, byte [rdi]", { 0x48, 0x0f, 0xb6, 0x07 }, 4, 4 },
    { "movnti [rdi], rax", { 0x48, 0x0f, 0xc3, 0x07 }, 4, 4 },
    { "mov rax, [abs64]",
      { 0x48, 0xa1, 0x00, 0x00, 0xe0, 0xfe, 0x00, 0x00, 0x00, 0x00 }, 10, 10 },
    { "test [rdi], rax", { 0x48, 0x85, 0x07 }, 3, 3 },
    { "lea rax, [rdi]", { 0x48, 0x8d, 0x07 }, 3, 3 },
    { "xchg [rdi], rax", { 0x48, 0x87, 0x07 }, 3, 3 },
    /* Any legacy prefix: operand and address size, a segment, lock, rep. */
    { "mov word [rdi], ax", { 0x66, 0x89, 0x07 }, 3, 3 },
    { "mov [edi], eax", { 0x67, 0x89, 0x07 }, 3, 3 },
    { "mov gs:[rdi], eax", { 0x65, 0x89, 0x07 }, 3, 3 },
    { "mov ax, [rdi]", { 0x66, 0x8b, 0x07 }, 3, 3 },
    { "mov eax, gs:[rdi]", { 0x65, 0x8b, 0x07 }, 3, 3 },
    { "mov rax, gs:[rdi]", { 0x65, 0x48, 0x8b, 0x07 }, 4, 4 },
    { "66 with rex.w", { 0x66, 0x48, 0x89, 0x07 }, 4, 4 },
    { "rep with rex.w", { 0xf3, 0x48, 0x8b, 0x07 }, 4, 4 },
    { "rex.w, then rex", { 0x48, 0x41, 0x89, 0x07 }, 4, 4 },
    { "mov fs:[rdi], eax", { 0x64, 0x89, 0x07 }, 3, 3 },
    { "lock prefix", { 0xf0, 0x89, 0x07 }, 3, 3 },
    { "rep prefix", { 0xf3, 0x89, 0x07 }, 3, 3 },
    { "prefix after rex", { 0x41, 0x66, 0x89, 0x07 }, 4, 4 },
    { "two rex prefixes", { 0x41, 0x41, 0x89, 0x07 }, 4, 4 },
    /* Bytes short of the instruction. */
    { "nothing", { 0 }, 0, 0 },
    { "opcode alone", { 0x89 }, 1, 0 },
    { "rex and opcode", { 0x41, 0x89 }, 2, 0 },
    { "rex.w and opcode", { 0x48, 0x8b }, 2, 0 },
    { "no sib", { 0x89, 0x04 }, 2, 0 },
    { "rex, no sib", { 0x41, 0x89, 0x04 }, 3, 0 },
    { "no disp8", { 0x89, 0x47 }, 2, 0 },
    { "short disp32", { 0x89, 0x87, 0x00, 0x01, 0x00 }, 5, 0 },
    { "short rip disp32", { 0x89, 0x05, 0x00, 0x00, 0x00 }, 5, 0 },
    { "load, short disp32", { 0x8b, 0x87, 0x00, 0x01, 0x00 }, 5, 0 },
    { "short imm32", { 0xc7, 0x07, 0x78, 0x56, 0x34 }, 5, 0 },
    { "short imm32 after disp8", { 0xc7, 0x47, 0x08, 0x01, 0x00, 0x00 }, 6, 0 },
    /* More bytes than an instruction has. */
    { "17 bytes", { 0x89, 0x07 }, 17, 0 },
    /* An exit length other than the decoded one. */
    { "exit length 3 for 2", { 0x89, 0x07, 0x90 }, 3, 3 },
    { "exit length 2 for 3", { 0x89, 0x47, 0x10 }, 3, 2 },
    { "load, exit length 3 for 2", { 0x8b, 0x07, 0x90 }, 3, 3 },
    { "exit length 6 for 10",
      { 0xc7, 0x05, 0x10, 0x00, 0x00, 0x00, 0x2a, 0x00, 0x00, 0x00 }, 10, 6 },
};

static void check_mov(const DecodeCase *c, const WhpxMov *got)
{
    const WhpxMov *want = &c->want;

    g_assert_cmpuint(got->len, ==, want->len);
    g_assert_cmpuint(got->size, ==, want->size);
    g_assert_cmpint(got->immediate, ==, want->immediate);
    if (want->immediate) {
        g_assert_cmpuint(got->value, ==, want->value);
    } else {
        g_assert_cmpuint(got->reg, ==, want->reg);
    }
    g_assert_cmpint(got->rip_relative, ==, want->rip_relative);
    g_assert_cmpint(got->has_base, ==, want->has_base);
    if (want->has_base) {
        g_assert_cmpuint(got->base_reg, ==, want->base_reg);
    }
    g_assert_cmpint(got->has_index, ==, want->has_index);
    if (want->has_index) {
        g_assert_cmpuint(got->index_reg, ==, want->index_reg);
        g_assert_cmpuint(got->scale, ==, want->scale);
    }
    g_assert_cmpint(got->disp, ==, want->disp);
}

/* Each decodes as what it is, a load or a store, and never as the other. */
static void check_decodes(const DecodeCase *cases, size_t n, bool load)
{
    for (size_t i = 0; i < n; i++) {
        const DecodeCase *c = &cases[i];
        WhpxMov got;

        g_test_message("%s", c->insn);
        g_assert_false(whpx_decode_mov(c->bytes, c->available, c->exit_len,
                                       !load, &got));
        g_assert_true(whpx_decode_mov(c->bytes, c->available, c->exit_len,
                                      load, &got));
        check_mov(c, &got);
    }
}

static void test_decode_stores(void)
{
    check_decodes(stores, ARRAY_SIZE(stores), false);
}

static void test_decode_loads(void)
{
    check_decodes(loads, ARRAY_SIZE(loads), true);
}

static void test_decode_refused(void)
{
    for (size_t i = 0; i < ARRAY_SIZE(refused); i++) {
        const DecodeCase *c = &refused[i];
        WhpxMov got;

        g_test_message("%s", c->insn);
        g_assert_false(whpx_decode_mov(c->bytes, c->available, c->exit_len,
                                       false, &got));
        g_assert_false(whpx_decode_mov(c->bytes, c->available, c->exit_len,
                                       true, &got));
    }
}

/* A device's error keeps its data, as the emulator's read does. */
static void test_read_value(void)
{
    const uint64_t data = 0x123456789abcdef0ULL;

    g_assert_cmphex(whpx_mmio_read_value(MEMTX_OK, 0x12345678, 4), ==,
                    0x12345678);
    g_assert_cmphex(whpx_mmio_read_value(MEMTX_ERROR, 0x12345678, 4), ==,
                    0x12345678);
    g_assert_cmphex(whpx_mmio_read_value(MEMTX_DECODE_ERROR, 0, 4), ==,
                    0xffffffff);
    g_assert_cmphex(whpx_mmio_read_value(MEMTX_ACCESS_ERROR, 0x12345678, 4),
                    ==, 0);
    g_assert_cmphex(whpx_mmio_read_value(MEMTX_OK, data, 8), ==, data);
    g_assert_cmphex(whpx_mmio_read_value(MEMTX_ERROR, data, 8), ==, data);
    g_assert_cmphex(whpx_mmio_read_value(MEMTX_DECODE_ERROR, 0, 8), ==,
                    UINT64_MAX);
    g_assert_cmphex(whpx_mmio_read_value(MEMTX_ACCESS_ERROR, data, 8), ==, 0);
}

/*
 * The effective address: the base, plus the index times the scale,
 * plus the sign-extended displacement, in 64 bits; RIP-relative from the
 * next instruction's RIP.
 */
static void test_effective_address(void)
{
    WhpxMov store = { .len = 3, .has_base = true, .scale = 1,
                      .disp = -0x10 };

    g_assert_cmpuint(whpx_mov_ea(&store, 0, 0x1000, 0), ==, 0xff0);
    store.disp = -0x20;
    g_assert_cmpuint(whpx_mov_ea(&store, 0, 0x10, 0), ==,
                     0xfffffffffffffff0ULL);

    store = (WhpxMov) { .len = 5, .has_base = true, .has_index = true,
                        .scale = 8, .disp = 4 };
    g_assert_cmpuint(whpx_mov_ea(&store, 0, 0x1000, 3), ==, 0x101c);

    store = (WhpxMov) { .len = 6, .rip_relative = true, .scale = 1,
                        .disp = 0x10 };
    g_assert_cmpuint(whpx_mov_ea(&store, 0xfffff80000001000ULL, 0, 0),
                     ==, 0xfffff80000001016ULL);
    store.disp = -0x100;
    g_assert_cmpuint(whpx_mov_ea(&store, 0x1000, 0, 0), ==, 0xf06);

    /* A disp32 alone, which the caller passes no base or index for. */
    store = (WhpxMov) { .len = 11, .scale = 1,
                        .disp = (int32_t)0xfee00000 };
    g_assert_cmpuint(whpx_mov_ea(&store, 0x1000, 0, 0), ==,
                     0xfffffffffee00000ULL);
}

/*
 * The address check: the decoded address is the exit's guest virtual
 * address, aligned to the access's size (so in one page), and in the same
 * place in its page as the guest physical address.
 */
static void test_address_valid(void)
{
    const uint64_t gva = 0xffffff8012341010ULL;
    const uint64_t end = 0xffffff8012342000ULL;

    for (unsigned int size = 4; size <= 8; size += 4) {
        g_assert_true(whpx_mmio_address_valid(0xfebf1010, gva, gva, size));
        /* The last one of a page. */
        g_assert_true(whpx_mmio_address_valid(0xfebf2000 - size, end - size,
                                              end - size, size));
        /* Not the exit's address: a segment base, or another insn's bytes. */
        g_assert_false(whpx_mmio_address_valid(0xfebf1010, gva, gva + 8,
                                               size));
        g_assert_false(whpx_mmio_address_valid(0xfebf1010, gva, gva + 0x1000,
                                               size));
        /* Unaligned, and so at the page's end for all that would cross it. */
        for (unsigned int off = 1; off < size; off++) {
            g_assert_false(whpx_mmio_address_valid(0xfebf1010 + off, gva + off,
                                                   gva + off, size));
            g_assert_false(whpx_mmio_address_valid(0xfebf2000 - off,
                                                   end - off, end - off,
                                                   size));
        }
        /* The guest physical address elsewhere in its page. */
        g_assert_false(whpx_mmio_address_valid(0xfebf1020, gva, gva, size));
        g_assert_false(whpx_mmio_address_valid(0xfebf1018, gva, gva, size));
    }
    /* A dword's place that a qword can't have. */
    g_assert_true(whpx_mmio_address_valid(0xfebf1014, gva + 4, gva + 4, 4));
    g_assert_false(whpx_mmio_address_valid(0xfebf1014, gva + 4, gva + 4, 8));
}

/*
 * RFLAGS as an Intel host gives them with every exit on a memory access, RF
 * set: the short path takes the instruction, and RF is clear after it. A
 * guest that single-steps is left to the emulator.
 */
static void test_rflags(void)
{
    g_assert_true(whpx_mmio_rflags_valid(0x246));
    g_assert_true(whpx_mmio_rflags_valid(0x10246));
    g_assert_false(whpx_mmio_rflags_valid(0x346));
    g_assert_false(whpx_mmio_rflags_valid(0x10346));
    g_assert_cmphex(whpx_mmio_rflags_done(0x10246), ==, 0x246);
    g_assert_cmphex(whpx_mmio_rflags_done(0x246), ==, 0x246);
}

/*
 * The three together, as the fast path runs them on an exit: a doorbell's
 * MOV [rdi+0x10], eax at RDI 0xffffff8012340ff0 is taken; the same store
 * 2 bytes lower, across the page's end, is not.
 */
static void test_doorbell_store(void)
{
    static const uint8_t mov[] = { 0x89, 0x47, 0x10 };
    static const uint8_t mov_across[] = { 0x89, 0x47, 0x0e };
    const uint64_t rdi = 0xffffff8012340ff0ULL;
    WhpxMov store;
    uint64_t ea;

    g_assert_true(whpx_decode_mov(mov, sizeof(mov), sizeof(mov), false,
                                  &store));
    ea = whpx_mov_ea(&store, 0x1000, rdi, 0);
    g_assert_cmpuint(ea, ==, 0xffffff8012341000ULL);
    g_assert_true(whpx_mmio_address_valid(0xfebf1000, ea, ea, 4));

    g_assert_true(whpx_decode_mov(mov_across, sizeof(mov_across),
                                  sizeof(mov_across), false, &store));
    ea = whpx_mov_ea(&store, 0x1000, rdi, 0);
    g_assert_cmpuint(ea, ==, 0xffffff8012340ffeULL);
    g_assert_false(whpx_mmio_address_valid(0xfebf0ffe, ea, ea, 4));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/whpx-mmio/decode/stores", test_decode_stores);
    g_test_add_func("/whpx-mmio/decode/loads", test_decode_loads);
    g_test_add_func("/whpx-mmio/decode/refused", test_decode_refused);
    g_test_add_func("/whpx-mmio/effective-address", test_effective_address);
    g_test_add_func("/whpx-mmio/address-valid", test_address_valid);
    g_test_add_func("/whpx-mmio/read-value", test_read_value);
    g_test_add_func("/whpx-mmio/rflags", test_rflags);
    g_test_add_func("/whpx-mmio/doorbell-store", test_doorbell_store);
    return g_test_run();
}
