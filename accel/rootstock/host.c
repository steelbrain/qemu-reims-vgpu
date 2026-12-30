/*
 * Whether this PC can run Rootstock
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
/* Windows has it as an empty word, and the monitor as a register. */
#undef far

#include "qapi/error.h"
#include "host.h"
#include "monitor_abi.h"
#include "whole.h"

/* A virtual machine may be without it on any CPU. */
#define STEADY  "time-stamp counter of a constant rate"

const char *cpu_lacks(LeafFn *leaf)
{
    Leaf basic = leaf(1), more = leaf(7), extended = leaf(0x80000001);
    const struct { const char *name; uint32_t there; } needs[] = {
        { STEADY, leaf(0x80000007).edx & 1 << 8 },
        { "x2APIC", basic.ecx & 1 << 21 },
        { "XSAVE", basic.ecx & 1 << 26 },
        { "CMPXCHG16B", basic.ecx & 1 << 13 },
        { "SSE4.2", basic.ecx & 1 << 20 },
        { "POPCNT", basic.ecx & 1 << 23 },
        { "PCLMULQDQ", basic.ecx & 1 << 1 },
        { "AES", basic.ecx & 1 << 25 },
        { "FMA", basic.ecx & 1 << 12 },
        { "F16C", basic.ecx & 1 << 29 },
        { "MOVBE", basic.ecx & 1 << 22 },
        { "LZCNT", extended.ecx & 1 << 5 },
        { "AVX2", more.ebx & 1 << 5 },
        { "BMI1", more.ebx & 1 << 3 },
        { "BMI2", more.ebx & 1 << 8 },
        { "FSGSBASE", more.ebx & 1 },
        { "SMEP", more.ebx & 1 << 7 },
        { "SMAP", more.ebx & 1 << 20 },
        { "NX", extended.edx & 1 << 20 },
        { "SYSCALL", extended.edx & 1 << 11 },
    };

    for (unsigned int i = 0; i < ARRAY_SIZE(needs); i++) {
        if (!needs[i].there) {
            return needs[i].name;
        }
    }
    return NULL;
}

bool check_cpu(LeafFn *leaf, Error **errp)
{
    const char *lacks = cpu_lacks(leaf);

    if (lacks) {
        error_setg(errp, "this PC's CPU has no %s%s", lacks,
                   !strcmp(lacks, STEADY) ? "" : ": Rootstock needs an Intel "
                   "Core of the 5th generation or later, or an AMD Zen");
    }
    return !lacks;
}

/*
 * Whether macOS has run on such a CPU. This list and the table in the README of
 * Rootstock's repository are to say the same.
 */
static bool cpu_was_tried(LeafFn *leaf, unsigned int *family,
                          unsigned int *model)
{
    Leaf maker = leaf(0), basic = leaf(1);

    *family = basic.eax >> 8 & 0xf;
    *model = (basic.eax >> 4 & 0xf) | (basic.eax >> 12 & 0xf0);
    if (*family == 0xf) {
        *family += basic.eax >> 20 & 0xff;
    }
    if (maker.ebx == MAKER_AMD) {
        /* AMD's Zen 4: Zen 3 has the same family, and no AVX-512 */
        return *family == 0x19 && leaf(7).ebx & 1 << 16;
    }
    /* Intel's Core of the 8th generation for desktops, and of the 13th */
    return maker.ebx == 0x756e6547 && *family == 6 &&
           (*model == 0x9e ||
            *model == 0xb7 || *model == 0xba || *model == 0xbf);
}

G_NORETURN void tell_check(const char *check, LeafFn *leaf, const char *place,
                           Error *err)
{
    /* 15 has run on AMD's Zen 4, and not on Intel yet. */
    static const char *const macos[] = { "14", "15", "26", "27" };
    unsigned int family, model;
    size_t major = strcspn(check, ".");
    bool tried = !strcmp(check, "on"), cpu_known;
    bool all_cores = true;
    Whole whole = WHOLE;

    for (unsigned int i = 0; i < ARRAY_SIZE(macos); i++) {
        tried |= major == strlen(macos[i]) &&
                 !strncmp(check, macos[i], major);
    }
    if (err) {
        printf("Rootstock can't run here: %s\n", error_get_pretty(err));
        exit(1);
    }
    if (!strcmp(check, "abi")) {
        printf("This monitor and this QEMU go together: both speak version %u "
               "of the interface\n", MONITOR_VERSION);
        exit(0);
    }
    cpu_known = cpu_was_tried(leaf, &family, &model);
    if (!cpu_known) {
        whole = whole_check_once(place, &all_cores);
    }
    if (whole == WHOLE_TORN) {
        printf("Rootstock can't run here: this PC's CPU (family %u, model %u) "
               "shows values that are half written\n", family, model);
        exit(1);
    }
    if (whole == WHOLE_UNKNOWN) {
        printf("Rootstock finds all it needs here, but its test of this CPU "
               "(family %u, model %u) had no two processors to itself\n",
               family, model);
        exit(2);
    }
    if (!tried) {
        printf("Rootstock can run here, but nobody has tried macOS %s on it\n",
               check);
        exit(2);
    }
    if (cpu_known) {
        printf("Rootstock can run here\n");
    } else {
        printf("Rootstock can run here: nobody has tried it on such a CPU "
               "(family %u, model %u), and its own test found nothing wrong%s\n",
               family, model,
               all_cores ? "" : ". It could not use all of the CPU's cores, "
               "so some of them are untested");
    }
    exit(0);
}
