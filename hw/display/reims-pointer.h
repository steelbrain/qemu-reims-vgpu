/*
 * Reims host-window pointer boundaries.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_DISPLAY_REIMS_POINTER_H
#define HW_DISPLAY_REIMS_POINTER_H

/*
 * QEMU scales [0, width] to the tablet's full range. An outer right edge
 * needs the endpoint; interior heads stop one pixel short to avoid wrapping.
 */
static inline uint16_t reims_pointer_x(uint16_t x, uint16_t width,
                                       uint32_t head, uint32_t right_edge_head)
{
    width = MAX(width, 1);
    x = MIN(x, width - 1);
    return width > 1 && x == width - 1 && head == right_edge_head ? width : x;
}

#endif
