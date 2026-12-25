/*
 * QEMU PipeWire audio driver
 *
 * Copyright (c) 2023 Red Hat Inc.
 *
 * Author: Dorinda Bassey       <dbassey@redhat.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/audio.h"
#include "qemu/error-report.h"
#include "qemu/atomic.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qom/object.h"
#include <spa/param/audio/format-utils.h>
#include <spa/utils/ringbuffer.h>
#include <spa/utils/result.h>
#include <spa/param/props.h>

#include <pipewire/pipewire.h>

#include "audio_int.h"
#include "start-reserve.h"
#include "trace.h"

#define RINGBUFFER_SIZE    (1u << 22)
#define RINGBUFFER_MASK    (RINGBUFFER_SIZE - 1)

/*
 * How long, in virtual time, an enabled stream may go unrun by PipeWire
 * before its voice stops waiting for it. PipeWire runs a stream only once a
 * session manager has linked it to a device and the device runs, and the
 * stream starts inactive at each enable: a suspended sink resumes in tens of
 * milliseconds, a Bluetooth one in up to about 2 s, the slowest resume this
 * allows for. Until then the voice takes no playback and gives no capture,
 * as before, so that nothing is lost on a host that runs the stream late.
 * Past it the voice plays to nothing and records silence at the stream's own
 * rate, as the none backend does: a host whose PipeWire never runs the stream
 * (a daemon with no session manager) would otherwise leave the guest's
 * device waiting for ever, and a guest that waits for a sound to end, or for
 * audio to record, hung.
 */
#define PW_UNRUN_GRACE_NS (2 * NANOSECONDS_PER_SECOND)

/*
 * How long, in real time, the backend's realize waits for the daemon to
 * answer its first sync (wait_resync): 2 s, as PW_UNRUN_GRACE_NS. QEMU's
 * whole start against a working daemon measured 40 to 46 ms in
 * tests/qtest/audio-pipewire-test.c, so the bound is at least 40 times that,
 * and short enough that a VM's start does not wait on audio. A daemon
 * answers nothing to a client still waiting for its permissions: one that
 * libpipewire-module-access leaves to a session manager that has not granted
 * them yet, or one no access module grants. Past it the backend is kept: its
 * streams wait in the client's queue and run if the daemon answers later,
 * and until then each voice plays and records at its rate once its grace has
 * passed (qpw_voice_unrun).
 */
#define PW_SYNC_WAIT_NS (2 * NANOSECONDS_PER_SECOND)

#define TYPE_AUDIO_PW "audio-pipewire"
OBJECT_DECLARE_SIMPLE_TYPE(AudioPw, AUDIO_PW)

static AudioBackendClass *audio_pw_parent_class;
static const struct pw_core_events core_events;
static const struct pw_registry_events pin_registry_events;

struct AudioPw {
    AudioMixengBackend parent_obj;

    struct pw_thread_loop *thread_loop;
    struct pw_context *context;

    struct pw_core *core;
    struct spa_hook core_listener;
    int last_seq, pending_seq, error;
    /*
     * The connection to PipeWire ended (on_core_error), as its daemon did, and
     * when QEMU last tried for another (qpw_reconnect), in virtual time.
     */
    bool lost;
    int64_t tried;

    /*
     * A pinned microphone (in.name): the capture stream must record that one
     * host source or nothing, never another device the session manager would
     * substitute. WirePlumber's own node.dont-fallback is ignored by 0.4
     * (Ubuntu 24.04, our release floor), so QEMU holds the pin itself: it
     * watches PipeWire's registry for a SOURCE of that node.name, connects the
     * capture stream only while such a source exists, and records silence (the
     * unrun path) when it is absent or has gone. Owned by the thread loop.
     * The registry callbacks only record what the registry says, under the
     * thread loop; the capture stream is made and dropped against it by
     * qpw_pin_sync, called on the voice's own calls (qpw_streaming,
     * qpw_voice_set_enabled) and from a main-loop timer the callbacks arm
     * (pin_timer) -- the callbacks still walk no voices, and the timer picks up
     * a source that returns while nobody reads. A source seen before a voice
     * exists is picked up by that voice's first call.
     *   pin_in_name   the input target (in.name), or NULL for no pin
     *   pin_registry  the registry whose globals it watches, kept for life
     *   pin_in_present / pin_in_id  whether the source is here, and its global
     */
    const char *pin_in_name;
    struct pw_registry *pin_registry;
    struct spa_hook pin_registry_listener;
    bool pin_in_present;
    uint32_t pin_in_id;
    /*
     * The present source's object.serial, which PipeWire never reuses: the
     * capture's target.object is bound to it, not to the node.name, so a
     * second source that takes the same name in the window before the stream
     * links cannot catch the capture. NULL where the source gave none, and the
     * name is used instead.
     */
    char *pin_in_serial;
    /*
     * A main-loop timer (QEMU_CLOCK_VIRTUAL) that re-syncs the pinned capture
     * against the registry without waiting for the guest to read. pin_on_global
     * and pin_on_global_remove arm it with timer_mod (safe from the PipeWire
     * thread); its callback, on QEMU's thread, walks the capture voices under
     * the thread loop's lock. NULL when no pin is set.
     */
    QEMUTimer *pin_timer;
};


typedef struct pwvolume {
    uint32_t channels;
    float values[SPA_AUDIO_MAX_CHANNELS];
} pwvolume;

typedef struct PWVoice {
    struct pw_stream *stream;
    struct spa_hook stream_listener;
    struct spa_audio_info_raw info;
    uint32_t highwater_mark;
    uint32_t frame_size, req;
    struct spa_ringbuffer ring;
    uint8_t buffer[RINGBUFFER_SIZE];

    /* The guest's last volume and mute; no channels before the first. */
    pwvolume volume;
    bool muted;
    /* PipeWire has run the stream, and keeps a volume set on it. */
    bool ran;

    /*
     * The capture overruns: the cycles that found the ring full, and the
     * bytes they dropped. Written on PipeWire's data thread, read once the
     * stream is gone.
     */
    uint64_t overruns, overrun_bytes;
    /*
     * The bytes qpw_read skipped in a full ring to read its newest audio.
     * Written by the reader, read once the stream is gone.
     */
    uint64_t skipped_bytes;

    /* The voice plays (an output's) rather than records (an input's). */
    bool playback;
    /*
     * Playback: the silence before the guest's first samples. PipeWire's
     * data thread's alone.
     */
    AudioStartReserve reserve;
    /*
     * Playback: when PipeWire's last cycle took its samples, and how many
     * frames, for the frames the voice still has to play (qpw_held). Written
     * on PipeWire's data thread before the ring's read index, and read after
     * it.
     */
    int64_t cycle_ns;
    uint32_t cycle_frames;
    /*
     * The voice's wait for PipeWire to run its stream (PW_UNRUN_GRACE_NS),
     * kept on QEMU's side under the thread loop's lock: the virtual time
     * the enabled stream has gone unrun since it last ran (unrun_ns, and
     * the current stretch's start, unrun_since, -1 where none is counted),
     * and whether the voice now drops its audio, or records silence, at
     * the stream's rate (dropping, paced by rate).
     */
    int64_t unrun_ns, unrun_since;
    bool dropping;
    RateCtl rate;
    /*
     * A pinned capture: when its stream was last (re)made, to throttle a
     * remake to once a second (qpw_pin_sync). Per voice, so two voices on one
     * pin do not wait on each other.
     */
    int64_t pin_tried;
    /*
     * When an enabled pinned capture's stream was first seen not streaming,
     * or 0 when it is streaming, disabled, or just (re)made. qpw_pin_sync
     * counts the two-second unlinked grace from here, not from pin_tried: a
     * stream made long ago and paused because nobody recorded is healthy, and
     * the start of a new recording (hw->enabled set before enable_in, then
     * qpw_pin_sync before the stream is made active) must not take it for a
     * stale one and tear it down, losing the recording's first moments.
     */
    int64_t pin_idle;
    /*
     * The voice's enables, those in which it dropped, and the bytes it
     * dropped or recorded as silence.
     */
    uint64_t enables, dropping_enables, dropped_bytes;
    /*
     * Playback: the ring's write index when the voice began to drop, which
     * playback_on_process moves its read index up to at its next run (where
     * drop_pending is set), so that the audio the ring held when PipeWire
     * stopped running the stream is not played late; and the bytes it
     * skipped so, written on PipeWire's data thread and read once the
     * stream is gone.
     */
    uint32_t drop_to;
    bool drop_pending;
    uint64_t stale_bytes;
} PWVoice;

