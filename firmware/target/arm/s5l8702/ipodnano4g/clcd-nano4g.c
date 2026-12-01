/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * S5L8720 CLCD video presentation (iPod Nano 4G)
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
 * The S5L8720 CLCD reads a YCbCr 4:2:0 picture (NV12) from memory, scales
 * and converts it and streams it to the panel through the LCD interface
 * (LCD-IF), which the CPU and the LCD DMA otherwise drive. A transfer of
 * a full panel takes 13.8 ms; the CPU path converts and sends one in about
 * 50 ms. The register programming follows what Apple's firmware does; no
 * vendor colour table or filter data is used.
 *
 * The CLCD is set up and enabled once and stays enabled between frames;
 * each frame only changes its video window registers. For each frame the
 * LCD-IF is taken from the LCD driver, switched to the CLCD, the panel
 * window is set and the transfer is kicked. The LCD driver gets the
 * interface back once the transfer has ended, before its next user.
 *
 * As in Apple's firmware, two planes are composed: the video window,
 * which scales the whole picture into the requested rectangle of the
 * screen, and RGB window 0, a full-screen ARGB8888 surface above it. That
 * surface is transparent over the picture, opaque black over the bars
 * around it and carries the optional overlay strip.
 *
 * The video window shows pictures up to 1024x576 correctly; with larger
 * ones it scans only part of the picture. Those are scaled and converted
 * by the 2-D scaler into the picture rectangle of the RGB surface instead,
 * which is then shown opaque with the video window off.
 */

#include "config.h"
#include "system.h"
#include "kernel.h"
#include "s5l87xx.h"
#include "clocking-s5l8702.h"
#include "lcd-s5l8702.h"
#include "hw_video_display.h"
#include "hw_scaler2d.h"

#define CLCD(off)           (*(volatile uint32_t *)(0x38900000u + (off)))
#define LCDIF(off)          (*(volatile uint32_t *)(0x38300000u + (off)))
#define PAD(n)              (*(volatile uint32_t *)(0x3d700080u + 4u * (n)))
#define FRAME_TIMEOUT_US    250000u
/* The largest picture the video window reads correctly */
#define PLANE_MAX_W         1024
#define PLANE_MAX_H         576

/* The landscape screen */
#define SCREEN_W            LCD_HEIGHT
#define SCREEN_H            LCD_WIDTH

struct clcd_transfer
{
    bool pending, done, enabled, flip;
    int result;
    uint32_t submitted, saved_mode, mux, size, timing, kick;
    uint32_t pads[8];
    const uint16_t *overlay;                /* NULL: none */
    int overlay_y, overlay_h;
};

/* The picture rectangle and the strip rows the RGB surface was drawn for */
struct surface_layout
{
    int x, y, w, h, osd_y, osd_h;
    bool scaled;
};

static bool physical_plane(const uint8_t *ptr, unsigned stride,
                           unsigned rows, unsigned width, uint32_t *physical)
{
    uintptr_t p = (uintptr_t)ptr;
    /* SDRAM through its cached or uncached alias only. Apple's firmware
     * hands the CLCD planes whose second-line addresses (plane + stride)
     * are only 16-byte aligned, as for a 720-pixel picture. */
    if (p >= 0x48000000u && p < 0x4a000000u)
        p -= 0x40000000u;
    if ((p & 15) || p < 0x08000000u || p >= 0x0a000000u)
        return false;
    uint32_t size = (rows - 1) * stride + width;
    if (size > 0x0a000000u - p)
        return false;
    *physical = p;
    return true;
}

/* Two centre taps with unit gain 128, linear interpolation over nine
 * half-phase samples that the scaler mirrors. */
