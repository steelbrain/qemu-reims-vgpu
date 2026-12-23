/*
 * The trim of a playback voice's rate, which keeps the audio it holds to a
 * level as its guest's clock and its device's part
 *
 * Apart from the drivers, so that tests/unit/test-dsound-ring.c holds it on
 * any host.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef AUDIO_TRIM_H
#define AUDIO_TRIM_H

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
 * AUDIO_TRIM_BUCKET_NS, the trim takes the margin's least. The level is the
 * least of the last AUDIO_TRIM_LEVEL buckets. The drift is how fast the host's
 * device takes the voice's audio past the guest, in millihertz of the voice's
 * frequency: the slope of the buckets' least margins, with what the trim's
 * own offset played out added back, by least squares over the last
 * AUDIO_TRIM_BUCKETS buckets, once AUDIO_TRIM_DRIFT_MIN are in. The offset
 * is the drift's negative, and 1 Hz more for each millisecond the level stands
 * past the margin kept, AUDIO_TRIM_KEEP_US, within AUDIO_TRIM_MAX_PPM of the
 * voice's frequency: at 44100 Hz, 44 Hz either way, a drain of 1 ms a second.
 * A gap keeps AUDIO_TRIM_KEEP_STEP_US more, up to AUDIO_TRIM_KEEP_MAX_US or
 * the voice's own @keep_max_us, and starts the buckets again, as a placement
 * of the write position does; the drift stays, as a property of the device.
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
#define AUDIO_TRIM_BUCKET_NS (2 * 1000000000LL)
#define AUDIO_TRIM_LEVEL 5
#define AUDIO_TRIM_BUCKETS 30
#define AUDIO_TRIM_DRIFT_MIN 15
#define AUDIO_TRIM_KEEP_US 15000
#define AUDIO_TRIM_KEEP_STEP_US 10000
#define AUDIO_TRIM_KEEP_MAX_US 45000
#define AUDIO_TRIM_MAX_PPM 1000

/*
 * A trim that waits (@waits) leaves the voice's samples as they are, copied at
 * equal rates, until the clocks show that they part: the voice's level moves
 * AUDIO_TRIM_WAIT_FALL_US down from its first, or AUDIO_TRIM_WAIT_RISE_US up,
 * or the voice runs out. It then trims, from then on, and keeps the first
 * level, which is what its reserve gives (start-reserve.h). A guest's load
 * moves the level by up to 3 ms.
 */
#define AUDIO_TRIM_WAIT_FALL_US 4000
#define AUDIO_TRIM_WAIT_RISE_US 10000

typedef struct AudioTrimBucket {
    /* Its last read; the margin's least in it, in us. */
    int64_t end_ns;
    int64_t least_us;
    /* What the offset played out from the buckets' start to its end, in us. */
    int64_t played_us;
} AudioTrimBucket;

typedef struct AudioTrim {
    /* The voice's frequency, in Hz. */
    int freq;
    /* The buckets, oldest first from @head - @buckets; the open one. */
    AudioTrimBucket bucket[AUDIO_TRIM_BUCKETS];
    unsigned buckets;
    unsigned head;
    bool open;
    int64_t start_ns;
    int64_t least_us;
    /* The last read, and the offset times the time since the buckets began. */
    int64_t read_ns;
    int64_t played_hz_ns;
    /* The margin kept, and its most, in us. */
    int64_t keep_us;
    int64_t keep_max_us;
    /* The drift, in mHz; the offset, in Hz. */
    int64_t drift_mhz;
    int offset_hz;
    /* The trim waits; the voice's first level, once known. */
    bool waits;
    bool has_first;
    int64_t first_us;
} AudioTrim;

/* @mhz in whole hertz, halves away from zero. */
static inline int64_t audio_trim_round(int64_t mhz)
{
    return mhz >= 0 ? (mhz + 500) / 1000 : -((-mhz + 500) / 1000);
}

/* @mhz within AUDIO_TRIM_MAX_PPM of the voice's frequency. */
static inline int64_t audio_trim_clamp(const AudioTrim *t, int64_t mhz)
{
    int64_t max = (int64_t)t->freq * AUDIO_TRIM_MAX_PPM / 1000;

    return MIN(MAX(mhz, -max), max);
}

/* A voice of @freq Hz, with no drift known. */
static inline void audio_trim_init(AudioTrim *t, int freq)
{
    memset(t, 0, sizeof(*t));
    t->freq = freq;
    t->keep_us = AUDIO_TRIM_KEEP_US;
    t->keep_max_us = AUDIO_TRIM_KEEP_MAX_US;
}

