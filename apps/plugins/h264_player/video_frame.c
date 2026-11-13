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
#include <string.h>
#include "config.h"
#include "video_frame.h"

int video_frame_acquire(const struct hw_video_decoder_api *api,
                        const struct hw_video_decoder *decoder,
                        struct hw_video_frame *frame, int native)
{
    if (native && api->get_native_frame)
        return api->get_native_frame(decoder, frame);
    api->get_frame(decoder, &frame->plane[0], &frame->plane[1],
                    &frame->plane[2], &frame->width, &frame->height,
                    &frame->stride[0]);
    frame->stride[1] = frame->stride[2] = frame->stride[0] / 2;
    frame->format = HW_VIDEO_I420;
    return 0;
}

#ifndef HAVE_HW_VIDEO_DISPLAY
int video_frame_scale(const struct hw_video_frame *f, uint8_t *out,
                      int width, int height, int aspect_w, int aspect_h)
{
    int dw = width, dh, x, y, row, col;
    uint32_t sx, sy, dx, dy;
    if (!f) return -1;
    int interleaved = f->format != HW_VIDEO_I420;
    int swap = f->format == HW_VIDEO_NV21;
    uint8_t *u, *v;

    if (!out || width < 2 || height < 2 || (width | height) & 1 ||
        f->width < 2 || f->height < 2 || (f->width | f->height) & 1 ||
        f->width > 4096 || f->height > 4096 || width > 4096 || height > 4096 ||
        !f->plane[0] || !f->plane[1] || f->stride[0] < f->width ||
        f->stride[1] < f->width / (interleaved ? 1 : 2) ||
        (!interleaved && (!f->plane[2] || f->stride[2] < f->width / 2)) ||
        f->format > HW_VIDEO_NV21)
        return -1;
    if (aspect_w <= 0 || aspect_h <= 0)
    {
        aspect_w = f->width;
        aspect_h = f->height;
    }
    dh = aspect_h * width / aspect_w;
    if (dh > height)
    {
        dh = height;
        dw = aspect_w * height / aspect_h;
    }
    dw &= ~1;
    dh &= ~1;
    if (!dw || !dh)
        return -1;
    x = ((width - dw) / 2) & ~1;
    y = ((height - dh) / 2) & ~1;
    u = out + width * height;
    v = u + width * height / 4;
    /* Fill only the letterbox. Image pixels are all written below. */
    for (row = 0; row < height; row++)
    {
        int left = row < y || row >= y + dh ? width : x;
        for (col = 0; col < left; col++) out[row * width + col] = 16;
        for (col = x + dw; col < width; col++) out[row * width + col] = 16;
    }
    for (row = 0; row < height / 2; row++)
    {
        int left = row < y / 2 || row >= (y + dh) / 2 ? width / 2 : x / 2;
        for (col = 0; col < left; col++)
            u[row * (width / 2) + col] = v[row * (width / 2) + col] = 128;
        for (col = (x + dw) / 2; col < width / 2; col++)
            u[row * (width / 2) + col] = v[row * (width / 2) + col] = 128;
    }
    dx = ((uint32_t)f->width << 16) / dw;
    dy = ((uint32_t)f->height << 16) / dh;
    /* Native size and integer reductions need no per-pixel fixed-point
     * coordinates. Read only the chroma samples used by the output. */
    if (!(dx & 0xffff))
    {
        int step = dx >> 16;
        for (row = 0, sy = 0; row < dh; row++, sy += dy)
        {
            const uint8_t *src = f->plane[0] + (sy >> 16) * f->stride[0];
            uint8_t *dst = out + (y + row) * width + x;
            if (step == 1)
                memcpy(dst, src, dw);
            else
                for (col = 0; col < dw; col++, src += step)
                    dst[col] = *src;
        }
        for (row = 0, sy = 0; row < dh / 2; row++, sy += dy)
        {
            const uint8_t *su = f->plane[1] + (sy >> 16) * f->stride[1];
            const uint8_t *sv = interleaved ? su :
                f->plane[2] + (sy >> 16) * f->stride[2];
            int base = (y / 2 + row) * (width / 2) + x / 2;
            if (interleaved)
                for (col = 0; col < dw / 2; col++, su += step * 2)
                {
                    u[base + col] = su[swap];
                    v[base + col] = su[!swap];
                }
            else
                for (col = 0; col < dw / 2; col++, su += step, sv += step)
                {
                    u[base + col] = *su;
                    v[base + col] = *sv;
                }
        }
        return 0;
    }
    for (row = 0, sy = 0; row < dh; row++, sy += dy)
    {
        const uint8_t *src = f->plane[0] + (sy >> 16) * f->stride[0];
        uint8_t *dst = out + (y + row) * width + x;
        for (col = 0, sx = 0; col < dw; col++, sx += dx)
            dst[col] = src[sx >> 16];
    }
    /* Split only samples that survive scaling, sharing chroma coordinates. */
    for (row = 0, sy = 0; row < dh / 2; row++, sy += dy)
    {
        const uint8_t *su = f->plane[1] + (sy >> 16) * f->stride[1];
        const uint8_t *sv = interleaved ? su :
            f->plane[2] + (sy >> 16) * f->stride[2];
        int base = (y / 2 + row) * (width / 2) + x / 2;
        if (interleaved)
            for (col = 0, sx = 0; col < dw / 2; col++, sx += dx)
            {
                int at = (sx >> 16) * 2;
                u[base + col] = su[at + swap];
                v[base + col] = su[at + !swap];
            }
        else
            for (col = 0, sx = 0; col < dw / 2; col++, sx += dx)
            {
                u[base + col] = su[sx >> 16];
                v[base + col] = sv[sx >> 16];
            }
    }
    return 0;
}
#endif
