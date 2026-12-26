/*
 * QEMU's VNC display and the frame its console shows, as QEMU quits.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <glib/gstdio.h>
#include "qemu/config-file.h"
#include "qemu/datadir.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/option.h"
#include "qapi/error.h"
#include "ui/console.h"

static void frame_freed(pixman_image_t *image, void *data)
{
    bool *freed = data;

    *freed = true;
}

/* A frame of a graphics device's, which waits for it to come back. */
static DisplaySurface *device_frame(int width, int height, bool *freed)
{
    pixman_image_t *image = pixman_image_create_bits(PIXMAN_x8r8g8b8, width,
                                                     height, NULL, 0);
    DisplaySurface *surface = qemu_create_displaysurface_pixman(image);

    pixman_image_set_destroy_function(image, frame_freed, freed);
    pixman_image_unref(image);
    return surface;
}

/*
 * QEMU frees its displays before its devices. The VNC display kept the frame
 * it had last been shown, and the graphics device then waited for it.
 */
static void test_frame_goes(void)
{
    static const GraphicHwOps no_ops;
    QemuConsole *con = qemu_graphic_console_create(NULL, 0, &no_ops, NULL);
    bool first = false, second = false;

    qemu_console_set_surface(con, device_frame(640, 480, &first));
    vnc_parse("none");
    g_assert_cmpint(qemu_opts_foreach(qemu_find_opts("vnc"), vnc_init_func,
                                      NULL, &error_abort), ==, 0);

    /* The guest's next frame, a page flip; the display lets the first go. */
    qemu_console_set_surface(con, device_frame(640, 480, &second));
    g_assert_true(first);
    g_assert_false(second);

    vnc_cleanup();
    g_assert_false(second);
    qemu_console_set_surface(con, NULL);
    g_assert_true(second);
}

int main(int argc, char **argv)
{
    /* A keymap for the display to read, which names no key. */
    g_autofree char *dir = g_dir_make_tmp("test-vnc-display-XXXXXX", NULL);
    g_autofree char *keymaps = g_build_filename(dir, "keymaps", NULL);
    g_autofree char *keymap = g_build_filename(keymaps, "en-us", NULL);
    int ret;

    g_test_init(&argc, &argv, NULL);
    g_assert_cmpint(g_mkdir(keymaps, 0700), ==, 0);
    g_assert_true(g_file_set_contents(keymap, "", -1, NULL));
    qemu_add_data_dir(g_strdup(dir));
    module_call_init(MODULE_INIT_QOM);
    module_call_init(MODULE_INIT_OPTS);
    qemu_init_main_loop(&error_abort);
    g_test_add_func("/vnc-display/frame-goes", test_frame_goes);
    ret = g_test_run();
    g_unlink(keymap);
    g_rmdir(keymaps);
    g_rmdir(dir);
    return ret;
}
