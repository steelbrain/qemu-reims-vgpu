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

/*
 * Exclude corners and all drags: relative pressure is only for a
 * pointer over the bottom edge. A tiny window has no non-corner bottom edge.
 */
static inline bool reims_pointer_bottom(uint16_t x, uint16_t y,
                                        uint16_t width, uint16_t height,
                                        uint32_t buttons)
{
    return !buttons && width > 32 && height > 1 && y >= height - 1 &&
           x >= 16 && x < width - 16;
}
#endif