typedef struct PWVoiceOut {
    HWVoiceOut hw;
    PWVoice v;
} PWVoiceOut;

typedef struct PWVoiceIn {
    HWVoiceIn hw;
    PWVoice v;
} PWVoiceIn;

#define PW_VOICE_IN(v) ((PWVoiceIn *)v)
#define PW_VOICE_OUT(v) ((PWVoiceOut *)v)

static void
stream_destroy(void *data)
{
    PWVoice *v = (PWVoice *) data;
    spa_hook_remove(&v->stream_listener);
    v->stream = NULL;
}

/*
 * PipeWire asks for @frames of the voice: a cycle of its own, or the rest of
 * one that the voice gave part of, within a millisecond of it.
 */
static void
qpw_cycle(PWVoice *v, uint32_t frames)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);

    if (now - v->cycle_ns >= SCALE_MS) {
        qatomic_set(&v->cycle_frames, frames);
        qatomic_store_release(&v->cycle_ns, now);
    }
}

/*
 * The frames the voice still has to play, its ring holding @filled bytes: the
 * ring's, and those of the last cycle whose turn has not come. A cycle takes
 * its samples at once and plays them over its length, so the ring alone falls
 * in steps of a cycle.
 */
static size_t
qpw_held(PWVoice *v, int32_t filled)
{
    int64_t since, cycle, played;

    if (filled <= 0) {
        return 0;
    }
    since = qemu_clock_get_ns(QEMU_CLOCK_REALTIME) -
        qatomic_load_acquire(&v->cycle_ns);
    cycle = qatomic_read(&v->cycle_frames);
    played = MAX(since, 0) / 1000 * v->info.rate / 1000000;
    return filled / v->frame_size + MAX(cycle - played, 0);
}

/*
 * The most the ring holds: the voice's latency, and a cycle, which leaves the
 * ring at once.
 */
static uint32_t
qpw_most(PWVoiceOut *pw)
{
    PWVoice *v = &pw->v;
    uint64_t gaps = (uint64_t)pw->hw.trim.gap_us * v->info.rate / 1000000;

    return MIN(v->highwater_mark +
               (gaps + qatomic_read(&v->cycle_frames)) * v->frame_size,
               RINGBUFFER_SIZE);
}

/* output data processing function to read stuffs from the buffer */
static void
playback_on_process(void *data)
{
    PWVoice *v = data;
    PWVoiceOut *vo = container_of(v, PWVoiceOut, v);
    void *p;
    struct pw_buffer *b;
    struct spa_buffer *buf;
    uint32_t req, index, n_bytes, silence;
    int32_t avail;

    assert(v->stream);

    if (qatomic_load_acquire(&v->drop_pending)) {
        /*
         * The voice dropped its audio while PipeWire did not run the stream
         * (qpw_voice_unrun), writing nothing into the ring: what the ring
         * holds up to drop_to was written before that, and is skipped
         * rather than played late. What was written since is kept.
         */
        uint32_t to = v->drop_to;

        qatomic_set(&v->drop_pending, false);
        spa_ringbuffer_get_read_index(&v->ring, &index);
        if ((int32_t)(to - index) > 0) {
            v->stale_bytes += to - index;
            spa_ringbuffer_read_update(&v->ring, to);
        }
    }

    /* obtain a buffer to read from */
    b = pw_stream_dequeue_buffer(v->stream);
    if (b == NULL) {
        error_report("out of buffers: %s", strerror(errno));
        return;
    }

    buf = b->buffer;
    p = buf->datas[0].data;
    if (p == NULL) {
        return;
    }
    /* calculate the total no of bytes to read data from buffer */
    req = b->requested * v->frame_size;
    if (req == 0) {
        req = v->req;
    }
    n_bytes = SPA_MIN(req, buf->datas[0].maxsize);

    /* get no of available bytes to read data from buffer */
    avail = spa_ringbuffer_get_read_index(&v->ring, &index);
    qpw_cycle(v, n_bytes / v->frame_size);

    /*
     * PipeWire immediately calls this callback again if we provide less than
     * n_bytes, as the end of the silence before the guest's samples, and the
     * end of the samples held, do.
     */
    silence = audio_start_reserve(&v->reserve, v->info.rate,
                                  MAX(avail, 0) / v->frame_size,
                                  n_bytes / v->frame_size,
                                  qatomic_read(&vo->hw.trim.gap_us));
    if (silence) {
        n_bytes = silence * v->frame_size;
        audio_pcm_info_clear_buf(&vo->hw.info, p, silence);
    } else {
        if ((uint32_t) avail < n_bytes) {
            n_bytes = avail;
        }

        spa_ringbuffer_read_data(&v->ring,
                                    v->buffer, RINGBUFFER_SIZE,
                                    index & RINGBUFFER_MASK, p, n_bytes);

        index += n_bytes;
        spa_ringbuffer_read_update(&v->ring, index);

    }
    buf->datas[0].chunk->offset = 0;
    buf->datas[0].chunk->stride = v->frame_size;
    buf->datas[0].chunk->size = n_bytes;

    /* queue the buffer for playback */
    pw_stream_queue_buffer(v->stream, b);
}

/* output data processing function to generate stuffs in the buffer */
static void
capture_on_process(void *data)
{
    PWVoice *v = (PWVoice *) data;
    void *p;
    struct pw_buffer *b;
    struct spa_buffer *buf;
    int32_t filled;
    uint32_t index, offs, n_bytes;

    assert(v->stream);

    /* obtain a buffer */
    b = pw_stream_dequeue_buffer(v->stream);
    if (b == NULL) {
        error_report("out of buffers: %s", strerror(errno));
        return;
    }

    /* Write data into buffer */
    buf = b->buffer;
    p = buf->datas[0].data;
    if (p == NULL) {
        pw_stream_queue_buffer(v->stream, b);
        return;
    }
    offs = SPA_MIN(buf->datas[0].chunk->offset, buf->datas[0].maxsize);
    n_bytes = SPA_MIN(buf->datas[0].chunk->size, buf->datas[0].maxsize - offs);

    filled = spa_ringbuffer_get_write_index(&v->ring, &index);


    if (filled < 0) {
        error_report("%p: underrun write:%u filled:%d", p, index, filled);
        pw_stream_queue_buffer(v->stream, b);
        return;
    } else if ((uint32_t) filled + n_bytes > RINGBUFFER_SIZE) {
        /*
         * Nothing has read the ring for as long as it holds: the guest's
         * input stream runs, and the guest takes none of it. The source runs
         * on, a cycle each quantum (every 5.3 ms at 256 frames of 48 kHz),
         * each finding the ring full: what does not fit is dropped, said at
         * the first such cycle and counted, and the count is said as the
         * stream closes.
         */
        uint32_t room = RINGBUFFER_SIZE - (uint32_t)filled;

        if (v->overruns++ == 0) {
            warn_report("pipewire: capture stream %s: its %u-byte buffer is "
                        "full of audio nothing has read: captured audio is "
                        "dropped while it stays full, and counted",
                        pw_stream_get_name(v->stream), RINGBUFFER_SIZE);
        }
        v->overrun_bytes += n_bytes - room;
        n_bytes = room;
    }
    spa_ringbuffer_write_data(&v->ring,
                                v->buffer, RINGBUFFER_SIZE,
                                index & RINGBUFFER_MASK,
                                SPA_PTROFF(p, offs, void), n_bytes);
    index += n_bytes;
    spa_ringbuffer_write_update(&v->ring, index);

    /* queue the buffer for playback */
    pw_stream_queue_buffer(v->stream, b);
}

