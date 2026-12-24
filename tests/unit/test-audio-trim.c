/*
 * A playback voice's trim that waits until its guest's clock and its host's
 * part (audio/trim.h), over the start's reserve (audio/start-reserve.h), on
 * the posts of a macOS guest and the cycles of a sound server.
 *
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include "qemu/queue.h"
#include "audio/start-reserve.h"
#include "audio/trim.h"

#define FREQ 48000
#define PERIOD 4096
/* The guest's timer, and the most its first post comes before its latest. */
#define GRID_S (1.0 / 24)
#define FIRST_S 0.0365
/* What the voice's ring holds beside a cycle. */
#define LATENCY_S 0.04644

typedef struct Play {
    int breaks;
    /* When the last was, in seconds, and what they added to the reserve. */
    double last_break;
    int gap_us;
    /* When the trim began, in seconds, or -1; its offset at the end. */
    double began;
    int offset_hz;
    /* The most a post waited to play, in ms, and its median in the last ten
     * minutes. */
    double most_ms;
    double late_ms;
} Play;

static int cmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;

    return (x > y) - (x < y);
}

/*
 * Play @secs of a guest whose clock runs @ppm slower than the host's, in
 * cycles of @cycle frames, from the host's second 0, its posts up to
 * 1.5 ms late, and 4.5 ms from the 600th second on, as a busy guest's are.
 * The voice is read every 10 ms and at each post, as QEMU runs its audio, and
 * its gaps may add @gap_most_us to its reserve. Each @hold_every seconds the
 * host holds QEMU and the guest still for up to @hold seconds.
 */
static Play play_held(int ppm, size_t cycle, double secs, bool trims, int seed,
                      int gap_most_us, double hold_every, double hold)
{
    const double grid = GRID_S * (1 + ppm * 1e-6);
    const double pace = (double)PERIOD / FREQ * (1 + ppm * 1e-6);
    g_autoptr(GRand) rnd = g_rand_new_with_seed(seed);
    g_autofree double *waits = g_new(double, (size_t)(secs / 0.08));
    Play r = { .began = -1 };
    AudioStartReserve reserve = { };
    AudioTrim t;
    /* The frames the ring holds, and the guest's past it. */
    double ring = 0, queue = 0;
    double next_cycle = 0.0021, next_read = 0, last_cycle = 0, post = 0;
    size_t n = 0, late;
    int64_t tick = 0;
    double phase = FIRST_S + g_rand_double(rnd) * 0.004;
    double next_hold = hold_every;

    audio_trim_init_waiting(&t, FREQ);
    while (true) {
        double now = MIN(post, MIN(next_cycle, next_read)), moved;

        if (post > secs) {
            break;
        }
        if (hold && now >= next_hold) {
            double until = next_hold + hold * (0.5 + g_rand_double(rnd) / 2);

            post = MAX(post, until);
            next_read = MAX(next_read, until);
            next_hold += hold_every;
            continue;
        }
        if (next_cycle == now) {
            size_t want = cycle;

            last_cycle = now;
            while (want) {
                size_t held = ring, silence, given;

                if (!held && reserve.playing) {
                    r.breaks++;
                    r.last_break = now;
                }
                silence = audio_start_reserve(&reserve, FREQ, held, want,
                                              t.gap_us);
                given = silence ? 0 : MIN(held, want);
                ring -= given;
                want -= silence + given;
            }
            next_cycle += (double)cycle / FREQ;
            continue;
        }
        if (trims) {
            if (ring < 1) {
                audio_trim_dry(&t, (int64_t)(now * 1e9));
            } else {
                double held = ring + MAX(0, cycle - (now - last_cycle) * FREQ);

                audio_trim_read(&t, (int64_t)(now * 1e9),
                                (int64_t)(held * 1e6 / FREQ));
            }
            if (!t.waits && r.began < 0) {
                r.began = now;
            }
        }
        if (post == now) {
            waits[n++] = (ring + queue + reserve.left) * 1000 / FREQ;
            r.most_ms = MAX(r.most_ms, waits[n - 1]);
            queue += PERIOD * (1 - (double)t.offset_hz / FREQ);
            /* The next tick by which the guest's clock is a period on. */
            do {
                tick++;
            } while (tick * grid + phase < n * pace);
            post = tick * grid + g_rand_double(rnd) *
                   (tick * grid > 600 ? 0.0045 : 0.0015);
            /* A guest that was held posts what it owes at once. */
            post = MAX(post, now);
        } else {
            next_read += 0.01005;
        }
        if (queue >= 1) {
            audio_trim_resume(&t, (int64_t)(now * 1e9), gap_most_us);
        }
        moved = MIN(queue, LATENCY_S * FREQ + cycle +
                           (double)t.gap_us * FREQ / 1000000 - ring);
        ring += moved;
        queue -= moved;
    }
    r.offset_hz = t.offset_hz;
    r.gap_us = t.gap_us;
    late = MIN(n, 7000);
    qsort(waits + n - late, late, sizeof(double), cmp);
    r.late_ms = waits[n - late + late / 2];
    return r;
}

static Play play(int ppm, size_t cycle, double secs, bool trims, int seed)
{
    return play_held(ppm, cycle, secs, trims, seed, AUDIO_TRIM_GAP_MOST_US,
                     0, 0);
}

static const size_t cycles[] = { 256, 512, 1024, 2048 };

/*
 * With clocks 20 to 300 ppm apart either way, an hour of sound plays without a
 * break, and a post waits no longer at its end than about a period.
 */
