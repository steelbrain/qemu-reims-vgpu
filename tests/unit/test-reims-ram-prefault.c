/*
 * reims-graphics-pci: which of the guest's RAM the pre-fault takes, and when
 * it leaves the rest (hw/display/reims-ram-prefault.h).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/display/reims-ram-prefault.h"

/* Takes all that is left in slices, and answers the bytes. */
static uint64_t take_all(ReimsRamPrefault *ram, unsigned *slices)
{
    ReimsRamPrefaultSlice slice = { 0 };
    uint64_t bytes = 0;

    *slices = 0;
    while (reims_ram_prefault_next(ram, &slice)) {
        g_assert_cmpuint(slice.size, >, 0);
        g_assert_cmpuint(slice.size, <=, REIMS_RAM_PREFAULT_SLICE);
        /* No slice lies over a multiple of the slice's size. */
        g_assert_cmpuint(slice.gpa / REIMS_RAM_PREFAULT_SLICE, ==,
                         (slice.gpa + slice.size - 1) /
                         REIMS_RAM_PREFAULT_SLICE);
        reims_ram_prefault_took(ram, &slice);
        bytes += slice.size;
        (*slices)++;
    }
    return bytes;
}

static void assert_next(const ReimsRamPrefault *ram, uint64_t gpa,
                        uint64_t size)
{
    ReimsRamPrefaultSlice slice = { 0 };

    g_assert_true(reims_ram_prefault_next(ram, &slice));
    g_assert_cmphex(slice.gpa, ==, gpa);
    g_assert_cmphex(slice.size, ==, size);
}

static void assert_none(const ReimsRamPrefault *ram)
{
    ReimsRamPrefaultSlice slice = { 0 };

    g_assert_false(reims_ram_prefault_next(ram, &slice));
}

static void test_a_pcs_ram_is_taken_once_from_1_mib(void)
{
    ReimsRamPrefault ram = { 0 };
    unsigned slices;

    /* What the firmware's start changes the mapping of: none of it. */
    reims_ram_prefault_map(&ram, 0, 0xa0000);
    reims_ram_prefault_map(&ram, 0xc0000, 0x40000);
    assert_none(&ram);
    reims_ram_prefault_map(&ram, 0x100000, 2 * GiB - 0x100000);
    reims_ram_prefault_map(&ram, 4 * GiB, 2 * GiB);
    assert_next(&ram, 1 * MiB, 1 * MiB);
    g_assert_cmpuint(take_all(&ram, &slices), ==, 4 * GiB - 1 * MiB);
    g_assert_cmpuint(slices, ==, 2048);
}

static void test_a_range_over_1_mib_is_taken_from_it(void)
{
    ReimsRamPrefault ram = { 0 };
    ReimsRamPrefaultSlice slice = { 0 };

    reims_ram_prefault_map(&ram, 0, 4 * MiB);
    assert_next(&ram, 1 * MiB, 1 * MiB);
    g_assert_true(reims_ram_prefault_next(&ram, &slice));
    reims_ram_prefault_took(&ram, &slice);
    assert_next(&ram, 2 * MiB, 2 * MiB);
}

static void test_a_large_guest_has_all_its_ram_taken(void)
{
    ReimsRamPrefault ram = { 0 };
    unsigned slices;

    reims_ram_prefault_map(&ram, 1 * MiB, 2 * GiB - 1 * MiB);
    reims_ram_prefault_map(&ram, 4 * GiB, 30 * GiB);
    reims_ram_prefault_map(&ram, 64 * GiB, 1 * GiB);
    g_assert_cmpuint(take_all(&ram, &slices), ==, 33 * GiB - 1 * MiB);

    /* The low RAM mapped again: it is taken again, and nothing else. */
    reims_ram_prefault_unmap(&ram, 1 * MiB, 2 * GiB - 1 * MiB);
    reims_ram_prefault_map(&ram, 0xf0000, 2 * GiB - 0xf0000);
    g_assert_cmpuint(take_all(&ram, &slices), ==, 2 * GiB - 1 * MiB);
    g_assert_cmpuint(reims_ram_prefault_mapped(&ram), ==, 33 * GiB - 1 * MiB);
}

/*
 * The firmware lets the guest write [0xf0000, 1 MiB) while a slice of the
 * low RAM is in the hypervisor's hands: QEMU unmaps the range that starts at
 * 1 MiB and maps one that starts at 0xf0000.
 */
static void remap_low_ram(ReimsRamPrefault *ram, ReimsRamPrefaultSlice *slice)
{
    unsigned i;

    reims_ram_prefault_map(ram, 1 * MiB, 2 * GiB - 1 * MiB);
    reims_ram_prefault_map(ram, 4 * GiB, 1 * GiB);
    for (i = 0; i < 20; i++) {
        g_assert_true(reims_ram_prefault_next(ram, slice));
        reims_ram_prefault_took(ram, slice);
    }
    g_assert_true(reims_ram_prefault_next(ram, slice));
    g_assert_cmphex(slice->gpa, ==, 40 * MiB);
    reims_ram_prefault_unmap(ram, 1 * MiB, 2 * GiB - 1 * MiB);
    /* The rest goes on meanwhile, and nothing is asked for in the gap. */
    assert_next(ram, 4 * GiB, 2 * MiB);
    reims_ram_prefault_map(ram, 0xf0000, 2 * GiB - 0xf0000);
}

