/*
 * What user networking keeps from a guest for a moment (net/slirp-hold.h).
 *
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include "net/slirp-hold.h"

#define DNS 0x0a000203
#define GUEST 0x0a00020f
#define OUT(n) (0x11000000 + (n))

enum { SERVFAIL = 2, NXDOMAIN = 3, REFUSED = 5 };
enum { SYN = 2, RST = 4, ACK = 16 };

static uint8_t frame[256];

static SlirpHold fresh(void)
{
    return (SlirpHold) { .net = 0x0a000200, .mask = 0xffffff00, .dns = DNS };
}

/* An IPv4 packet of @len bytes behind its header; returns where they go */
static uint8_t *ip(uint8_t *p, int proto, uint32_t src, uint32_t dst)
{
    memset(p, 0, 20);
    p[0] = 0x45;
    p[9] = proto;
    stl_be_p(p + 12, src);
    stl_be_p(p + 16, dst);
    return p + 20;
}

static uint8_t *eth(int proto, uint32_t src)
{
    memset(frame, 0, sizeof(frame));
    stw_be_p(frame + 12, 0x0800);
    return ip(frame + 14, proto, src, GUEST);
}

/* The answer @rcode of the name server @src for "<name>.test", type @type */
static size_t answer(uint32_t src, const char *name, int type, int rcode)
{
    uint8_t *p = eth(17, src);
    size_t n = strlen(name);

    stw_be_p(p, 53);
    p[10] = 0x81;
    p[11] = 0x80 | rcode;
    p[13] = 1;
    p += 20;
    *p++ = n;
    memcpy(p, name, n);
    p += n;
    memcpy(p, "\4test\0\0\0\0\1", 10);
    p[7] = type;
    return p + 10 - frame;
}

/* ICMP's destination unreachable, @code, for @proto to @port of @dst */
static size_t unreachable(int code, int proto, uint32_t dst, int port)
{
    uint8_t *p = eth(1, 0x0a000202);

    p[0] = 3;
    p[1] = code;
    p = ip(p + 8, proto, GUEST, dst);
    stw_be_p(p + 2, port);
    return p + 8 - frame;
}

static size_t tcp(uint32_t src, int flags)
{
    uint8_t *p = eth(6, src);

    p[13] = flags;
    return p + 20 - frame;
}

static bool held(SlirpHold *h, size_t len, int64_t s)
{
    return slirp_hold(h, frame, len, 1000000 + s * 1000);
}

/* A failure is not sent while it has just begun; what goes well always is. */
static void test_begins(void)
{
    SlirpHold h = fresh();
    int s;

    for (s = 0; s < 600; s += 20) {
        g_assert_true(held(&h, answer(DNS, "a", 1, SERVFAIL), s));
        g_assert_true(held(&h, answer(DNS, "A", 1, REFUSED), s + 1));
        g_assert_false(held(&h, answer(DNS, "a", 1, 0), s + 3));
        g_assert_true(held(&h, unreachable(0, 6, OUT(1), 443), s));
        g_assert_true(held(&h, unreachable(1, 6, OUT(1), 443), s + 1));
        g_assert_false(held(&h, tcp(OUT(1), SYN | ACK), s + 3));
    }
}

/* One name or address that fails for good waits once, not at each try. */
static void test_one_lasts(void)
{
    SlirpHold h = fresh();
    int s;

    for (s = 0; s < 200; s++) {
        g_assert_cmpint(held(&h, answer(DNS, "broken", 1, SERVFAIL), s), ==,
                        s < 30);
        g_assert_cmpint(held(&h, unreachable(1, 6, OUT(9), 443), s), ==,
                        s < 30);
        /* what goes well beside them, and what begins to fail there */
        g_assert_false(held(&h, answer(DNS, "a", 1, NXDOMAIN), s));
        g_assert_false(held(&h, tcp(OUT(1), SYN | ACK), s));
        if (s == 100) {
            g_assert_true(held(&h, answer(DNS, "b", 1, SERVFAIL), s));
            g_assert_true(held(&h, answer(DNS, "broken", 65, SERVFAIL), s));
            g_assert_true(held(&h, unreachable(0, 6, OUT(2), 443), s));
        }
    }
    g_assert_false(held(&h, answer(DNS, "broken", 1, SERVFAIL), 199 + 300));
    g_assert_true(held(&h, answer(DNS, "broken", 1, SERVFAIL), 199 + 601));
}

/* On a host that is offline, new names and addresses are told at once too. */
static void test_all_last(void)
{
    SlirpHold h = fresh();
    char name[16];
    int s;

    for (s = 0; s < 200; s++) {
        snprintf(name, sizeof(name), "n%d", s);
        g_assert_cmpint(held(&h, answer(DNS, name, 1, SERVFAIL), s), ==,
                        s < 30);
        g_assert_cmpint(held(&h, unreachable(0, 6, OUT(s), 443), s), ==,
                        s < 30);
        /* the host itself, which a guest reaches all the time */
        g_assert_false(held(&h, tcp(0x0a000202, SYN | ACK), s));
    }
    /* and the names' queries where the resolver is out of reach */
    g_assert_false(held(&h, unreachable(0, 17, OUT(300), 53), s));

    /* the host is back: a failure is one that begins again */
    g_assert_false(held(&h, answer(DNS, "back", 1, 0), s));
    g_assert_true(held(&h, answer(DNS, "new", 1, SERVFAIL), s));
    g_assert_false(held(&h, unreachable(0, 6, OUT(400), 443), s));
    g_assert_false(held(&h, tcp(OUT(401), SYN | ACK), s));
    g_assert_true(held(&h, unreachable(0, 6, OUT(402), 443), s));
}

/* Everything else goes to the guest, a frame cut anywhere among it. */
static void test_the_rest(void)
{
    SlirpHold h = fresh();
    size_t len, n;

    g_assert_false(held(&h, tcp(OUT(1), RST | ACK), 0));
    g_assert_false(held(&h, tcp(OUT(1), ACK), 0));
    g_assert_false(held(&h, unreachable(3, 6, OUT(1), 443), 0));
    g_assert_false(held(&h, unreachable(0, 17, OUT(1), 443), 0));
    /* a name server the guest was given by a person */
    g_assert_false(held(&h, answer(OUT(1), "a", 1, SERVFAIL), 0));

    len = answer(DNS, "a", 1, SERVFAIL);
    for (n = 0; n < len - 2; n++) {
        g_autofree uint8_t *cut = g_memdup2(frame, n);
        g_assert_false(slirp_hold(&h, cut, n, 0));
    }
    len = unreachable(0, 6, OUT(1), 443);
    for (n = 0; n < len - 4; n++) {
        g_autofree uint8_t *cut = g_memdup2(frame, n);
        g_assert_false(slirp_hold(&h, cut, n, 0));
    }
    /* a name that points back, and one longer than the frame */
    len = answer(DNS, "a", 1, SERVFAIL);
    frame[54] = 0xc0;
    g_assert_false(held(&h, len, 0));
    frame[54] = 63;
    g_assert_false(held(&h, len, 0));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/slirp-hold/begins", test_begins);
    g_test_add_func("/slirp-hold/one-lasts", test_one_lasts);
    g_test_add_func("/slirp-hold/all-last", test_all_last);
    g_test_add_func("/slirp-hold/the-rest", test_the_rest);
    return g_test_run();
}
