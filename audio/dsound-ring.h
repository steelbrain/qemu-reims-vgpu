/*
 * QEMU DirectSound audio driver: its playback buffer's arithmetic, and the
 * trim of its playback rate
 *
 * Apart from dsoundaudio.c, which builds only on Windows, so that
 * tests/unit/test-dsound-ring.c holds it on any host.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef AUDIO_DSOUND_RING_H
#define AUDIO_DSOUND_RING_H

#include "qemu/host-utils.h"

/*
 * The reserve past the write cursor. An x86-64 macOS guest posts its periods
 * on a 41.67 ms grid, their arrivals spread over 43 to 53 ms about their pace,
 * and DirectSound's cursors move in 10 ms steps: 60 ms covers both, where the
 * voice is written as each period comes.
 */
#define DSOUND_RESERVE_US 60000

/*
 * The reserve in bytes of a voice of @freq frames a second and @bpf bytes a
 * frame in a buffer of @size_emul bytes, where the write cursor leads the
 * play cursor by @lead bytes, below @size_emul, each whole frames: whole
 * frames, a frame short of the play cursor at least. A reserve that reached
 * the play cursor would leave the voice no room to write, and a voice never
 * written is placed again at each read, silent.
 */
static inline size_t dsound_reserve(int freq, size_t bpf, size_t size_emul,
                                    size_t lead)
{
    size_t reserve = (size_t)muldiv64(freq, DSOUND_RESERVE_US,
                                      1000000) * bpf;

    return MIN(reserve, size_emul - lead - 1) / bpf * bpf;
}

/* The play cursor @ppos at its frame's start. */
static inline size_t dsound_play_frame(size_t ppos, size_t bpf)
{
    return ppos / bpf * bpf;
}

/* The first frame's start at or past the write cursor @wpos, in the buffer. */
static inline size_t dsound_write_frame(size_t wpos, size_t bpf,
                                        size_t size_emul)
{
    return (wpos + bpf - 1) / bpf * bpf % size_emul;
}

/*
 * The bytes from the play cursor to the write position once the play cursor
 * has moved @played bytes, @since_ns after its last read, of @filled before:
 * none where it passed them all, or where most of a turn of the buffer
 * (@buffer_ns) went by since, short of a stall of the main loop.
 */
static inline size_t dsound_filled_after(size_t filled, size_t played,
                                         int64_t since_ns, int64_t buffer_ns)
{
    if (played >= filled ||
        since_ns >= buffer_ns / 4 * 3) {
        return 0;
    }
    return filled - played;
}

/*
 * The trim of a playback voice's rate.
 *
 * Placed DSOUND_RESERVE_US past the write cursor, a voice holds more audio
 * than its guest needs once the guest's posts show where they fall: its
 * margin past the write cursor (its fill less the write cursor's lead) comes
 * down to its least once a turn of the guest's post grid, every 1.79 s for an
 * x86-64 macOS guest, and the rest of the reserve is only latency. And the
 * host's device plays to its own clock, not the guest's, so it takes the
 * guest's audio a little faster or slower than the guest posts it: faster, it
 * eats the margin until the audio runs out before the write cursor (a gap);
 * slower, the fill and the latency grow. The voice corrects both through the
 * rate its guest's audio is resampled to (audio_pcm_hw_trim_out), a little
 * over or under its own frequency.
 *
 * Over the voice's reads with audio flowing, in buckets of
 * DSOUND_TRIM_BUCKET_NS, the trim takes the margin's least. The level is the
 * least of the last DSOUND_TRIM_LEVEL buckets. The drift is how fast the host's
 * device takes the voice's audio past the guest, in millihertz of the voice's
 * frequency: the slope of the buckets' least margins, with what the trim's
 * own offset played out added back, by least squares over the last
 * DSOUND_TRIM_BUCKETS buckets, once DSOUND_TRIM_DRIFT_MIN are in. The offset
 * is the drift's negative, and 1 Hz more for each millisecond the level stands
 * past the margin kept, DSOUND_TRIM_KEEP_US, within DSOUND_TRIM_MAX_PPM of the
 * voice's frequency: at 44100 Hz, 44 Hz either way, a drain of 1 ms a second.
 * A gap keeps DSOUND_TRIM_KEEP_STEP_US more, up to DSOUND_TRIM_KEEP_MAX_US, and
 * starts the buckets again, as a placement of the write position does; the
 * drift stays, as a property of the device.
 *
 * Replayed on an x86-64 macOS guest's posts on a Windows host (2026-11-25, the
 * guest busy, 192 s each, tiled to 769 s), with the device forced 20 Hz
 * either way: no gap, the margin's least 9 to 13 ms, and the fill at a post's
 * write 70 ms at the median, where the fixed reserve gave 97 to 99. Measured
 * on a Windows 11 host (2026-12-02), the device forced 10 Hz fast: no gap in
 * 834 s, where the fixed reserve had one every 260 s, the margin's least
 * 11.8 ms; at rest and busy the fill at a post's write was 72 ms at the
 * median, where the fixed reserve gave 105 to 107.
 */
