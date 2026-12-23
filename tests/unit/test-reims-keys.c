/*
 * reims-graphics-pci: the keys the guest is told of as it hears again
 * (hw/display/reims-keys.h).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/display/reims-keys.h"

#define A 0x04
#define B 0x05
#define CAPS REIMS_KEYS_CAPS_LOCK
#define COMMAND 0xe3

static void assert_owed(ReimsKeys *keys, uint16_t usage, bool down)
{
    uint16_t next = 0;
    bool goes_down = false;

    g_assert_true(reims_keys_owed(keys, &next, &goes_down));
    g_assert_cmphex(next, ==, usage);
    g_assert_cmpint(goes_down, ==, down);
}

static void assert_none_owed(ReimsKeys *keys)
{
    uint16_t next = 0;
    bool goes_down = false;

    g_assert_false(reims_keys_owed(keys, &next, &goes_down));
}

static void test_a_guest_that_hears_is_told_at_once(void)
{
    ReimsKeys keys = { 0 };

    g_assert_true(reims_keys_event(&keys, A, true, true));
    g_assert_true(reims_keys_event(&keys, A, false, true));
    g_assert_true(reims_keys_event(&keys, CAPS, true, true));
    g_assert_true(reims_keys_event(&keys, CAPS, false, true));
    g_assert_false(reims_keys_event(&keys, REIMS_KEYS_USAGES, true, true));
    assert_none_owed(&keys);
}

static void test_a_key_let_go_while_it_did_not_comes_up(void)
{
    ReimsKeys keys = { 0 };

    reims_keys_event(&keys, A, true, true);
    reims_keys_event(&keys, COMMAND, true, true);
    g_assert_false(reims_keys_event(&keys, A, false, false));
    /* Pressed and let go, and pressed and held. */
    g_assert_false(reims_keys_event(&keys, B, true, false));
    g_assert_false(reims_keys_event(&keys, B, false, false));
    g_assert_false(reims_keys_event(&keys, B + 1, true, false));
    assert_owed(&keys, A, false);
    assert_owed(&keys, B + 1, true);
    assert_none_owed(&keys);
    /* ⌘ is held as it was, and its up is told as it comes. */
    g_assert_true(reims_keys_event(&keys, COMMAND, false, true));
    assert_none_owed(&keys);
}

static void test_caps_lock_toggles_as_often(void)
{
    ReimsKeys keys = { 0 };

    reims_keys_event(&keys, CAPS, true, false);
    reims_keys_event(&keys, CAPS, false, false);
    assert_owed(&keys, CAPS, true);
    assert_owed(&keys, CAPS, false);
    assert_none_owed(&keys);
    for (int i = 0; i < 2; i++) {
        reims_keys_event(&keys, CAPS, true, false);
        reims_keys_event(&keys, CAPS, false, false);
    }
    assert_none_owed(&keys);
    /* Still held: one press, its up to come. */
    reims_keys_event(&keys, CAPS, true, false);
    assert_owed(&keys, CAPS, true);
    assert_none_owed(&keys);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/reims-keys/hears",
                    test_a_guest_that_hears_is_told_at_once);
    g_test_add_func("/reims-keys/let-go",
                    test_a_key_let_go_while_it_did_not_comes_up);
    g_test_add_func("/reims-keys/caps-lock", test_caps_lock_toggles_as_often);
    return g_test_run();
}
