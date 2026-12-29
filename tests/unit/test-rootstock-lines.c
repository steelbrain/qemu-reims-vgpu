/*
 * No interrupt is lost where two devices share one of Rootstock's SPIs
 *
 * Each device gives itself work and raises the interrupt after it. The guest's
 * handler looks at one device after the other. In every order of the devices'
 * calls and of what the monitor and the guest do, it has to begin once more
 * after a device has raised it, or the guest never learns of that work.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "accel/rootstock/lines.h"

enum { SPI = 73, DEVICES = 2 };

/* Without padding: two that are the same have the same bytes. */
typedef struct World {
    uint64_t level[2], raised[2];
    /* Each device's next step, its work, and what the guest has seen of it */
    unsigned int at[DEVICES], work[DEVICES], seen[DEVICES];
    uint32_t told;              /* the monitor's vCPU has an interrupt */
    uint32_t pending;           /* in the monitor's GIC */
    uint64_t handler;           /* 0: none runs. Or its next step */
} World;
QEMU_BUILD_BUG_ON(sizeof(World) != 4 * 8 + 8 * 4 + 8);

/* Device @d does its next step: work, and then the interrupt, twice. */
static bool device_step(World *w, unsigned int d, bool line)
{
    unsigned int steps = line ? 3 : 2;

    if (w->at[d] == 2 * steps) {
        return false;
    }
    switch (w->at[d]++ % steps) {
    case 0:
        w->work[d]++;
        break;
    case 1:
        w->told |= line ? move_line(w->level, w->raised, SPI, true)
                        : pulse_line(w->raised, SPI);
        break;
    case 2:
        w->told |= move_line(w->level, w->raised, SPI, false);
        break;
    }
    return true;
}

/* The monitor takes the lines over, as its GIC does. */
static bool monitor_step(World *w)
{
    if (!w->told) {
        return false;
    }
    w->told = false;
    w->pending |= w->raised[SPI / 64] >> (SPI % 64) & 1;
    w->raised[SPI / 64] = 0;
    return true;
}

/* It acknowledges the interrupt, looks at each device, and ends it. */
static bool guest_step(World *w)
{
    if (!w->handler) {
        if (!w->pending) {
            return false;
        }
        w->pending = false;
        w->handler = 1;
    } else if (w->handler <= DEVICES) {
        w->seen[w->handler - 1] = w->work[w->handler - 1];
        w->handler++;
    } else {
        w->handler = 0;
    }
    return true;
}

/* Every order of the steps from here on. The worlds it comes to are @met. */
static void go_on(const World *from, const bool *line, GHashTable *met)
{
    bool over = true;

    if (!g_hash_table_add(met, g_bytes_new(from, sizeof(*from)))) {
        return;
    }
    for (int who = 0; who < DEVICES + 2; who++) {
        World w = *from;

        if (who < DEVICES ? device_step(&w, who, line[who]) :
            who == DEVICES ? monitor_step(&w) : guest_step(&w)) {
            over = false;
            go_on(&w, line, met);
        }
    }
    if (over) {
        for (int d = 0; d < DEVICES; d++) {
            g_assert_cmpuint(from->seen[d], ==, from->work[d]);
        }
        g_assert_cmpuint(from->level[SPI / 64], ==, 0);
        g_assert_cmpuint(from->raised[SPI / 64], ==, 0);
    }
}

static void every_order(bool first, bool second)
{
    g_autoptr(GHashTable) met = g_hash_table_new_full(
        g_bytes_hash, g_bytes_equal, (GDestroyNotify)g_bytes_unref, NULL);

    go_on(&(World) { }, (bool[]) { first, second }, met);
    g_assert_cmpuint(g_hash_table_size(met), >, 100);
}

static void test_two_pulses(void)
{
    every_order(false, false);
}

static void test_a_pulse_and_a_line(void)
{
    every_order(false, true);
}

static void test_two_that_move_the_line(void)
{
    every_order(true, true);
}

/* The monitor is told once for all that it has yet to take, and of a fall. */
static void test_who_tells(void)
{
    uint64_t level[2] = { }, raised[2] = { };

    g_assert_true(move_line(level, raised, SPI, true));
    g_assert_false(pulse_line(raised, SPI + 1));
    g_assert_true(pulse_line(raised, 1));
    g_assert_false(move_line(level, raised, SPI, false));
    g_assert_cmphex(raised[1], ==, 3ULL << (SPI % 64));

    raised[1] = 0;
    g_assert_true(move_line(level, raised, SPI, true));
    raised[1] = 0;
    g_assert_true(move_line(level, raised, SPI, false));
    g_assert_false(move_line(level, raised, SPI, false));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/rootstock-lines/pulses", test_two_pulses);
    g_test_add_func("/rootstock-lines/pulse-and-line", test_a_pulse_and_a_line);
    g_test_add_func("/rootstock-lines/lines", test_two_that_move_the_line);
    g_test_add_func("/rootstock-lines/tells", test_who_tells);
    return g_test_run();
}