#define DSOUND_TRIM_BUCKET_NS (2 * 1000000000LL)
#define DSOUND_TRIM_LEVEL 5
#define DSOUND_TRIM_BUCKETS 30
#define DSOUND_TRIM_DRIFT_MIN 15
#define DSOUND_TRIM_KEEP_US 15000
#define DSOUND_TRIM_KEEP_STEP_US 10000
#define DSOUND_TRIM_KEEP_MAX_US 45000
#define DSOUND_TRIM_MAX_PPM 1000

typedef struct DSoundTrimBucket {
    /* Its last read; the margin's least in it, in us. */
    int64_t end_ns;
    int64_t least_us;
    /* What the offset played out from the buckets' start to its end, in us. */
    int64_t played_us;
} DSoundTrimBucket;

typedef struct DSoundTrim {
    /* The voice's frequency, in Hz. */
    int freq;
    /* The buckets, oldest first from @head - @buckets; the open one. */
    DSoundTrimBucket bucket[DSOUND_TRIM_BUCKETS];
    unsigned buckets;
    unsigned head;
    bool open;
    int64_t start_ns;
    int64_t least_us;
    /* The last read, and the offset times the time since the buckets began. */
    int64_t read_ns;
    int64_t played_hz_ns;
    /* The margin kept, in us; the drift, in mHz; the offset, in Hz. */
    int64_t keep_us;
    int64_t drift_mhz;
    int offset_hz;
} DSoundTrim;

/* @mhz in whole hertz, halves away from zero. */
static inline int64_t dsound_trim_round(int64_t mhz)
{
    return mhz >= 0 ? (mhz + 500) / 1000 : -((-mhz + 500) / 1000);
}

/* @mhz within DSOUND_TRIM_MAX_PPM of the voice's frequency. */
static inline int64_t dsound_trim_clamp(const DSoundTrim *t, int64_t mhz)
{
    int64_t max = (int64_t)t->freq * DSOUND_TRIM_MAX_PPM / 1000;

    return MIN(MAX(mhz, -max), max);
}

/* A voice of @freq Hz, with no drift known. */
static inline void dsound_trim_init(DSoundTrim *t, int freq)
{
    memset(t, 0, sizeof(*t));
    t->freq = freq;
    t->keep_us = DSOUND_TRIM_KEEP_US;
}

/*
 * The buckets start again, at a placement of the write position: the offset
 * is the drift's alone until two buckets show the level.
 */
static inline void dsound_trim_restart(DSoundTrim *t)
{
    t->buckets = 0;
    t->head = 0;
    t->open = false;
    t->played_hz_ns = 0;
    t->offset_hz = dsound_trim_round(dsound_trim_clamp(t, -t->drift_mhz));
}

