/*
 * QEMU HID devices
 *
 * Copyright (c) 2005 Fabrice Bellard
 * Copyright (c) 2007 OpenMoko, Inc.  (andrew@openedhand.com)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "ui/console.h"
#include "ui/input.h"
#include "qemu/timer.h"
#include "hw/input/hid.h"
#include "migration/vmstate.h"
#include "trace.h"

#define HID_USAGE_ERROR_ROLLOVER        0x01
#define HID_USAGE_POSTFAIL              0x02
#define HID_USAGE_ERROR_UNDEFINED       0x03

/* Indices are QEMU keycodes, values are from HID Usage Table.  Indices
 * above 0x80 are for keys that come after 0xe0 or 0xe1+0x1d or 0xe1+0x9d.  */
static const uint8_t hid_usage_keys[0x100] = {
    0x00, 0x29, 0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23,
    0x24, 0x25, 0x26, 0x27, 0x2d, 0x2e, 0x2a, 0x2b,
    0x14, 0x1a, 0x08, 0x15, 0x17, 0x1c, 0x18, 0x0c,
    0x12, 0x13, 0x2f, 0x30, 0x28, 0xe0, 0x04, 0x16,
    0x07, 0x09, 0x0a, 0x0b, 0x0d, 0x0e, 0x0f, 0x33,
    0x34, 0x35, 0xe1, 0x31, 0x1d, 0x1b, 0x06, 0x19,
    0x05, 0x11, 0x10, 0x36, 0x37, 0x38, 0xe5, 0x55,
    0xe2, 0x2c, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e,
    0x3f, 0x40, 0x41, 0x42, 0x43, 0x53, 0x47, 0x5f,
    0x60, 0x61, 0x56, 0x5c, 0x5d, 0x5e, 0x57, 0x59,
    0x5a, 0x5b, 0x62, 0x63, 0x46, 0x6b, 0x64, 0x44,
    0x45, 0x67, 0x6f, 0x00, 0x8c, 0x68, 0x69, 0x6a,
    0xe8, 0xe9, 0x00, 0x00, 0x74, 0x7d, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x72, 0x00, 0x73,
    0x88, 0x91, 0x90, 0x87, 0x70, 0x00, 0x94, 0x93,
    0x92, 0x8a, 0x00, 0x8b, 0x00, 0x89, 0x85, 0x65,

    0x00, 0x00, 0x00, 0x6c, 0x6e, 0x79, 0x00, 0x7a,
    0x00, 0x00, 0x00, 0x00, 0x77, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x58, 0xe4, 0x76, 0x00,
    0x7f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x81, 0x00,
    0x80, 0x00, 0x00, 0x00, 0x00, 0x54, 0x00, 0x46,
    0xe6, 0x00, 0x00, 0x00, 0x7b, 0x00, 0x00, 0x00,
    0x00, 0x7e, 0x00, 0x00, 0x00, 0x48, 0x48, 0x4a,
    0x52, 0x4b, 0x00, 0x50, 0x00, 0x4f, 0x00, 0x4d,
    0x51, 0x4e, 0x49, 0x4c, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0xe3, 0xe7, 0x65, 0x66, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x78, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x75, 0x00, 0x6d,
    0x7c, 0x71, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

bool hid_has_events(HIDState *hs)
{
    return hs->n > 0 || hs->idle_pending ||
           (hs->kind == HID_KEYBOARD && hs->kbd.lost);
}

/*
 * The guest set an idle rate, and nothing changed for that long: the report
 * is due once more.
 *
 * A keyboard's repeats at that rate while a key is down.  With none down it
 * repeats once, and is then silent until something changes: macOS sets a rate,
 * and a guest left alone took 40 reports a second that nothing is pressed.
 */
static void hid_idle_timer(void *opaque)
{
    HIDState *hs = opaque;

    if (hs->kind == HID_KEYBOARD && hs->kbd.quiet) {
        return;
    }
    hs->idle_pending = true;
    hs->event(hs);
}

static void hid_del_idle_timer(HIDState *hs)
{
    if (hs->idle_timer) {
        timer_free(hs->idle_timer);
        hs->idle_timer = NULL;
    }
}

void hid_set_next_idle(HIDState *hs)
{
    if (hs->kind == HID_KEYBOARD) {
        hs->kbd.quiet = false;
    }
    if (hs->idle) {
        uint64_t expire_time = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                               NANOSECONDS_PER_SECOND * hs->idle * 4 / 1000;
        if (!hs->idle_timer) {
            hs->idle_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, hid_idle_timer, hs);
        }
        timer_mod_ns(hs->idle_timer, expire_time);
    } else {
        hid_del_idle_timer(hs);
    }
}