/* Called with the thread loop's lock. */
static void
qpw_voice_apply_volume(PWVoice *v)
{
    float mute = v->muted ? 1.f : 0.f;
    int ret;

    ret = pw_stream_set_control(v->stream,
        SPA_PROP_channelVolumes, v->volume.channels, v->volume.values, 0);
    trace_pw_vol(ret == 0 ? "success" : "failed");
    pw_stream_set_control(v->stream, SPA_PROP_mute, 1, &mute, 0);
}

static void
on_stream_state_changed(void *data, enum pw_stream_state old,
                        enum pw_stream_state state, const char *error)
{
    PWVoice *v = (PWVoice *) data;

    trace_pw_state_changed(pw_stream_get_node_id(v->stream),
                           pw_stream_state_as_string(state));

    /*
     * PipeWire puts a stream at full volume as it settles its format, after
     * the guest's device may have set its own. Set it again as the stream
     * first runs, before its first samples, and not later: from then on the
     * person at the host may have changed it.
     */
    if (state == PW_STREAM_STATE_STREAMING && !v->ran) {
        v->ran = true;
        if (v->volume.channels) {
            qpw_voice_apply_volume(v);
        }
    }
}

static const struct pw_stream_events capture_stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .destroy = stream_destroy,
    .state_changed = on_stream_state_changed,
    .process = capture_on_process
};

static const struct pw_stream_events playback_stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .destroy = stream_destroy,
    .state_changed = on_stream_state_changed,
    .process = playback_on_process
};

/*
 * Whether the enabled voice drops its audio (playback) or records silence
 * (capture) at the stream's rate now, PipeWire running its stream or not
 * (streaming). Called by the voice's free space, write and read, under the
 * thread loop's lock.
 *
 * The voice counts the virtual time its stream goes unrun while enabled,
 * across enables, until PipeWire runs it again: past PW_UNRUN_GRACE_NS it
 * drops, and an enable that begins with the grace already spent drops at
 * once, so a host that never runs the stream costs the grace once, not at
 * each sound. Once PipeWire runs the stream the count starts again from
 * nothing. A paused VM's virtual time stands still, so a pause neither
 * spends the grace nor lets the voice drop. Each start of a drop and each
 * return to the ring is said once, never per period.
 */
