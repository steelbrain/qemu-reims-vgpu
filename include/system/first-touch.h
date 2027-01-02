/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Memory a device gives the guest that Windows has reserved and not
 * committed: a large range of which a guest uses a small part, as
 * reims-graphics-pci's BAR 2. Windows charges a program for what it commits,
 * used or not. Hyper-V maps such a range like any other. A vCPU's access to a
 * page not committed comes out with nothing of it done, as
 * WHvRunVpExitReasonMemoryAccess with GpaUnmapped clear, and the accelerator
 * asks here. The same access made again after the commit finds the page, with
 * the range mapped as it was. An access of this process's faults, and is the
 * device's to take.
 *
 * The device marks its region (first_touch of MemoryRegion). Of any other the
 * answer is FIRST_TOUCH_NONE, and the exit is what it was without this.
 */
#ifndef SYSTEM_FIRST_TOUCH_H
#define SYSTEM_FIRST_TOUCH_H

#include "exec/hwaddr.h"
#include "qemu/atomic.h"

typedef enum FirstTouch {
    /* No access to such memory: what the vCPU came out for is something else */
    FIRST_TOUCH_NONE,
    /* It is committed, by this call or another: the vCPU does its access again */
    FIRST_TOUCH_COMMITTED,
    /*
     * Windows refused it just now. The vCPU looks at what else is wanted of it,
     * and makes its access again. Refused for a second, the VM is asked to
     * pause: as it runs again the vCPU is back at the same access.
     */
    FIRST_TOUCH_REFUSED,
} FirstTouch;

/*
 * For a vCPU that came out at an access to @gpa, without the BQL. Where
 * Windows refuses it waits 10 ms, so that asking again and again costs little.
 */
FirstTouch first_touch(hwaddr gpa);

/* Windows refuses for a moment while it makes its paging file larger. */
#define FIRST_TOUCH_PATIENCE_MS 1000

/*
 * Whether Windows has refused for so long that the VM pauses, at a refusal
 * at @now_ms. @since holds the first refusal of this run of them, 0 for none.
 * One of several vCPUs is told so, and then the time begins anew.
 */
static inline bool first_touch_gives_up(int64_t *since, int64_t now_ms)
{
    int64_t first = qatomic_cmpxchg(since, 0, now_ms);

    return first && now_ms - first >= FIRST_TOUCH_PATIENCE_MS &&
           qatomic_cmpxchg(since, first, 0) == first;
}

#endif
