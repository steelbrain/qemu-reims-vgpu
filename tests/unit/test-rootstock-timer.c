/*
 * Which PCs Rootstock has a timer on under Windows
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "accel/rootstock/which-timer.h"

/* own_cpus of the monitors of 0.1.0-beta.5.1 and beta.7 */
enum { BETA_5_1 = 0x300, BETA_7 = 0x603700 };
/* What Windows says of the APIC's timer */
enum { RATE = 200000000 };

/* With the deadline timer, as on Intel's CPUs, nothing else is asked for. */
static void test_a_deadline_timer_is_enough(void)
{
    g_assert_null(timer_lacks(true, RATE, BETA_7));
    g_assert_null(timer_lacks(true, 0, BETA_7));
    g_assert_null(timer_lacks(true, RATE, BETA_5_1));
    g_assert_null(timer_lacks(true, 0, BETA_5_1));
}

/* Without one, as on AMD's, it takes the rate and a monitor that counts. */
static void test_the_other_takes_two_things(void)
{
    g_assert_null(timer_lacks(false, RATE, BETA_7));
    g_assert_cmpstr(timer_lacks(false, 0, BETA_7), ==,
                    "no rate of its other timer");
}

/* An old monitor is what the user can do something about, so it goes first. */
static void test_an_old_monitor_says_which_to_take(void)
{
    g_assert_nonnull(strstr(timer_lacks(false, RATE, BETA_5_1),
                            "take Rootstock 0.1.0-beta.6 or later"));
    g_assert_cmpstr(timer_lacks(false, 0, BETA_5_1), ==,
                    timer_lacks(false, RATE, BETA_5_1));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/rootstock-timer/deadline",
                    test_a_deadline_timer_is_enough);
    g_test_add_func("/rootstock-timer/rate", test_the_other_takes_two_things);
    g_test_add_func("/rootstock-timer/old-monitor",
                    test_an_old_monitor_says_which_to_take);
    return g_test_run();
}