/* The audio ran out before the write cursor: keep more, and start again. */
static inline void dsound_trim_gap(DSoundTrim *t)
{
    t->keep_us = MIN(t->keep_us + DSOUND_TRIM_KEEP_STEP_US,
                     DSOUND_TRIM_KEEP_MAX_US);
    dsound_trim_restart(t);
}

/* The bucket @i back from the newest. */
static inline const DSoundTrimBucket *dsound_trim_bucket(const DSoundTrim *t,
                                                         unsigned i)
{
    return &t->bucket[(t->head + DSOUND_TRIM_BUCKETS - 1 - i) %
                      DSOUND_TRIM_BUCKETS];
}

/*
 * The drift, in mHz: the least squares slope of the buckets' least margins
 * with what the offset played out added back, in us a second, times the
 * frequency, negated (a margin that falls is a device that plays fast).
 */
static inline int64_t dsound_trim_drift(const DSoundTrim *t)
{
    double n = t->buckets, sx = 0, sy = 0, sxx = 0, sxy = 0, d, mhz;
    int64_t t0 = dsound_trim_bucket(t, t->buckets - 1)->end_ns;
    unsigned i;

    for (i = 0; i < t->buckets; i++) {
        const DSoundTrimBucket *b = dsound_trim_bucket(t, i);
        double x = (double)(b->end_ns - t0) / 1e9;
        double y = (double)(b->least_us + b->played_us);

        sx += x;
        sy += y;
        sxx += x * x;
        sxy += x * y;
    }
    d = n * sxx - sx * sx;
    if (d <= 0) {
        return t->drift_mhz;
    }
    mhz = -(n * sxy - sx * sy) / d * t->freq / 1000;
    return dsound_trim_clamp(t, (int64_t)(mhz >= 0 ? mhz + 0.5 : mhz - 0.5));
}

/*
 * A read of the voice at @now_ns with its audio flowing, @margin_us past the
 * write cursor. Returns whether the offset changed.
 */
static inline bool dsound_trim_read(DSoundTrim *t, int64_t now_ns,
                                    int64_t margin_us)
{
    DSoundTrimBucket *b;
    int64_t level, mhz;
    unsigned i;
    int old = t->offset_hz;

    if (!t->open) {
        t->open = true;
        t->start_ns = now_ns;
        t->read_ns = now_ns;
        t->least_us = margin_us;
        return false;
    }
    t->played_hz_ns += (int64_t)t->offset_hz * (now_ns - t->read_ns);
    t->read_ns = now_ns;
    t->least_us = MIN(t->least_us, margin_us);
    if (now_ns - t->start_ns < DSOUND_TRIM_BUCKET_NS) {
        return false;
    }

    b = &t->bucket[t->head];
    b->end_ns = now_ns;
    b->least_us = t->least_us;
    b->played_us = t->played_hz_ns / ((int64_t)t->freq * 1000);
    t->head = (t->head + 1) % DSOUND_TRIM_BUCKETS;
    t->buckets = MIN(t->buckets + 1, DSOUND_TRIM_BUCKETS);
    t->start_ns = now_ns;
    t->least_us = margin_us;

    if (t->buckets >= DSOUND_TRIM_DRIFT_MIN) {
        t->drift_mhz = dsound_trim_drift(t);
    }
    mhz = -t->drift_mhz;
    if (t->buckets >= 2) {
        level = INT64_MAX;
        for (i = 0; i < MIN(t->buckets, DSOUND_TRIM_LEVEL); i++) {
            level = MIN(level, dsound_trim_bucket(t, i)->least_us);
        }
        /* 1 Hz a millisecond: 1 mHz a microsecond. */
        mhz += level - t->keep_us;
    }
    t->offset_hz = dsound_trim_round(dsound_trim_clamp(t, mhz));
    return t->offset_hz != old;
}

#endif
