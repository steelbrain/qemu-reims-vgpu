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

/*
 * Takes a second, and one more where the cores are of two kinds or have more
 * than one L3 cache. @all_cores becomes false where this process may not use all
 * cores of such a CPU. Its threads run where they did before once this is over.
 */
Whole whole_check(bool *all_cores);

#endif
