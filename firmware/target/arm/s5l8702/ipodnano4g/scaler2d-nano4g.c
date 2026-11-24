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

/*
 * The S5L8720 scaler resizes images in memory with Catmull-Rom filters
 * and converts YUV to RGB using BT.601. The driver polls the interrupt
 * latch for completion.
 */

#include "config.h"
#include "system.h"
#include "kernel.h"
#include "s5l87xx.h"
#include "clocking-s5l8702.h"
#include "hw_scaler2d.h"

#define TIMEOUT_US      200000u
#define BUSY_POLL_US    2000u

static struct mutex scaler2d_mtx;
static bool scaler2d_ready, scaler2d_powered;

/* BT.601, rows R, G, B of columns Y, Cb, Cr (512 = 1.0): JFIF full range,
 * and 16..235 video range; then the inverse rows Y, Cb, Cr of R, G, B,
 * which iPod OS loads for an RGB source. */
static const int16_t yuv_to_rgb[2][9] = {
    { 512, 0, 718,  512, -176, -366,  512, 907, 0 },
    { 596, 0, 817,  596, -201, -416,  596, 1033, 0 },
};
static const int16_t rgb_to_yuv[2][9] = {
    { 153, 301, 58,  -86, -170, 256,  256, -214, -42 },
    { 131, 258, 50,  -76, -149, 225,  225, -188, -37 },
};

static int hw_format(enum scaler2d_format f)
{
    switch (f)
    {
        case SCALER2D_YUV420: return SCALER2D_FMT_YUV420;
        case SCALER2D_YUV422: return SCALER2D_FMT_YUV422;
        case SCALER2D_RGB565: return SCALER2D_FMT_RGB565;
        default:              return SCALER2D_FMT_RGB888;
    }
}

static bool is_yuv(enum scaler2d_format f)
{
    return f == SCALER2D_YUV420 || f == SCALER2D_YUV422;
}

static int pixel_bytes(enum scaler2d_format f)
{
    return f == SCALER2D_RGB565 ? 2 : f == SCALER2D_RGB888 ? 4 : 1;
}

static uint32_t physical(const void *p)
{
    uint32_t a = (uint32_t)p;
    if (a >= 0x48000000u && a < 0x4a000000u)
        a -= 0x40000000u;
    return a;
}

/* Catmull-Rom weight at x (16.16), in 16.16 */
static int32_t cubic(int32_t x)
{
    int64_t a = x < 0 ? -x : x;
    int64_t a2 = (a * a) >> 16, a3 = (a2 * a) >> 16;
    if (a < 0x10000)
        return (int32_t)((3 * a3 - 5 * a2) / 2 + 0x10000);
    if (a < 0x20000)
        return (int32_t)((-a3 + 5 * a2) / 2 - 4 * a + 0x20000);
    return 0;
}

static int32_t tent(int32_t x)
{
    int32_t a = x < 0 ? -x : x;
    return a < 0x10000 ? 0x10000 - a : 0;
}

/* Taps for output positions 'phase'/16 past tap n/2 - 1, summing to 128.
 * Shrinking by s widens the kernel by s; the 4-tap filter then uses a
 * tent, widened by 2 at most to stay within its taps. */
static void make_taps(int16_t *taps, int n, int phase, uint32_t ratio)
{
    int32_t w[8], sum = 0;
    int64_t s = ratio > 0x10000 ? ratio : 0x10000;
    if (n == 4 && s > 0x20000)
        s = 0x20000;
    int best = 0, total = 0;
    for (int j = 0; j < n; j++)
    {
        int32_t x = ((j - (n / 2 - 1)) << 16) - (phase << 12);
        int32_t xs = (int32_t)(((int64_t)x << 16) / s);
        w[j] = (n == 4 && s > 0x10000) ? tent(xs) : cubic(xs);
        sum += w[j];
    }
    for (int j = 0; j < n; j++)
    {
        int64_t t = (int64_t)w[j] * 128;
        taps[j] = (int16_t)((t + (t >= 0 ? sum / 2 : -sum / 2)) / sum);
        total += taps[j];
        if (taps[j] > taps[best])
            best = j;
    }
    taps[best] += 128 - total;
}

