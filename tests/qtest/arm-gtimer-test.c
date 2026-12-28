/*
 * QTest: the Arm generic timer against another clock of the machine
 *
 * The guest counts between two seconds of its real time clock that are an hour
 * apart, both on the virtual clock, and sleeps until a timer it set for the
 * end of that hour. The virtual clock follows the guest's instructions
 * (-icount) and skips its sleep, so the hour takes a few seconds.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"

/* The machine "virt" */
#define GICD                0x08000000
#define GICD_CTLR           (GICD + 0x000)
#define GICD_ISENABLER0     (GICD + 0x100)
#define GICC                0x08010000
#define GICC_CTLR           (GICC + 0x000)
#define GICC_PMR            (GICC + 0x004)
#define VIRTUAL_TIMER_IRQ   27

/* What the guest answers, 64 bits each */
#define ANSWERS             0x41000000
#define DONE                (ANSWERS + 0x20)

static const uint32_t hour_guest[] = {
    0xd2a12020, /*        mov x0, #0x9010000       PL031, its seconds first */
    0xd2a82002, /*        mov x2, #0x41000000      the answers */
    0xd53be005, /*        mrs x5, cntfrq_el0 */
    0xb940000a, /*        ldr w10, [x0] */
    0xb940000b, /* start: ldr w11, [x0]            until a second begins */
    0x6b0a017f, /*        cmp w11, w10 */
    0x54ffffc0, /*        b.eq start */
    0xd5033fdf, /*        isb */
    0xd53be048, /*        mrs x8, cntvct_el0 */
    0x5281c206, /*        mov w6, #3600 */
    0x9b0620ac, /*        madd x12, x5, x6, x8 */
    0xd51be34c, /*        msr cntv_cval_el0, x12 */
    0xd2800027, /*        mov x7, #1 */
    0xd51be327, /*        msr cntv_ctl_el0, x7 */
    0xd5033fdf, /*        isb */
    0xd280000d, /*        mov x13, #0 */
    0xd503207f, /* sleep: wfi */
    0x910005ad, /*        add x13, x13, #1 */
    0xd5033fdf, /*        isb */
    0xd53be327, /*        mrs x7, cntv_ctl_el0 */
    0x3617ff87, /*        tbz w7, #2, sleep        until it says ISTATUS */
    0xd53be049, /*        mrs x9, cntvct_el0 */
    0xd51be33f, /*        msr cntv_ctl_el0, xzr */
    0xb940000a, /*        ldr w10, [x0] */
    0xb940000e, /* end:   ldr w14, [x0]            until a second begins */
    0x6b0a01df, /*        cmp w14, w10 */
    0x54ffffc0, /*        b.eq end */
    0xd5033fdf, /*        isb */
    0xd53be04f, /*        mrs x15, cntvct_el0 */
    0x4b0b01ce, /*        sub w14, w14, w11 */
    0xcb0801ef, /*        sub x15, x15, x8 */
    0xcb0c0129, /*        sub x9, x9, x12 */
    0xa9003c4e, /*        stp x14, x15, [x2]       seconds, their counts */
    0xa9013449, /*        stp x9, x13, [x2, #16]   counts late, and wakeups */
    0xd5033fbf, /*        dmb sy */
    0xf9001045, /*        str x5, [x2, #32]        done */
    0xd503207f, /* stop:  wfi */
    0x17ffffff, /*        b stop */
};

/* No interrupt is enabled, so that only the time ends its waits. */
static const uint32_t wait_guest[] = {
    0xd2a82002, /*        mov x2, #0x41000000      the answers */
    0xd53be005, /*        mrs x5, cntfrq_el0 */
    0x52800146, /*        mov w6, #10 */
    0xd5033f5f, /*        clrex                    no exclusive access */
    0xd50320bf, /*        sevl */
    0xd503205f, /*        wfe                      and no event is left */
    0xd5033fdf, /*        isb */
    0xd53be048, /*        mrs x8, cntvct_el0 */
    0x9b0620ac, /*        madd x12, x5, x6, x8     in ten seconds */
    0xd503102c, /*        wfit x12 */
    0xd5033fdf, /*        isb */
    0xd53be049, /*        mrs x9, cntvct_el0 */
    0xcb0c0129, /*        sub x9, x9, x12 */
    0xf9000049, /*        str x9, [x2]             counts late */
    0x9b0630ac, /*        madd x12, x5, x6, x12    and ten more */
    0xd50320bf, /*        sevl */
    0xd503205f, /*        wfe */
    0xd503100c, /*        wfet x12 */
    0xd5033fdf, /*        isb */
    0xd53be049, /*        mrs x9, cntvct_el0 */
    0xcb0c0129, /*        sub x9, x9, x12 */
    0xf9000449, /*        str x9, [x2, #8]         counts late */
    0xd5033fbf, /*        dmb sy */
    0xf9001045, /*        str x5, [x2, #32]        done */
    0xd503207f, /* stop:  wfi */
    0x17ffffff, /*        b stop */
};

