/*
 * reims-graphics-pci: where a window's pointer goes on the guest's tablet.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_DISPLAY_REIMS_POINTER_H
#define HW_DISPLAY_REIMS_POINTER_H

/*
 * The value the device gives QEMU's input layer, which scales [0, @size]
 * over the tablet's range, for the pointer at pixel @at of a display @size
 * pixels along one axis: each pixel as itself, one past the last held at
 * the last, and the last as @size, the tablet's maximum.
 *
 * A macOS guest scales the tablet's range back over the display its cursor
 * is on, and the last pixel sent as itself left the cursor short of it: at
 * x 2014.92 and y 1258.94 of a display of 2016 x 1260 pixels (x86-64 macOS
 * 26.7.2), and at 1007.43 of 1008 points across (arm64 macOS 26 at 2x), so
 * never in its last column or row. The maximum puts it at 2015.98 and
 * 1259.98, in the last pixel and still on its display, with a display of
 * the guest's placed beside it too.
 */
static inline uint16_t reims_pointer_axis(uint16_t at, uint16_t size)
{
    if (size <= 1) {
        return 0;
    }
    return at >= size - 1 ? size : at;
}

#endif