/* The same, for a trim that waits until the clocks part. */
static inline void audio_trim_init_waiting(AudioTrim *t, int freq)
{
    audio_trim_init(t, freq);
    t->waits = true;
}

/*
 * The buckets start again, at a placement of the write position: the offset
 * is the drift's alone until two buckets show the level.
 */
static inline void audio_trim_restart(AudioTrim *t)
{
    t->buckets = 0;
    t->head = 0;
    t->open = false;
    t->played_hz_ns = 0;
    if (t->waits) {
        t->has_first = false;
        t->offset_hz = 0;
        return;
    }
    t->offset_hz = audio_trim_round(audio_trim_clamp(t, -t->drift_mhz));
}

/* A trim that waits trims from now on. */
static inline void audio_trim_begin(AudioTrim *t)
{
    t->waits = false;
    t->keep_us = MIN(t->first_us, t->keep_max_us);
}

/*
 * The voice holds nothing, its reserve still to come or its audio run out:
 * its buckets start again. Returns whether the offset may have changed.
 */
static inline bool audio_trim_dry(AudioTrim *t)
{
    if (!t->open) {
        return false;
    }
    if (t->waits && t->has_first) {
        audio_trim_begin(t);
    }
    audio_trim_restart(t);
    return !t->waits;
}

/* The audio ran out before the write cursor: keep more, and start again. */
static inline void audio_trim_gap(AudioTrim *t)
{
    t->keep_us = MIN(t->keep_us + AUDIO_TRIM_KEEP_STEP_US, t->keep_max_us);
    audio_trim_restart(t);
}

/* The bucket @i back from the newest. */
static inline const AudioTrimBucket *audio_trim_bucket(const AudioTrim *t,
                                                         unsigned i)
{
    return &t->bucket[(t->head + AUDIO_TRIM_BUCKETS - 1 - i) %
                      AUDIO_TRIM_BUCKETS];
}

/*
 * The drift, in mHz: the least squares slope of the buckets' least margins
 * with what the offset played out added back, in us a second, times the
 * frequency, negated (a margin that falls is a device that plays fast).
 */
static inline int64_t audio_trim_drift(const AudioTrim *t)
{
    double n = t->buckets, sx = 0, sy = 0, sxx = 0, sxy = 0, d, mhz;
    int64_t t0 = audio_trim_bucket(t, t->buckets - 1)->end_ns;
    unsigned i;

    for (i = 0; i < t->buckets; i++) {
        const AudioTrimBucket *b = audio_trim_bucket(t, i);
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
    return audio_trim_clamp(t, (int64_t)(mhz >= 0 ? mhz + 0.5 : mhz - 0.5));
}

/*
 * A read of the voice at @now_ns with its audio flowing, @margin_us past the
 * write cursor. Returns whether the offset changed.
 */
static inline bool audio_trim_read(AudioTrim *t, int64_t now_ns,
                                    int64_t margin_us)
{
    AudioTrimBucket *b;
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
    if (now_ns - t->start_ns < AUDIO_TRIM_BUCKET_NS) {
        return false;
    }

    b = &t->bucket[t->head];
    b->end_ns = now_ns;
    b->least_us = t->least_us;
    b->played_us = t->played_hz_ns / ((int64_t)t->freq * 1000);
    t->head = (t->head + 1) % AUDIO_TRIM_BUCKETS;
    t->buckets = MIN(t->buckets + 1, AUDIO_TRIM_BUCKETS);
    t->start_ns = now_ns;
    t->least_us = margin_us;

    if (t->buckets >= AUDIO_TRIM_DRIFT_MIN) {
        t->drift_mhz = audio_trim_drift(t);
    }
    level = INT64_MAX;
    for (i = 0; i < MIN(t->buckets, AUDIO_TRIM_LEVEL); i++) {
        level = MIN(level, audio_trim_bucket(t, i)->least_us);
    }
    if (t->waits) {
        if (t->buckets >= AUDIO_TRIM_LEVEL && !t->has_first) {
            t->has_first = true;
            t->first_us = level;
        }
        if (!t->has_first ||
            (level >= t->first_us - AUDIO_TRIM_WAIT_FALL_US &&
             level <= t->first_us + AUDIO_TRIM_WAIT_RISE_US)) {
            return false;
        }
        audio_trim_begin(t);
    }
    mhz = -t->drift_mhz;
    if (t->buckets >= 2) {
        /* 1 Hz a millisecond: 1 mHz a microsecond. */
        mhz += level - t->keep_us;
    }
    t->offset_hz = audio_trim_round(audio_trim_clamp(t, mhz));
    return t->offset_hz != old;
}

#endif /* AUDIO_TRIM_H */