/* Runs @guest until it is done, and leaves its answers in @answers. */
static void run_guest(const char *cpu, uint64_t hz, const uint32_t *guest,
                      size_t size, uint64_t answers[4])
{
    g_autofree char *kernel = NULL;
    g_autofree uint32_t *code = g_malloc(size);
    QTestState *qts;
    gint64 end;
    int fd;

    for (int i = 0; i < size / sizeof(*code); i++) {
        code[i] = cpu_to_le32(guest[i]);
    }
    fd = g_file_open_tmp("qtest-arm-gtimer-XXXXXX", &kernel, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, code, size), ==, size);
    close(fd);

    qts = qtest_initf("-S -accel tcg -icount shift=7,sleep=off -rtc clock=vm "
                      "-machine virt,gic-version=2 -cpu %s,cntfrq=%" PRIu64 " "
                      "-nodefaults -display none -kernel %s", cpu, hz, kernel);
    qtest_writel(qts, GICD_ISENABLER0, 1u << VIRTUAL_TIMER_IRQ);
    qtest_writel(qts, GICD_CTLR, 1);
    qtest_writel(qts, GICC_PMR, 0xff);
    qtest_writel(qts, GICC_CTLR, 1);
    qtest_qmp_assert_success(qts, "{ 'execute': 'cont' }");

    end = g_get_monotonic_time() + 120 * G_USEC_PER_SEC;
    while (qtest_readq(qts, DONE) != hz) {
        g_assert_cmpint(g_get_monotonic_time(), <, end);
        g_usleep(10 * 1000);
    }
    for (int i = 0; i < 4; i++) {
        answers[i] = qtest_readq(qts, ANSWERS + i * 8);
    }
    qtest_quit(qts);
    unlink(kernel);
}

/* The counter keeps time, and a timer comes when it reaches its value. */
static void test_hour(const void *opaque)
{
    uint64_t hz = *(const uint64_t *)opaque;
    /* What the guest takes to see a second begin, or its timer's interrupt */
    uint64_t slack = hz / 1000;
    uint64_t answers[4];

    run_guest("cortex-a57", hz, hour_guest, sizeof(hour_guest), answers);
    g_assert_cmpuint(answers[0], >=, 3600);
    g_assert_cmpuint(answers[1], >, answers[0] * hz - slack);
    g_assert_cmpuint(answers[1], <, answers[0] * hz + slack);
    /* Negative, and so huge, where the timer came too early */
    g_assert_cmpuint(answers[2], <, slack);
    g_assert_cmpuint(answers[3], ==, 1);
}

/* WFIT and WFET wait for as long as they are told. */
static void test_wait_with_timeout(void)
{
    uint64_t hz = 24000000;
    uint64_t answers[4];

    run_guest("max", hz, wait_guest, sizeof(wait_guest), answers);
    g_assert_cmpuint(answers[0], <, hz / 1000);
    g_assert_cmpuint(answers[1], <, hz / 1000);
}

int main(int argc, char **argv)
{
    /* Apple's CPUs have the first. A period of the second is 16 ns. */
    static const uint64_t apple = 24000000, whole = 62500000;

    g_test_init(&argc, &argv, NULL);

    if (qtest_has_accel("tcg") && qtest_has_machine("virt")) {
        qtest_add_data_func("/arm-gtimer/hour/24MHz", &apple, test_hour);
        qtest_add_data_func("/arm-gtimer/hour/62.5MHz", &whole, test_hour);
        qtest_add_func("/arm-gtimer/wait-with-timeout", test_wait_with_timeout);
    }

    return g_test_run();
}