static void hid_pointer_event(DeviceState *dev, QemuConsole *src,
                              QemuInputEvent *evt)
{
    static const int bmap[INPUT_BUTTON__MAX] = {
        [INPUT_BUTTON_LEFT]   = 0x01,
        [INPUT_BUTTON_RIGHT]  = 0x02,
        [INPUT_BUTTON_MIDDLE] = 0x04,
        [INPUT_BUTTON_SIDE] = 0x08,
        [INPUT_BUTTON_EXTRA] = 0x10,
    };
    HIDState *hs = (HIDState *)dev;
    HIDPointerEvent *e;

    assert(hs->n < QUEUE_LENGTH);
    e = &hs->ptr.queue[(hs->head + hs->n) & QUEUE_MASK];

    switch (evt->type) {
    case INPUT_EVENT_KIND_REL:
        if (evt->rel.axis == INPUT_AXIS_X) {
            e->xdx += evt->rel.value;
        } else if (evt->rel.axis == INPUT_AXIS_Y) {
            e->ydy += evt->rel.value;
        }
        break;

    case INPUT_EVENT_KIND_ABS:
        if (evt->abs.axis == INPUT_AXIS_X) {
            e->xdx = evt->abs.value;
        } else if (evt->abs.axis == INPUT_AXIS_Y) {
            e->ydy = evt->abs.value;
        }
        break;

    case INPUT_EVENT_KIND_BTN:
        if (evt->btn.down) {
            e->buttons_state |= bmap[evt->btn.button];
            if (evt->btn.button == INPUT_BUTTON_WHEEL_UP) {
                e->dz--;
            } else if (evt->btn.button == INPUT_BUTTON_WHEEL_DOWN) {
                e->dz++;
            }
        } else {
            e->buttons_state &= ~bmap[evt->btn.button];
        }
        break;

    default:
        /* keep gcc happy */
        break;
    }

}

/*
 * Whether the tablet's newest event @curr joins @prev, the last one the guest
 * has not read. Moves and wheel steps join a move or wheel step. A press
 * takes over an unread move, as it brings its own place, so that it goes with
 * the guest's next read and not behind a move that a fast mouse always has
 * waiting; not a wheel step, which would come at the press's place and state.
 * With a button held the move is a drag, and stays: macOS posts a report's
 * change of the buttons before its move (measured), so a release that took the
 * drag over would leave the program without the drag's last place. Nothing
 * joins a change, which keeps its place and its turn: the unread events are
 * the changes, in order, and at most one move or wheel step after each.
 */
static bool hid_tablet_event_joins(const HIDState *hs,
                                   const HIDPointerEvent *prev,
                                   const HIDPointerEvent *curr)
{
    /* the event before @prev, unread or the last one read */
    const HIDPointerEvent *last =
        &hs->ptr.queue[(hs->head + hs->n - 2) & QUEUE_MASK];

    if (prev->buttons_state != last->buttons_state) {
        /* a change: only what says nothing new */
        return curr->buttons_state == prev->buttons_state && !curr->dz &&
               curr->xdx == prev->xdx && curr->ydy == prev->ydy;
    }
    return curr->buttons_state == prev->buttons_state ||
           (!prev->buttons_state && !prev->dz);
}

/*
 * Queue the event after the queue's last, or join it to that one, and say
 * whether the guest has one more to read.
 */