static void linear_filter(unsigned base, unsigned taps)
{
    for (unsigned phase = 0; phase < 9; phase++)
    for (unsigned pair = 0; pair < taps / 2; pair++)
    {
        uint32_t value = 0;
        for (unsigned half = 0; half < 2; half++)
        {
            unsigned tap = pair * 2 + half;
            unsigned weight = tap == taps / 2 - 1 ? 128 - phase * 8 :
                              tap == taps / 2 ? phase * 8 : 0;
            value |= weight << ((1 - half) * 16); /* even tap high */
        }
        CLCD(base + (phase * (taps / 2) + pair) * 4) = value;
    }
}

/* State of the transfer in flight, owned under lcd_mutex while pending. */
static struct clcd_transfer clcd;

/* Hand the LCD-IF back to the CPU. The CLCD itself stays enabled and
 * configured between frames, as in Apple's firmware: switching it off and on
 * again around each frame left every frame after the first one dark. Only a
 * transfer that did not finish is stopped, by disabling and gating the CLCD;
 * the next frame then enables it again. */
static void clcd_restore(bool stuck)
{
    LCDIF(0x70) = 0;
    if (stuck)
    {
        CLCD(4) = 0;
        CLCD(0) = 0x80;
        clockgate_enable(CLOCKGATE_CLCD, false);
        lcd_video_delay();
        clockgate_enable(CLOCKGATE_CLCD, true);
        clcd.enabled = false;
    }
    lcd_video_delay();
    for (unsigned i = 0; i < 8; i++)
        PAD(i) = clcd.pads[i];
    LCDIF(0x80) = clcd.kick;
    LCDIF(0x74) = clcd.size;
    LCDIF(0x78) = clcd.timing;
    LCDIF(0x70) = clcd.mux;
}

/* Output path and enhancer setup, then the enable bit last, as Apple's
 * firmware does. Done once; frames only change the window registers. */
static void clcd_enable(void)
{
    /* The two LCD-IF words Apple's firmware writes after LCD_CON (+0x88,
     * then +0x7c), in disk mode and the OS alike; CPU and DMA pixels are
     * sent with them set. Without them every CLCD stream slipped one pixel
     * every two panel rows. */
    LCDIF(0x88) = 0x01000000;
    LCDIF(0x7c) = 0x00000201;
    CLCD(0) |= 0x80;
    CLCD(0x300) = (CLCD(0x300) & 0xccccfffeu) | 0x81110001u;
    CLCD(0x304) = 0x00080808;
    /* Direct colour path: no colour table or enhancement selection. */
    CLCD(0x400) &= ~7u;
    CLCD(0x1b10) = 0x10080;
    CLCD(0x1b14) = CLCD(0x1b1c) = 2;
    CLCD(0x1b18) = 0;
    CLCD(0x1b20) = 0x10110;
    CLCD(0x1b24) = 0x00ef013f;
    /* Keep the content-adaptive enhancer stopped, with its fade bit 1
     * clear as Apple's firmware has it while video plays (bit 5 set). With
     * the fade set (Apple's state without video) the video came out mixed
     * towards white. */
    CLCD(0x1b30) = (CLCD(0x1b30) & ~3u) | 0x20;
    CLCD(0x1b38) = (CLCD(0x1b38) & ~0x1ffu) | 0x80;
    CLCD(0x1b3c) = (CLCD(0x1b3c) & ~0xfu) | 10;
    CLCD(0) |= 1;
    /* Video window control as Apple's firmware sets it once after the
     * enable: 0x114 cleared below the reserved bits and 0x118 written whole
     * (rotation and mirror in bits 1:0, the rest zero). Frames then change
     * only bits 1:0. */
    CLCD(0x114) &= 0xf000f000u;
    CLCD(0x118) = 3;
    clcd.enabled = true;
}

/* Runs under lcd_mutex: wait for the panel transfer, then restore. */
static void clcd_complete(void)
{
    long until = current_tick + HZ / 4 + 1;
    clcd.result = HW_VIDEO_DISPLAY_TIMEOUT;
    do
    {
        if (!(LCDIF(0x8c) & 3))
        {
            clcd.result = HW_VIDEO_DISPLAY_OK;
            break;
        }
        yield();
    } while ((uint32_t)(USEC_TIMER - clcd.submitted) < FRAME_TIMEOUT_US &&
             !TIME_AFTER(current_tick, until));
    clcd_restore(clcd.result != HW_VIDEO_DISPLAY_OK);
    if (lcd_video_restore(clcd.saved_mode) < 0)
        clcd.result = HW_VIDEO_DISPLAY_LCD_ERROR;
    clcd.pending = false;
    clcd.done = true;
}