static bool
qpw_voice_unrun(PWVoice *v, bool streaming)
{
    const char *dir = v->playback ? "playback" : "capture";
    const char *name = v->stream ? pw_stream_get_name(v->stream) : "none";
    int64_t now, unrun;

    if (streaming) {
        if (v->dropping) {
            v->dropping = false;
            info_report("pipewire: %s stream %s: run by PipeWire again in "
                        "enable %" PRIu64 ", after %" PRIu64 " bytes %s",
                        dir, name, v->enables,
                        v->dropped_bytes,
                        v->playback ? "dropped" : "recorded as silence");
            if (!v->playback) {
                uint32_t index;

                /*
                 * The ring holds what PipeWire captured before it stopped
                 * running the stream: stale, as qpw_enable_in has it.
                 */
                spa_ringbuffer_get_write_index(&v->ring, &index);
                spa_ringbuffer_read_update(&v->ring, index);
            }
        }
        v->unrun_ns = 0;
        v->unrun_since = -1;
        return false;
    }
    if (v->dropping) {
        return true;
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (v->unrun_since < 0) {
        v->unrun_since = now;
    }
    unrun = v->unrun_ns + (now - v->unrun_since);
    if (unrun < PW_UNRUN_GRACE_NS) {
        return false;
    }
    v->dropping = true;
    v->dropping_enables++;
    audio_rate_start(&v->rate);
    if (v->playback) {
        spa_ringbuffer_get_write_index(&v->ring, &v->drop_to);
        qatomic_store_release(&v->drop_pending, true);
    }
    info_report("pipewire: %s stream %s: not run by PipeWire %" PRId64
                " ms into enable %" PRIu64 " (%" PRId64 " ms enabled since it "
                "last ran): %s at its rate until PipeWire runs it",
                dir, name,
                (now - v->unrun_since) / SCALE_MS, v->enables,
                unrun / SCALE_MS,
                v->playback ? "its audio is dropped"
                            : "the guest records silence");
    return true;
}

/*
 * The voice's enable or disable, for its wait for PipeWire to run its
 * stream (qpw_voice_unrun), under the thread loop's lock: a disable ends the
 * stretch counted, keeping what it counted.
 */
static void
qpw_voice_unrun_enable(PWVoice *v, bool enable)
{
    if (enable) {
        v->enables++;
    } else if (v->unrun_since >= 0) {
        v->unrun_ns += qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - v->unrun_since;
    }
    v->unrun_since = -1;
    v->dropping = false;
}

static void qpw_reconnect(AudioPw *c);
static void qpw_pin_sync(AudioPw *c, PWVoice *v);

/*
 * Whether PipeWire runs the voice's stream, under the thread loop's lock. A
 * voice whose daemon has ended looks for another each second.
 */
static bool
qpw_streaming(AudioPw *c, PWVoice *v)
{
    if (c->lost && qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - c->tried >=
        NANOSECONDS_PER_SECOND) {
        qpw_reconnect(c);
    }
    /* A pinned capture's stream follows the source the registry reported. */
    qpw_pin_sync(c, v);
    return v->stream &&
        pw_stream_get_state(v->stream, NULL) == PW_STREAM_STATE_STREAMING;
}

static size_t
qpw_read(HWVoiceIn *hw, void *data, size_t len)
{
    AudioPw *c = AUDIO_PW(hw->s);
    PWVoiceIn *pw = (PWVoiceIn *) hw;
    PWVoice *v = &pw->v;
    size_t l;
    int32_t avail;
    uint32_t index;
    bool streaming;

    pw_thread_loop_lock(c->thread_loop);
    streaming = qpw_streaming(c, v);
    if (qpw_voice_unrun(v, streaming)) {
        /* Silence, at the stream's rate, as none's input gives. */
        l = audio_rate_get_bytes(&v->rate, &hw->info, len);
        audio_pcm_info_clear_buf(&hw->info, data, l / hw->info.bytes_per_frame);
        v->dropped_bytes += l;
        goto done_unlock;
    }
    if (!streaming) {
        /* wait for stream to become ready */
        l = 0;
        goto done_unlock;
    }
    /* get no of available bytes to read data from buffer */
    avail = spa_ringbuffer_get_read_index(&v->ring, &index);

    trace_pw_read(avail, index, len);
    if (avail <= 0) {
        l = 0;
        goto done_unlock;
    }

    if ((uint32_t)avail >= RINGBUFFER_SIZE && (size_t)avail > len) {
        /*
         * A full ring holds its oldest audio: capture_on_process drops what
         * does not fit. Read from its start, it would give the reader as
         * much stale audio as it holds (about 24 s of 16-bit stereo at
         * 44.1 kHz), and that delay for the rest of the stream. Skip to the
         * newest len bytes, in whole frames, and count what is skipped. A
         * reader that keeps up never finds the ring full.
         */
        uint32_t skip = ((uint32_t)avail - len) / v->frame_size * v->frame_size;

        index += skip;
        avail -= skip;
        v->skipped_bytes += skip;
    }

    if ((size_t)avail < len) {
        len = avail;
    }

    spa_ringbuffer_read_data(&v->ring,
                             v->buffer, RINGBUFFER_SIZE,
                             index & RINGBUFFER_MASK, data, len);
    index += len;
    spa_ringbuffer_read_update(&v->ring, index);
    l = len;

done_unlock:
    pw_thread_loop_unlock(c->thread_loop);
    return l;
}

static size_t qpw_buffer_get_free(HWVoiceOut *hw)
{
    AudioPw *c = AUDIO_PW(hw->s);
    PWVoiceOut *pw = (PWVoiceOut *)hw;
    PWVoice *v = &pw->v;
    int32_t filled, avail;
    uint32_t index;
    bool streaming, holds = false;
    size_t held = 0;

    pw_thread_loop_lock(c->thread_loop);
    streaming = qpw_streaming(c, v);
    if (qpw_voice_unrun(v, streaming)) {
        /* Room for what qpw_write drops at the stream's rate, as none's. */
        avail = MIN(audio_generic_buffer_get_free(hw), INT32_MAX);
        goto done_unlock;
    }
    if (!streaming) {
        /* wait for stream to become ready */
        avail = 0;
        goto done_unlock;
    }

    filled = spa_ringbuffer_get_write_index(&v->ring, &index);
    holds = true;
    held = qpw_held(v, filled);
    avail = (int32_t)qpw_most(pw) - filled;
    if (avail < 0) {
        avail = 0;
    }

done_unlock:
    pw_thread_loop_unlock(c->thread_loop);
    if (holds) {
        audio_pcm_hw_held_out(hw, held);
    }
    return avail;
}

static size_t
qpw_write(HWVoiceOut *hw, void *data, size_t len)
{
    AudioPw *c = AUDIO_PW(hw->s);
    PWVoiceOut *pw = (PWVoiceOut *) hw;
    PWVoice *v = &pw->v;
    int32_t filled, avail;
    uint32_t index;
    bool streaming;

    pw_thread_loop_lock(c->thread_loop);
    streaming = qpw_streaming(c, v);
    if (qpw_voice_unrun(v, streaming)) {
        /*
         * Taken at the stream's rate and dropped, as none's output is: the
         * ring gets none of it (playback_on_process).
         */
        len = audio_rate_get_bytes(&v->rate, &hw->info, len);
        v->dropped_bytes += len;
        goto done_unlock;
    }
    if (!streaming) {
        /* wait for stream to become ready */
        len = 0;
        goto done_unlock;
    }
    filled = spa_ringbuffer_get_write_index(&v->ring, &index);
    avail = (int32_t)qpw_most(pw) - filled;

    trace_pw_write(filled, avail, index, len);
    if (avail <= 0) {
        len = 0;
        goto done_unlock;
    }

    if (len > (size_t)avail) {
        len = avail;
    }

    if (filled < 0) {
        error_report("%p: underrun write:%u filled:%d", pw, index, filled);
        len = 0;
        goto done_unlock;
    } else {
        if ((uint32_t) filled + len > RINGBUFFER_SIZE) {
            error_report("%p: overrun write:%u filled:%d + size:%zu > max:%u",
            pw, index, filled, len, RINGBUFFER_SIZE);
            len = RINGBUFFER_SIZE - (uint32_t)filled;
        }
    }

    spa_ringbuffer_write_data(&v->ring,
                                v->buffer, RINGBUFFER_SIZE,
                                index & RINGBUFFER_MASK, data, len);
    index += len;
    spa_ringbuffer_write_update(&v->ring, index);

done_unlock:
    pw_thread_loop_unlock(c->thread_loop);
    return len;
}

static int
audfmt_to_pw(AudioFormat fmt, bool big_endian)
{
    int format;

    switch (fmt) {
    case AUDIO_FORMAT_S8:
        format = SPA_AUDIO_FORMAT_S8;
        break;
    case AUDIO_FORMAT_U8:
        format = SPA_AUDIO_FORMAT_U8;
        break;
    case AUDIO_FORMAT_S16:
        format = big_endian ? SPA_AUDIO_FORMAT_S16_BE : SPA_AUDIO_FORMAT_S16_LE;
        break;
    case AUDIO_FORMAT_U16:
        format = big_endian ? SPA_AUDIO_FORMAT_U16_BE : SPA_AUDIO_FORMAT_U16_LE;
        break;
    case AUDIO_FORMAT_S32:
        format = big_endian ? SPA_AUDIO_FORMAT_S32_BE : SPA_AUDIO_FORMAT_S32_LE;
        break;
    case AUDIO_FORMAT_U32:
        format = big_endian ? SPA_AUDIO_FORMAT_U32_BE : SPA_AUDIO_FORMAT_U32_LE;
        break;
    case AUDIO_FORMAT_F32:
        format = big_endian ? SPA_AUDIO_FORMAT_F32_BE : SPA_AUDIO_FORMAT_F32_LE;
        break;
    default:
        error_report("pipewire: internal logic error: bad audio format %d", fmt);
        format = SPA_AUDIO_FORMAT_U8;
        break;
    }
    return format;
}

static AudioFormat
pw_to_audfmt(enum spa_audio_format fmt, bool *big_endian,
             uint32_t *sample_size)
{
    switch (fmt) {
    case SPA_AUDIO_FORMAT_S8:
        *sample_size = 1;
        return AUDIO_FORMAT_S8;
    case SPA_AUDIO_FORMAT_U8:
        *sample_size = 1;
        return AUDIO_FORMAT_U8;
    case SPA_AUDIO_FORMAT_S16_BE:
        *sample_size = 2;
        *big_endian = true;
        return AUDIO_FORMAT_S16;
    case SPA_AUDIO_FORMAT_S16_LE:
        *sample_size = 2;
        *big_endian = false;
        return AUDIO_FORMAT_S16;
    case SPA_AUDIO_FORMAT_U16_BE:
        *sample_size = 2;
        *big_endian = true;
        return AUDIO_FORMAT_U16;
    case SPA_AUDIO_FORMAT_U16_LE:
        *sample_size = 2;
        *big_endian = false;
        return AUDIO_FORMAT_U16;
    case SPA_AUDIO_FORMAT_S32_BE:
        *sample_size = 4;
        *big_endian = true;
        return AUDIO_FORMAT_S32;
    case SPA_AUDIO_FORMAT_S32_LE:
        *sample_size = 4;
        *big_endian = false;
        return AUDIO_FORMAT_S32;
    case SPA_AUDIO_FORMAT_U32_BE:
        *sample_size = 4;
        *big_endian = true;
        return AUDIO_FORMAT_U32;
    case SPA_AUDIO_FORMAT_U32_LE:
        *sample_size = 4;
        *big_endian = false;
        return AUDIO_FORMAT_U32;
    case SPA_AUDIO_FORMAT_F32_BE:
        *sample_size = 4;
        *big_endian = true;
        return AUDIO_FORMAT_F32;
    case SPA_AUDIO_FORMAT_F32_LE:
        *sample_size = 4;
        *big_endian = false;
        return AUDIO_FORMAT_F32;
    default:
        *sample_size = 1;
        error_report("pipewire: internal logic error: bad spa_audio_format %d", fmt);
        return AUDIO_FORMAT_U8;
    }
}

static int
qpw_stream_new(AudioPw *c, PWVoice *v, const char *stream_name,
               const char *name, enum spa_direction dir)
{
    int res;
    uint32_t n_params;
    const struct spa_pod *params[2];
    uint8_t buffer[1024];
    struct spa_pod_builder b;
    uint64_t buf_samples;
    struct pw_properties *props;

    props = pw_properties_new(NULL, NULL);
    if (!props) {
        error_report("Failed to create PW properties: %s", g_strerror(errno));
        return -1;
    }

    /* 75% of the timer period for faster updates */
    buf_samples = (uint64_t)AUDIO_MIXENG_BACKEND(c)->dev->timer_period
        * v->info.rate * 3 / 4 / 1000000;
    pw_properties_setf(props, PW_KEY_NODE_LATENCY, "%" PRIu64 "/%u",
                       buf_samples, v->info.rate);

    /*
     * The session manager keeps one volume and mute for all the streams of an
     * application, and gives them to each stream it opens next. QEMU's voices
     * belong to different devices of the guest, which set their own: one
     * device's volume must not reach another's voice.
     */
    pw_properties_set(props, "state.restore-props", "false");

    trace_pw_period(buf_samples, v->info.rate);
    if (name) {
        /*
         * A pinned capture binds to the present source's object.serial, which
         * is never reused, rather than its node.name, so a later source of the
         * same name cannot catch it in the link window. We connect only while
         * the source is here (qpw_voice_open), so a serial is set by then;
         * the name is the fallback where the source gave no serial.
         */
        const char *target = name;
        if (dir == SPA_DIRECTION_INPUT && c->pin_in_serial) {
            target = c->pin_in_serial;
        }
        pw_properties_set(props, PW_KEY_TARGET_OBJECT, target);
        if (dir == SPA_DIRECTION_INPUT) {
            /*
             * The pin's safety net, alongside "connect only while the source
             * is here" (qpw_voice_open, qpw_pin_sync): should the session
             * manager ever try to move this capture to another source, it must
             * fail rather than record the default. dont-reconnect is what holds
             * the pin on BOTH versions -- WirePlumber falls back only `if
             * reconnect or not has_defined_target`, so a stream with
             * target.object and dont-reconnect never falls back; instead the
             * node is destroyed, and qpw_pin_sync then remakes it when the
             * source returns. dont-fallback also refuses a substitute at
             * connect on 0.5 (which honours it; 0.4 ignores it); we connect
             * only when the source is present, so it never errors a wanted
             * connect. restore-target stops a remembered move from overriding
             * the target. Keep all three: none is redundant.
             */
            pw_properties_set(props, "node.dont-fallback", "true");
            pw_properties_set(props, "node.dont-reconnect", "true");
            pw_properties_set(props, "state.restore-target", "false");
        }
    }
    v->stream = pw_stream_new(c->core, stream_name, props);
    if (v->stream == NULL) {
        error_report("Failed to create PW stream: %s", g_strerror(errno));
        return -1;
    }

    if (dir == SPA_DIRECTION_INPUT) {
        pw_stream_add_listener(v->stream,
                            &v->stream_listener, &capture_stream_events, v);
    } else {
        pw_stream_add_listener(v->stream,
                            &v->stream_listener, &playback_stream_events, v);
    }

    n_params = 0;
    spa_pod_builder_init(&b, buffer, sizeof(buffer));
    params[n_params++] = spa_format_audio_raw_build(&b,
                            SPA_PARAM_EnumFormat,
                            &v->info);

    /* connect the stream to a sink or source */
    res = pw_stream_connect(v->stream,
                            dir ==
                            SPA_DIRECTION_INPUT ? PW_DIRECTION_INPUT :
                            PW_DIRECTION_OUTPUT, PW_ID_ANY,
                            PW_STREAM_FLAG_AUTOCONNECT |
                            PW_STREAM_FLAG_INACTIVE |
                            PW_STREAM_FLAG_MAP_BUFFERS |
                            PW_STREAM_FLAG_RT_PROCESS, params, n_params);
    if (res < 0) {
        error_report("Failed to connect PW stream: %s", g_strerror(errno));
        pw_stream_destroy(v->stream);
        return -1;
    }

    return 0;
}

/*
 * The voice's stream, by the options of its direction. A voice opened while
 * the daemon is away gets its stream once QEMU has connected again.
 */
static int
qpw_voice_open(AudioPw *c, PWVoice *v)
{
    Audiodev *dev = AUDIO_MIXENG_BACKEND(c)->dev;
    AudiodevPipewirePerDirectionOptions *ppdo =
        v->playback ? dev->u.pipewire.out : dev->u.pipewire.in;

    if (c->lost) {
        qpw_reconnect(c);
    }
    if (c->lost) {
        return 0;
    }
    /*
     * A pinned microphone whose source is not present records silence: the
     * stream is left unmade, as it is while the daemon is away, and the voice
     * runs at its rate (qpw_voice_unrun). qpw_pin_sync makes it, on the voice's
     * next call, once the source appears. Only the capture side is pinned this
     * way; a pinned speaker may be moved by the session manager, not gated here.
     */
    if (!v->playback && c->pin_in_name && !c->pin_in_present) {
        return 0;
    }
    return qpw_stream_new(c, v, ppdo->stream_name ?: dev->id, ppdo->name,
                          v->playback ? SPA_DIRECTION_OUTPUT
                                      : SPA_DIRECTION_INPUT);
}

static void
qpw_set_position(uint32_t channels, uint32_t position[SPA_AUDIO_MAX_CHANNELS])
{
    memcpy(position, (uint32_t[SPA_AUDIO_MAX_CHANNELS]) { SPA_AUDIO_CHANNEL_UNKNOWN, },
           sizeof(uint32_t) * SPA_AUDIO_MAX_CHANNELS);
    /*
     * TODO: This currently expects the only frontend supporting more than 2
     * channels is the usb-audio.  We will need some means to set channel
     * order when a new frontend gains multi-channel support.
     */
    switch (channels) {
    case 8:
        position[6] = SPA_AUDIO_CHANNEL_SL;
        position[7] = SPA_AUDIO_CHANNEL_SR;
        /* fallthrough */
    case 6:
        position[2] = SPA_AUDIO_CHANNEL_FC;
        position[3] = SPA_AUDIO_CHANNEL_LFE;
        position[4] = SPA_AUDIO_CHANNEL_RL;
        position[5] = SPA_AUDIO_CHANNEL_RR;
        /* fallthrough */
    case 2:
        position[0] = SPA_AUDIO_CHANNEL_FL;
        position[1] = SPA_AUDIO_CHANNEL_FR;
        break;
    case 1:
        position[0] = SPA_AUDIO_CHANNEL_MONO;
        break;
    default:
        error_report("pipewire: unsupported channel count %d", channels);
    }
}

static int
qpw_init_out(HWVoiceOut *hw, struct audsettings *as)
{
    AudioPw *c = AUDIO_PW(hw->s);
    PWVoiceOut *pw = (PWVoiceOut *) hw;
    PWVoice *v = &pw->v;
    struct audsettings obt_as = *as;
    AudiodevPipewireOptions *popts = &AUDIO_MIXENG_BACKEND(c)->dev->u.pipewire;
    AudiodevPipewirePerDirectionOptions *ppdo = popts->out;
    int r;

    pw_thread_loop_lock(c->thread_loop);

    v->playback = true;
    v->unrun_since = -1;

    v->info.format = audfmt_to_pw(as->fmt, as->big_endian);
    v->info.channels = as->nchannels;
    qpw_set_position(as->nchannels, v->info.position);
    v->info.rate = as->freq;

    obt_as.fmt =
        pw_to_audfmt(v->info.format, &obt_as.big_endian, &v->frame_size);
    v->frame_size *= as->nchannels;

    v->req = (uint64_t)AUDIO_MIXENG_BACKEND(c)->dev->timer_period * v->info.rate
        * 1 / 2 / 1000000 * v->frame_size;

    /* call the function that creates a new stream for playback */
    r = qpw_voice_open(c, v);
    if (r < 0) {
        pw_thread_loop_unlock(c->thread_loop);
        return -1;
    }

    /* report the audio format we support */
    audio_pcm_init_info(&hw->info, &obt_as);

    /* report the buffer size to qemu */
    hw->samples = audio_buffer_frames(
        qapi_AudiodevPipewirePerDirectionOptions_base(ppdo), &obt_as, 46440);
    v->highwater_mark = MIN(RINGBUFFER_SIZE,
                            (ppdo->has_latency ? ppdo->latency : 46440)
                            * (uint64_t)v->info.rate / 1000000 * v->frame_size);
    hw->gap_most_us = AUDIO_TRIM_GAP_MOST_US;

    pw_thread_loop_unlock(c->thread_loop);
    return 0;
}

static int
qpw_init_in(HWVoiceIn *hw, struct audsettings *as)
{
    AudioPw *c = AUDIO_PW(hw->s);
    PWVoiceIn *pw = (PWVoiceIn *) hw;
    PWVoice *v = &pw->v;
    struct audsettings obt_as = *as;
    AudiodevPipewireOptions *popts = &AUDIO_MIXENG_BACKEND(c)->dev->u.pipewire;
    AudiodevPipewirePerDirectionOptions *ppdo = popts->in;
    int r;

    pw_thread_loop_lock(c->thread_loop);

    v->playback = false;
    v->unrun_since = -1;

    v->info.format = audfmt_to_pw(as->fmt, as->big_endian);
    v->info.channels = as->nchannels;
    qpw_set_position(as->nchannels, v->info.position);
    v->info.rate = as->freq;

    obt_as.fmt =
        pw_to_audfmt(v->info.format, &obt_as.big_endian, &v->frame_size);
    v->frame_size *= as->nchannels;

    /* call the function that creates a new stream for recording */
    r = qpw_voice_open(c, v);
    if (r < 0) {
        pw_thread_loop_unlock(c->thread_loop);
        return -1;
    }

    /* report the audio format we support */
    audio_pcm_init_info(&hw->info, &obt_as);

    /* report the buffer size to qemu */
    hw->samples = audio_buffer_frames(
        qapi_AudiodevPipewirePerDirectionOptions_base(ppdo), &obt_as, 46440);

    pw_thread_loop_unlock(c->thread_loop);
    return 0;
}

static void
qpw_voice_fini(AudioPw *c, PWVoice *v)
{
    g_autofree char *name = NULL;

    /* Read v->stream under the lock: qpw_pin_sync (on QEMU's thread, in a
     * voice's own call) may null it as the pinned source goes, so a check
     * outside the lock could race to pw_stream_get_name(NULL). */
    pw_thread_loop_lock(c->thread_loop);
    if (!v->stream) {
        pw_thread_loop_unlock(c->thread_loop);
        return;
    }
    name = g_strdup(pw_stream_get_name(v->stream));
    pw_stream_destroy(v->stream);
    v->stream = NULL;
    pw_thread_loop_unlock(c->thread_loop);
    if (v->overruns) {
        info_report("pipewire: capture stream %s: %" PRIu64 " bytes of "
                    "captured audio dropped in %" PRIu64 " cycles that found "
                    "its buffer full", name, v->overrun_bytes, v->overruns);
    }
    if (v->skipped_bytes) {
        info_report("pipewire: capture stream %s: %" PRIu64 " bytes of its "
                    "oldest audio skipped to read the newest", name,
                    v->skipped_bytes);
    }
    if (v->dropping_enables) {
        info_report("pipewire: %s stream %s: %" PRIu64 " bytes %s in %" PRIu64
                    " of its %" PRIu64 " enables, PipeWire not running it",
                    v->playback ? "playback" : "capture", name,
                    v->dropped_bytes,
                    v->playback ? "dropped" : "recorded as silence",
                    v->dropping_enables, v->enables);
    }
    if (v->stale_bytes) {
        info_report("pipewire: playback stream %s: %" PRIu64 " bytes it held "
                    "when PipeWire stopped running it skipped, not played "
                    "late", name, v->stale_bytes);
    }
}

static void
qpw_fini_out(HWVoiceOut *hw)
{
    qpw_voice_fini(AUDIO_PW(hw->s), &PW_VOICE_OUT(hw)->v);
}

static void
qpw_fini_in(HWVoiceIn *hw)
{
    qpw_voice_fini(AUDIO_PW(hw->s), &PW_VOICE_IN(hw)->v);
}

/*
 * A new stream on the new connection for a voice of the old one. What the ring
 * holds is of before, and the volume is set again as the stream first runs.
 */
static void
qpw_voice_reopen(AudioPw *c, PWVoice *v, bool enabled)
{
    uint32_t index;

    spa_ringbuffer_get_write_index(&v->ring, &index);
    spa_ringbuffer_read_update(&v->ring, index);
    v->drop_pending = false;
    v->ran = false;
    v->reserve = (AudioStartReserve) { 0 };
    /* A pinned capture whose source is absent opens no stream (records
     * silence); guard the activation against that NULL. */
    if (qpw_voice_open(c, v) == 0 && v->stream && enabled) {
        pw_stream_set_active(v->stream, true);
    }
}

/*
 * Connects to PipeWire again, under the thread loop's lock, after the
 * connection ended: its daemon was restarted, by its user or an update.
 * Without a daemon to connect to, everything stays as it is.
 */
static void
qpw_reconnect(AudioPw *c)
{
    AudioMixengBackend *s = AUDIO_MIXENG_BACKEND(c);
    struct pw_core *core = pw_context_connect(c->context, NULL, 0);
    HWVoiceOut *out;
    HWVoiceIn *in;

    c->tried = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (!core) {
        return;
    }
    /*
     * The pin registry is the caller's proxy; pw_core_disconnect does not free
     * it (the core only logs it leaked), so destroy it here, before the old
     * core goes, and remake it on the new core below. Forget which source was
     * present: the pinned captures stay unmade (recording silence) until the
     * new registry names the source again (pin_on_global), made by the voice's
     * own call (qpw_pin_sync).
     */
    if (c->pin_registry) {
        spa_hook_remove(&c->pin_registry_listener);
        pw_proxy_destroy((struct pw_proxy *)c->pin_registry);
        c->pin_registry = NULL;
    }
    c->pin_in_present = false;
    g_clear_pointer(&c->pin_in_serial, g_free);
    /* This destroys the voices' streams too (stream_destroy). */
    spa_hook_remove(&c->core_listener);
    pw_core_disconnect(c->core);
    c->core = core;
    c->error = 0;
    c->lost = false;
    spa_zero(c->core_listener);
    pw_core_add_listener(c->core, &c->core_listener, &core_events, c);
    if (c->pin_in_name) {
        spa_zero(c->pin_registry_listener);
        c->pin_registry = pw_core_get_registry(c->core, PW_VERSION_REGISTRY, 0);
        if (c->pin_registry) {
            pw_registry_add_listener(c->pin_registry,
                                     &c->pin_registry_listener,
                                     &pin_registry_events, c);
        }
    }
    info_report("pipewire: connected again");
    QLIST_FOREACH(out, &s->hw_head_out, entries) {
        qpw_voice_reopen(c, &PW_VOICE_OUT(out)->v, out->enabled);
    }
    QLIST_FOREACH(in, &s->hw_head_in, entries) {
        qpw_voice_reopen(c, &PW_VOICE_IN(in)->v, in->enabled);
    }
}

static void
qpw_voice_set_enabled(AudioPw *c, PWVoice *v, bool enable)
{
    pw_thread_loop_lock(c->thread_loop);
    if (enable && c->lost) {
        qpw_reconnect(c);
    }
    /* Make or drop a pinned capture's stream against the present source, so
     * enabling one whose source is here starts it at once. A change of enabled
     * restarts the not-streaming grace: a recording that begins (hw->enabled is
     * already set here) must not find a long-paused stream "stale" and remake
     * it, and one that ends must not leave a stale count behind. */
    v->pin_idle = 0;
    qpw_pin_sync(c, v);
    qpw_voice_unrun_enable(v, enable);
    if (v->stream) {
        pw_stream_set_active(v->stream, enable);
    }
    pw_thread_loop_unlock(c->thread_loop);
}

static void
qpw_enable_out(HWVoiceOut *hw, bool enable)
{
    qpw_voice_set_enabled(AUDIO_PW(hw->s), &PW_VOICE_OUT(hw)->v, enable);
}

static void
qpw_enable_in(HWVoiceIn *hw, bool enable)
{
    AudioPw *c = AUDIO_PW(hw->s);
    PWVoice *v = &PW_VOICE_IN(hw)->v;

    if (enable) {
        uint32_t index;

        /*
         * What the stream captured before it stopped is stale: a capture
         * that starts again gives the reader what the source captures from
         * then on, as ALSA's snd_pcm_drop and snd_pcm_start do for alsa.
         */
        pw_thread_loop_lock(c->thread_loop);
        spa_ringbuffer_get_write_index(&v->ring, &index);
        spa_ringbuffer_read_update(&v->ring, index);
        pw_thread_loop_unlock(c->thread_loop);
    }
    qpw_voice_set_enabled(c, v, enable);
}

static void
qpw_voice_set_volume(AudioPw *c, PWVoice *v, Volume *vol)
{
    int i;

    pw_thread_loop_lock(c->thread_loop);
    v->volume.channels = vol->channels;

    for (i = 0; i < vol->channels; ++i) {
        v->volume.values[i] = (float)vol->vol[i] / 255;
    }

    v->muted = vol->mute;
    if (v->stream) {
        qpw_voice_apply_volume(v);
    }
    pw_thread_loop_unlock(c->thread_loop);
}

static void
qpw_volume_out(HWVoiceOut *hw, Volume *vol)
{
    qpw_voice_set_volume(AUDIO_PW(hw->s), &PW_VOICE_OUT(hw)->v, vol);
}

static void
qpw_volume_in(HWVoiceIn *hw, Volume *vol)
{
    qpw_voice_set_volume(AUDIO_PW(hw->s), &PW_VOICE_IN(hw)->v, vol);
}

static int wait_resync(AudioPw *pw)
{
    struct timespec deadline;
    int res;
    pw->pending_seq = pw_core_sync(pw->core, PW_ID_CORE, pw->pending_seq);
    pw_thread_loop_get_time(pw->thread_loop, &deadline, PW_SYNC_WAIT_NS);

    while (true) {
        if (pw_thread_loop_timed_wait_full(pw->thread_loop, &deadline) ==
            -ETIMEDOUT) {
            warn_report("pipewire: the server answered nothing in %d ms: "
                        "its streams run once it does",
                        (int)(PW_SYNC_WAIT_NS / SCALE_MS));
            return -ETIMEDOUT;
        }

        res = pw->error;
        if (res < 0) {
            pw->error = 0;
            return res;
        }
        if (pw->pending_seq == pw->last_seq) {
            break;
        }
    }
    return 0;
}

static void
on_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
    AudioPw *pw = data;

    error_report("error id:%u seq:%d res:%d (%s): %s",
                id, seq, res, spa_strerror(res), message);

    /*
     * An error on the core can come in place of the done that wait_resync
     * waits for: the wait returns it.
     */
    if (id == PW_ID_CORE) {
        pw->error = res;
        /* The connection's end, as the daemon's (qpw_reconnect) */
        if (res == -EPIPE) {
            pw->lost = true;
        }
    }

    /* stop and exit the thread loop */
    pw_thread_loop_signal(pw->thread_loop, FALSE);
}

