/*
 * When a recording's full buffers go to their guest
 * (hw/audio/virtio-snd-pace.h)
 *
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include "hw/audio/virtio-snd-pace.h"

#define MS 1000000LL
#define SECOND (1000 * MS)
#define FREQ 48000
/* A macOS guest's buffer, of which it posts four. */
#define FRAMES 4096
#define LENGTH (FRAMES * SECOND / FREQ)
#define ROOM (3 * LENGTH / 2)

typedef struct Run {
    /* The source's clock against QEMU's, in millionths, and its blocks. */
    int ppm;
    int block;
    /* The audio timer's step, and every @late_each s it comes @late_ns late. */
    int64_t step_ns;
    int late_each;
    int64_t late_ns;
    bool paced;
} Run;

typedef struct Found {
    /*
     * How far after the time that the buffers before it lead to expect a
     * buffer came, at most, and how many came over 2.7 ms after it; from
     * @from_s on.
     */
    int64_t behind_ns;
    int behind;
    /* The longest from a buffer's last sample to its completion. */
    int64_t wait_ns;
} Found;

static Found record(const Run *r, int seconds, int from_s)
{
    VirtIOSoundPace p = { };
    Found f = { };
    int64_t i, line = 0;
    int spike = 1;

    for (i = 0; i < seconds * SECOND / LENGTH; i++) {
        /* The source gives the buffer's last sample with its whole block. */
        int64_t frames = ROUND_UP((i + 1) * FRAMES, r->block);
        int64_t came = frames * SECOND / FREQ * 1000000 / (1000000 + r->ppm);
        int64_t full = ROUND_UP(came + 1, r->step_ns), sent, at = i * LENGTH;

        if (r->late_each && at >= (int64_t)spike * r->late_each * SECOND) {
            full += r->late_ns;
            spike++;
        }
        sent = r->paced ? virtio_snd_pace(&p, full, LENGTH, ROOM) : full;
        g_assert_cmpint(sent, >=, full);
        if (r->paced) {
            g_assert_cmpint(sent, <=, full + LENGTH);
        }
        /* The guest's idea of the device's clock follows what it is given. */
        if (!i) {
            line = sent;
        } else {
            line += LENGTH;
        }
        if (at >= from_s * SECOND) {
            f.behind_ns = MAX(f.behind_ns, sent - line);
            f.behind += sent - line > 27 * MS / 10;
            f.wait_ns = MAX(f.wait_ns, sent - came);
        }
        line += (sent - line) / 8;
    }
    return f;
}

/* The audio timer finds a buffer full up to its step late; none is sent so. */
static void test_step(void)
{
    Run r = { .block = 1, .step_ns = 10 * MS };
    Found f = record(&r, 100, 2);

    g_assert_cmpint(f.behind_ns, >, 5 * MS);
    g_assert_cmpint(f.behind, >, 100);
    r.paced = true;
    f = record(&r, 100, 0);
    g_assert_cmpint(f.behind_ns, <, MS / 2);
    g_assert_cmpint(f.behind, ==, 0);
    g_assert_cmpint(f.wait_ns, <=, 24 * MS);
}

/* The source's clock parts from QEMU's, and the wait neither grows nor ends. */
static void test_drift(void)
{
    static const int ppms[] = { -300, -40, 40, 300 };
    size_t i;

    for (i = 0; i < ARRAY_SIZE(ppms); i++) {
        Run r = { .ppm = ppms[i], .block = 1, .step_ns = 10 * MS,
                  .paced = true };
        Found f = record(&r, 1800, 0);

        g_assert_cmpint(f.behind, ==, 0);
        g_assert_cmpint(f.wait_ns, <=, 25 * MS);
    }
}

/* A sound server's blocks that do not divide the buffers: learnt, then even. */
static void test_blocks(void)
{
    static const int blocks[] = { 480, 1024, 1115, 2048 };
    size_t i;

    for (i = 0; i < ARRAY_SIZE(blocks); i++) {
        Run r = { .ppm = 30, .block = blocks[i], .step_ns = 10 * MS,
                  .paced = true };
        Found f = record(&r, 600, 30);

        g_assert_cmpint(f.behind, ==, 0);
        g_assert_cmpint(f.wait_ns, <=, 50 * MS);
    }
}

/* What comes late once goes at once, and next time there is enough in hand. */
static void test_late(void)
{
    Run r = { .block = 1, .step_ns = 10 * MS, .late_each = 20,
              .late_ns = 20 * MS, .paced = true };
    Found f = record(&r, 30, 0);

    g_assert_cmpint(f.behind, ==, 1);
    g_assert_cmpint(f.behind_ns, <, 20 * MS);
    f = record(&r, 600, 60);
    g_assert_cmpint(f.behind, ==, 0);
    g_assert_cmpint(f.wait_ns, <=, 45 * MS);
}

/* A guest with one buffer gets it at once, and one with little room soon. */
static void test_room(void)
{
    VirtIOSoundPace p = { };
    int64_t i;

    for (i = 1; i < 100; i++) {
        g_assert_cmpint(virtio_snd_pace(&p, i * 5 * MS, 5 * MS, 0), ==,
                        i * 5 * MS);
    }
    p = (VirtIOSoundPace) { };
    for (i = 1; i < 1000; i++) {
        g_assert_cmpint(virtio_snd_pace(&p, i * 5 * MS, 5 * MS, 2 * MS), <=,
                        i * 5 * MS + 2 * MS);
    }
}

/* A guest that posts no buffers for a while begins again with the next. */
static void test_away(void)
{
    VirtIOSoundPace p = { };
    int64_t first = virtio_snd_pace(&p, 0, LENGTH, ROOM);
    int64_t next = virtio_snd_pace(&p, LENGTH, LENGTH, ROOM);

    g_assert_cmpint(first, ==, VIRTIO_SND_PACE_START_NS);
    g_assert_cmpint(next, ==, first + LENGTH);
    g_assert_cmpint(virtio_snd_pace(&p, 9 * LENGTH, LENGTH, ROOM), ==,
                    9 * LENGTH + VIRTIO_SND_PACE_START_NS);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/virtio-snd/pace/step", test_step);
    g_test_add_func("/virtio-snd/pace/drift", test_drift);
    g_test_add_func("/virtio-snd/pace/blocks", test_blocks);
    g_test_add_func("/virtio-snd/pace/late", test_late);
    g_test_add_func("/virtio-snd/pace/room", test_room);
    g_test_add_func("/virtio-snd/pace/away", test_away);

    return g_test_run();
}
