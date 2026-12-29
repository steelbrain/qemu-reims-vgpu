/*
 * Lines of the log that nobody waits for. stderr may be a file on a busy disk,
 * or a pipe that nobody empties, and whoever writes there stands still: a vCPU,
 * or all of the machine where it holds the main lock. These lines are printed
 * by a thread of their own, in their order. An end of QEMU waits for them, and
 * a crash of it does for up to 3 seconds.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef ROOTSTOCK_LOG_LATER_H
#define ROOTSTOCK_LOG_LATER_H

/* Prints the line, without a newline in it, soon. On any thread. */
void G_GNUC_PRINTF(1, 2) log_later(const char *fmt, ...);

/* Waits until all of the lines are out. */
void log_later_finish(void);

#endif
