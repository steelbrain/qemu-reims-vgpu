/*
 * More CPUs than one list of an SGI's targets has: a vmapple machine numbers
 * them in a row in affinity 0, starts each by that number, and each gets the
 * interrupt that is sent to it alone.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "libqtest.h"

#define GICD_TYPER      0x10000004
#define GICD_TYPER_RSS  BIT(26)
#define ICC_CTLR_RSS    BIT(18)
#define RAM             0x100000000ULL
#define TIMEOUT_US      (60 * 1000 * 1000)

/* What the guest finds and writes, 64 bits each */
#define CPUS            RAM
#define ICC_CTLR        (RAM + 8)
#define ANSWER(n)       (RAM + (n) * 32)
#define NUMBER(n)       (RAM + (n) * 32 + 8)
#define INTERRUPT(n)    (RAM + (n) * 32 + 16)

/* The firmware. x1 is a CPU's number, x2 the RAM, x4 this CPU's place there. */
static const uint32_t firmware[] = {
    0xd2c00022, /*        mov  x2, #0x100000000 */
    0x52800240, /*        mov  w0, #0x12 */
    0xd2a20009, /*        mov  x9, #0x10000000 */
    /* GICD_CTLR: affinity routing, group 1 */
    0xb9000120, /*        str  w0, [x9] */
    0xd2800021, /*        mov  x1, #1 */
    0xd2800060, /* start: mov  x0, #3 */
    0xf2b88000, /*        movk x0, #0xc400, lsl #16  -- PSCI's CPU_ON */
    0x100003a2, /*        adr  x2, other */
    0xaa0103e3, /*        mov  x3, x1 */
    0xd4000002, /*        hvc  #0 */
    0xd2c00022, /*        mov  x2, #0x100000000 */
    0x8b011444, /*        add  x4, x2, x1, lsl #5 */
    0xf9000080, /*        str  x0, [x4]  -- its answer */
    0x91000421, /*        add  x1, x1, #1 */
    0xf9400045, /*        ldr  x5, [x2]  -- how many there are */
    0xeb05003f, /*        cmp  x1, x5 */
    0x54fffea3, /*        b.lo start */
    0xd2800021, /*        mov  x1, #1 */
    0x8b011444, /* send:  add  x4, x2, x1, lsl #5 */
    0xf9400480, /* 1:     ldr  x0, [x4, #8] */
    0xb4ffffe0, /*        cbz  x0, 1b */
    0xd2800020, /*        mov  x0, #1 */
    0x9ac12000, /*        lsl  x0, x0, x1 */
    0xd344fc26, /*        lsr  x6, x1, #4 */
    0xd37cecc7, /*        lsl  x7, x6, #4 */
    0x9ac72400, /*        lsr  x0, x0, x7  -- 1 << x1 % 16 */
    0xaa06b000, /*        orr  x0, x0, x6, lsl #44  -- the range */
    0xb2680000, /*        orr  x0, x0, #1 << 24  -- SGI 1 */
    0xd518cba0, /*        msr  s3_0_c12_c11_5, x0  -- ICC_SGI1R_EL1 */
    0x91000421, /*        add  x1, x1, #1 */
    0xeb05003f, /*        cmp  x1, x5 */
    0x54fffe63, /*        b.lo send */
    0xd538cc80, /*        mrs  x0, s3_0_c12_c12_4  -- ICC_CTLR_EL1 */
    0xf9000440, /*        str  x0, [x2, #8] */
    0xd503207f, /* 2:     wfi */
    0x17ffffff, /*        b    2b */
    0xaa0003e1, /* other: mov  x1, x0 */
    0xd2c00022, /*        mov  x2, #0x100000000 */
    0x8b011444, /*        add  x4, x2, x1, lsl #5 */
    0xd2a20029, /*        mov  x9, #0x10010000 */
    0x8b014529, /*        add  x9, x9, x1, lsl #17  -- its redistributor */
    0xb900153f, /*        str  wzr, [x9, #0x14]  -- GICR_WAKER */
    0x91404129, /*        add  x9, x9, #0x10, lsl #12 */
    0x12800000, /*        mov  w0, #-1 */
    0xb9008120, /*        str  w0, [x9, #0x80]  -- GICR_IGROUPR0 */
    0x52800040, /*        mov  w0, #2 */
    0xb9010120, /*        str  w0, [x9, #0x100]  -- GICR_ISENABLER0 */
    0xd2801fe0, /*        mov  x0, #0xff */
    0xd5184600, /*        msr  s3_0_c4_c6_0, x0  -- ICC_PMR_EL1 */
    0xd2800020, /*        mov  x0, #1 */
    0xd518cce0, /*        msr  s3_0_c12_c12_7, x0  -- ICC_IGRPEN1_EL1 */
    0xd5033fdf, /*        isb */
    0xd53800a0, /*        mrs  x0, mpidr_el1 */
    0xf9000480, /*        str  x0, [x4, #8] */
    0xd503207f, /* 3:     wfi */
    0xd538cc00, /*        mrs  x0, s3_0_c12_c12_0  -- ICC_IAR1_EL1 */
    0xf100041f, /*        cmp  x0, #1 */
    0x54ffffa1, /*        b.ne 3b */
    0xf9000880, /*        str  x0, [x4, #16] */
    0xd503207f, /* 4:     wfi */
    0x17ffffff, /*        b    4b */
};

