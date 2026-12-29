/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef WHPX_MMIO_H
#define WHPX_MMIO_H

#include <stdbool.h>
#include <stdint.h>
#include "exec/memattrs.h"

/*
 * A MOV of 4 or 8 bytes between memory and a register, or of 4 from an
 * immediate to memory: reg is a load's destination or a store's source.
 */
typedef struct WhpxMov {
    unsigned int len;
    unsigned int size;
    unsigned int reg;
    uint32_t value;
    bool immediate;
    bool has_base;
    unsigned int base_reg;
    bool has_index;
    unsigned int index_reg;
    unsigned int scale;
    bool rip_relative;
    int32_t disp;
} WhpxMov;

static inline uint64_t whpx_mov_ea(const WhpxMov *mov, uint64_t rip,
                                   uint64_t base, uint64_t index)
{
    if (mov->rip_relative) {
        base = rip + mov->len;
    }
    return base + index * mov->scale + mov->disp;
}

/* An access that is aligned to its size, 4 or 8, lies within one page. */
static inline bool whpx_mmio_address_valid(uint64_t gpa, uint64_t gva,
                                           uint64_t ea, unsigned int size)
{
    return ea == gva && (ea & (size - 1)) == 0 &&
           (gpa & 0xfff) == (ea & 0xfff);
}

/*
 * What a read's load gets, as from the emulator: all ones where nothing is at
 * the address, and 0 where the read is denied.
 */
static inline uint64_t whpx_mmio_read_value(MemTxResult result, uint64_t data,
                                            unsigned int size)
{
    if (result == MEMTX_DECODE_ERROR) {
        return size == 8 ? UINT64_MAX : UINT32_MAX;
    }
    return result == MEMTX_ACCESS_ERROR ? 0 : data;
}

/*
 * RFLAGS at an exit. A guest that single-steps (TF) is left to the emulator.
 * RF is no reason for that: on an Intel host it is set at every exit on a
 * memory access.
 */
#define WHPX_RFLAGS_TF (1ULL << 8)
#define WHPX_RFLAGS_RF (1ULL << 16)

static inline bool whpx_mmio_rflags_valid(uint64_t rflags)
{
    return !(rflags & WHPX_RFLAGS_TF);
}

/*
 * RFLAGS once the instruction is done, which clears RF: left set, it would
 * hide an instruction breakpoint on the next one from the guest.
 */
static inline uint64_t whpx_mmio_rflags_done(uint64_t rflags)
{
    return rflags & ~WHPX_RFLAGS_RF;
}

static inline uint32_t whpx_mov_read_le32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

/*
 * A load (0x8b) where @load is set, and else a store (0x89 or 0xc7 /0), of 4
 * bytes, or with REX.W of 8. A 64-bit store of an immediate, which is
 * sign-extended, is the emulator's.
 */
static inline bool whpx_decode_mov(const uint8_t *bytes,
                                   unsigned int available,
                                   unsigned int exit_len, bool load,
                                   WhpxMov *mov)
{
    unsigned int len = 0;
    uint8_t rex = 0;

    if (available < 2 || available > 16) {
        return false;
    }
    if ((bytes[0] & 0xf0) == 0x40) {
        rex = bytes[len++];
        if (available < 3) {
            return false;
        }
    }

    uint8_t opcode = bytes[len++];
    if (load ? opcode != 0x8b : opcode != 0x89 && opcode != 0xc7) {
        return false;
    }
    uint8_t modrm = bytes[len++];
    unsigned int mod = modrm >> 6;
    unsigned int reg = (modrm >> 3) & 7;
    unsigned int base = modrm & 7;
    bool immediate = opcode == 0xc7;
    bool has_sib = base == 4;
    unsigned int index = 4;
    unsigned int scale = 1;

    if (mod == 3 || (immediate && (reg != 0 || (rex & 8)))) {
        return false;
    }
    if (has_sib) {
        if (len == available) {
            return false;
        }
        uint8_t sib = bytes[len++];

        base = sib & 7;
        index = ((sib >> 3) & 7) + ((rex & 2) ? 8 : 0);
        scale = 1U << (sib >> 6);
    }
    /* mod=00/base=5 means disp32, with or without a SIB or REX.B. */
    bool has_base = mod != 0 || base != 5;
    unsigned int disp_size = (mod == 2 || !has_base) ? 4 : (mod == 1);
    const uint8_t *disp = bytes + len;

    len += disp_size;
    if (immediate) {
        len += 4;
    }
    if (len > available || (exit_len && len != exit_len)) {
        return false;
    }

    *mov = (WhpxMov) {
        .len = len,
        .size = (rex & 8) ? 8 : 4,
        .reg = reg + ((rex & 4) ? 8 : 0),
        .immediate = immediate,
        .has_base = has_base,
        .base_reg = base + ((rex & 1) ? 8 : 0),
        .has_index = index != 4,
        .index_reg = index,
        .scale = scale,
        .rip_relative = !has_sib && !has_base,
    };
    if (disp_size == 4) {
        mov->disp = (int32_t)whpx_mov_read_le32(disp);
    } else if (disp_size == 1) {
        mov->disp = (int8_t)*disp;
    }
    if (immediate) {
        mov->value = whpx_mov_read_le32(bytes + len - 4);
    }
    return true;
}

#endif