static bool hid_pointer_queue(HIDState *hs)
{
    HIDPointerEvent *prev, *curr, *next;
    bool event_compression = false;

    if (hs->n == QUEUE_LENGTH-1) {
        /*
         * Queue full.  Clicks are lost, but the event keeps the newest place
         * and buttons and the wheel's steps, and goes in as the guest reads:
         * a button let go meanwhile would otherwise stay down in the guest
         * until the pointer moved.
         */
        hs->ptr.lost = true;
        return false;
    }
    hs->ptr.lost = false;

    prev = &hs->ptr.queue[(hs->head + hs->n - 1) & QUEUE_MASK];
    curr = &hs->ptr.queue[(hs->head + hs->n) & QUEUE_MASK];
    next = &hs->ptr.queue[(hs->head + hs->n + 1) & QUEUE_MASK];

    if (hs->n > 0 && hs->kind == HID_TABLET) {
        event_compression = hid_tablet_event_joins(hs, prev, curr);
    } else if (hs->n > 0) {
        /*
         * No button state change between previous and current event
         * (and previous wasn't seen by the guest yet), so there is
         * motion information only and we can combine the two event
         * into one.
         */
        if (curr->buttons_state == prev->buttons_state) {
            event_compression = true;
        }
    }

    if (event_compression) {
        /* add current motion to previous, clear current */
        if (hs->kind == HID_MOUSE) {
            prev->xdx += curr->xdx;
            curr->xdx = 0;
            prev->ydy += curr->ydy;
            curr->ydy = 0;
        } else {
            prev->xdx = curr->xdx;
            prev->ydy = curr->ydy;
            prev->buttons_state = curr->buttons_state;
        }
        prev->dz += curr->dz;
        curr->dz = 0;
    } else {
        /* prepare next (clear rel, copy abs + btns) */
        if (hs->kind == HID_MOUSE) {
            next->xdx = 0;
            next->ydy = 0;
        } else {
            next->xdx = curr->xdx;
            next->ydy = curr->ydy;
        }
        next->dz = 0;
        next->buttons_state = curr->buttons_state;
        /* make current guest visible */
        hs->n++;
    }
    return !event_compression;
}

static void hid_pointer_sync(DeviceState *dev)
{
    HIDState *hs = (HIDState *)dev;

    if (hid_pointer_queue(hs)) {
        hs->event(hs);
    }
}

/*
 * What is typed while the guest reads nothing waits in the queue, and the
 * guest reads all of it, in order, at the rate at which it polls: a scan code
 * a read.
 *
 * A full queue drops a key, and every key after it until the guest has read
 * the queue empty, which then gets the keys as they are, from
 * hid_keyboard_catch_up(): a key let go while the guest reads nothing would
 * otherwise stay down in it, and repeat, until it was pressed again.
 */
static void hid_keyboard_event(DeviceState *dev, QemuConsole *src,
                               QemuInputEvent *evt)
{
    HIDState *hs = (HIDState *)dev;
    int scancodes[3], i, count;
    int slot;
    uint8_t usage;

    count = qemu_input_linux_to_scancode(evt->key.key, evt->key.down,
                                         scancodes);
    /* As hid_keyboard_process_keycode() reads them, 0xe0 or 0xe1 first. */
    usage = hid_usage_keys[(scancodes[count - 1] & 0x7f) |
                           (count > 1 ? 0x80 : 0)];
    if (usage && evt->key.down) {
        set_bit(usage, hs->kbd.down);
    } else {
        clear_bit(usage, hs->kbd.down);
    }
    if (hs->kbd.lost || hs->n + count > QUEUE_LENGTH) {
        trace_hid_kbd_queue_full();
        hs->kbd.lost = true;
        return;
    }
    for (i = 0; i < count; i++) {
        slot = (hs->head + hs->n) & QUEUE_MASK; hs->n++;
        hs->kbd.keycodes[slot] = scancodes[i];
    }
    hs->event(hs);
}

