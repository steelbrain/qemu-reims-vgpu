/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The guest's first touch of memory that Windows has only reserved.
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/rcu.h"
#include "system/address-spaces.h"
#include "system/first-touch.h"
#include "system/memory.h"
#include "system/runstate.h"

/* As qemu_win32_commit_at() of the guest's memory at @gpa */
static int commit_at(hwaddr gpa)
{
    hwaddr at, len = 1;
    MemoryRegion *mr;

    RCU_READ_LOCK_GUARD();
    mr = address_space_translate(&address_space_memory, gpa, &at, &len, false,
                                 MEMTXATTRS_UNSPECIFIED);
    /*
     * Only of a region that its device marked. Of other memory a vCPU also
     * comes out at a page that is there, as it writes to one mapped read-only
     * (a ROM, the chipset's shadow of one), and would for ever if it were told
     * to make that access again.
     */
    if (!mr->first_touch) {
        return 0;
    }
    return qemu_win32_commit_at((uint8_t *)memory_region_get_ram_ptr(mr) + at,
                                memory_region_size(mr) - at);
}

FirstTouch first_touch(hwaddr gpa)
{
    static int64_t refused_since;
    int committed = commit_at(gpa);

    if (committed >= 0) {
        if (committed && qatomic_read(&refused_since)) {
            qatomic_set(&refused_since, 0);
        }
        return committed ? FIRST_TOUCH_COMMITTED : FIRST_TOUCH_NONE;
    }
    g_usleep(10 * 1000);
    /* A vCPU of a paused VM comes here too, as somebody reads its registers. */
    if (first_touch_gives_up(&refused_since, g_get_monotonic_time() / 1000) &&
        runstate_is_running()) {
        error_report("Windows has no memory left for the guest's graphics (its "
                     "commit limit is reached), so the VM is paused and loses "
                     "nothing. Close other programs, then resume the VM");
        qemu_system_vmstop_request_prepare();
        qemu_system_vmstop_request(RUN_STATE_PAUSED);
    }
    return FIRST_TOUCH_REFUSED;
}