/* Report each completed transfer once, whoever completed it. */
static int clcd_finish(void)
{
    lcd_video_finish();
    if (!clcd.done)
        return HW_VIDEO_DISPLAY_OK;
    clcd.done = false;
    return clcd.result;
}

/* RGB window 0: a full-screen landscape ARGB8888 surface (0xAARRGGBB words,
 * per-pixel alpha) above the video window, as Apple's firmware keeps its UI
 * window during movie playback. Alpha 0 shows the picture; the bars around
 * the picture rectangle are opaque black, so no screen pixel depends on
 * what the CLCD puts where no plane is opaque, and the macroblock padding
 * the video window scans past the rectangle stays hidden. */
#define ARGB_BLACK          0xff000000u
static uint32_t clcd_surface[SCREEN_H * SCREEN_W]
    __attribute__((aligned(1024)));
static struct surface_layout surface;

/* Bars and the picture rectangle, redrawn only when they, the strip's
 * rows or the path of the picture change; then, for every frame, the
 * picture if it is scaled and the strip over it, converted from RGB565. */
static int draw_surface(const struct hw_video_frame *f, bool scaled,
                        int x, int y, int w, int h)
{
    int osd_y = clcd.overlay ? clcd.overlay_y : 0;
    int osd_h = clcd.overlay ? clcd.overlay_h : 0;
    if (surface.x != x || surface.y != y || surface.w != w ||
        surface.h != h || surface.osd_y != osd_y || surface.osd_h != osd_h ||
        surface.scaled != scaled)
    {
        for (int r = 0; r < SCREEN_H; r++)
        {
            uint32_t *line = clcd_surface + r * SCREEN_W;
            bool bar = r < y || r >= y + h;
            for (int col = 0; col < SCREEN_W; col++)
                line[col] = bar || col < x || col >= x + w ? ARGB_BLACK : 0;
        }
        surface.x = x, surface.y = y, surface.w = w, surface.h = h;
        surface.osd_y = osd_y, surface.osd_h = osd_h;
        surface.scaled = scaled;
    }
    if (scaled)
    {
        /* The visible picture into the rectangle, BT.601 video range as
         * the video window converts it, one 0x00RRGGBB word per pixel. */
        struct scaler2d_surface src =
        {
            .addr = (void *)f->plane[0], .addr_c = (void *)f->plane[1],
            .stride = f->stride[0], .stride_c = f->stride[1],
            .format = SCALER2D_YUV420, .w = f->width, .h = f->height,
        };
        struct scaler2d_surface dst =
        {
            .addr = clcd_surface, .stride = SCREEN_W * 4,
            .format = SCALER2D_RGB888, .x = x, .y = y, .w = w, .h = h,
        };
        if (scaler2d_scale(&src, &dst, SCALER2D_VIDEO_RANGE, NULL) < 0)
            return HW_VIDEO_DISPLAY_TIMEOUT;
    }
    for (int r = 0; r < osd_h; r++)
    {
        const uint16_t *in = clcd.overlay + r * SCREEN_W;
        uint32_t *out = clcd_surface + (osd_y + r) * SCREEN_W;
        for (int col = 0; col < SCREEN_W; col++)
        {
            unsigned p = in[col];
            unsigned r5 = p >> 11, g6 = (p >> 5) & 63, b5 = p & 31;
            out[col] = ARGB_BLACK | (r5 << 3 | r5 >> 2) << 16 |
                       (g6 << 2 | g6 >> 4) << 8 | (b5 << 3 | b5 >> 2);
        }
    }
    return HW_VIDEO_DISPLAY_OK;
}