static void hid_keyboard_process_keycode(HIDState *hs)
{
    uint8_t hid_code, index, key;
    int i, keycode, slot;

    if (hs->n == 0) {
        return;
    }
    slot = hs->head & QUEUE_MASK; QUEUE_INCR(hs->head); hs->n--;
    keycode = hs->kbd.keycodes[slot];

    if (!hs->n) {
        trace_hid_kbd_queue_empty();
    }

    key = keycode & 0x7f;
    index = key | ((hs->kbd.modifiers & (1 << 8)) >> 1);
    hid_code = hid_usage_keys[index];
    hs->kbd.modifiers &= ~(1 << 8);

    switch (hid_code) {
    case 0x00:
        return;

    case 0xe0:
        assert(key == 0x1d);
        if (hs->kbd.modifiers & (1 << 9)) {
            /* The hid_codes for the 0xe1/0x1d scancode sequence are 0xe9/0xe0.
             * Here we're processing the second hid_code.  By dropping bit 9
             * and setting bit 8, the scancode after 0x1d will access the
             * second half of the table.
             */
            hs->kbd.modifiers ^= (1 << 8) | (1 << 9);
            return;
        }
        /* fall through to process Ctrl_L */
    case 0xe1 ... 0xe7:
        /* Ctrl_L/Ctrl_R, Shift_L/Shift_R, Alt_L/Alt_R, Win_L/Win_R.
         * Handle releases here, or fall through to process presses.
         */
        if (keycode & (1 << 7)) {
            hs->kbd.modifiers &= ~(1 << (hid_code & 0x0f));
            return;
        }
        /* fall through */
    case 0xe8 ... 0xe9:
        /* USB modifiers are just 1 byte long.  Bits 8 and 9 of
         * hs->kbd.modifiers implement a state machine that detects the
         * 0xe0 and 0xe1/0x1d sequences.  These bits do not follow the
         * usual rules where bit 7 marks released keys; they are cleared
         * elsewhere in the function as the state machine dictates.
         */
        hs->kbd.modifiers |= 1 << (hid_code & 0x0f);
        return;

    case 0xea ... 0xef:
        abort();

    default:
        break;
    }

    if (keycode & (1 << 7)) {
        for (i = hs->kbd.keys - 1; i >= 0; i--) {
            if (hs->kbd.key[i] == hid_code) {
                hs->kbd.key[i] = hs->kbd.key[-- hs->kbd.keys];
                hs->kbd.key[hs->kbd.keys] = 0x00;
                break;
            }
        }
        if (i < 0) {
            return;
        }
    } else {
        for (i = hs->kbd.keys - 1; i >= 0; i--) {
            if (hs->kbd.key[i] == hid_code) {
                break;
            }
        }
        if (i < 0) {
            if (hs->kbd.keys < sizeof(hs->kbd.key)) {
                hs->kbd.key[hs->kbd.keys++] = hid_code;
            }
        } else {
            return;
        }
    }
}

static inline int int_clamp(int val, int vmin, int vmax)
{
    if (val < vmin) {
        return vmin;
    } else if (val > vmax) {
        return vmax;
    } else {
        return val;
    }
}

void hid_pointer_activate(HIDState *hs)
{
    if (!hs->ptr.mouse_grabbed) {
        qemu_input_handler_activate(hs->s);
        hs->ptr.mouse_grabbed = 1;
    }
}

