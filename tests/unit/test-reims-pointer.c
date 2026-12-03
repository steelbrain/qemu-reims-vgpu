/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/display/reims-pointer.h"

static void test_endpoints(void)
{
    /* Defaults and interior heads retain the old scale. */
    g_assert_cmpuint(reims_pointer_x(1919, 1920, 0, UINT32_MAX), ==, 1919);
    g_assert_cmpuint(reims_pointer_x(1919, 1920, 0, 1), ==, 1919);
    g_assert_cmpuint(reims_pointer_x(1919, 1920, 1, 1), ==, 1920);
    g_assert_cmpuint(reims_pointer_x(65535, 1920, 1, 1), ==, 1920);
    g_assert_cmpuint(reims_pointer_x(100, 1920, 1, 1), ==, 100);
    g_assert_cmpuint(reims_pointer_x(0, 1920, 1, 1), ==, 0);
    g_assert_cmpuint(reims_pointer_x(65535, 65535, 1, 1), ==, 65535);
    g_assert_cmpuint(reims_pointer_x(10, 0, 1, 1), ==, 0);
    g_assert_cmpuint(reims_pointer_x(10, 1, 1, 1), ==, 0);
}

static void test_bottom(void)
{
    g_assert_true(reims_pointer_bottom(100, 1079, 1920, 1080, 0));
    g_assert_false(reims_pointer_bottom(100, 1078, 1920, 1080, 0));
    g_assert_false(reims_pointer_bottom(100, 1079, 1920, 1080, 1));
    g_assert_false(reims_pointer_bottom(15, 1079, 1920, 1080, 0));
    g_assert_true(reims_pointer_bottom(16, 1079, 1920, 1080, 0));
    g_assert_true(reims_pointer_bottom(1903, 1079, 1920, 1080, 0));
    g_assert_false(reims_pointer_bottom(1904, 1079, 1920, 1080, 0));
    g_assert_false(reims_pointer_bottom(16, 1079, 32, 1080, 0));
    g_assert_false(reims_pointer_bottom(100, 0, 1920, 1, 0));
    g_assert_false(reims_pointer_bottom(0, 0, 0, 0, 0));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/reims-pointer/endpoints", test_endpoints);
    g_test_add_func("/reims-pointer/bottom", test_bottom);
    return g_test_run();
}
