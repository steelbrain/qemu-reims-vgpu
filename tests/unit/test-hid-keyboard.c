/*
 * usb-kbd's reports: the keys the guest reads as the host's go down and up
 * (hw/input/hid.c), from the USB usage a window names a key by, through QEMU's
 * key maps (ui/input-keymap.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/timer.h"
#include "hw/input/hid.h"
#include "migration/vmstate.h"
#include "system/cpu-timers.h"

/* The guest's clock, which a test moves on. */
static int64_t now;

int64_t cpus_get_virtual_clock(void)
{
    return now;
}

void cpus_set_virtual_clock(int64_t new_time)
{
    now = new_time;
}

static const QemuInputHandler *handler;

QemuInputHandlerState *qemu_input_handler_register(DeviceState *dev,
                                                   const QemuInputHandler *h)
{
    handler = h;
    return (QemuInputHandlerState *)dev;
}

void qemu_input_handler_activate(QemuInputHandlerState *s)
{
}

void qemu_input_handler_unregister(QemuInputHandlerState *s)
{
}

void qemu_input_handler_set_leds_mask(QemuInputHandlerState *s, uint32_t leds)
{
}

/* The guest reads the keyboard only where a test polls it. */
static void changed(HIDState *hs)
{
}

static HIDState *keyboard(void)
{
    HIDState *hs = g_new0(HIDState, 1);

    hid_init(hs, HID_KEYBOARD, changed);
    return hs;
}

/* The key with USB usage @usage goes down or up on the host. */
static void key(HIDState *hs, uint8_t usage, bool down)
{
    QemuInputEvent evt = { .type = INPUT_EVENT_KIND_KEY };

    g_assert_cmpuint(usage, <, qemu_input_map_usb_to_linux_len);
    evt.key.key = qemu_input_map_usb_to_linux[usage];
    evt.key.down = down;
    g_assert_cmpuint(evt.key.key, !=, 0);
    handler->event((DeviceState *)hs, NULL, &evt);
}

/* The guest reads every report there is, the last of them in @report. */
static unsigned int read_all(HIDState *hs, uint8_t report[8])
{
    unsigned int reads = 0;

    while (hid_has_events(hs)) {
        g_assert_cmpint(hid_keyboard_poll(hs, report, 8), ==, 8);
        g_assert_cmpuint(++reads, <, 100);
    }
    return reads;
}

static void assert_nothing_down(const uint8_t report[8])
{
    static const uint8_t none[8];

    g_assert_cmpmem(report, 8, none, 8);
}

/* Keys of each kind, those past a PC keyboard's and the modifiers whole. */
static void test_each_key_arrives_as_itself(void)
{
    static const uint8_t keys[] = {
        0x04, 0x1d, 0x1e, 0x27, 0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x31, 0x35,
        0x39, 0x3a, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x4b, 0x4c, 0x4d,
        0x4e, 0x4f, 0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
        0x59, 0x63, 0x64, 0x65,
        /* keypad =, and F13 to F24 */
        0x67, 0x68, 0x69, 0x6a, 0x6b, 0x6c, 0x6d, 0x6e, 0x6f, 0x70, 0x71,
        0x72, 0x73,
        /* mute, volume up and volume down */
        0x7f, 0x80, 0x81,
        /* keypad comma, Ro, Katakana Hiragana, Yen, Henkan and Muhenkan */
        0x85, 0x87, 0x88, 0x89, 0x8a, 0x8b,
        /* JIS's keypad comma; Kana or Hangul, Eisu or Hanja */
        0x8c, 0x90, 0x91,
    };
    g_autofree HIDState *hs = keyboard();
    uint8_t report[8];

    for (size_t i = 0; i < ARRAY_SIZE(keys); i++) {
        const uint8_t alone[8] = { 0, 0, keys[i] };

        key(hs, keys[i], true);
        g_assert_cmpuint(read_all(hs, report), >, 0);
        g_assert_cmpmem(report, 8, alone, 8);
        key(hs, keys[i], false);
        g_assert_cmpuint(read_all(hs, report), >, 0);
        assert_nothing_down(report);
    }
    for (int i = 0; i < 8; i++) {
        const uint8_t alone[8] = { 1 << i };

        key(hs, 0xe0 + i, true);
        read_all(hs, report);
        g_assert_cmpmem(report, 8, alone, 8);
        key(hs, 0xe0 + i, false);
        read_all(hs, report);
        assert_nothing_down(report);
    }
}

/* B goes down and up until the queue takes no more. */
static void fill(HIDState *hs)
{
    for (int i = 0; i < 2 * QUEUE_LENGTH; i++) {
        key(hs, 0x05, true);
        key(hs, 0x05, false);
    }
    g_assert_cmpuint(hs->n, >=, QUEUE_LENGTH - 1);
}

/*
 * A key and a modifier let go while the queue is full come up once the guest
 * reads again, a key held then stays down and one pressed then goes down.
 */
static void test_a_full_queue_leaves_no_key_down(void)
{
    static const uint8_t held[8] = { 0x08, 0, 0x06, 0x07 };
    g_autofree HIDState *hs = keyboard();
    uint8_t report[8];

    key(hs, 0xe1, true);
    key(hs, 0x04, true);
    key(hs, 0x06, true);
    read_all(hs, report);
    fill(hs);
    key(hs, 0x04, false);
    key(hs, 0xe1, false);
    key(hs, 0xe3, true);
    key(hs, 0x07, true);
    read_all(hs, report);
    g_assert_cmpmem(report, 8, held, 8);
    /* The queue takes keys again. */
    key(hs, 0x06, false);
    key(hs, 0x07, false);
    key(hs, 0xe3, false);
    g_assert_false(hs->kbd.lost);
    read_all(hs, report);
    assert_nothing_down(report);
}

