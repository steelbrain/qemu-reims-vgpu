/*
 * reims-graphics-pci: where a window's pointer goes on the guest's tablet
 * (hw/display/reims-pointer.h).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/host-utils.h"
#include "hw/display/reims-pointer.h"

/* The tablet's value for @at, as QEMU's input layer scales it. */
static uint64_t tablet(uint16_t at, uint16_t size)
{
    return muldiv64(reims_pointer_axis(at, size), 0x7fff, MAX(size, 1));
}

static void test_each_pixel_but_the_last_goes_as_itself(void)
{
    g_assert_cmpuint(reims_pointer_axis(0, 2016), ==, 0);
    g_assert_cmpuint(reims_pointer_axis(1, 2016), ==, 1);
    g_assert_cmpuint(reims_pointer_axis(1007, 2016), ==, 1007);
    g_assert_cmpuint(reims_pointer_axis(2014, 2016), ==, 2014);
    g_assert_cmpuint(tablet(0, 2016), ==, 0);
    g_assert_cmpuint(tablet(2014, 2016), ==, 0x7fde);
}

static void test_the_last_pixel_goes_as_the_tablet_s_maximum(void)
{
    g_assert_cmpuint(reims_pointer_axis(2015, 2016), ==, 2016);
    g_assert_cmpuint(reims_pointer_axis(1259, 1260), ==, 1260);
    g_assert_cmpuint(tablet(2015, 2016), ==, 0x7fff);
    g_assert_cmpuint(tablet(1259, 1260), ==, 0x7fff);
    /* What it went as before: 0x7fee and 0x7fe4, short of the last pixel. */
    g_assert_cmpuint(muldiv64(2015, 0x7fff, 2016), ==, 0x7fee);
    g_assert_cmpuint(muldiv64(1259, 0x7fff, 1260), ==, 0x7fe4);
}

static void test_past_the_last_pixel_holds_at_it(void)
{
    g_assert_cmpuint(reims_pointer_axis(2016, 2016), ==, 2016);
    g_assert_cmpuint(reims_pointer_axis(65535, 2016), ==, 2016);
    g_assert_cmpuint(reims_pointer_axis(65535, 65535), ==, 65535);
    g_assert_cmpuint(tablet(65535, 2016), ==, 0x7fff);
}

static void test_a_display_of_one_pixel_has_its_first_alone(void)
{
    g_assert_cmpuint(reims_pointer_axis(0, 1), ==, 0);
    g_assert_cmpuint(reims_pointer_axis(10, 1), ==, 0);
    g_assert_cmpuint(reims_pointer_axis(10, 0), ==, 0);
    g_assert_cmpuint(tablet(10, 1), ==, 0);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/reims-pointer/pixels",
                    test_each_pixel_but_the_last_goes_as_itself);
    g_test_add_func("/reims-pointer/last-pixel",
                    test_the_last_pixel_goes_as_the_tablet_s_maximum);
    g_test_add_func("/reims-pointer/past-the-last-pixel",
                    test_past_the_last_pixel_holds_at_it);
    g_test_add_func("/reims-pointer/one-pixel",
                    test_a_display_of_one_pixel_has_its_first_alone);
    return g_test_run();
}