static char *bios;

static uint64_t await(QTestState *s, uint64_t at)
{
    int64_t end = g_get_monotonic_time() + TIMEOUT_US;
    uint64_t value;

    while (!(value = qtest_readq(s, at)) && g_get_monotonic_time() < end) {
        g_usleep(1000);
    }
    return value;
}

static void test_cpus(const void *data)
{
    unsigned int cpus = GPOINTER_TO_UINT(data), n;
    bool ranges = cpus > 16;
    QTestState *s = qtest_initf(
        "-accel tcg -machine vmapple -m 64 -smp %u -bios %s -nodefaults "
        "-display none -S "
        "-drive if=pflash,unit=0,format=raw,file=null-co:// "
        "-drive if=pflash,unit=1,format=raw,file=null-co://", cpus, bios);

    g_assert_cmphex(qtest_readl(s, GICD_TYPER) & GICD_TYPER_RSS, ==,
                    ranges ? GICD_TYPER_RSS : 0);
    qtest_writeq(s, CPUS, cpus);
    for (n = 1; n < cpus; n++) {
        qtest_writeq(s, ANSWER(n), 1);
    }
    qtest_qmp_assert_success(s, "{ 'execute': 'cont' }");
    for (n = 1; n < cpus; n++) {
        /* U and MT aside, the number is all there is */
        g_assert_cmphex(await(s, NUMBER(n)) & 0xff00ffffffULL, ==, n);
        g_assert_cmpint(qtest_readq(s, ANSWER(n)), ==, 0);
    }
    for (n = 1; n < cpus; n++) {
        g_assert_cmpint(await(s, INTERRUPT(n)), ==, 1);
    }
    g_assert_cmphex(await(s, ICC_CTLR) & ICC_CTLR_RSS, ==,
                    ranges ? ICC_CTLR_RSS : 0);
    qtest_quit(s);
}

int main(int argc, char **argv)
{
    uint32_t code[ARRAY_SIZE(firmware)];
    int ret, fd;

    g_test_init(&argc, &argv, NULL);
    if (!qtest_has_accel("tcg")) {
        g_test_skip("the CPUs run the firmware under TCG");
        return g_test_run();
    }
    for (int i = 0; i < ARRAY_SIZE(firmware); i++) {
        code[i] = cpu_to_le32(firmware[i]);
    }
    fd = g_file_open_tmp("vmapple-cpus-XXXXXX", &bios, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(qemu_write_full(fd, code, sizeof(code)), ==, sizeof(code));
    close(fd);

    qtest_add_data_func("/vmapple/cpus/16", GUINT_TO_POINTER(16), test_cpus);
    qtest_add_data_func("/vmapple/cpus/24", GUINT_TO_POINTER(24), test_cpus);
    qtest_add_data_func("/vmapple/cpus/32", GUINT_TO_POINTER(32), test_cpus);
    ret = g_test_run();
    unlink(bios);
    g_free(bios);
    return ret;
}