/* A VM saved with keys down gets them up as it is loaded. */
static void test_a_load_lifts_the_keys_of_the_save(void)
{
    g_autofree HIDState *hs = keyboard();
    uint8_t report[8];

    key(hs, 0xe3, true);
    key(hs, 0x04, true);
    read_all(hs, report);
    g_assert_cmpint(vmstate_hid_keyboard_device.post_load(hs, 1), ==, 0);
    g_assert_cmpuint(read_all(hs, report), ==, 1);
    assert_nothing_down(report);
}

/* The guest reads one report, as usb-kbd gives it. */
static void read_one(HIDState *hs, uint8_t report[8])
{
    g_assert_true(hid_has_events(hs));
    hid_set_next_idle(hs);
    g_assert_cmpint(hid_keyboard_poll(hs, report, 8), ==, 8);
}

/* Nothing changes for longer than the idle rate. */
static void idle(HIDState *hs)
{
    now += (hs->idle * 4 + 1) * SCALE_MS;
    qemu_clock_run_timers(QEMU_CLOCK_VIRTUAL);
}

/* The guest is told once that no key is down, and then no more. */
static void assert_told_once(HIDState *hs)
{
    uint8_t report[8];

    idle(hs);
    read_one(hs, report);
    assert_nothing_down(report);
    for (int i = 0; i < 3; i++) {
        idle(hs);
        g_assert_false(hid_has_events(hs));
    }
}

/* A keyboard whose guest sets an idle rate of 24 ms, as macOS does. */
static HIDState *idle_keyboard(void)
{
    HIDState *hs = keyboard();

    hs->idle = 6;
    hid_set_next_idle(hs);
    return hs;
}

static void test_an_idle_keyboard_falls_silent(void)
{
    HIDState *hs = idle_keyboard();
    uint8_t report[8];

    assert_told_once(hs);
    /* The guest sets a rate again, and resets the keyboard. */
    hid_set_next_idle(hs);
    assert_told_once(hs);
    hid_reset(hs);
    g_assert_cmpuint(hs->idle, ==, 0);
    idle(hs);
    g_assert_false(hid_has_events(hs));
    hs->idle = 6;
    hid_set_next_idle(hs);
    assert_told_once(hs);
    /* Its VM is loaded. */
    g_assert_cmpint(vmstate_hid_keyboard_device.post_load(hs, 1), ==, 0);
    read_one(hs, report);
    assert_nothing_down(report);
    assert_told_once(hs);
    hid_free(hs);
    g_free(hs);
}

/* A report comes again and again while a key or a modifier is down. */
static void test_a_held_key_repeats(void)
{
    static const uint8_t keys[] = { 0x04, 0xe1 };
    static const uint8_t held[][8] = { { 0, 0, 0x04 }, { 0x02 } };
    HIDState *hs = idle_keyboard();
    uint8_t report[8];

    assert_told_once(hs);
    for (int k = 0; k < ARRAY_SIZE(keys); k++) {
        key(hs, keys[k], true);
        for (int i = 0; i < 4; i++) {
            read_one(hs, report);
            g_assert_cmpmem(report, 8, held[k], 8);
            g_assert_false(hid_has_events(hs));
            idle(hs);
        }
        read_one(hs, report);
        /* Let go between two repeats, it is told at once. */
        key(hs, keys[k], false);
        read_one(hs, report);
        assert_nothing_down(report);
        assert_told_once(hs);
    }
    hid_free(hs);
    g_free(hs);
}

/* What happens while the guest doesn't read is there when it does. */
static void test_a_silent_keyboard_forgets_nothing(void)
{
    static const uint8_t a[8] = { 0, 0, 0x04 };
    HIDState *hs = idle_keyboard();
    uint8_t report[8];

    assert_told_once(hs);
    /* Down and up between two reads, and then a long time without one. */
    key(hs, 0x04, true);
    key(hs, 0x04, false);
    idle(hs);
    idle(hs);
    read_one(hs, report);
    g_assert_cmpmem(report, 8, a, 8);
    read_one(hs, report);
    assert_nothing_down(report);
    assert_told_once(hs);
    /* Let go with the queue full. */
    key(hs, 0x04, true);
    read_one(hs, report);
    fill(hs);
    key(hs, 0x04, false);
    g_assert_true(hs->kbd.lost);
    idle(hs);
    while (hs->n || hs->kbd.lost) {
        read_one(hs, report);
    }
    assert_nothing_down(report);
    assert_told_once(hs);
    hid_free(hs);
    g_free(hs);
}

int main(int argc, char **argv)
{
    qemu_init_clocks(NULL);
    /* It runs while a VM does. */
    qemu_clock_enable(QEMU_CLOCK_VIRTUAL, true);
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/hid-keyboard/keys", test_each_key_arrives_as_itself);
    g_test_add_func("/hid-keyboard/full-queue",
                    test_a_full_queue_leaves_no_key_down);
    g_test_add_func("/hid-keyboard/load",
                    test_a_load_lifts_the_keys_of_the_save);
    g_test_add_func("/hid-keyboard/idle", test_an_idle_keyboard_falls_silent);
    g_test_add_func("/hid-keyboard/held", test_a_held_key_repeats);
    g_test_add_func("/hid-keyboard/idle-unread",
                    test_a_silent_keyboard_forgets_nothing);
    return g_test_run();
}