static void
on_core_done(void *data, uint32_t id, int seq)
{
    AudioPw *pw = data;
    assert(id == PW_ID_CORE);
    pw->last_seq = seq;
    if (pw->pending_seq == seq) {
        /* stop and exit the thread loop */
        pw_thread_loop_signal(pw->thread_loop, FALSE);
    }
}

static const struct pw_core_events core_events = {
    PW_VERSION_CORE_EVENTS,
    .done = on_core_done,
    .error = on_core_error,
};

/* Whether PipeWire has a node a person can hear, of all it has. */
static void
on_global(void *data, uint32_t id, uint32_t permissions, const char *type,
          uint32_t version, const struct spa_dict *props)
{
    bool *output = data;
    const char *class, *name;

    if (!props || !g_str_equal(type, PW_TYPE_INTERFACE_Node)) {
        return;
    }
    class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
    name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
    /*
     * auto_null is the stand-in, "Dummy Output" to its user, which PipeWire
     * makes itself where there is no other and which plays nowhere.
     */
    if (class && (g_str_has_prefix(class, "Audio/Sink") ||
                  g_str_equal(class, "Audio/Duplex")) &&
        g_strcmp0(name, "auto_null")) {
        *output = true;
    }
}

static const struct pw_registry_events registry_events = {
    PW_VERSION_REGISTRY_EVENTS,
    .global = on_global,
};

