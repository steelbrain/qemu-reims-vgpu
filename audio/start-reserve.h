/*
 * The silence a playback voice plays before its guest's first samples
 *
 * Apart from the drivers, so that tests/unit/test-start-reserve.c holds it.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef AUDIO_START_RESERVE_H
#define AUDIO_START_RESERVE_H

/*
 * A macOS guest posts its sound a period of 4096 frames at a time, at the
 * ticks of a timer of its own, 41.67 ms apart: 83.3 ms after the last period,
 * and 125 ms after it about once in 21, where a period lasts 85.3 ms. Its
 * first period comes with its timer near the latest it ever is, so later ones
 * come up to 38 ms early and few ms late against it. A voice that plays the
 * first period as it comes has nothing left when the late ones are due: its
 * sound broke 1.7 s after it began, and again each time the guest was a
 * little later still.
 *
 * Measured on a 26.7.2 x86-64 guest over 285 s (2026-12-22), a period came at
 * most 5.3 ms late in the first minute, and 11.2 ms at any time, the guest's
 * GPU and processors busy. The reserve covers that, and the cycle in which
 * the host's sound server takes a voice's samples, which are gone from the
 * voice up to a cycle before they play.
 */
#define AUDIO_START_RESERVE_US 12000

typedef struct AudioStartReserve {
    /* The voice plays its guest's samples, or the silence before them. */
    bool playing;
    /* The frames of that silence left to play. */
    size_t left;
} AudioStartReserve;

/*
 * The reserve's frames, at @freq frames a second in cycles of @cycle frames,
 * of a voice whose gaps have added @gap_us to it (trim.h).
 */
static inline size_t audio_start_reserve_frames(int freq, size_t cycle,
                                                int gap_us)
{
    return (size_t)freq * (AUDIO_START_RESERVE_US + gap_us) / 1000000 + cycle;
}

/*
 * The frames of silence a voice of @freq frames a second gives next, of the
 * @want its host asks for in a cycle, where the guest's samples it holds are
 * @held frames: all of them where it holds none, and the reserve's where it
 * begins to play, or begins again after it ran out, @gap_us more by its gaps.
 */
static inline size_t audio_start_reserve(AudioStartReserve *r, int freq,
                                         size_t held, size_t want, int gap_us)
{
    size_t silence;

    if (!held) {
        r->playing = false;
        return want;
    }
    if (!r->playing) {
        r->playing = true;
        r->left = audio_start_reserve_frames(freq, want, gap_us);
    }
    silence = MIN(r->left, want);
    r->left -= silence;
    return silence;
}

#endif /* AUDIO_START_RESERVE_H */
