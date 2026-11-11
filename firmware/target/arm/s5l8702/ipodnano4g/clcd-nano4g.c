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
 */

#include "config.h"
#include "system.h"
#include "kernel.h"
#include "string.h"
#include "s5l87xx.h"
#include "clocking-s5l8702.h"
#include "lcd-s5l8702.h"
#include "hw_video_display.h"

#define CLCD(off)           (*(volatile uint32_t *)(0x38900000u + (off)))
#define LCDIF(off)          (*(volatile uint32_t *)(0x38300000u + (off)))
#define PAD(n)              (*(volatile uint32_t *)(0x3d700080u + 4u * (n)))
#define FRAME_TIMEOUT_US    250000u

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

/* The stage size, the frame's position and size in it, and the strip */
struct stage_layout
{
    int w, h, x, y, fw, fh;
    bool osd;
};

static bool physical_plane(const uint8_t *ptr, unsigned stride,
                           unsigned rows, unsigned width, uint32_t *physical)
{
    uintptr_t p = (uintptr_t)ptr;
    /* SDRAM through its cached or uncached alias only, 32-byte aligned */
    if (p >= 0x48000000u && p < 0x4a000000u)
        p -= 0x40000000u;
    if ((p & 31) || p < 0x08000000u || p >= 0x0a000000u)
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

/* A source that is not 4:3, or one with the overlay strip, is copied into
 * a 4:3 stage with black bars, sized so that the plane scales to exactly
 * the screen and covers the whole panel; the strip is drawn into the same
 * stage. (The stage was added while every stream slipped one pixel every
 * two rows; that turned out to be the LCD-IF words set in clcd_enable(),
 * and smaller planes have not been retried since.) */
#define STAGE_MAX_W 640
#define STAGE_MAX_H 480
static uint8_t clcd_stage[STAGE_MAX_W * STAGE_MAX_H * 3 / 2]
    __attribute__((aligned(1024)));
static struct stage_layout stage;

/* Stage size for a width x height source, or false when it does not fit.
 * Width a multiple of 64 makes the height (3/4) a multiple of 16. */
static bool stage_size(int width, int height, int *sw, int *sh)
{
    if (width * 3 >= height * 4)
    {
        *sw = (width + 63) & ~63;
        *sh = *sw * 3 / 4;
    }
    else
    {
        *sh = (height + 47) / 48 * 48;
        *sw = *sh * 4 / 3;
    }
    return *sw <= STAGE_MAX_W && *sh <= STAGE_MAX_H;
}

static void stage_frame(const struct hw_video_frame *f, int sw, int sh)
{
    int sx = ((sw - f->width) / 2) & ~1, sy = ((sh - f->height) / 2) & ~1;
    uint8_t *y = clcd_stage, *c = clcd_stage + sw * sh;
    if (stage.w != sw || stage.h != sh || stage.x != sx || stage.y != sy ||
        stage.fw != f->width || stage.fh != f->height)
    {
        /* black bars, kept while the geometry stays */
        memset(y, 16, sw * sh);
        memset(c, 128, sw * sh / 2);
        stage.w = sw, stage.h = sh, stage.x = sx, stage.y = sy;
        stage.fw = f->width, stage.fh = f->height;
    }
    stage.osd = false;
    for (int r = 0; r < f->height; r++)
        memcpy(y + (sy + r) * sw + sx, f->plane[0] + r * f->stride[0],
               f->width);
    for (int r = 0; r < f->height / 2; r++)
        memcpy(c + (sy / 2 + r) * sw + sx, f->plane[1] + r * f->stride[1],
               f->width);
}

/* Draw the overlay strip into the stage at the scale the plane shows it
 * (sw / SCREEN_W stage pixels per screen pixel), converting RGB565 to
 * BT.601 limited range YCbCr. */
static void stage_overlay(int sw, int sh)
{
    uint8_t *y = clcd_stage, *c = clcd_stage + sw * sh;
    int r0 = clcd.overlay_y * sw / SCREEN_W;
    int r1 = MIN((clcd.overlay_y + clcd.overlay_h) * sw / SCREEN_W, sh);
    for (int r = r0 & ~1; r < r1; r++)
    {
        int oy = r * SCREEN_W / sw - clcd.overlay_y;
        if (oy < 0 || oy >= clcd.overlay_h)
            continue;
        const uint16_t *line = clcd.overlay + oy * SCREEN_W;
        for (int col = 0; col < sw; col++)
        {
            unsigned p = line[col * SCREEN_W / sw];
            unsigned r5 = p >> 11, g6 = (p >> 5) & 63, b5 = p & 31;
            int R = r5 << 3 | r5 >> 2, G = g6 << 2 | g6 >> 4;
            int B = b5 << 3 | b5 >> 2;
            y[r * sw + col] = (66 * R + 129 * G + 25 * B + 128 + 4096) >> 8;
            if (!(r & 1) && !(col & 1))
            {
                c[(r / 2) * sw + col] =
                    (-38 * R - 74 * G + 112 * B + 128 + 32768) >> 8;
                c[(r / 2) * sw + col + 1] =
                    (112 * R - 94 * G - 18 * B + 128 + 32768) >> 8;
            }
        }
    }
    stage.osd = true;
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
    uint32_t start = USEC_TIMER, addr_y, addr_c = 0, status;
    /* Apple's decoders hand the CLCD whole macroblocks (the coded size,
     * cropping ignored), and sources whose height is not a multiple of 16
     * come out sheared. Scan the padding the decoder keeps after the crop. */
    int src_w = f ? (f->width + 15) & ~15 : 0;
    int src_h = f ? (f->height + 15) & ~15 : 0;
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
        (f->stride[0] & 31) || f->stride[1] != f->stride[0] ||
        src_w > f->stride[0] || f->width > w * 8 || f->height > h * 8 ||
        !physical_plane(f->plane[0], f->stride[0], src_h, src_w, &addr_y) ||
        !physical_plane(f->plane[1], f->stride[1], src_h / 2, src_w,
                        &addr_c))
    {
        clcd_finish();
        return HW_VIDEO_DISPLAY_UNSUPPORTED;
    }

    /* Sources that are not 4:3 go through the stage (see above). */
    int stride_y = f->stride[0], stride_c = f->stride[1];
    if (src_w * 3 != src_h * 4 || clcd.overlay)
    {
        int sw, sh;
        if (!stage_size(f->width, f->height, &sw, &sh))
        {
            clcd_finish();
            return HW_VIDEO_DISPLAY_UNSUPPORTED;
        }
        /* OSD rows left in the bars are cleared by a full refill */
        if (stage.osd && !clcd.overlay)
            stage.w = 0;
        stage_frame(f, sw, sh);
        if (clcd.overlay)
            stage_overlay(sw, sh);
        physical_plane(clcd_stage, sw, sh, sw, &addr_y);
        physical_plane(clcd_stage + sw * sh, sw, sh / 2, sw, &addr_c);
        src_w = sw, src_h = sh, stride_y = stride_c = sw;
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
    /* Written on every commit by Apple's firmware, apparently the order of
     * the three planes (RGB windows 0/1 and video) */
    CLCD(0x10) = 0x231;
    CLCD(0x64) = CLCD(0x68) = CLCD(0x6c) = 0;

    /* Keep the bits Apple's firmware keeps. */
    CLCD(0x14) = (CLCD(0x14) & 0xfffeff00u) | 255;
    CLCD(0x114) &= 0xf000f000u;
    /* Value 1, Apple's rotation 3 (by 90 degrees, no mirror), shows the
     * picture as lcd_blit_yuv() does; value 3, Apple's rotation 1 (by 90
     * degrees and mirrored), on the other landscape side. The plane always
     * covers the whole panel, so no position changes. */
    CLCD(0x118) = (CLCD(0x118) & ~3u) | (clcd.flip ? 3 : 1);
    CLCD(0x11c) = addr_y;
    CLCD(0x120) = addr_c;
    CLCD(0x124) = addr_y + stride_y;
    CLCD(0x128) = addr_c + stride_c;
    /* Apple's player mode (full screen and fit): the whole macroblock-
     * aligned source, never cropped, scaled with one ratio to fit the
     * panel and centred, and the enhancer's video rectangle set to the
     * same area. Cropping the source to fill the panel left the scanned
     * area off the 16-pixel grid and came out sheared. */
    uint32_t ratio = MAX(((uint32_t)src_w << 16) / SCREEN_W,
                         ((uint32_t)src_h << 16) / SCREEN_H);
    uint32_t out_w = ((uint32_t)src_w << 16) / ratio;
    uint32_t out_h = ((uint32_t)src_h << 16) / ratio;
    uint32_t pad_x = out_w < SCREEN_W ? (SCREEN_W - out_w) / 2 : 0;
    uint32_t pad_y = out_h < SCREEN_H ? (SCREEN_H - out_h) / 2 : 0;
    CLCD(0x130) = 0;
    CLCD(0x134) = src_w << 16 | src_h;
    CLCD(0x138) = pad_y << 16 | pad_x;
    CLCD(0x13c) = (out_h & 0xfff) << 16 | (out_w & 0xfff);
    CLCD(0x2c0) = ratio & 0xfffff;
    CLCD(0x2c4) = ratio & 0xfffff;
    CLCD(0x1b78) = 0;
    CLCD(0x1b7c) = 0x00ef013f;
    CLCD(0x1b70) = pad_y << 16 | pad_x;
    CLCD(0x1b74) = (pad_y + out_h - 1) << 16 | (pad_x + out_w - 1);
    CLCD(0x2e0) = stride_y << 17 | (CLCD(0x2e0) & 0xc000ffffu);
    CLCD(0x2e4) = stride_c << 17 | (CLCD(0x2e4) & 0xc000ffffu);
    linear_filter(0x140, 8);
    linear_filter(0x1d0, 4);
    linear_filter(0x220, 4);
    linear_filter(0x270, 4);
    CLCD(4) = (CLCD(4) & ~0x38u) | 1u << 3;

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
    uint32_t addr;
    if (strip && (y < 0 || h < 2 || y > SCREEN_H - h || ((y | h) & 1) ||
                  !physical_plane((const uint8_t *)strip, SCREEN_W * 2, h,
                                  SCREEN_W * 2, &addr)))
        return HW_VIDEO_DISPLAY_UNSUPPORTED;
    /* Drawn into the stage of the following frames. */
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