/* An audio SOURCE a capture can read, by its media.class: a real or virtual
 * source, or a duplex -- never a sink or a sink's monitor. */
static bool
qpw_pin_is_source(const char *class)
{
    return class && (g_str_has_prefix(class, "Audio/Source") ||
                     g_str_equal(class, "Audio/Duplex"));
}

/*
 * The pinned capture's stream against the source the registry last reported,
 * on the thread loop and under its lock. Called by the voice's own calls
 * (qpw_streaming, qpw_voice_set_enabled) and by the main-loop timer the
 * registry callbacks arm -- never from a registry callback itself, which would
 * walk the voices without serialising with QEMU's thread. It makes the stream
 * when the source is present and there is none (or it has died, or it sat
 * unlinked past the grace), drops it when the source is gone, and leaves the
 * voice recording silence (qpw_voice_unrun) meanwhile. A remake is throttled to
 * once a second, as the reconnect is. The timer, armed when a source comes or
 * goes, drives this even for a voice that is not reading, so a source that
 * returns while the guest is quiet is taken up within about a second.
 */
static void
qpw_pin_sync(AudioPw *c, PWVoice *v)
{
    enum pw_stream_state st;

    if (v->playback || !c->pin_in_name) {
        return;
    }
    if (!c->pin_in_present) {
        if (v->stream) {
            /*
             * Drop the stream so nothing is re-homed to another device.
             * Disconnect before destroy: pw_stream_destroy fires .destroy
             * (stream_destroy nulls v->stream) before it unlinks the node, and
             * the data thread's capture_on_process asserts on v->stream until
             * the node is gone.
             */
            pw_stream_disconnect(v->stream);
            pw_stream_destroy(v->stream);
        }
        return;
    }
    if (v->stream) {
        bool enabled = container_of(v, PWVoiceIn, v)->hw.enabled;
        st = pw_stream_get_state(v->stream, NULL);
        if (st == PW_STREAM_STATE_STREAMING) {
            v->pin_idle = 0;
            return;
        }
        if (st != PW_STREAM_STATE_ERROR && st != PW_STREAM_STATE_UNCONNECTED) {
            /*
             * PAUSED or CONNECTING: the stream is alive but not streaming. A
             * disabled voice's stream is PAUSED by right, so leave it (and stop
             * counting). An enabled voice's stream that has stayed so for two
             * seconds since it was FIRST SEEN this way never got its link --
             * WirePlumber could not link the target when the source's global
             * came (the replug race named below), and dont-reconnect keeps the
             * stream from homing elsewhere, so it waits forever. Count from the
             * first sight, not from when the stream was made: a stream made
             * long ago and paused because nobody recorded is healthy, and a new
             * recording must not take it for a stale one. Re-arm the timer so a
             * guest that never reads is still looked at again a second on.
             */
            if (!enabled) {
                v->pin_idle = 0;
                return;
            }
            if (v->pin_idle == 0) {
                v->pin_idle = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
                if (c->pin_timer) {
                    timer_mod(c->pin_timer,
                              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                              NANOSECONDS_PER_SECOND);
                }
                return;
            }
            if (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - v->pin_idle <
                2 * NANOSECONDS_PER_SECOND) {
                return;
            }
        }
        /*
         * The stream died, or sat unlinked past the grace, though the source's
         * global is still here: dont-reconnect had WirePlumber destroy our node
         * or never link it -- our callback fired on the global before
         * WirePlumber had a linkable for it (a replug race), or the session
         * manager restarted. Drop the stream and make another below.
         */
        pw_stream_disconnect(v->stream);
        pw_stream_destroy(v->stream);
    }
    if (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - v->pin_tried <
        NANOSECONDS_PER_SECOND) {
        return;
    }
    v->pin_idle = 0;
    v->pin_tried = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    qpw_voice_reopen(c, v, container_of(v, PWVoiceIn, v)->hw.enabled);
}

