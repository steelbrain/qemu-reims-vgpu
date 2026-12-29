/*
 * Whether this host's CPU reads and writes 8 bytes at once where Rootstock
 * counts on it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef ROOTSTOCK_WHOLE_H
#define ROOTSTOCK_WHOLE_H

typedef enum Whole {
    WHOLE,                      /* no value was seen half written */
    WHOLE_TORN,
    WHOLE_UNKNOWN,              /* the two threads did not run side by side */
} Whole;

/* Takes about a second. */
Whole whole_check(void);

#endif
