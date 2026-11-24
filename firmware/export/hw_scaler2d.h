/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2026 Viktor Krapivin
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This software is distributed on an "AS IS" basis, WITHOUT WARRANTY OF ANY
 * KIND, either express or implied.
 *
 ****************************************************************************/
#ifndef HW_SCALER2D_H
#define HW_SCALER2D_H
#include <stdbool.h>
#include <stdint.h>

/* Pixel formats. YUV formats are a luma plane plus one plane of
 * interleaved Cb, Cr bytes (Cb first); RGB565 is native-endian 16-bit,
 * RGB888 one 32-bit word per pixel. */
enum scaler2d_format {
    SCALER2D_YUV420,            /* chroma subsampled 2x2 */
    SCALER2D_YUV422,            /* chroma subsampled 2x1 */
    SCALER2D_RGB565,
    SCALER2D_RGB888,
};

enum scaler2d_result {
    SCALER2D_OK = 0,
    SCALER2D_BAD_REQUEST = -1,  /* zero size, YUV destination */
    SCALER2D_TIMEOUT = -2,
};

/* Flags */
#define SCALER2D_VIDEO_RANGE    (1 << 0)    /* BT.601 16..235 instead of
                                             * full-range conversion */

/* One rectangle of a surface. 'stride' is in bytes; 'addr_c' and
 * 'stride_c' name the chroma plane of a YUV surface. Buffers are in SDRAM
 * (cached or uncached alias). */
struct scaler2d_surface {
    void *addr, *addr_c;
    int stride, stride_c;
    enum scaler2d_format format;
    int x, y, w, h;
};

struct scaler2d_stats {
    uint32_t setup_us, run_us;
    uint32_t status_before, status_after, irq_before, irq_after;
};

/* Scales and converts src into dst and waits for completion. Source and
 * destination must not overlap. Ratios from 1/16 to 4 per axis are the
 * range the iPod OS uses. 'stats' may be NULL. */
int scaler2d_scale(const struct scaler2d_surface *src,
                   const struct scaler2d_surface *dst, unsigned flags,
                   struct scaler2d_stats *stats);

/* The filter taps scaler2d_scale loads for a src/dst ratio in 16.16, for
 * a software reference: 'h' 8 taps and 'v' 4 taps for each of 16 phases
 * (1/16 pixel steps). */
void scaler2d_filter(uint32_t hratio, uint32_t vratio,
                     int16_t h[16][8], int16_t v[16][4]);

/* The colour matrix scaler2d_scale loads for a conversion, 512 = 1.0;
 * false when the source is RGB and the destination RGB. */
bool scaler2d_matrix(enum scaler2d_format src, enum scaler2d_format dst,
                     unsigned flags, int16_t m[9]);

#endif /* HW_SCALER2D_H */
