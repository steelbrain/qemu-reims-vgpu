/*
 * QEMU CoreAudio driver: a voice between QEMU and the Mac's device
 *
 * Apart from coreaudio.m, which builds only on macOS, so that
 * tests/unit/test-coreaudio-voice.c holds it on any host.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef AUDIO_COREAUDIO_VOICE_H
#define AUDIO_COREAUDIO_VOICE_H

#include "qemu/host-utils.h"
#include "qemu/lockable.h"
#include "qemu/queue.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "start-reserve.h"
#include "trim.h"

/*
 * How long a voice that plays waits for a device that takes nothing. A
 * Bluetooth device can take a second or more to start, and nothing is lost
 * meanwhile. Past it the voice drops its audio at its rate, as it does at
 * once where there is no device: a guest whose audio nothing takes gets none
 * of its buffers back, and what plays a sound in it waits.
 */
#define COREAUDIO_GRACE_NS (2 * NANOSECONDS_PER_SECOND)

/* The most frames a device takes at once that the ring makes room for. */
#define COREAUDIO_CYCLE_MOST 8192

/*
 * How long a voice that records gets nothing before it gives silence for the
 * time since its last sample. No device needs that long for its next samples;
 * a device that starts does, and so does a person whom macOS asks whether
 * QEMU may use the microphone.
 */
#define COREAUDIO_QUIET_NS (100 * SCALE_MS)

typedef struct CoreaudioVoice CoreaudioVoice;

/*
 * What a voice asks of the Mac. Each can take as long as the Mac's audio
 * service likes, so only the voice's queue calls them, without its lock.
 */
typedef struct CoreaudioDevice {
    /* The default output device, taken for the voice; false where none is. */
    bool (*open)(CoreaudioVoice *v);
    bool (*start)(CoreaudioVoice *v);
    void (*stop)(CoreaudioVoice *v);
    void (*close)(CoreaudioVoice *v);
} CoreaudioDevice;

struct CoreaudioVoice {
    const CoreaudioDevice *dev;
    int freq;
    int channels;
    /* It records. */
    bool input;
    /* Bytes a frame; the frames held as latency; the ring's frames. */
    size_t frame_size, samples, size;

    /* The queue's alone. */
    void *unit;
    bool open, running;
    QTAILQ_ENTRY(CoreaudioVoice) next;

    QemuMutex lock;
    /* With the lock. What QEMU asks for. */
    bool enabled, closed;
    /* There is no device, or it did not start. */
    bool absent;
    /*
     * The voice drops its audio, as many frames since @since_ns; one that
     * records gave as many of silence.
     */
    bool dropping;
    uint64_t dropped;
    /* The device last took or gave audio, or the voice was last enabled. */
    int64_t since_ns;
    /* The ring, and what it holds, in frames. */
    uint8_t *ring;
    size_t pos, held;
    /* The device's last cycle, for the frames it took and still plays. */
    int64_t cycle_ns;
    size_t cycle;
    AudioStartReserve reserve;
    int gap_us;
    /* The frames played or recorded, and when the first was, since a start. */
    uint64_t played;
    int64_t first_ns;
};

/*
 * A voice of @freq frames a second and @frame_size bytes a frame that holds
 * @samples frames of latency.
 */
static inline CoreaudioVoice *coreaudio_voice_new(const CoreaudioDevice *dev,
                                                  int freq, int channels,
                                                  size_t frame_size,
                                                  size_t samples)
{
    CoreaudioVoice *v = g_new0(CoreaudioVoice, 1);

    v->dev = dev;
    v->freq = freq;
    v->channels = channels;
    v->frame_size = frame_size;
    v->samples = samples;
    v->size = samples + COREAUDIO_CYCLE_MOST +
        muldiv64(freq, AUDIO_TRIM_GAP_MOST_US, 1000000);
    v->ring = g_malloc(v->size * frame_size);
    qemu_mutex_init(&v->lock);
    return v;
}

static inline void coreaudio_voice_free(CoreaudioVoice *v)
{
    qemu_mutex_destroy(&v->lock);
    g_free(v->ring);
    g_free(v);
}

/*
 * The queue brings the device to what QEMU last asked for. @changed: the
 * Mac's default output device is another, or its audio service began again.
 */
static inline void coreaudio_voice_settle(CoreaudioVoice *v, bool changed)
{
    bool enabled, closed;

    WITH_QEMU_LOCK_GUARD(&v->lock) {
        enabled = v->enabled;
        closed = v->closed;
    }
    if (v->running && (changed || closed || !enabled)) {
        v->dev->stop(v);
        v->running = false;
    }
    /* A recording that ends lets go of the microphone. */
    if (v->open && (changed || closed || (v->input && !enabled))) {
        v->dev->close(v);
        v->open = false;
    }
    if (closed) {
        return;
    }
    if (enabled && !v->running) {
        v->open = v->open || v->dev->open(v);
        v->running = v->open && v->dev->start(v);
        if (v->open && !v->running) {
            v->dev->close(v);
            v->open = false;
        }
    }
    WITH_QEMU_LOCK_GUARD(&v->lock) {
        v->absent = enabled && !v->running;
    }
}

/* QEMU starts or stops the voice at @now; the queue then settles it. */
static inline void coreaudio_voice_enable(CoreaudioVoice *v, bool enable,
                                          int64_t now)
{
    QEMU_LOCK_GUARD(&v->lock);
    v->enabled = enable;
    if (enable) {
        /* What an earlier sound left is not played late. */
        v->held = 0;
        v->reserve.playing = false;
        v->since_ns = now;
        v->dropped = 0;
        v->played = 0;
    }
}