int hid_pointer_poll(HIDState *hs, uint8_t *buf, int len)
{
    int dx, dy, dz, l;
    int index, buttons;
    HIDPointerEvent *e;

    hs->idle_pending = false;

    hid_pointer_activate(hs);

    /* When the buffer is empty, return the last event.  Relative
       movements will all be zero.  */
    index = (hs->n ? hs->head : hs->head - 1);
    e = &hs->ptr.queue[index & QUEUE_MASK];

    if (hs->kind == HID_MOUSE) {
        dx = int_clamp(e->xdx, -127, 127);
        dy = int_clamp(e->ydy, -127, 127);
        e->xdx -= dx;
        e->ydy -= dy;
    } else {
        dx = e->xdx;
        dy = e->ydy;
    }
    dz = int_clamp(e->dz, -127, 127);
    e->dz -= dz;
    buttons = e->buttons_state;

    if (hs->n &&
        !e->dz &&
        (hs->kind == HID_TABLET || (!e->xdx && !e->ydy))) {
        /* that deals with this event */
        QUEUE_INCR(hs->head);
        hs->n--;
        if (hs->ptr.lost) {
            hid_pointer_queue(hs);
        }
    }

    /* Appears we have to invert the wheel direction */
    dz = 0 - dz;
    l = 0;
    switch (hs->kind) {
    case HID_MOUSE:
        if (len > l) {
            buf[l++] = buttons;
        }
        if (len > l) {
            buf[l++] = dx;
        }
        if (len > l) {
            buf[l++] = dy;
        }
        if (len > l) {
            buf[l++] = dz;
        }
        break;

    case HID_TABLET:
        if (len > l) {
            buf[l++] = buttons;
        }
        if (len > l) {
            buf[l++] = dx & 0xff;
        }
        if (len > l) {
            buf[l++] = dx >> 8;
        }
        if (len > l) {
            buf[l++] = dy & 0xff;
        }
        if (len > l) {
            buf[l++] = dy >> 8;
        }
        if (len > l) {
            buf[l++] = dz;
        }
        break;

    default:
        abort();
    }

    return l;
}

/*
 * The guest has read every key queued before one was dropped: what it is told
 * is down becomes the keys down on the host, in one report.
 */
static void hid_keyboard_catch_up(HIDState *hs)
{
    HIDKeyboardState *kbd = &hs->kbd;
    int i = 0;
    unsigned long usage;

    kbd->lost = false;
    kbd->modifiers = 0;
    while (i < kbd->keys) {
        if (test_bit(kbd->key[i], kbd->down)) {
            i++;
        } else {
            kbd->key[i] = kbd->key[--kbd->keys];
            kbd->key[kbd->keys] = 0x00;
        }
    }
    for (usage = find_first_bit(kbd->down, 256); usage < 256;
         usage = find_next_bit(kbd->down, 256, usage + 1)) {
        if (usage >= 0xe0 && usage <= 0xe7) {
            kbd->modifiers |= 1 << (usage & 0x07);
        } else if (kbd->keys < sizeof(kbd->key) &&
                   !memchr(kbd->key, usage, kbd->keys)) {
            kbd->key[kbd->keys++] = usage;
        }
    }
}

int hid_keyboard_poll(HIDState *hs, uint8_t *buf, int len)
{
    bool repeat = hs->idle_pending && !hs->n && !hs->kbd.lost;

    hs->idle_pending = false;

    if (len < 2) {
        return 0;
    }

    if (!hs->n && hs->kbd.lost) {
        hid_keyboard_catch_up(hs);
    } else {
        hid_keyboard_process_keycode(hs);
    }

    buf[0] = hs->kbd.modifiers & 0xff;
    buf[1] = 0;
    hs->kbd.quiet = repeat && !buf[0] && !hs->kbd.keys;
    if (hs->kbd.keys > 6) {
        memset(buf + 2, HID_USAGE_ERROR_ROLLOVER, MIN(8, len) - 2);
    } else {
        memcpy(buf + 2, hs->kbd.key, MIN(8, len) - 2);
    }

    return MIN(8, len);
}

int hid_keyboard_write(HIDState *hs, uint8_t *buf, int len)
{
    if (len > 0) {
        int ledstate = 0;
        /* 0x01: Num Lock LED
         * 0x02: Caps Lock LED
         * 0x04: Scroll Lock LED
         * 0x08: Compose LED
         * 0x10: Kana LED */
        hs->kbd.leds = buf[0];
        if (hs->kbd.leds & 0x04) {
            ledstate |= QEMU_SCROLL_LOCK_LED;
        }
        if (hs->kbd.leds & 0x01) {
            ledstate |= QEMU_NUM_LOCK_LED;
        }
        if (hs->kbd.leds & 0x02) {
            ledstate |= QEMU_CAPS_LOCK_LED;
        }
        qemu_input_handler_set_leds_mask(hs->s, ledstate);
        return 1;
    }
    return 0;
}