static void test_apart(void)
{
    static const int ppm[] = { 20, 100, 300, -20, -100, -300 };
    size_t c, p;

    for (c = 0; c < ARRAY_SIZE(cycles); c++) {
        for (p = 0; p < ARRAY_SIZE(ppm); p++) {
            Play r = play(ppm[p], cycles[c], 3600, true, ppm[p] + 1000);

            g_test_message("guest %+d ppm slow, cycles of %zu: %d breaks, "
                           "trims from %.0f s, %+d Hz at the end; waits "
                           "%.1f ms in the last ten minutes, %.1f at most",
                           ppm[p], cycles[c], r.breaks, r.began, r.offset_hz,
                           r.late_ms, r.most_ms);
            g_assert_cmpint(r.breaks, ==, 0);
            g_assert_cmpfloat(r.began, >, 0);
            g_assert_cmpfloat(r.late_ms, <, 85);
            g_assert_cmpfloat(r.most_ms, <, 120);
        }
    }
}

/* What the trim is for: without it the voice breaks, or its delay grows. */
static void test_untrimmed(void)
{
    Play slow = play(100, 256, 3600, false, 1), fast = play(-100, 256, 3600,
                                                            false, 1);

    g_test_message("untrimmed for an hour: %d breaks with the guest 100 ppm "
                   "slow, a wait of %.0f ms with it 100 ppm fast", slow.breaks,
                   fast.most_ms);
    g_assert_cmpint(slow.breaks, >, 5);
    g_assert_cmpfloat(fast.most_ms, >, 300);
}

/* With clocks that agree the voice's samples stay as they are: no trim. */
static void test_agree(void)
{
    size_t c;
    int seed;

    for (c = 0; c < ARRAY_SIZE(cycles); c++) {
        for (seed = 1; seed <= 4; seed++) {
            Play r = play(0, cycles[c], 3600, true, seed);

            g_assert_cmpint(r.breaks, ==, 0);
            g_assert_cmpfloat(r.began, ==, -1);
            g_assert_cmpint(r.offset_hz, ==, 0);
        }
    }
}

/* A sound that ends before its first level is known starts no trim. */
static void test_short_sounds(void)
{
    AudioTrim t;
    int i, k;

    audio_trim_init_waiting(&t, FREQ);
    for (i = 0; i < 50; i++) {
        for (k = 0; k < 800; k++) {
            audio_trim_read(&t, (i * 1000LL + k) * 10000000, 20000 - k * 20);
        }
        audio_trim_dry(&t, (i * 1000LL + k) * 10000000);
        g_assert_true(t.waits);
        g_assert_cmpint(t.offset_hz, ==, 0);
    }
}

/*
 * On a host that holds QEMU still for 50 to 100 ms each 20 s, the sound breaks
 * a few times, until its gaps have added what the holds need, and it is no
 * later at the end than the most reserve makes it. With a reserve that learns
 * nothing it goes on breaking.
 */
static void test_held(void)
{
    size_t c;

    for (c = 0; c < ARRAY_SIZE(cycles); c++) {
        Play r = play_held(30, cycles[c], 3600, true, 7,
                           AUDIO_TRIM_GAP_MOST_US, 20, 0.1);
        Play old = play_held(30, cycles[c], 3600, true, 7, 0, 20, 0.1);

        g_test_message("held up to 100 ms each 20 s, cycles of %zu: %d breaks, "
                       "the last after %.0f s, %d ms more in reserve, a wait "
                       "of %.1f ms at the end; learning nothing %d, the last "
                       "after %.0f s, %.1f ms", cycles[c], r.breaks,
                       r.last_break, r.gap_us / 1000, r.late_ms, old.breaks,
                       old.last_break, old.late_ms);
        g_assert_cmpint(r.breaks, <=, 9);
        g_assert_cmpint(r.gap_us, <=, AUDIO_TRIM_GAP_MOST_US);
        g_assert_cmpint(old.breaks, >, 3 * r.breaks);
        g_assert_cmpfloat(r.late_ms, <, 85.4 + 12 + 90 +
                                        cycles[c] * 1000.0 / FREQ);
    }
}

/*
 * A gap adds 10 ms, up to the most the driver takes. A sound's own end adds
 * nothing, nor does a guest that stays away for longer.
 */
static void test_gaps(void)
{
    AudioTrim t;
    int64_t now = 0;
    int i, k;

    audio_trim_init_waiting(&t, FREQ);
    /* A voice that has not played yet has no gap. */
    audio_trim_dry(&t, now);
    g_assert_false(audio_trim_resume(&t, now, 25000));
    for (i = 0; i < 6; i++) {
        /* Long enough for the first level, 20 ms. */
        for (k = 0; k < 1200; k++) {
            audio_trim_read(&t, now += 10000000, 20000);
        }
        audio_trim_dry(&t, now);
        switch (i) {
        case 0:
            audio_trim_stop(&t);
            break;
        case 1:
            now += AUDIO_TRIM_GAP_NS;
            break;
        default:
            now += 80000000;
        }
        g_assert_cmpint(audio_trim_resume(&t, now, 25000), ==,
                        i > 1 && i < 5);
        g_assert_cmpint(t.gap_us, ==, MIN(MAX(i - 1, 0) * 10000, 25000));
        g_assert_cmpint(t.keep_us, ==, 20000 + t.gap_us);
        g_assert_false(audio_trim_resume(&t, now, 25000));
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    /* Each check says its own failure. */
    g_test_set_nonfatal_assertions();
    g_test_add_func("/audio/trim/apart", test_apart);
    g_test_add_func("/audio/trim/untrimmed", test_untrimmed);
    g_test_add_func("/audio/trim/agree", test_agree);
    g_test_add_func("/audio/trim/short-sounds", test_short_sounds);
    g_test_add_func("/audio/trim/gaps", test_gaps);
    g_test_add_func("/audio/trim/held", test_held);
    return g_test_run();
}