void scaler2d_filter(uint32_t hratio, uint32_t vratio,
                     int16_t h[16][8], int16_t v[16][4])
{
    for (int p = 0; p < 16; p++)
    {
        make_taps(h[p], 8, p, hratio);
        make_taps(v[p], 4, p, vratio);
    }
}

bool scaler2d_matrix(enum scaler2d_format src, enum scaler2d_format dst,
                     unsigned flags, int16_t m[9])
{
    if (!is_yuv(src) || is_yuv(dst))
        return false;
    for (int i = 0; i < 9; i++)
        m[i] = yuv_to_rgb[flags & SCALER2D_VIDEO_RANGE ? 1 : 0][i];
    return true;
}

/* Phases 0..8; the hardware mirrors them for 9..15 */
static void load_taps(unsigned off, int n, uint32_t ratio)
{
    for (int p = 0; p < 9; p++)
    {
        int16_t t[8];
        make_taps(t, n, p, ratio);
        for (int k = 0; k < n / 2; k++)
            SCALER2D_REG(off + (p * n / 2 + k) * 4) =
                (t[2 * k] & 0x3ff) << 16 | (t[2 * k + 1] & 0x3ff);
    }
}

/* iPod OS loads both banks with the same taps */
static void load_filters(uint32_t hratio, uint32_t vratio)
{
    static const unsigned bank[2] = { SCALER2D_BANK0, SCALER2D_BANK1 };
    for (int b = 0; b < 2; b++)
    {
        load_taps(bank[b], 8, hratio);
        load_taps(bank[b] + SCALER2D_VTAPS_OFF, 4, vratio);
    }
}

static void set_format(volatile uint32_t *reg, enum scaler2d_format f)
{
    *reg = (*reg & ~7u) | hw_format(f);
}

/* Bytes of a plane up to the end of the rectangle */
static uint32_t plane_size(int stride, int rows, int row_bytes)
{
    return (uint32_t)(rows - 1) * stride + row_bytes;
}

static void wait_idle(void)
{
    uint32_t start = USEC_TIMER;
    while (!(SCALER2D_STATUS & 1) && USEC_TIMER - start < TIMEOUT_US);
}

int scaler2d_scale(const struct scaler2d_surface *src,
                   const struct scaler2d_surface *dst, unsigned flags,
                   struct scaler2d_stats *stats)
{
    struct scaler2d_stats st;
    int sx = src->x, sy = src->y, sw = src->w, sh = src->h;
    int dbpp = pixel_bytes(dst->format), sbpp = pixel_bytes(src->format);
    int video = flags & SCALER2D_VIDEO_RANGE ? 1 : 0;
    uint32_t daddr, hratio, vratio, start;
    int result = SCALER2D_OK;

    /* Align the source rectangle to the chroma sampling grid. */
    if (src->format == SCALER2D_YUV420)
    {
        sx &= ~1; sy &= ~1; sw &= ~1; sh &= ~1;
    }
    else if (src->format == SCALER2D_YUV422)
    {
        sx &= ~1; sw &= ~1;
    }
    if (sw <= 0 || sh <= 0 || dst->w <= 0 || dst->h <= 0 ||
        is_yuv(dst->format))
        return SCALER2D_BAD_REQUEST;

    if (!scaler2d_ready)
    {
        int oldlevel = disable_irq_save();
        if (!scaler2d_ready)
        {
            mutex_init(&scaler2d_mtx);
            scaler2d_ready = true;
        }
        restore_irq(oldlevel);
    }
    mutex_lock(&scaler2d_mtx);
    start = USEC_TIMER;

