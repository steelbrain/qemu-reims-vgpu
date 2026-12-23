/*
 * reims-graphics-pci: the keys its windows hold down, and those the guest was
 * told of.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_DISPLAY_REIMS_KEYS_H
#define HW_DISPLAY_REIMS_KEYS_H

#include "qemu/bitmap.h"

/* USB HID keyboard usages (page 0x07) */
#define REIMS_KEYS_USAGES 256
#define REIMS_KEYS_CAPS_LOCK 0x39

/*
 * QEMU's input layer drops what comes while the VM does not run. A key let
 * go then would stay down in the guest, and repeat, once it runs again.
 */
typedef struct ReimsKeys {
    DECLARE_BITMAP(held, REIMS_KEYS_USAGES); /* down in the windows */
    DECLARE_BITMAP(told, REIMS_KEYS_USAGES); /* down in the guest */
    /* An odd number of presses of Caps Lock, which toggles, went untold. */
    bool caps_lock;
} ReimsKeys;

/*
 * Key @usage went down or up in a window: whether the guest is told now. It
 * is where it @hears; else what it is owed comes from reims_keys_owed().
 */
static inline bool reims_keys_event(ReimsKeys *keys, uint16_t usage, bool down,
                                    bool hears)
{
    if (usage >= REIMS_KEYS_USAGES) {
        return false;
    }
    if (down) {
        set_bit(usage, keys->held);
    } else {
        clear_bit(usage, keys->held);
    }
    if (!hears) {
        keys->caps_lock ^= down && usage == REIMS_KEYS_CAPS_LOCK;
        return false;
    }
    if (down) {
        set_bit(usage, keys->told);
    } else {
        clear_bit(usage, keys->told);
    }
    return true;
}

/*
 * The next key the guest, which hears again, is to be told of, until false:
 * those let go, then Caps Lock pressed and let go, then those pressed and
 * still down. A key pressed and let go meanwhile is not told.
 */
static inline bool reims_keys_owed(ReimsKeys *keys, uint16_t *usage,
                                   bool *down)
{
    unsigned long i;

    for (i = 0; i < REIMS_KEYS_USAGES; i++) {
        if (test_bit(i, keys->told) && !test_bit(i, keys->held)) {
            clear_bit(i, keys->told);
            *usage = i;
            *down = false;
            return true;
        }
    }
    if (keys->caps_lock) {
        keys->caps_lock = false;
        set_bit(REIMS_KEYS_CAPS_LOCK, keys->told);
        *usage = REIMS_KEYS_CAPS_LOCK;
        *down = true;
        return true;
    }
    for (i = 0; i < REIMS_KEYS_USAGES; i++) {
        if (test_bit(i, keys->held) && !test_bit(i, keys->told)) {
            set_bit(i, keys->told);
            *usage = i;
            *down = true;
            return true;
        }
    }
    return false;
}

#endif
