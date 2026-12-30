#ifndef QEMU_HID_H
#define QEMU_HID_H

#include "qemu/bitmap.h"
#include "ui/input.h"

#define HID_MOUSE     1
#define HID_TABLET    2
#define HID_KEYBOARD  3

typedef struct HIDPointerEvent {
    int32_t xdx, ydy; /* relative iff it's a mouse, otherwise absolute */
    int32_t dz, buttons_state;
} HIDPointerEvent;

/*
 * What a guest that reads nothing for some seconds has to read then: the scan
 * codes of some 250 letters, one a read, or 250 clicks.  A key that takes two
 * scan codes, as an arrow does, takes four places.
 */
#define QUEUE_LENGTH    512
#define QUEUE_MASK      (QUEUE_LENGTH-1u)
#define QUEUE_INCR(v)   ((v)++, (v) &= QUEUE_MASK)
/* The queue's length before, which is what a saved machine has. */
#define QUEUE_SAVED     16
#define QUEUE_SAVED_MASK (QUEUE_SAVED - 1u)

typedef struct HIDState HIDState;
typedef void (*HIDEventFunc)(HIDState *s);

typedef struct HIDMouseState {
    HIDPointerEvent queue[QUEUE_LENGTH];
    /* The queue as it is saved; see hid_pre_save(). */
    HIDPointerEvent saved[QUEUE_SAVED];
    int mouse_grabbed;
    /* The event after the queue's last says something the full queue lost */
    bool lost;
} HIDMouseState;

typedef struct HIDKeyboardState {
    uint8_t keycodes[QUEUE_LENGTH];
    /* The queue as it is saved; see hid_pre_save(). */
    uint32_t saved[QUEUE_SAVED];
    uint16_t modifiers;
    uint8_t leds;
    uint8_t key[16];
    int32_t keys;
    /* The keys down on the host, by their usages */
    DECLARE_BITMAP(down, 256);
    /* The guest is owed them: keys went up or down that it was not told of */
    bool lost;
    /*
     * The guest was told twice that no key is down.  Not migrated: a loaded VM
     * is told once more.
     */
    bool quiet;
} HIDKeyboardState;

struct HIDState {
    union {
        HIDMouseState ptr;
        HIDKeyboardState kbd;
    };
    uint32_t head; /* index into circular queue */
    uint32_t n;
    uint32_t saved_head;
    uint32_t saved_n;
    int kind;
    int32_t protocol;
    uint8_t idle;
    bool idle_pending;
    QEMUTimer *idle_timer;
    HIDEventFunc event;
    QemuInputHandlerState *s;
};

void hid_init(HIDState *hs, int kind, HIDEventFunc event);
void hid_reset(HIDState *hs);
void hid_free(HIDState *hs);

bool hid_has_events(HIDState *hs);
void hid_set_next_idle(HIDState *hs);
void hid_pointer_activate(HIDState *hs);
int hid_pointer_poll(HIDState *hs, uint8_t *buf, int len);
int hid_keyboard_poll(HIDState *hs, uint8_t *buf, int len);
int hid_keyboard_write(HIDState *hs, uint8_t *buf, int len);

extern const VMStateDescription vmstate_hid_keyboard_device;

#define VMSTATE_HID_KEYBOARD_DEVICE(_field, _state) {                \
    .name       = (stringify(_field)),                               \
    .size       = sizeof(HIDState),                                  \
    .vmsd       = &vmstate_hid_keyboard_device,                      \
    .flags      = VMS_STRUCT,                                        \
    .offset     = vmstate_offset_value(_state, _field, HIDState),    \
}

extern const VMStateDescription vmstate_hid_ptr_device;

#define VMSTATE_HID_POINTER_DEVICE(_field, _state) {                 \
    .name       = (stringify(_field)),                               \
    .size       = sizeof(HIDState),                                  \
    .vmsd       = &vmstate_hid_ptr_device,                           \
    .flags      = VMS_STRUCT,                                        \
    .offset     = vmstate_offset_value(_state, _field, HIDState),    \
}


#endif /* QEMU_HID_H */