    commit_dcache_range(src->addr, plane_size(src->stride, sy + sh,
                                              (sx + sw) * sbpp));
    if (is_yuv(src->format))
        commit_dcache_range(src->addr_c, plane_size(src->stride_c,
            src->format == SCALER2D_YUV420 ? (sy + sh) / 2 : sy + sh,
            sx + sw));
    daddr = (uint32_t)dst->addr + dst->y * dst->stride + dst->x * dbpp;
    commit_discard_dcache_range((void *)daddr,
                                plane_size(dst->stride, dst->h,
                                           dst->w * dbpp));

    clockgate_enable(CLOCKGATE_SCALER2D, true);
    if (!scaler2d_powered)
    {
        /* Clear any pending interrupt before the first job. */
        SCALER2D_IRQ_EN = 0;
        SCALER2D_IRQ_STAT |= 1;
        wait_idle();
        scaler2d_powered = true;
    }

    set_format(&SCALER2D_SRC_FMT, src->format);
    SCALER2D_SRC_ADDR0 = physical(src->addr);
    if (is_yuv(src->format))
    {
        SCALER2D_SRC_ADDR1 = physical(src->addr_c);
        SCALER2D_SRC_STRIDE = (src->stride_c & 0xfffe) << 16 |
                              (src->stride & 0xffff);
    }
    else
    {
        SCALER2D_SRC_ADDR1 = 0;
        SCALER2D_SRC_STRIDE = (src->stride / sbpp) & 0xffff;
    }
    SCALER2D_SRC_POS = sx << 16 | (sy & 0xffff);
    SCALER2D_SRC_SIZE = (sw & 0x1fff) << 16 | (sh & 0x1fff);

    set_format(&SCALER2D_DST_FMT, dst->format);
    SCALER2D_DST_ADDR0 = physical((void *)daddr);
    SCALER2D_DST_ADDR1 = 0;
    SCALER2D_DST_STRIDE = (dst->stride / dbpp) & 0xffff;
    SCALER2D_DST_SIZE = dst->w << 16 | (dst->h & 0x1ffff);

    hratio = ((uint32_t)sw << 16) / dst->w;
    vratio = ((uint32_t)sh << 16) / dst->h;
    SCALER2D_HRATIO = hratio;
    SCALER2D_VRATIO = vratio;
    load_filters(hratio, vratio);

    SCALER2D_CTRL = (SCALER2D_CTRL & ~(SCALER2D_CTRL_B8 | SCALER2D_CTRL_B9))
                  | (video ? SCALER2D_CTRL_B9 : 0);
    {
        const int16_t *m = is_yuv(src->format) ? yuv_to_rgb[video]
                                               : rgb_to_yuv[video];
        for (int i = 0; i < 9; i++)
            SCALER2D_CSC(i) = m[i] & 0xfff;
    }

    st.status_before = SCALER2D_STATUS;
    st.irq_before = SCALER2D_IRQ_STAT;
    SCALER2D_IRQ_STAT |= 1;
    SCALER2D_IRQ_EN = 1;        /* latch only: the VIC line stays masked */
    st.setup_us = USEC_TIMER - start;

    start = USEC_TIMER;
    SCALER2D_CTRL |= SCALER2D_CTRL_START;
    while (!(SCALER2D_IRQ_STAT & 1))
    {
        uint32_t t = USEC_TIMER - start;
        if (t >= TIMEOUT_US)
        {
            result = SCALER2D_TIMEOUT;
            break;
        }
        if (t >= BUSY_POLL_US)
            yield();
    }
    st.run_us = USEC_TIMER - start;
    st.status_after = SCALER2D_STATUS;
    st.irq_after = SCALER2D_IRQ_STAT;
    SCALER2D_IRQ_STAT |= 1;
    SCALER2D_IRQ_EN = 0;

    /* Wait for the scaler to become idle before gating its clock. */
    wait_idle();
    clockgate_enable(CLOCKGATE_SCALER2D, false);

    discard_dcache_range((void *)daddr, plane_size(dst->stride, dst->h,
                                                   dst->w * dbpp));
    mutex_unlock(&scaler2d_mtx);
    if (stats)
        *stats = st;
    return result;
}
