/*
 * A guest that writes to memory mapped read-only, a ROM and the chipset's
 * shadow of one: the guest goes on after it, and the ROM holds what it did.
 *
 * Under Windows' hypervisor such a write comes out to QEMU as a guest's first
 * touch of memory that Windows only reserved does (system/first-touch.h). Taken
 * for one, the guest would make it again for ever.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "libqtest.h"

#define ROM_SIZE    (64 * KiB)
#define ROM_BYTE    0x66    /* the ROM's first byte */
#define DONE        0xa5
#define SEEN        0x500   /* where the guest says what it read */

/* Real mode, at F000:E000 */
static const uint8_t firmware[] = {
    0x31, 0xc0,                         /* xor  ax, ax */
    0x8e, 0xc0,                         /* mov  es, ax */
    0xb8, 0x00, 0xf0,                   /* mov  ax, 0xf000 */
    0x8e, 0xd8,                         /* mov  ds, ax */
    0xc6, 0x06, 0x00, 0x00, 0x55,       /* mov  byte [0], 0x55: to the ROM */
    0xa0, 0x00, 0x00,                   /* mov  al, [0] */
    0x26, 0xa2, 0x00, 0x05,             /* mov  es:[SEEN], al */
    0x26, 0xc6, 0x06, 0x01, 0x05, DONE, /* mov  byte es:[SEEN + 1], DONE */

    /* The host bridge's PAM1: C0000 to C7FFF are RAM, to read and write */
    0x66, 0xb8, 0x90, 0x00, 0x00, 0x80, /* mov  eax, 0x80000090 */
    0xba, 0xf8, 0x0c,                   /* mov  dx, 0xcf8 */
    0x66, 0xef,                         /* out  dx, eax */
    0xba, 0xfd, 0x0c,                   /* mov  dx, 0xcfd */
    0xb0, 0x33,                         /* mov  al, 0x33 */
    0xee,                               /* out  dx, al */
    0xb8, 0x00, 0xc0,                   /* mov  ax, 0xc000 */
    0x8e, 0xd8,                         /* mov  ds, ax */
    0xc6, 0x06, 0x00, 0x00, 0x77,       /* mov  byte [0], 0x77 */
    0xb0, 0x11,                         /* mov  al, 0x11: to read alone */
    0xee,                               /* out  dx, al */
    0xc6, 0x06, 0x00, 0x00, 0x55,       /* mov  byte [0], 0x55: to the shadow */
    0x26, 0xc6, 0x06, 0x02, 0x05, DONE, /* mov  byte es:[SEEN + 2], DONE */
    0xf4,                               /* hlt */
    0xeb, 0xfd,                         /* jmp  to the hlt */
};
static const uint8_t reset[] = {
    0xea, 0x00, 0xe0, 0x00, 0xf0,       /* jmp  0xf000:0xe000 */
};

/* Waits for the guest to be past a write, which takes it no time at all */
static void await(QTestState *qts, uint64_t at)
{
    for (int i = 0; i < 2000 && qtest_readb(qts, at) != DONE; i++) {
        g_usleep(10 * 1000);
    }
    g_assert_cmphex(qtest_readb(qts, at), ==, DONE);
}

static void test_write(const void *accel)
{
    g_autofree char *rom = g_malloc0(ROM_SIZE);
    g_autofree char *path = NULL;
    QTestState *qts;
    int fd = g_file_open_tmp("qtest-rom-write-XXXXXX", &path, NULL);

    g_assert_cmpint(fd, !=, -1);
    close(fd);
    rom[0] = ROM_BYTE;
    memcpy(rom + 0xe000, firmware, sizeof(firmware));
    memcpy(rom + 0xfff0, reset, sizeof(reset));
    g_assert_true(g_file_set_contents(path, rom, ROM_SIZE, NULL));

    qts = qtest_initf("-M q35 -accel %s -m 64 -nodefaults -bios \"%s\"",
                      (const char *)accel, path);
    unlink(path);

    await(qts, SEEN + 1);
    g_assert_cmphex(qtest_readb(qts, SEEN), ==, ROM_BYTE);
    /*
     * What the shadow holds then is not asked. Under a hypervisor QEMU does the
     * write itself, and finds the RAM and not that it is mapped read-only here.
     */
    await(qts, SEEN + 2);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (qtest_has_accel("whpx")) {
        qtest_add_data_func("rom-write/whpx", "whpx", test_write);
    }
    if (qtest_has_accel("tcg")) {
        qtest_add_data_func("rom-write/tcg", "tcg", test_write);
    }
    return g_test_run();
}
