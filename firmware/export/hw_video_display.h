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
#ifndef HW_VIDEO_DISPLAY_H
#define HW_VIDEO_DISPLAY_H

#include <stdbool.h>
#include <stdint.h>
#include "hw_video_frame.h"

enum hw_video_display_result
{
    HW_VIDEO_DISPLAY_OK = 0,
    HW_VIDEO_DISPLAY_UNSUPPORTED = -1,  /* rejected before any hardware use */
    HW_VIDEO_DISPLAY_BUSY = -2,         /* the previous frame is still sent */
    HW_VIDEO_DISPLAY_TIMEOUT = -3,      /* the transfer did not end */
    HW_VIDEO_DISPLAY_NO_START = -4,     /* the transfer did not start */
    HW_VIDEO_DISPLAY_LCD_ERROR = -5,    /* the LCD interface was unusable */
};

/* A display controller that shows decoded frames on the LCD without
 * converting them on the CPU. The container, scheduling and UI live in
 * the plugin; only the target hardware is exported by core. */
struct hw_video_display_api
{
    /* Start showing a frame in the landscape rectangle (x, y, w, h) of the
     * screen, the coordinates lcd_blit_yuv() takes, and return without
     * waiting for the transfer. The frame is read until finish() returns
     * or a later present() returns OK; the caller keeps it unchanged until
     * then. Ordinary LCD updates may follow at once: the LCD driver
     * completes the transfer first. */
    int (*present)(const struct hw_video_frame *frame,
                   int x, int y, int w, int h);
    /* Wait for the last transfer and release its frame. Returns that
     * transfer's result, or OK when there was none. */
    int (*finish)(void);
    /* Optional: an opaque RGB565 strip shown over the video, as wide as
     * the landscape screen (LCD_HEIGHT pixels per row) and h rows high
     * from landscape row y, in every following frame until called with
     * NULL. The strip is read under the same rule as the frame. */
    int (*set_overlay)(const uint16_t *strip, int y, int h);
    /* Optional: turn the picture by 180 degrees from the lcd_blit_yuv()
     * orientation, from the next frame on. */
    void (*set_flip)(bool flip);
};

extern const struct hw_video_display_api target_hw_video_display_api;

#endif /* HW_VIDEO_DISPLAY_H */
