/*
 * A vmapple VM saved and loaded: what its AES engine and its clock were in the
 * middle of; and its counter over a stop and a save, for a guest that sets its
 * clock itself and for one that does not.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#ifdef CONFIG_DARWIN
#include <sys/sysctl.h>
#endif

#define AES             0x30220000
#define AES_IRQ_STATUS  (AES + 0x18)
#define AES_IRQ_ENABLE  (AES + 0x1c)
#define AES_FLAG_INFO   (AES + 0x30)
#define AES_FIFO        (AES + 0x200)
#define AVP_RTC         0x30240000
#define AVP_RTC_COUNTER (AVP_RTC + 0x00)
#define AVP_RTC_CTRL    (AVP_RTC + 0x18)
#define AVP_RTC_INT_EN  (AVP_RTC + 0x20)
#define RAM             0x100000000ULL

/* What the guest writes, 64 bits each */
#define COUNT           RAM
#define FREQUENCY       (RAM + 8)

/* The firmware: writes the counter to memory, for ever. */
static const uint32_t firmware[] = {
    0xd2c00022, /*        mov x2, #0x100000000 */
    0xd53be009, /*        mrs x9, cntfrq_el0 */
    0xf9000449, /*        str x9, [x2, #8] */
    0xd5033fdf, /* next:  isb */
    0xd53be048, /*        mrs x8, cntvct_el0 */
    0xf9000048, /*        str x8, [x2] */
    0x17fffffd, /*        b next */
};

static char *bios;
static char *state;

static QTestState *start(const char *accel, const char *more)
{
    return qtest_initf("%s -machine vmapple -m 64 -bios %s -nodefaults "
                       "-display none "
                       "-drive if=pflash,unit=0,format=raw,file=null-co:// "
                       "-drive if=pflash,unit=1,format=raw,file=null-co:// %s",
                       accel, bios, more);
}

static void await_migration(QTestState *s)
{
    for (;;) {
        QDict *rsp = qtest_qmp_assert_success_ref(
            s, "{ 'execute': 'query-migrate' }");
        const char *status = qdict_get_try_str(rsp, "status");
        bool done = !g_strcmp0(status, "completed");

        g_assert_cmpstr(status, !=, "failed");
        qobject_unref(rsp);
        if (done) {
            return;
        }
        g_usleep(10 * 1000);
    }
}

static void save(QTestState *s)
{
    g_autofree char *uri = g_strdup_printf("file:%s", state);

    qtest_qmp_assert_success(s, "{ 'execute': 'migrate',"
                             "  'arguments': { 'uri': %s } }", uri);
    await_migration(s);
    qtest_quit(s);
}

static QTestState *load(const char *accel)
{
    g_autofree char *more = g_strdup_printf("-S -incoming file:%s", state);
    QTestState *s = start(accel, more);

    await_migration(s);
    return s;
}

/* AES-128-ECB of the block 00 11 22 ... ff, FIPS 197's example C.1 */
static void test_aes(void)
{
    static const uint8_t key[16] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
    };
    static const uint8_t plain[16] = {
        0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
        0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff,
    };
    static const uint8_t cipher[16] = {
        0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
        0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a,
    };
    uint64_t from = RAM + 0x1000, to = RAM + 0x2000;
    uint8_t got[16];
    QTestState *s = start("", "");

    qtest_memwrite(s, from, plain, sizeof(plain));
    qtest_writel(s, AES_IRQ_ENABLE, 0x24);
    /* The key: encrypt, ECB, 128 bits, the words that follow */
    qtest_writel(s, AES_FIFO, 0x1u << 28 | 1u << 20);
    for (int i = 0; i < 4; i++) {
        qtest_writel(s, AES_FIFO, ldl_le_p(key + i * 4));
    }
    /* A flag, which raises the interrupt and stays */
    qtest_writel(s, AES_FIFO, 0x8u << 28 | 1u << 27 | 0x5a);
    g_assert_cmphex(qtest_readl(s, AES_IRQ_STATUS), ==, 0x20);
    /* Half of a DATA command */
    qtest_writel(s, AES_FIFO, 0x5u << 28 | sizeof(plain));
    qtest_writel(s, AES_FIFO, (from >> 32) << 16 | to >> 32);
    save(s);

    s = load("");
    g_assert_cmphex(qtest_readl(s, AES_IRQ_STATUS), ==, 0x20);
    g_assert_cmphex(qtest_readl(s, AES_IRQ_ENABLE), ==, 0x24);
    g_assert_cmphex(qtest_readl(s, AES_FLAG_INFO), ==, 0x5a);
    /* The other half */
    qtest_writel(s, AES_FIFO, from);
    qtest_writel(s, AES_FIFO, to);
    qtest_memread(s, to, got, sizeof(got));
    g_assert_cmpmem(got, sizeof(got), cipher, sizeof(cipher));
    g_assert_cmphex(qtest_readl(s, AES_IRQ_STATUS), ==, 0x20);
    qtest_quit(s);
}

