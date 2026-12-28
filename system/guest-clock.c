/*
 * Whether the guest sets its own clock
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/main-loop.h"
#include "migration/vmstate.h"
#include "system/guest-clock.h"
#include "system/reset.h"
#include "trace.h"

static struct {
    bool guest_sets;
} guest_clock;

bool qemu_guest_sets_clock(void)
{
    return qatomic_read(&guest_clock.guest_sets);
}

void qemu_set_guest_sets_clock(bool sets)
{
    assert(bql_locked());
    if (sets != guest_clock.guest_sets) {
        trace_guest_sets_clock(sets);
        qatomic_set(&guest_clock.guest_sets, sets);
    }
}

/* A load resets the machine first, and comes without the section if false. */
static void guest_clock_reset(void *opaque)
{
    qemu_set_guest_sets_clock(false);
}

static bool guest_clock_needed(void *opaque)
{
    return guest_clock.guest_sets;
}

static const VMStateDescription vmstate_guest_clock = {
    .name = "guest-clock",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = guest_clock_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(guest_sets, typeof(guest_clock)),
        VMSTATE_END_OF_LIST()
    },
};

void qemu_guest_clock_init(void)
{
    qemu_register_reset(guest_clock_reset, NULL);
    vmstate_register(NULL, 0, &vmstate_guest_clock, &guest_clock);
}