/* Start transfers at the panel's tearing-effect edge, as Apple's firmware
 * does from its GPIO interrupt: the panel output (V-blank only) on port 1
 * pin 6 rises when the panel starts a new scan, and a 13.8 ms transfer
 * started there stays ahead of the scan, so no tear line runs through a
 * moving picture. Busy-polled, bounded to one refresh per phase; if the line
 * never toggles the wait is given up for good. */
#define TE_HIGH()       (PDAT(1) & (1u << 6))
#define TE_TIMEOUT_US   20000u
static bool te_broken;

static void wait_te_edge(void)
{
    if (te_broken)
        return;
    uint32_t start = USEC_TIMER;
    while (TE_HIGH())
        if ((uint32_t)(USEC_TIMER - start) >= TE_TIMEOUT_US)
            goto broken;
    start = USEC_TIMER;
    while (!TE_HIGH())
        if ((uint32_t)(USEC_TIMER - start) >= TE_TIMEOUT_US)
            goto broken;
    return;
broken:
    te_broken = true;
}

static int clcd_present(const struct hw_video_frame *f,
                        int x, int y, int w, int h)
{
    uint32_t start = USEC_TIMER, addr_y, addr_c = 0, addr_ui = 0, status;
    /* The previous frame owns the panel until busy clears; do not wait.
     * A stuck transfer falls through to the bounded completion below. */
    if (clcd.pending && (LCDIF(0x8c) & 3) &&
        (uint32_t)(start - clcd.submitted) < FRAME_TIMEOUT_US)
        return HW_VIDEO_DISPLAY_BUSY;
    if (!f || f->format != HW_VIDEO_NV12 ||
        f->width < 16 || f->height < 16 ||
        f->width > 1920 || f->height > 1088 ||
        x < 0 || y < 0 || w < 2 || h < 2 || w > SCREEN_W || h > SCREEN_H ||
        x > SCREEN_W - w || y > SCREEN_H - h ||
        ((x | y | w | h | f->width | f->height) & 1) ||
        f->stride[0] < f->width || f->stride[0] > 8191 ||
        (f->stride[0] & 15) || f->stride[1] != f->stride[0] ||
        f->width > w * 8 || f->height > h * 8)
    {
        clcd_finish();
        return HW_VIDEO_DISPLAY_UNSUPPORTED;
    }
    /* The scaler shrinks by 4 at most. */
    bool scaled = f->width > PLANE_MAX_W || f->height > PLANE_MAX_H;
    if (scaled && (f->width > w * 4 || f->height > h * 4))
    {
        clcd_finish();
        return HW_VIDEO_DISPLAY_UNSUPPORTED;
    }

    /* Apple's player mode: the whole picture, never cropped, scaled into
     * the rectangle (the caller fits it to the screen with the display
     * aspect, so both ratios are equal unless the pixels are not square)
     * and surrounded by bars. Apple's decoders hand the CLCD whole
     * macroblocks; the padding the decoder keeps after the visible picture
     * is scanned too where it stays on the screen, under the opaque bars of
     * the RGB surface, else only the visible picture. */
    uint32_t ratio_w = ((uint32_t)f->width << 16) / w;
    uint32_t ratio_h = ((uint32_t)f->height << 16) / h;
    int src_w = (f->width + 15) & ~15, src_h = (f->height + 15) & ~15;
    int out_w = (int)(((uint32_t)src_w << 16) / ratio_w);
    int out_h = (int)(((uint32_t)src_h << 16) / ratio_h);
    if (scaled || src_w > f->stride[0] || out_w > SCREEN_W - x)
        src_w = f->width, out_w = w;
    if (scaled || out_h > SCREEN_H - y)
        src_h = f->height, out_h = h;
    if (!physical_plane(f->plane[0], f->stride[0], src_h, src_w, &addr_y) ||
        !physical_plane(f->plane[1], f->stride[1], src_h / 2, src_w,
                        &addr_c))
    {
        clcd_finish();
        return HW_VIDEO_DISPLAY_UNSUPPORTED;
    }

    /* Begin completes and restores any earlier transfer first. */
    uint32_t saved_mode;
    if (lcd_video_begin(&saved_mode) < 0)
        return HW_VIDEO_DISPLAY_LCD_ERROR;
    if (clcd.done)
    {
        clcd.done = false;
        if (clcd.result < 0)
        {
            /* Report the earlier frame's failure instead of starting
             * another. */
            lcd_video_end(saved_mode);
            return clcd.result;
        }
    }
    int result = HW_VIDEO_DISPLAY_BUSY;
    clcd.saved_mode = saved_mode;
    clcd.mux = LCDIF(0x70), clcd.size = LCDIF(0x74);
    clcd.timing = LCDIF(0x78), clcd.kick = LCDIF(0x80);
    if (clcd.mux || clcd.kick || (LCDIF(0x8c) & 3))
        goto unlock;

    /* Ungated on first use and left running; a gated CLCD is set up
     * again. */
    if (PWRCON(3) & (1u << (CLOCKGATE_CLCD - 96)))
    {
        clockgate_enable(CLOCKGATE_CLCD, true);
        lcd_video_delay();
        clcd.enabled = false;
    }
    for (unsigned i = 0; i < 8; i++)
    {
        clcd.pads[i] = PAD(i);
        unsigned field = i >= 1 && i <= 3 ? 2 : i == 4 ? 1 : 0;
        PAD(i) = (clcd.pads[i] & ~0x00300000u) | field << 20;
    }

    if (!clcd.enabled)
        clcd_enable();
    result = draw_surface(f, scaled, x, y, w, h);
    if (result < 0)
    {
        clcd_restore(false);
        goto unlock;
    }
    result = HW_VIDEO_DISPLAY_BUSY;
    physical_plane((const uint8_t *)clcd_surface, SCREEN_W * 4, SCREEN_H,
                   SCREEN_W * 4, &addr_ui);
    /* Written on every commit by Apple's firmware, apparently the order of
     * the three planes (RGB windows 0/1 and video) */
    CLCD(0x10) = 0x231;
    CLCD(0x64) = CLCD(0x68) = CLCD(0x6c) = 0;

    /* Keep the bits Apple's firmware keeps. */
    CLCD(0x14) = (CLCD(0x14) & 0xfffeff00u) | 255;
    CLCD(0x114) &= 0xf000f000u;
    /* Value 1, Apple's rotation 3 (by 90 degrees, no mirror), shows the
     * picture as lcd_blit_yuv() does; value 3, Apple's rotation 1 (by 90
     * degrees and mirrored), on the other landscape side. */
    CLCD(0x118) = (CLCD(0x118) & ~3u) | (clcd.flip ? 3 : 1);
    CLCD(0x11c) = addr_y;
    CLCD(0x120) = addr_c;
    CLCD(0x124) = addr_y + f->stride[0];
    CLCD(0x128) = addr_c + f->stride[1];
    /* The source is given in its own coordinates; the destination offset
     * and size, the ratios and the enhancer's video rectangle in those of
     * the portrait panel (x across its 240 columns, high halfword), into
     * which the rotation turns the landscape rectangle the way Apple's
     * firmware places its windows. The picture's first row and column stay
     * at (x, y) of the landscape screen; the scanned padding runs on to
     * its right and bottom. */
    int panel_x = clcd.flip ? y : SCREEN_H - out_h - y;
    int panel_y = clcd.flip ? SCREEN_W - out_w - x : x;
    CLCD(0x130) = 0;
    CLCD(0x134) = src_w << 16 | src_h;
    CLCD(0x138) = panel_x << 16 | panel_y;
    CLCD(0x13c) = (out_h & 0xfff) << 16 | (out_w & 0xfff);
    CLCD(0x2c0) = ratio_h & 0xfffff;
    CLCD(0x2c4) = ratio_w & 0xfffff;
    CLCD(0x1b78) = 0;
    CLCD(0x1b7c) = 0x00ef013f;
    CLCD(0x1b70) = panel_x << 16 | panel_y;
    CLCD(0x1b74) = (panel_x + out_h - 1) << 16 | (panel_y + out_w - 1);
    CLCD(0x2e0) = f->stride[0] << 17 | (CLCD(0x2e0) & 0xc000ffffu);
    CLCD(0x2e4) = f->stride[1] << 17 | (CLCD(0x2e4) & 0xc000ffffu);
    linear_filter(0x140, 8);
    linear_filter(0x1d0, 4);
    linear_filter(0x220, 4);
    linear_filter(0x270, 4);
    /* Window 0 as Apple's firmware sets its landscape UI window: ARGB8888
     * (code 7) with per-pixel alpha (bit 16) and global alpha 255, the
     * video's rotation (bit 22) and mirror (bit 23), stride in pixels,
     * size in surface coordinates, position 0. The 32-bit scaler output
     * carries no alpha, so with a scaled picture per-pixel alpha is off
     * and the global alpha makes the whole surface opaque, as Apple's
     * firmware shows its half-transparent window; the video window,
     * programmed all the same, is then off. */
    CLCD(0x20) = 0x00600000u | (scaled ? 0 : 1u << 16) |
                 (clcd.flip ? 1u << 23 : 0) | 7u << 8 | 255;
    CLCD(0x24) = addr_ui;
    CLCD(0x28) = SCREEN_W;
    CLCD(0x2c) = 0;
    CLCD(0x30) = SCREEN_W << 16 | SCREEN_H;
    CLCD(0x34) = 0;
    CLCD(4) = (CLCD(4) & ~0x38u) | (scaled ? 0 : 1u << 3) | 1u << 4;

    commit_dcache();
    wait_te_edge();
    LCDIF(0x78) = 0x000a000a;
    LCDIF(0x74) = 0x00f00140;
    LCDIF(0x70) = 1;
    LCDIF(0x80) = 1;
    if (lcd_video_window(0, 0, LCD_WIDTH, LCD_HEIGHT) < 0)
    {
        result = HW_VIDEO_DISPLAY_LCD_ERROR;
        clcd_restore(false);
        goto unlock;
    }
    clcd.submitted = USEC_TIMER;
    LCDIF(0x80) = 0;
    status = LCDIF(0x8c);
    /* Busy normally asserts at once; otherwise allow it 2 ms to start.
     * The spin bound covers a stopped microsecond timer. */
    for (unsigned spins = 0; !(status & 3) && spins < 65536 &&
         (uint32_t)(USEC_TIMER - clcd.submitted) < 2000; spins++)
        status |= LCDIF(0x8c);
    if (!(status & 3))
    {
        result = HW_VIDEO_DISPLAY_NO_START;
        clcd_restore(true);
        goto unlock;
    }
    clcd.result = HW_VIDEO_DISPLAY_OK;
    clcd.pending = true;
    lcd_video_release(clcd_complete);
    return HW_VIDEO_DISPLAY_OK;

unlock:
    if (lcd_video_end(saved_mode) < 0)
        result = HW_VIDEO_DISPLAY_LCD_ERROR;
    return result;
}

static int clcd_set_overlay(const uint16_t *strip, int y, int h)
{
    if (strip && (y < 0 || h < 2 || y > SCREEN_H - h || ((y | h) & 1)))
        return HW_VIDEO_DISPLAY_UNSUPPORTED;
    /* Copied into the RGB surface by each following present(). */
    clcd.overlay = strip;
    clcd.overlay_y = y;
    clcd.overlay_h = h;
    return HW_VIDEO_DISPLAY_OK;
}

static void clcd_set_flip(bool flip)
{
    clcd.flip = flip;
}

const struct hw_video_display_api target_hw_video_display_api =
{
    .present = clcd_present,
    .finish = clcd_finish,
    .set_overlay = clcd_set_overlay,
    .set_flip = clcd_set_flip,
};