static void test_avp_rtc(void)
{
    QTestState *s = start("", "");
    int64_t now;

    qtest_writeq(s, AVP_RTC_CTRL, 1);
    qtest_writeq(s, AVP_RTC_INT_EN, 6);
    save(s);

    s = load("");
    g_assert_cmphex(qtest_readq(s, AVP_RTC_CTRL), ==, 1);
    g_assert_cmphex(qtest_readq(s, AVP_RTC_INT_EN), ==, 6);
    /* It is the host's time of day, whatever the save's was. */
    now = g_get_real_time();
    g_assert_cmpint(ABS((int64_t)qtest_readq(s, AVP_RTC_COUNTER) - now), <,
                    60 * G_USEC_PER_SEC);
    qtest_quit(s);
}

/* Lets the VM's guest count, and stops it: `*saved` is its last count. */
static void stop(QTestState *s, uint64_t *saved)
{
    uint64_t before = qtest_readq(s, COUNT);

    while (qtest_readq(s, COUNT) == before) {
        g_usleep(1000);
    }
    qtest_qmp_assert_success(s, "{ 'execute': 'stop' }");
    *saved = qtest_readq(s, COUNT);
}

/*
 * Runs the VM, whose guest last counted `saved`, and holds what its counter
 * gained in between against the second and more that the VM was away for: all
 * of it where `counts`, else none.
 */
static void run(QTestState *s, uint64_t saved, bool counts)
{
    uint64_t hz = qtest_readq(s, FREQUENCY), count;
    int64_t running, ran, went;

    g_assert_cmpuint(qtest_readq(s, COUNT), ==, saved);
    running = g_get_monotonic_time();
    qtest_qmp_assert_success(s, "{ 'execute': 'cont' }");
    do {
        g_usleep(1000);
        count = qtest_readq(s, COUNT);
    } while (count == saved);
    ran = g_get_monotonic_time();
    went = (count - saved) * 1000 / (hz / 1000);
    g_test_message("the counter went on by %.6f s in %.6f s", went / 1e6,
                   (ran - running) / 1e6);
    g_assert_cmpuint(count, >, saved);
    if (counts) {
        g_assert_cmpint(went, >=, G_USEC_PER_SEC);
        return;
    }
    /*
     * The vCPU may have waited for the host before the stop, past its last
     * count, but not for the second that the VM was away for.
     */
    g_assert_cmpint(went, <, ran - running + G_USEC_PER_SEC / 2);
}

static void stay_away(void)
{
    g_usleep(G_USEC_PER_SEC + G_USEC_PER_SEC / 10);
}

/*
 * A guest that said that it sets its clock itself (system/guest-clock.h) has a
 * counter that goes on from a stop, under every accelerator, until its machine
 * is reset. Any other guest's counts the stop under HVF and KVM, as its clock
 * follows it, and never under TCG.
 */