void hid_reset(HIDState *hs)
{
    switch (hs->kind) {
    case HID_KEYBOARD:
        memset(hs->kbd.keycodes, 0, sizeof(hs->kbd.keycodes));
        memset(hs->kbd.key, 0, sizeof(hs->kbd.key));
        hs->kbd.keys = 0;
        hs->kbd.modifiers = 0;
        hs->kbd.lost = false;
        hs->kbd.quiet = false;
        break;
    case HID_MOUSE:
    case HID_TABLET:
        memset(hs->ptr.queue, 0, sizeof(hs->ptr.queue));
        hs->ptr.lost = false;
        break;
    }
    hs->head = 0;
    hs->n = 0;
    hs->protocol = 1;
    hs->idle = 0;
    hs->idle_pending = false;
    hid_del_idle_timer(hs);
}

void hid_free(HIDState *hs)
{
    qemu_input_handler_unregister(hs->s);
    hid_del_idle_timer(hs);
}

static const QemuInputHandler hid_keyboard_handler = {
    .name  = "QEMU HID Keyboard",
    .mask  = INPUT_EVENT_MASK_KEY,
    .event = hid_keyboard_event,
};

static const QemuInputHandler hid_mouse_handler = {
    .name  = "QEMU HID Mouse",
    .mask  = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_REL,
    .event = hid_pointer_event,
    .sync  = hid_pointer_sync,
};

static const QemuInputHandler hid_tablet_handler = {
    .name  = "QEMU HID Tablet",
    .mask  = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = hid_pointer_event,
    .sync  = hid_pointer_sync,
};

void hid_init(HIDState *hs, int kind, HIDEventFunc event)
{
    hs->kind = kind;
    hs->event = event;

    if (hs->kind == HID_KEYBOARD) {
        hs->s = qemu_input_handler_register((DeviceState *)hs,
                                            &hid_keyboard_handler);
        qemu_input_handler_activate(hs->s);
    } else if (hs->kind == HID_MOUSE) {
        hs->s = qemu_input_handler_register((DeviceState *)hs,
                                            &hid_mouse_handler);
    } else if (hs->kind == HID_TABLET) {
        hs->s = qemu_input_handler_register((DeviceState *)hs,
                                            &hid_tablet_handler);
    }
}

/*
 * A saved machine has a queue of QUEUE_SAVED, as before the queue was longer,
 * and what does not fit is not saved.  The queue itself stays as it is: the
 * machine may run on.
 *
 * Of a longer queue a keyboard saves its beginning.  hid_post_load() has the
 * guest told that no key is down once it has read that, so none of those
 * whose release was behind it stays down.  A pointer saves its beginning and,
 * behind it, the newest place and buttons, so that no button stays down
 * either.
 */
static int hid_pre_save(void *opaque)
{
    HIDState *s = opaque;
    uint32_t i;

    s->saved_head = 0;
    if (s->kind == HID_KEYBOARD) {
        s->saved_n = MIN(s->n, QUEUE_SAVED);
        for (i = 0; i < QUEUE_SAVED; i++) {
            s->kbd.saved[i] = i < s->saved_n ?
                s->kbd.keycodes[(s->head + i) & QUEUE_MASK] : 0;
        }
        return 0;
    }
    /*
     * The events to read, the one after them, which is being made, and the
     * last one read, in front of the first.
     */
    memset(s->ptr.saved, 0, sizeof(s->ptr.saved));
    s->saved_n = MIN(s->n, QUEUE_SAVED - 2);
    for (i = 0; i <= s->saved_n; i++) {
        s->ptr.saved[i] = s->ptr.queue[(s->head + i) & QUEUE_MASK];
    }
    s->ptr.saved[QUEUE_SAVED - 1] = s->ptr.queue[(s->head - 1) & QUEUE_MASK];
    if (s->saved_n < s->n) {
        HIDPointerEvent *made = &s->ptr.saved[s->saved_n];

        *made = s->ptr.queue[(s->head + s->n) & QUEUE_MASK];
        made->dz = 0;
        if (s->kind == HID_MOUSE) {
            made->xdx = 0;
            made->ydy = 0;
        }
        s->ptr.saved[s->saved_n - 1] = *made;
    }
    return 0;
}

