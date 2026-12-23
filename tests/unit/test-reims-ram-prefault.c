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
    uint64_t gpa, size, bytes = 0;

    *slices = 0;
    while ((size = reims_ram_prefault_next(ram, &gpa)) != 0) {
        g_assert_cmpuint(size, <=, REIMS_RAM_PREFAULT_SLICE);
        /* No slice lies over a multiple of the slice's size. */
        g_assert_cmpuint(gpa / REIMS_RAM_PREFAULT_SLICE, ==,
                         (gpa + size - 1) / REIMS_RAM_PREFAULT_SLICE);
        reims_ram_prefault_took(ram, size);
        bytes += size;
        (*slices)++;
    }
    return bytes;
}

static void test_a_pcs_ram_is_taken_once_from_1_mib(void)
{
    ReimsRamPrefault ram = { 0 };
    uint64_t gpa;
    unsigned slices;

    /* What the firmware's start changes the mapping of: none of it. */
    reims_ram_prefault_add(&ram, 0, 0xa0000);
    reims_ram_prefault_add(&ram, 0xc0000, 0x40000);
    g_assert_cmpuint(reims_ram_prefault_next(&ram, &gpa), ==, 0);
    reims_ram_prefault_add(&ram, 0x100000, 2 * GiB - 0x100000);
    reims_ram_prefault_add(&ram, 4 * GiB, 2 * GiB);
    g_assert_cmpuint(reims_ram_prefault_next(&ram, &gpa), ==, 1 * MiB);
    g_assert_cmpuint(gpa, ==, 1 * MiB);
    g_assert_cmpuint(take_all(&ram, &slices), ==, 4 * GiB - 1 * MiB);
    g_assert_cmpuint(slices, ==, 2048);
}

static void test_a_range_over_1_mib_is_taken_from_it(void)
{
    ReimsRamPrefault ram = { 0 };
    uint64_t gpa;

    reims_ram_prefault_add(&ram, 0, 4 * MiB);
    g_assert_cmpuint(reims_ram_prefault_next(&ram, &gpa), ==, 1 * MiB);
    g_assert_cmpuint(gpa, ==, 1 * MiB);
    reims_ram_prefault_took(&ram, 1 * MiB);
    g_assert_cmpuint(reims_ram_prefault_next(&ram, &gpa), ==, 2 * MiB);
    g_assert_cmpuint(gpa, ==, 2 * MiB);
}

static void test_a_large_guest_has_8_gib_taken(void)
{
    ReimsRamPrefault ram = { 0 };
    unsigned slices;

    reims_ram_prefault_add(&ram, 1 * MiB, 2 * GiB - 1 * MiB);
    reims_ram_prefault_add(&ram, 4 * GiB, 30 * GiB);
    reims_ram_prefault_add(&ram, 64 * GiB, 1 * GiB);
    g_assert_cmpuint(take_all(&ram, &slices), ==, 8 * GiB);
}

static void test_an_end_leaves_the_rest(void)
{
    ReimsRamPrefault ram = { 0 };
    uint64_t gpa, size;

    reims_ram_prefault_add(&ram, 4 * GiB, 1 * GiB);
    size = reims_ram_prefault_next(&ram, &gpa);
    g_assert_cmpuint(size, ==, 2 * MiB);
    /* An end while the slice is in the hypervisor's hands. */
    reims_ram_prefault_end(&ram);
    reims_ram_prefault_took(&ram, size);
    g_assert_cmpuint(reims_ram_prefault_next(&ram, &gpa), ==, 0);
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
                    test_a_large_guest_has_8_gib_taken);
    g_test_add_func("/reims-ram-prefault/end", test_an_end_leaves_the_rest);
    g_test_add_func("/reims-ram-prefault/low-memory",
                    test_a_host_short_of_memory_is_left_alone);
    return g_test_run();
}
