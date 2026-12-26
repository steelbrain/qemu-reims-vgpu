/*
 * A CPU that signs pointers with nothing (-cpu max,pauth-null=on)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <stdint.h>
#include <minilib.h>

#define PTR     0x0000000040123450UL
#define CODE    0x002a000000000000UL    /* bits a code would be in */
#define SCTLR_KEYS  ((1UL << 31) | (1UL << 30) | (1UL << 27) | (1UL << 13))

static int errors;

static void check(const char *what, uint64_t got, uint64_t want)
{
    if (got != want) {
        errors++;
        ml_printf("FAIL: %s: got %lx, not %lx\n", what, got, want);
    }
}

#define OP(insn, ptr, mod) ({                                           \
            uint64_t __p = (ptr);                                       \
            asm volatile(insn " %0, %1" : "+r" (__p)                    \
                         : "r" ((uint64_t)(mod)));                      \
            __p;                                                        \
})

#define XPAC(insn, ptr) ({                                              \
            uint64_t __p = (ptr);                                       \
            asm volatile(insn " %0" : "+r" (__p));                      \
            __p;                                                        \
})

#define KEY(name) do {                                                  \
        check("PAC" name, OP("pac" name, PTR, 7), PTR);                 \
        check("AUT" name, OP("aut" name, PTR, 7), PTR);                 \
        check("AUT" name " of a code", OP("aut" name, PTR | CODE, 7),   \
              PTR | CODE);                                              \
} while (0)

static uint64_t pacga(uint64_t val, uint64_t mod)
{
    uint64_t mac;

    asm volatile("pacga %0, %1, %2" : "=r" (mac) : "r" (val), "r" (mod));
    return mac;
}

/* An indirect call and a return that check their targets. */
static uint64_t call(void)
{
    uint64_t ret;

    asm volatile("mov x17, #7\n\t"
                 "adr x16, 1f\n\t"
                 "pacia x16, x17\n\t"
                 "blraa x16, x17\n\t"
                 "b 2f\n"
                 "1:\n\t"
                 "bti c\n\t"
                 "paciasp\n\t"
                 "mov %0, #42\n\t"
                 "retaa\n"
                 "2:"
                 : "=r" (ret) : : "x16", "x17", "x30");
    return ret;
}

int main(void)
{
    uint64_t val, mac;

    /* The CPU has PAuth and generic codes, by its ID registers. */
    asm volatile("mrs %0, id_aa64isar1_el1" : "=r" (val));
    if (!(val & 0xff0) || !(val >> 24 & 0xff)) {
        ml_printf("FAIL: ID_AA64ISAR1_EL1 is %lx\n", val);
        errors++;
    }

    asm volatile("msr s3_0_c2_c1_0, %1\n\t"     /* APIAKeyLo_EL1 */
                 "msr s3_0_c2_c3_0, %1\n\t"     /* APGAKeyLo_EL1 */
                 "mrs %0, sctlr_el1\n\t"
                 "orr %0, %0, %2\n\t"
                 "msr sctlr_el1, %0\n\t"
                 "isb"
                 : "=&r" (val) : "r" (0x1234567UL), "r" (SCTLR_KEYS));

    KEY("ia");
    KEY("ib");
    KEY("da");
    KEY("db");
    check("XPACI", XPAC("xpaci", PTR | CODE), PTR);
    check("XPACD", XPAC("xpacd", PTR | CODE), PTR);
    check("BLRAA and RETAA", call(), 42);

    /* A generic code is a value of its data, its modifier and its key. */
    mac = pacga(PTR, 7);
    check("PACGA's lower half", (uint32_t)mac, 0);
    asm volatile("msr s3_0_c2_c3_0, %0; isb" : : "r" (0x7654321UL));
    if (!mac || mac == pacga(PTR, 7) || pacga(PTR, 7) == pacga(PTR, 8) ||
        pacga(PTR, 7) == pacga(PTR + 8, 7)) {
        ml_printf("FAIL: PACGA\n");
        errors++;
    }

    ml_printf(errors ? "FAIL\n" : "OK\n");
    return errors != 0;
}