static int hid_post_load(void *opaque, int version_id)
{
    HIDState *s = opaque;
    uint32_t i;

    if (s->saved_head >= QUEUE_SAVED || s->saved_n > QUEUE_SAVED) {
        return -EINVAL;
    }
    s->head = 0;
    s->n = s->saved_n;
    hid_set_next_idle(s);

    if (s->kind == HID_KEYBOARD) {
        for (i = 0; i < s->n; i++) {
            s->kbd.keycodes[i] =
                s->kbd.saved[(s->saved_head + i) & QUEUE_SAVED_MASK];
        }
        /*
         * The keys down as the VM was saved were let go where it ran: no key
         * went down on this host yet.
         */
        bitmap_zero(s->kbd.down, 256);
        s->kbd.lost = true;
        return 0;
    }

    s->ptr.lost = false;
    for (i = 0; i <= s->n; i++) {
        s->ptr.queue[i] =
            s->ptr.saved[(s->saved_head + i) & QUEUE_SAVED_MASK];
    }
    s->ptr.queue[QUEUE_LENGTH - 1] =
        s->ptr.saved[(s->saved_head - 1) & QUEUE_SAVED_MASK];
    if (s->n == QUEUE_SAVED) {
        /*
         * Handle ptr device migration from old qemu with full queue.
         *
         * Throw away everything but the last event, so we propagate
         * at least the current button state to the guest.  Also keep
         * current position for the tablet, signal "no motion" for the
         * mouse.
         */
        HIDPointerEvent evt;
        evt = s->ptr.queue[s->n];
        if (s->kind == HID_MOUSE) {
            evt.xdx = 0;
            evt.ydy = 0;
        }
        s->ptr.queue[0] = evt;
        s->n = 1;
    }
    return 0;
}

static const VMStateDescription vmstate_hid_ptr_queue = {
    .name = "HIDPointerEventQueue",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_INT32(xdx, HIDPointerEvent),
        VMSTATE_INT32(ydy, HIDPointerEvent),
        VMSTATE_INT32(dz, HIDPointerEvent),
        VMSTATE_INT32(buttons_state, HIDPointerEvent),
        VMSTATE_END_OF_LIST()
    }
};

const VMStateDescription vmstate_hid_ptr_device = {
    .name = "HIDPointerDevice",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = hid_pre_save,
    .post_load = hid_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(ptr.saved, HIDState, QUEUE_SAVED, 0,
                             vmstate_hid_ptr_queue, HIDPointerEvent),
        VMSTATE_UINT32(saved_head, HIDState),
        VMSTATE_UINT32(saved_n, HIDState),
        VMSTATE_INT32(protocol, HIDState),
        VMSTATE_UINT8(idle, HIDState),
        VMSTATE_END_OF_LIST(),
    }
};

const VMStateDescription vmstate_hid_keyboard_device = {
    .name = "HIDKeyboardDevice",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = hid_pre_save,
    .post_load = hid_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(kbd.saved, HIDState, QUEUE_SAVED),
        VMSTATE_UINT32(saved_head, HIDState),
        VMSTATE_UINT32(saved_n, HIDState),
        VMSTATE_UINT16(kbd.modifiers, HIDState),
        VMSTATE_UINT8(kbd.leds, HIDState),
        VMSTATE_UINT8_ARRAY(kbd.key, HIDState, 16),
        VMSTATE_INT32(kbd.keys, HIDState),
        VMSTATE_INT32(protocol, HIDState),
        VMSTATE_UINT8(idle, HIDState),
        VMSTATE_END_OF_LIST(),
    }
};
