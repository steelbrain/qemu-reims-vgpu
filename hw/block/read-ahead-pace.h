/*
 * How much is read ahead of a guest at a time, and when to stop
 *
 * Apart from hw/block/read-ahead.c, so that tests/unit/test-read-ahead-pace.c
 * holds it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_BLOCK_READ_AHEAD_PACE_H
#define HW_BLOCK_READ_AHEAD_PACE_H

/*
 * A read that the guest waits for stands behind those that are under way, so
 * on a disk that takes long for them the guest would wait for the reading
 * ahead. What such a wait is like, the time that our own requests take tells.
 * So it begins with one, has one more under way with each that was quick, up to
 * READ_AHEAD_MOST, and half as many with each that was slow. One that began
 * before the last such change tells of the time before it. Where even one alone
 * is slow, the disk is the guest's for as long as that one took.
 */
#define READ_AHEAD_MOST     8
#define READ_AHEAD_QUICK_NS (10 * 1000000LL)
#define READ_AHEAD_SLOW_NS  (25 * 1000000LL)

typedef struct ReadAheadPace {
    unsigned most;          /* requests under way */
    int64_t changed;        /* when @most did */
    int64_t rest_until;     /* none begins before */
} ReadAheadPace;

static inline void read_ahead_pace_start(ReadAheadPace *pace)
{
    *pace = (ReadAheadPace) { .most = 1 };
}

/* A request that began at @begun ended at @now */
static inline void read_ahead_pace_ended(ReadAheadPace *pace, int64_t begun,
                                         int64_t now)
{
    int64_t took = now - begun;

    if (begun < pace->changed) {
        return;
    }
    if (took <= READ_AHEAD_QUICK_NS && pace->most < READ_AHEAD_MOST) {
        pace->most++;
        pace->changed = now;
    } else if (took >= READ_AHEAD_SLOW_NS && pace->most > 1) {
        pace->most /= 2;
        pace->changed = now;
    } else if (took >= READ_AHEAD_SLOW_NS) {
        pace->rest_until = now + took;
    }
}

static inline bool read_ahead_pace_may(const ReadAheadPace *pace, int64_t now,
                                       unsigned under_way)
{
    return under_way < pace->most && now >= pace->rest_until;
}

/*
 * What is read ahead takes memory that the host has free, or that it can take
 * from what else it has read of its disks. It has to stay there until the guest
 * asks for it, and no program should be swapped out for it. Up to 512 MiB lie
 * ahead of the guest, so there have to be twice as many.
 */
#define READ_AHEAD_ROOM (1024 * 1024 * 1024ULL)

static inline bool read_ahead_has_room(uint64_t available)
{
    return available >= READ_AHEAD_ROOM;
}

/* The bytes in the text of Linux's /proc/meminfo; UINT64_MAX: it has none */
static inline uint64_t read_ahead_meminfo_available(const char *text)
{
    const char *line = strstr(text, "\nMemAvailable:");
    unsigned long long kib;

    if (!line || sscanf(line, "\nMemAvailable: %llu kB", &kib) != 1) {
        return UINT64_MAX;
    }
    return kib * 1024;
}

#endif
