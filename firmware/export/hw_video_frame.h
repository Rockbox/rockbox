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
#ifndef HW_VIDEO_FRAME_H
#define HW_VIDEO_FRAME_H

#include <stdint.h>

enum hw_video_format
{
    HW_VIDEO_I420,      /* planes Y, Cb, Cr */
    HW_VIDEO_NV12,      /* planes Y and interleaved CbCr */
    HW_VIDEO_NV21,      /* planes Y and interleaved CrCb */
};

/* A decoded picture in the decoder's own memory, read only. The pointers
 * include the visible crop; the strides remain those of the coded picture.
 * The decoder completes DMA and cache maintenance before it returns a
 * frame, which stays valid until the next decode, drain or close. */
struct hw_video_frame
{
    const uint8_t *plane[3];
    int stride[3];
    int width, height;
    enum hw_video_format format;
};

#endif /* HW_VIDEO_FRAME_H */