static void test_ram_mapped_again_is_taken_from_its_start(void)
{
    ReimsRamPrefault ram = { 0 };
    ReimsRamPrefaultSlice slice = { 0 };
    unsigned slices;

    remap_low_ram(&ram, &slice);
    /* The slice's answer comes after: it is the old mapping's. */
    reims_ram_prefault_took(&ram, &slice);
    g_assert_cmpuint(take_all(&ram, &slices), ==, 3 * GiB - 1 * MiB);
}

static void test_a_call_the_remap_fails_costs_nothing(void)
{
    ReimsRamPrefault ram = { 0 };
    ReimsRamPrefaultSlice slice = { 0 };
    unsigned slices;

    remap_low_ram(&ram, &slice);
    g_assert_false(reims_ram_prefault_refused(&ram, &slice));
    g_assert_cmpuint(ram.refusals, ==, 0);
    g_assert_cmpuint(take_all(&ram, &slices), ==, 3 * GiB - 1 * MiB);
}

static void test_a_refusal_leaves_the_range_until_its_next_map(void)
{
    ReimsRamPrefault ram = { 0 };
    ReimsRamPrefaultSlice slice = { 0 };
    unsigned i, slices;

    reims_ram_prefault_map(&ram, 4 * GiB, 1 * GiB);
    for (i = 1; i < REIMS_RAM_PREFAULT_REFUSALS; i++) {
        reims_ram_prefault_map(&ram, 1 * MiB, 1 * GiB);
        take_all(&ram, &slices);
        reims_ram_prefault_unmap(&ram, 1 * MiB, 1 * GiB);
        reims_ram_prefault_map(&ram, 1 * MiB, 1 * GiB);
        assert_next(&ram, 1 * MiB, 1 * MiB);
        g_assert_true(reims_ram_prefault_next(&ram, &slice));
        g_assert_true(reims_ram_prefault_refused(&ram, &slice));
        g_assert_false(ram.ended);
        assert_none(&ram);
        reims_ram_prefault_unmap(&ram, 1 * MiB, 1 * GiB);
    }
    /* The last one ends it, for whatever is mapped later too. */
    reims_ram_prefault_map(&ram, 1 * MiB, 1 * GiB);
    g_assert_true(reims_ram_prefault_next(&ram, &slice));
    g_assert_true(reims_ram_prefault_refused(&ram, &slice));
    g_assert_true(ram.ended);
    reims_ram_prefault_map(&ram, 8 * GiB, 1 * GiB);
    assert_none(&ram);
}

static void test_an_end_leaves_the_rest(void)
{
    ReimsRamPrefault ram = { 0 };
    ReimsRamPrefaultSlice slice = { 0 };

    reims_ram_prefault_map(&ram, 4 * GiB, 1 * GiB);
    g_assert_true(reims_ram_prefault_next(&ram, &slice));
    g_assert_cmpuint(slice.size, ==, 2 * MiB);
    /* An end while the slice is in the hypervisor's hands. */
    reims_ram_prefault_end(&ram);
    reims_ram_prefault_took(&ram, &slice);
    assert_none(&ram);
    /* A range mapped after it is the guest's as well. */
    reims_ram_prefault_map(&ram, 1 * MiB, 1 * GiB);
    assert_none(&ram);
}

static void test_a_host_short_of_memory_is_left_alone(void)
{
    /* A host of 16 GiB with half of it in use; a quarter is what stays. */
    g_assert_true(reims_ram_prefault_spares(16 * GiB, 8 * GiB));
    g_assert_true(reims_ram_prefault_spares(16 * GiB, 4 * GiB + 2 * MiB));
    g_assert_false(reims_ram_prefault_spares(16 * GiB, 4 * GiB));
    g_assert_false(reims_ram_prefault_spares(16 * GiB, 0));
    /* A host that does not say has none to spare. */
    g_assert_false(reims_ram_prefault_spares(0, 0));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/reims-ram-prefault/pc",
                    test_a_pcs_ram_is_taken_once_from_1_mib);
    g_test_add_func("/reims-ram-prefault/floor",
                    test_a_range_over_1_mib_is_taken_from_it);
    g_test_add_func("/reims-ram-prefault/large",
                    test_a_large_guest_has_all_its_ram_taken);
    g_test_add_func("/reims-ram-prefault/mapped-again",
                    test_ram_mapped_again_is_taken_from_its_start);
    g_test_add_func("/reims-ram-prefault/remap-fails-a-call",
                    test_a_call_the_remap_fails_costs_nothing);
    g_test_add_func("/reims-ram-prefault/refusal",
                    test_a_refusal_leaves_the_range_until_its_next_map);
    g_test_add_func("/reims-ram-prefault/end", test_an_end_leaves_the_rest);
    g_test_add_func("/reims-ram-prefault/low-memory",
                    test_a_host_short_of_memory_is_left_alone);
    return g_test_run();
}