static void test_stop_counter(const void *accel)
{
    bool counts = !strstr(accel, "tcg");
    QTestState *s = start(accel, "");
    uint64_t saved;

    stop(s, &saved);
    stay_away();
    run(s, saved, counts);

    qtest_guest_sets_clock(s);
    stop(s, &saved);
    stay_away();
    run(s, saved, false);

    qtest_system_reset(s);
    stop(s, &saved);
    stay_away();
    run(s, saved, counts);
    qtest_quit(s);
}

/* One that is reset while it is stopped takes nothing over from the stop. */
static void test_reset_counter(const void *accel)
{
    QTestState *s = start(accel, "");
    uint64_t saved;

    qtest_guest_sets_clock(s);
    stop(s, &saved);
    stay_away();
    qtest_system_reset_nowait(s);
    qtest_qmp_eventwait(s, "RESET");
    run(s, saved, !strstr(accel, "tcg"));
    qtest_quit(s);
}

/*
 * Every saved VM's counter goes on from the save, and at the stops after it as
 * its guest said before it.
 */
static void save_counter(const char *accel, bool sets)
{
    QTestState *s = start(accel, "");
    uint64_t saved;

    if (sets) {
        qtest_guest_sets_clock(s);
    }
    stop(s, &saved);
    save(s);
    stay_away();

    s = load(accel);
    run(s, saved, false);
    stop(s, &saved);
    stay_away();
    run(s, saved, !sets && !strstr(accel, "tcg"));
    qtest_quit(s);
}

static void test_save_counter(const void *accel)
{
    save_counter(accel, false);
}

static void test_save_counter_set(const void *accel)
{
    save_counter(accel, true);
}

static bool hvf_works(void)
{
#ifdef CONFIG_DARWIN
    /* A Mac that is a VM itself may have no HVF, though its QEMU has. */
    int has = 0;
    size_t size = sizeof(has);

    return qtest_has_accel("hvf") &&
           !sysctlbyname("kern.hv_support", &has, &size, NULL, 0) && has;
#else
    return false;
#endif
}

static bool kvm_works(void)
{
    return !strcmp(qtest_get_arch(), "aarch64") && qtest_has_accel("kvm") &&
           !access("/dev/kvm", R_OK | W_OK);
}

static void add_counter_tests(const char *name, const char *accel)
{
    static const struct {
        const char *name;
        void (*fn)(const void *accel);
    } tests[] = {
        { "stop", test_stop_counter },
        { "reset", test_reset_counter },
        { "save", test_save_counter },
        { "save-set", test_save_counter_set },
    };

    for (int i = 0; i < ARRAY_SIZE(tests); i++) {
        g_autofree char *path = g_strdup_printf("/vmapple/counter/%s/%s", name,
                                                tests[i].name);

        qtest_add_data_func(path, accel, tests[i].fn);
    }
}

int main(int argc, char **argv)
{
    int fd, ret;

    g_test_init(&argc, &argv, NULL);

    if (!qtest_has_machine("vmapple")) {
        g_test_skip("this QEMU has no vmapple machine");
        return g_test_run();
    }
    fd = g_file_open_tmp("qtest-vmapple-save-XXXXXX", &bios, NULL);
    g_assert_cmpint(fd, >=, 0);
    for (int i = 0; i < ARRAY_SIZE(firmware); i++) {
        uint32_t word = cpu_to_le32(firmware[i]);

        g_assert_cmpint(write(fd, &word, sizeof(word)), ==, sizeof(word));
    }
    close(fd);
    state = g_strdup_printf("%s.state", bios);

    qtest_add_func("/vmapple/save/aes", test_aes);
    qtest_add_func("/vmapple/save/avp-rtc", test_avp_rtc);
    if (qtest_has_accel("tcg")) {
        add_counter_tests("tcg", "-accel tcg");
    }
    if (hvf_works()) {
        add_counter_tests("hvf", "-accel hvf");
    }
    if (kvm_works()) {
        add_counter_tests("kvm", "-accel kvm");
    }
    ret = g_test_run();

    unlink(bios);
    unlink(state);
    g_free(bios);
    g_free(state);
    return ret;
}
