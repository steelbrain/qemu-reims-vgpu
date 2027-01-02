/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Tests of when a VM pauses for memory that Windows refuses
 * (include/system/first-touch.h), with refusals at times of our own.
 */

#include "qemu/osdep.h"
#include "system/first-touch.h"

/* It waits for a second of refusals, says so once, and begins anew */
static void test_gives_up(void)
{
    int64_t since = 0;

    g_assert_false(first_touch_gives_up(&since, 5000));
    for (int ms = 10; ms < FIRST_TOUCH_PATIENCE_MS; ms += 10) {
        g_assert_false(first_touch_gives_up(&since, 5000 + ms));
    }
    g_assert_true(first_touch_gives_up(&since, 6000));
    /* The VM runs on once it is resumed, and the next refusal is a first. */
    g_assert_false(first_touch_gives_up(&since, 90000));
    g_assert_false(first_touch_gives_up(&since, 90999));
    g_assert_true(first_touch_gives_up(&since, 91000));
}

/* A commit that went well in between ends the run of refusals */
static void test_a_commit_between(void)
{
    int64_t since = 0;

    g_assert_false(first_touch_gives_up(&since, 1));
    since = 0;
    g_assert_false(first_touch_gives_up(&since, 2000));
    g_assert_false(first_touch_gives_up(&since, 2999));
    g_assert_true(first_touch_gives_up(&since, 3000));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/first-touch/gives_up", test_gives_up);
    g_test_add_func("/first-touch/a_commit_between", test_a_commit_between);
    return g_test_run();
}
