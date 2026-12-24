/*
 * When a recording's full buffers go to their guest
 *
 * Apart from the device, so that tests/unit/test-virtio-snd-pace.c holds it.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef HW_AUDIO_VIRTIO_SND_PACE_H
#define HW_AUDIO_VIRTIO_SND_PACE_H

/*
 * A guest takes the completion of an input buffer for the device's clock:
 * macOS reads each buffer at the time the ones before it lead it to expect,
 * and records silence where the buffer has not come by then. It allows for as
 * much as an application reads at a time, 10.7 ms for the usual 512 frames
 * and 2.7 ms for 128. A buffer is full when QEMU's audio timer next runs after
 * its last sample came, up to 10 ms later, and the host's sound server hands
 * its samples over in blocks of its own.
 *
 * So a full buffer waits for its due time: the due time of the one before and
 * its own length. The first waits VIRTIO_SND_PACE_START_NS, which covers the
 * audio timer's step. From then on the due times keep to the source's clock:
 * once in VIRTIO_SND_PACE_WINDOW buffers they move, a little with each buffer,
 * to where the latest of the window's buffers was full @keep_ns before its due
 * time. One buffer later than all others by VIRTIO_SND_PACE_DIP_NS or more is
 * left out: that is what the time in hand is for, and to make up for it would
 * move the due times to and fro. A buffer that is full only after its due time
 * goes at once, and from then on as much more is kept, up to
 * VIRTIO_SND_PACE_KEEP_MOST_NS, until the stream stops: what made it late
 * comes back.
 *
 * Where the two part, the even beat gives way, and neither the sound nor the
 * delay does: no buffer waits longer than its own length, or than @most_ns.
 */
#define VIRTIO_SND_PACE_START_NS (12 * 1000000LL)
#define VIRTIO_SND_PACE_KEEP_NS (2 * 1000000LL)
#define VIRTIO_SND_PACE_KEEP_MOST_NS (30 * 1000000LL)
#define VIRTIO_SND_PACE_DIP_NS (4 * 1000000LL)
#define VIRTIO_SND_PACE_WINDOW 48
/*
 * The most the due times move with a buffer, as a part of its length: a guest
 * that follows them stays within 2 ms of them.
 */
#define VIRTIO_SND_PACE_LATER 400
#define VIRTIO_SND_PACE_EARLIER 1000

typedef struct VirtIOSoundPace {
    /* The last buffer's due time; none came yet where @running is false. */
    int64_t due_ns;
    bool running;
    /* What the latest of a window's buffers is to have in hand. */
    int64_t keep_ns;
    /* The least two a buffer of this window had, and the window's buffers. */
    int64_t least_ns;
    int64_t second_ns;
    unsigned seen;
    /* What the due times have yet to move, later or, below 0, earlier. */
    int64_t move_ns;
} VirtIOSoundPace;

/*
 * The due time of a buffer of @length_ns that is full at @now_ns: @now_ns
 * where it is late. @most_ns is the longest the guest's other empty buffers
 * let it wait, as the sound that comes meanwhile goes there.
 */
static inline int64_t virtio_snd_pace(VirtIOSoundPace *p, int64_t now_ns,
                                      int64_t length_ns, int64_t most_ns)
{
    int64_t hand;

    most_ns = MIN(most_ns, length_ns);
    p->due_ns += length_ns;
    if (!p->running || now_ns - p->due_ns > length_ns) {
        /* The first, or the first after the guest or the source was away. */
        *p = (VirtIOSoundPace) {
            .due_ns = now_ns + VIRTIO_SND_PACE_START_NS,
            .running = true,
            .keep_ns = MAX(p->keep_ns, VIRTIO_SND_PACE_KEEP_NS),
            .least_ns = INT64_MAX,
            .second_ns = INT64_MAX,
        };
    }
    if (p->move_ns) {
        int64_t move = MAX(MIN(p->move_ns, length_ns / VIRTIO_SND_PACE_LATER),
                           -length_ns / VIRTIO_SND_PACE_EARLIER);

        p->due_ns += move;
        p->move_ns -= move;
    }
    if (p->due_ns - now_ns > most_ns) {
        p->due_ns = now_ns + most_ns;
        p->move_ns = MIN(p->move_ns, 0);
    }
    hand = p->due_ns - now_ns;
    if (hand < 0) {
        p->keep_ns = MIN(p->keep_ns - hand, VIRTIO_SND_PACE_KEEP_MOST_NS);
        p->move_ns = p->keep_ns;
        p->seen = 0;
        p->least_ns = p->second_ns = INT64_MAX;
        return now_ns;
    }
    if (hand < p->least_ns) {
        p->second_ns = p->least_ns;
        p->least_ns = hand;
    } else {
        p->second_ns = MIN(p->second_ns, hand);
    }
    if (++p->seen == VIRTIO_SND_PACE_WINDOW) {
        bool dip = p->second_ns - p->least_ns > VIRTIO_SND_PACE_DIP_NS;

        p->move_ns = p->keep_ns - (dip ? p->second_ns : p->least_ns);
        p->seen = 0;
        p->least_ns = p->second_ns = INT64_MAX;
    }
    return p->due_ns;
}

#endif /* HW_AUDIO_VIRTIO_SND_PACE_H */
