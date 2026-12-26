/*
 * QEMU DirectSound audio driver: its playback buffer's arithmetic
 *
 * Apart from dsoundaudio.c, which builds only on Windows, so that
 * tests/unit/test-dsound-ring.c holds it on any host.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef AUDIO_DSOUND_RING_H
#define AUDIO_DSOUND_RING_H

#include "qemu/host-utils.h"
#include "trim.h"

/*
 * The reserve past the write cursor. An x86-64 macOS guest posts its periods
 * on a 41.67 ms grid, their arrivals spread over 43 to 53 ms about their pace,
 * and DirectSound's cursors move in 10 ms steps: 60 ms covers both, where the
 * voice is written as each period comes.
 */
#define DSOUND_RESERVE_US 60000

/*
 * The most that a voice's trim keeps, where gaps taught it to. A Windows host
 * with a load beside the VM wakes QEMU's main loop late now and then: 52 to
 * 117 ms on a user's host, where a voice that kept no more than 45 ms had a gap
 * every 45 s, for more than two hours. A host that is on time has no gap, and
 * its voice keeps AUDIO_TRIM_KEEP_US.
 */
#define DSOUND_KEEP_MAX_US 105000

/*
 * How long the sound after a gap takes to its full level. It would start in
 * the middle of a wave otherwise, at a step that is heard as a click.
 */
#define DSOUND_FADE_US 4000

/*
 * Raise the @frames frames at @buf from silence, the next of a fade of @fade
 * frames with @left still to come, and return how many are left after them.
 * Of 32-bit float samples where @is_float, else of 16-bit ones, each frame
 * @channels of them.
 */
static inline size_t dsound_fade_in(void *buf, size_t frames, int channels,
                                    bool is_float, size_t left, size_t fade)
{
    size_t n = MIN(frames, left);
    size_t i;
    int c;

    for (i = 0; i < n; i++) {
        size_t at = fade - left + i;

        for (c = 0; c < channels; c++) {
            if (is_float) {
                ((float *)buf)[i * channels + c] *= (float)at / fade;
            } else {
                int16_t *s = (int16_t *)buf + i * channels + c;

                *s = (int64_t)*s * (int64_t)at / (int64_t)fade;
            }
        }
    }
    return left - n;
}

/*
 * The reserve in bytes of a voice of @freq frames a second and @bpf bytes a
 * frame in a buffer of @size_emul bytes, where the write cursor leads the
 * play cursor by @lead bytes, below @size_emul, each whole frames, and the
 * voice's trim keeps @keep_us: DSOUND_RESERVE_US, or what the trim keeps
 * where that is more, in whole frames, a frame short of the play cursor at
 * least. A reserve that reached the play cursor would leave the voice no room
 * to write, and a voice never written is placed again at each read, silent.
 */
static inline size_t dsound_reserve(int freq, size_t bpf, size_t size_emul,
                                    size_t lead, int64_t keep_us)
{
    size_t reserve = (size_t)muldiv64(freq, MAX(DSOUND_RESERVE_US, keep_us),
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

#endif
