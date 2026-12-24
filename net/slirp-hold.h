/*
 * What user networking keeps from a guest for a moment: the answers that say
 * the host could not look a name up or reach an address.
 *
 * libslirp passes such an answer on at once: SERVFAIL or REFUSED of the host's
 * resolver, and ICMP's network or host unreachable where the host's own
 * connect() fails. A guest takes it for final. macOS fails the lookup without
 * asking again, and a connection after four or five of them, a quarter of a
 * second; its online installer then ends, or drops what it has downloaded. A
 * query or a SYN that nothing answers it sends again, after a second at first,
 * as where a network loses a packet. So a failure that has only just begun is
 * not sent, and the guest asks again by itself.
 *
 * One that lasts is told at once, as before: after SLIRP_HOLD_MS of it for one
 * name or address, whatever goes well beside it, or for every one asked, as on
 * a host that is offline. That is forgotten at the next answer or connection
 * that goes well, or after SLIRP_REMEMBER_MS without a failure.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef NET_SLIRP_HOLD_H
#define NET_SLIRP_HOLD_H

#include "qemu/bswap.h"
#include "qemu/ctype.h"

#define SLIRP_HOLD_MS 30000
#define SLIRP_REMEMBER_MS 300000

/* A failure, from its first time to its last with none going well between */
typedef struct SlirpFailure {
    uint64_t key;               /* what fails; 0 where nothing does */
    int64_t first, last;
} SlirpFailure;

enum { SLIRP_RESOLVER, SLIRP_NETWORK, SLIRP_KINDS };

typedef struct SlirpHold {
    /* The guest's network, its mask and its name server, in host order */
    uint32_t net, mask, dns;
    /* Every name asked, and every address tried */
    SlirpFailure all[SLIRP_KINDS];
    /* A name or an address each; the guest picks them, so the oldest goes */
    SlirpFailure one[32];
} SlirpHold;

/* The question of the DNS message in @p: its name and type, 0 without one. */
static inline uint64_t slirp_hold_question(const uint8_t *p, size_t len)
{
    uint64_t h = 0xcbf29ce484222325ull;
    size_t i = 12, end;

    if (len < 17 || !lduw_be_p(p + 4)) {
        return 0;
    }
    while (i < len && p[i] && p[i] < 64) {
        i += 1 + p[i];
    }
    end = i + 3;
    if (end > len || p[i]) {
        return 0;
    }
    for (i = 12; i < end; i++) {
        h = (h ^ qemu_tolower(p[i])) * 0x100000001b3ull;
    }
    return h | 1ull << 63;
}

/*
 * What the frame libslirp has for the guest says: -1 for nothing of this,
 * else the kind, with its name or address in @key and whether it failed.
 */
static inline int slirp_hold_read(const SlirpHold *h, const uint8_t *p,
                                  size_t len, uint64_t *key, bool *failed)
{
    uint32_t src;
    size_t ihl;
    uint8_t proto;

    if (len < 34 || lduw_be_p(p + 12) != 0x0800 || p[14] >> 4 != 4) {
        return -1;
    }
    ihl = (p[14] & 15) * 4;
    proto = p[23];
    src = ldl_be_p(p + 26);
    if (ihl < 20 || len < 14 + ihl) {
        return -1;
    }
    p += 14 + ihl;
    len -= 14 + ihl;

    if (proto == 17 && len >= 8 && src == h->dns && lduw_be_p(p) == 53) {
        *key = slirp_hold_question(p + 8, len - 8);
        /* An answer to a plain query, with SERVFAIL or REFUSED, or another */
        if (!*key || (p[10] & 0xf8) != 0x80) {
            return -1;
        }
        *failed = (p[11] & 15) == 2 || (p[11] & 15) == 5;
        return SLIRP_RESOLVER;
    }
    if (proto == 6 && len >= 20 && (src & h->mask) != h->net) {
        *key = 1ull << 32 | src;
        *failed = false;
        return (p[13] & 0x12) == 0x12 ? SLIRP_NETWORK : -1;
    }
    /* The packet that did not go out follows ICMP's own 8 bytes */
    if (proto == 1 && len >= 36 && p[0] == 3 && p[1] <= 1) {
        size_t in = (p[8] & 15) * 4;

        if (in < 20 || len < 12 + in ||
            (p[17] != 6 && (p[17] != 17 || lduw_be_p(p + 8 + in + 2) != 53))) {
            return -1;
        }
        *key = 1ull << 32 | ldl_be_p(p + 24);
        *failed = true;
        return SLIRP_NETWORK;
    }
    return -1;
}

/* Whether @f, which has failed for @key again, has only just begun to. */
static inline bool slirp_hold_new(SlirpFailure *f, uint64_t key, int64_t now)
{
    if (f->key != key || now - f->last > SLIRP_REMEMBER_MS) {
        f->key = key;
        f->first = now;
    }
    f->last = now;
    return now - f->first < SLIRP_HOLD_MS;
}

/* Whether the frame @p for the guest is not to be sent, at @now in ms. */
static inline bool slirp_hold(SlirpHold *h, const uint8_t *p, size_t len,
                              int64_t now)
{
    SlirpFailure *f = &h->one[0];
    bool failed, all, one;
    uint64_t key;
    int kind = slirp_hold_read(h, p, len, &key, &failed);
    int i;

    if (kind < 0) {
        return false;
    }
    for (i = 0; i < ARRAY_SIZE(h->one); i++) {
        if (h->one[i].key == key) {
            f = &h->one[i];
            break;
        }
        if (!h->one[i].key || (f->key && h->one[i].last < f->last)) {
            f = &h->one[i];
        }
    }
    if (!failed) {
        h->all[kind].key = 0;
        if (f->key == key) {
            f->key = 0;
        }
        return false;
    }
    all = slirp_hold_new(&h->all[kind], 1, now);
    one = slirp_hold_new(f, key, now);
    return all && one;
}

#endif
