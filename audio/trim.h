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

#include "qemu/atomic.h"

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

/*
 * A voice that plays a reserve of silence before its guest's samples
 * (start-reserve.h) learns from its gaps as DirectSound's does. Where the
 * guest's samples go on after a gap, its reserve and the level it keeps are
 * AUDIO_TRIM_KEEP_STEP_US more from then on, and at most
 * AUDIO_TRIM_GAP_MOST_US more in all, or what the driver's own buffer can take
 * (HWVoiceOut's @gap_most_us) where that is less. So the guest's sound comes
 * at most 90 ms later than without gaps, and a host that wakes QEMU or the
 * guest late again finds that much in hand. It stays until the voice is
 * closed, and does not come down again, as on DirectSound: what made a gap,
 * another program's work, comes back, and a reserve given up in between would
 * cost a gap each time.
 *
 * A gap is a voice that ran out and is given more within AUDIO_TRIM_GAP_NS,
 * its guest's sound not stopped between: a sound's own end leaves the voice
 * empty too, and a guest that stays away longer is past what a reserve covers.
 *
 * Such a voice's level leaves out a least more than AUDIO_TRIM_DIP_US under
 * the middle one of the last buckets (@reserve). A host or guest that is late
 * for a moment takes from the reserve, which is there for that, and gives it
 * back as it catches up. Were that dip the level, the trim would slow the
 * sound down to fill it, and each dip would add to the delay for good: with a
 * host held for up to 100 ms each 20 s, about a second in an hour (test_held).
 * What the clocks and a busy guest do moves all the leasts, or by less.
 */
#define AUDIO_TRIM_GAP_MOST_US 90000
#define AUDIO_TRIM_GAP_NS (500 * 1000000LL)
#define AUDIO_TRIM_DIP_US 10000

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
    /* The voice plays a reserve, which a moment's lateness is taken from. */
    bool reserve;
    /* The voice ran out, and when, its guest's sound not stopped since. */
    bool ran_dry;
    int64_t dry_ns;
    /*
     * What the gaps have added to the reserve, in us. Written before the
     * samples that follow a gap, read by the thread that plays them.
     */
    int gap_us;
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

/*
 * The same, for a voice that plays a reserve (start-reserve.h), whose trim
 * waits until the clocks part.
 */
static inline void audio_trim_init_waiting(AudioTrim *t, int freq)
{
    audio_trim_init(t, freq);
    t->waits = true;
    t->reserve = true;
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
    t->keep_us = MIN(t->first_us, t->keep_max_us + t->gap_us);
}

/*
 * The voice holds nothing at @now_ns, its reserve still to come or its audio
 * run out: its buckets start again. Returns whether the offset may have
 * changed.
 */
static inline bool audio_trim_dry(AudioTrim *t, int64_t now_ns)
{
    if (!t->open) {
        return false;
    }
    t->ran_dry = true;
    t->dry_ns = now_ns;
    if (t->waits && t->has_first) {
        audio_trim_begin(t);
    }
    audio_trim_restart(t);
    return !t->waits;
}

/* The guest's sound has stopped: what follows it is no gap's end. */
static inline void audio_trim_stop(AudioTrim *t)
{
    t->ran_dry = false;
}

/*
 * The voice is given samples at @now_ns. After a gap, the reserve that comes
 * before them grows, to at most @most_us over what the voice began with.
 * Returns whether it did.
 */
static inline bool audio_trim_resume(AudioTrim *t, int64_t now_ns, int most_us)
{
    bool gap = t->ran_dry && now_ns - t->dry_ns < AUDIO_TRIM_GAP_NS;
    int more = MIN(AUDIO_TRIM_KEEP_STEP_US, most_us - t->gap_us);

    t->ran_dry = false;
    if (!gap || more <= 0) {
        return false;
    }
    qatomic_set(&t->gap_us, t->gap_us + more);
    if (!t->waits) {
        t->keep_us += more;
    }
    return true;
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
 * The voice's level: the least of the last AUDIO_TRIM_LEVEL buckets, without
 * a moment's dips where the voice plays a reserve.
 */
static inline int64_t audio_trim_level(const AudioTrim *t)
{
    int64_t least[AUDIO_TRIM_LEVEL] = { };
    unsigned n = MIN(t->buckets, AUDIO_TRIM_LEVEL), i, k;

    /* From the least up. */
    for (i = 0; i < n; i++) {
        int64_t us = audio_trim_bucket(t, i)->least_us;

        for (k = i; k > 0 && least[k - 1] > us; k--) {
            least[k] = least[k - 1];
        }
        least[k] = us;
    }
    i = 0;
    while (t->reserve && least[i] < least[n / 2] - AUDIO_TRIM_DIP_US) {
        i++;
    }
    return least[i];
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
    level = audio_trim_level(t);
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
