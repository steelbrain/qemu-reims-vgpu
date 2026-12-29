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
 * Takes one second or two, and 4 where the cores are of three kinds: at most 8,
 * where its threads seldom run side by side. @all_cores becomes false where
 * this process may not use all cores of such a CPU. Its threads run where they
 * did before once this is over.
 */
Whole whole_check(bool *all_cores);

/*
 * The same, and where all is WHOLE and no core was left out, a file is made for
 * it: @cpu, a path, with the test's version behind it. Where that is there
 * already, it is the answer.
 */
Whole whole_check_once(const char *cpu, bool *all_cores);

#endif