/* The frames the voice takes at @now. Called with the lock. */
static inline size_t coreaudio_voice_room(CoreaudioVoice *v, int64_t now)
{
    size_t most;

    if (!v->dropping &&
        (v->absent || now - v->since_ns >= COREAUDIO_GRACE_NS)) {
        v->dropping = true;
        v->held = 0;
        v->since_ns = now;
        v->dropped = 0;
    }
    if (v->dropping) {
        uint64_t due = MAX(muldiv64(MAX(now - v->since_ns, 0), v->freq,
                                    NANOSECONDS_PER_SECOND), v->dropped);

        if (due - v->dropped > v->size) {
            /* The guest gave nothing for a while: go on from now. */
            v->dropped = due - v->samples;
        }
        return due - v->dropped;
    }
    most = MIN(v->samples + v->cycle +
               muldiv64(v->freq, v->gap_us, 1000000), v->size);
    return most - MIN(most, v->held);
}

/*
 * The frames the voice takes at @now, its gaps having added @gap_us to its
 * reserve (trim.h). Returns whether it plays, and in @playing the frames it
 * still has to play: the ring's, and those of the device's last cycle whose
 * turn has not come.
 */
static inline bool coreaudio_voice_free_frames(CoreaudioVoice *v, int64_t now,
                                               int gap_us, size_t *room,
                                               size_t *playing)
{
    int64_t since;

    QEMU_LOCK_GUARD(&v->lock);
    v->gap_us = gap_us;
    *room = coreaudio_voice_room(v, now);
    since = MAX(now - v->cycle_ns, 0) / 1000 * v->freq / 1000000;
    *playing = v->held ? v->held + MAX((int64_t)v->cycle - since, 0) : 0;
    return !v->dropping;
}

/* Take up to @frames of @data at @now. Returns how many it took. */
static inline size_t coreaudio_voice_write(CoreaudioVoice *v, const void *data,
                                           size_t frames, int64_t now)
{
    size_t left;

    QEMU_LOCK_GUARD(&v->lock);
    frames = MIN(frames, coreaudio_voice_room(v, now));
    if (v->dropping) {
        v->dropped += frames;
        return frames;
    }
    for (left = frames; left;) {
        size_t at = (v->pos + v->held) % v->size;
        size_t n = MIN(left, v->size - at);

        memcpy(v->ring + at * v->frame_size, data, n * v->frame_size);
        data = (const uint8_t *)data + n * v->frame_size;
        v->held += n;
        left -= n;
    }
    return frames;
}

/* The device takes @frames at @now, on a thread of its own. */
static inline void coreaudio_voice_play(CoreaudioVoice *v, void *out,
                                        size_t frames, int64_t now)
{
    uint8_t *to = out;

    QEMU_LOCK_GUARD(&v->lock);
    v->dropping = false;
    v->since_ns = now;
    v->cycle_ns = now;
    v->cycle = MIN(frames, COREAUDIO_CYCLE_MOST);
    while (frames) {
        size_t n = audio_start_reserve(&v->reserve, v->freq, v->held, frames,
                                       v->gap_us);

        if (n) {
            memset(to, 0, n * v->frame_size);
        } else {
            n = MIN(MIN(frames, v->held), v->size - v->pos);
            memcpy(to, v->ring + v->pos * v->frame_size, n * v->frame_size);
            v->pos = (v->pos + n) % v->size;
            v->held -= n;
            if (!v->played) {
                v->first_ns = now;
            }
            v->played += n;
        }
        to += n * v->frame_size;
        frames -= n;
    }
}

/*
 * The device gives @frames of @data at @now, on a thread of its own. A ring
 * that QEMU has not read keeps the newest.
 */
static inline void coreaudio_voice_record(CoreaudioVoice *v, const void *data,
                                          size_t frames, int64_t now)
{
    const uint8_t *from = data;
    size_t lost;

    QEMU_LOCK_GUARD(&v->lock);
    if (!v->enabled) {
        return;
    }
    if (!v->played) {
        v->first_ns = now;
    }
    v->played += frames;
    v->since_ns = now;
    v->dropped = 0;
    if (frames > v->size) {
        from += (frames - v->size) * v->frame_size;
        frames = v->size;
    }
    lost = v->held + frames > v->size ? v->held + frames - v->size : 0;
    v->pos = (v->pos + lost) % v->size;
    v->held -= lost;
    while (frames) {
        size_t at = (v->pos + v->held) % v->size;
        size_t n = MIN(frames, v->size - at);

        memcpy(v->ring + at * v->frame_size, from, n * v->frame_size);
        from += n * v->frame_size;
        v->held += n;
        frames -= n;
    }
}

/*
 * Read up to @frames at @now into @out: what the device gave, or silence at
 * the voice's rate where it gives nothing. Returns how many there were.
 */
static inline size_t coreaudio_voice_read(CoreaudioVoice *v, void *out,
                                          size_t frames, int64_t now)
{
    uint8_t *to = out;
    size_t done = 0;

    QEMU_LOCK_GUARD(&v->lock);
    while (done < frames && v->held) {
        size_t n = MIN(MIN(frames - done, v->held), v->size - v->pos);

        memcpy(to, v->ring + v->pos * v->frame_size, n * v->frame_size);
        v->pos = (v->pos + n) % v->size;
        v->held -= n;
        to += n * v->frame_size;
        done += n;
    }
    if (done < frames && now - v->since_ns >= COREAUDIO_QUIET_NS) {
        uint64_t due = muldiv64(now - v->since_ns, v->freq,
                                NANOSECONDS_PER_SECOND);
        size_t n = MIN(frames - done, due - MIN(due, v->dropped));

        memset(to, 0, n * v->frame_size);
        v->dropped += n;
        done += n;
    }
    return done;
}

#endif /* AUDIO_COREAUDIO_VOICE_H */