/*
 * The pinned microphone's source appeared, or went, on the thread loop. These
 * only record what the registry says and arm the main-loop timer (timer_mod,
 * safe from this thread); qpw_pin_sync, from the timer or the voice's next
 * call, makes or drops the stream. A global of the pin's node.name that is a
 * source (not a sink or a monitor) holds the pin; a node of the pin's name
 * whose class is not a source is not a microphone and is passed over. While one
 * source is held, a second of the same name is passed over; it is not announced
 * again, so if the held one then goes the capture stays silent until a source
 * of the name is announced afresh -- silence, never the wrong device.
 */
static void
pin_on_global(void *data, uint32_t id, uint32_t permissions, const char *type,
              uint32_t version, const struct spa_dict *props)
{
    AudioPw *c = data;
    const char *class, *name;

    if (c->pin_in_present || !props ||
        !g_str_equal(type, PW_TYPE_INTERFACE_Node)) {
        return;
    }
    name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
    class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
    if (g_strcmp0(name, c->pin_in_name) || !qpw_pin_is_source(class)) {
        return;
    }
    c->pin_in_present = true;
    c->pin_in_id = id;
    g_free(c->pin_in_serial);
    c->pin_in_serial = g_strdup(spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL));
    if (c->pin_timer) {
        timer_mod(c->pin_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
}

static void
pin_on_global_remove(void *data, uint32_t id)
{
    AudioPw *c = data;

    if (!c->pin_in_present || id != c->pin_in_id) {
        return;
    }
    c->pin_in_present = false;
    g_clear_pointer(&c->pin_in_serial, g_free);
    if (c->pin_timer) {
        timer_mod(c->pin_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
}

/*
 * On QEMU's thread, a moment after pin_on_global or pin_on_global_remove armed
 * it: sync every capture voice against the registry under the thread loop's
 * lock, so a pinned stream is made when its source returns and dropped when it
 * goes -- without waiting for the guest to read, which it may not while the
 * device is away. While the source is here and an enabled voice still has no
 * streaming stream (a remake held off by the once-a-second limit, or one whose
 * stream has not linked yet), arm again a second later; otherwise stop.
 */
static void
qpw_pin_timer(void *opaque)
{
    AudioPw *c = opaque;
    AudioMixengBackend *s = AUDIO_MIXENG_BACKEND(c);
    HWVoiceIn *in;
    bool again = false;

    pw_thread_loop_lock(c->thread_loop);
    QLIST_FOREACH(in, &s->hw_head_in, entries) {
        PWVoice *v = &PW_VOICE_IN(in)->v;

        qpw_pin_sync(c, v);
        if (c->pin_in_present && in->enabled &&
            (v->stream == NULL ||
             pw_stream_get_state(v->stream, NULL) !=
                 PW_STREAM_STATE_STREAMING)) {
            again = true;
        }
    }
    pw_thread_loop_unlock(c->thread_loop);

    if (again) {
        timer_mod(c->pin_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                NANOSECONDS_PER_SECOND);
    }
}

static const struct pw_registry_events pin_registry_events = {
    PW_VERSION_REGISTRY_EVENTS,
    .global = pin_on_global,
    .global_remove = pin_on_global_remove,
};

static bool
audio_pw_realize(AudioBackend *abe, Audiodev *dev, Error **errp)
{
    AudioPw *pw = AUDIO_PW(abe);
    struct pw_registry *registry;
    struct spa_hook registry_listener = { 0 };
    bool output = false;

    assert(dev->driver == AUDIODEV_DRIVER_PIPEWIRE);
    trace_pw_audio_init();

    if (!audio_pw_parent_class->realize(abe, dev, errp)) {
        return false;
    }

    pw_init(NULL, NULL);

    pw->thread_loop = pw_thread_loop_new("PipeWire thread loop", NULL);
    if (pw->thread_loop == NULL) {
        error_setg_errno(errp, errno, "Could not create PipeWire loop");
        goto fail;
    }

    pw->context =
        pw_context_new(pw_thread_loop_get_loop(pw->thread_loop), NULL, 0);
    if (pw->context == NULL) {
        error_setg_errno(errp, errno, "Could not create PipeWire context");
        goto fail;
    }

    if (pw_thread_loop_start(pw->thread_loop) < 0) {
        error_setg_errno(errp, errno, "Could not start PipeWire loop");
        goto fail;
    }

    pw_thread_loop_lock(pw->thread_loop);

    pw->core = pw_context_connect(pw->context, NULL, 0);
    if (pw->core == NULL) {
        pw_thread_loop_unlock(pw->thread_loop);
        error_setg_errno(errp, errno, "Failed to connect to PipeWire instance");
        goto fail;
    }

    if (pw_core_add_listener(pw->core, &pw->core_listener,
                             &core_events, pw) < 0) {
        pw_thread_loop_unlock(pw->thread_loop);
        error_setg(errp, "Failed to add PipeWire listener");
        goto fail;
    }

    /* PipeWire names all it has before it answers the sync below. */
    registry = pw_core_get_registry(pw->core, PW_VERSION_REGISTRY, 0);
    if (registry) {
        pw_registry_add_listener(registry, &registry_listener,
                                 &registry_events, &output);
    }

    /*
     * A pinned microphone: keep a registry of our own for the backend's life,
     * so pin_on_global/pin_on_global_remove hold the pin as sources come and
     * go. Adding it before the sync below lets it find a source already there
     * at the VM's start, so the first capture connects at once.
     */
    pw->pin_in_name = (dev->u.pipewire.in && dev->u.pipewire.in->name)
                      ? dev->u.pipewire.in->name : NULL;
    if (pw->pin_in_name) {
        pw->pin_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, qpw_pin_timer, pw);
        pw->pin_registry =
            pw_core_get_registry(pw->core, PW_VERSION_REGISTRY, 0);
        if (pw->pin_registry) {
            pw_registry_add_listener(pw->pin_registry,
                                     &pw->pin_registry_listener,
                                     &pin_registry_events, pw);
        }
    }

    /*
     * A sync that fails, a core error in place of its done (on_core_error
     * says it) or no answer by PW_SYNC_WAIT_NS (wait_resync says it), keeps
     * the backend: a voice whose stream PipeWire then never runs plays and
     * records at its rate once its grace has passed (qpw_voice_unrun). An
     * -audiodev named on the command line has no other backend to fall back
     * to, so failing here would end QEMU at its start.
     */
    if (wait_resync(pw) == 0 && registry && !output) {
        /* reims-ctl looks for these words, to say it at the VM's start. */
        warn_report("pipewire: no sound output device: the guest's sound "
                    "plays nowhere");
    }
    if (registry) {
        spa_hook_remove(&registry_listener);
        pw_proxy_destroy((struct pw_proxy *)registry);
    }
    pw_thread_loop_unlock(pw->thread_loop);
    return true;

fail:
    if (pw->thread_loop) {
        pw_thread_loop_stop(pw->thread_loop);
    }
    g_clear_pointer(&pw->context, pw_context_destroy);
    g_clear_pointer(&pw->thread_loop, pw_thread_loop_destroy);
    return false;
}

static void
audio_pw_finalize(Object *obj)
{
    AudioPw *pw = AUDIO_PW(obj);

    if (pw->thread_loop) {
        pw_thread_loop_stop(pw->thread_loop);
    }

    if (pw->pin_timer) {
        timer_free(pw->pin_timer);
        pw->pin_timer = NULL;
    }
    if (pw->pin_registry) {
        spa_hook_remove(&pw->pin_registry_listener);
        pw_proxy_destroy((struct pw_proxy *)pw->pin_registry);
        pw->pin_registry = NULL;
    }
    g_clear_pointer(&pw->pin_in_serial, g_free);

    if (pw->core) {
        spa_hook_remove(&pw->core_listener);
        spa_zero(pw->core_listener);
        pw_core_disconnect(pw->core);
    }

    if (pw->context) {
        pw_context_destroy(pw->context);
    }
    g_clear_pointer(&pw->thread_loop, pw_thread_loop_destroy);
}

static void audio_pw_class_init(ObjectClass *klass, const void *data)
{
    AudioBackendClass *b = AUDIO_BACKEND_CLASS(klass);
    AudioMixengBackendClass *k = AUDIO_MIXENG_BACKEND_CLASS(klass);

    audio_pw_parent_class = AUDIO_BACKEND_CLASS(object_class_get_parent(klass));

    b->realize = audio_pw_realize;
    k->max_voices_out = INT_MAX;
    k->max_voices_in = INT_MAX;
    k->voice_size_out = sizeof(PWVoiceOut);
    k->voice_size_in = sizeof(PWVoiceIn);

    k->init_out = qpw_init_out;
    k->fini_out = qpw_fini_out;
    k->write = qpw_write;
    k->buffer_get_free = qpw_buffer_get_free;
    k->run_buffer_out = audio_generic_run_buffer_out;
    k->enable_out = qpw_enable_out;
    k->volume_out = qpw_volume_out;

    k->init_in = qpw_init_in;
    k->fini_in = qpw_fini_in;
    k->read = qpw_read;
    k->run_buffer_in = audio_generic_run_buffer_in;
    k->enable_in = qpw_enable_in;
    k->volume_in = qpw_volume_in;
}

static const TypeInfo audio_types[] = {
    {
        .name = TYPE_AUDIO_PW,
        .parent = TYPE_AUDIO_MIXENG_BACKEND,
        .instance_size = sizeof(AudioPw),
        .class_init = audio_pw_class_init,
        .instance_finalize = audio_pw_finalize,
    },
};

DEFINE_TYPES(audio_types)
module_obj(TYPE_AUDIO_PW);
