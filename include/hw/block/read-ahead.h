/*
 * Reading a guest's disk ahead by what its last start read
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_BLOCK_READ_AHEAD_H
#define HW_BLOCK_READ_AHEAD_H

#include "system/block-backend.h"

typedef struct ReadAhead ReadAhead;

/*
 * Read ahead of the guest what the list in the file @path names, and write a
 * new list there once @seconds have passed since the guest's first read. The
 * list is a hint: one that is missing, damaged or another disk's is as none.
 * NULL where there is nothing to gain: the host's page cache is not used.
 */
ReadAhead *read_ahead_new(BlockBackend *blk, const char *path,
                          uint32_t seconds);

/* A read by the guest, within the disk. From any thread; @ra may be NULL */
void read_ahead_note(ReadAhead *ra, uint64_t offset, uint64_t bytes);

/* End it, from the main loop, while @blk still has its disk */
void read_ahead_free(ReadAhead *ra);

#endif
