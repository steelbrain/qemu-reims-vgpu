/*
 * The translation file on Windows
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef ACCEL_ROOTSTOCK_STORE_WINDOWS_H
#define ACCEL_ROOTSTOCK_STORE_WINDOWS_H

#include "monitor_abi.h"

/* The monitor's memory, as store_open() is given it */
typedef struct StoreMemory {
    uint8_t *low;               /* from guest-physical 0 on */
    uint64_t from, to;          /* what of it the monitor may name */
    MonitorShared *shared;
    /* Has Windows give memory for that range. False: there is none now. */
    bool (*need)(uint64_t at, uint64_t len);
} StoreMemory;

/*
 * Opens the file at @path, or makes it, for this machine alone. It may grow to
 * @limit, or to what is sensible with 0. The file's length, or 0 with @errp.
 */
uint64_t store_open(const char *path, uint64_t limit, const StoreMemory *memory,
                    Error **errp);

/* The monitor's call MONITOR_CALL_SAVE */
void store_call(void);
/* The monitor's call MONITOR_CALL_READ, on its vCPU's thread */
void store_reads(uint32_t place, uint32_t count);

/*
 * While no vCPU is in the guest: finishes the list that was given, and does no
 * more until store_go_on(). False: that took longer than @ms.
 */
bool store_hold(int ms);
void store_go_on(void);

#endif
