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
#ifndef VIDEO_FRAME_H
#define VIDEO_FRAME_H

#include "hw_video_frame.h"
#include "hw_video_decoder.h"

/* The decoder's last picture: its native layout when native is set and the
 * decoder has one, else planar 4:2:0 from get_frame(). */
int video_frame_acquire(const struct hw_video_decoder_api *api,
                        const struct hw_video_decoder *decoder,
                        struct hw_video_frame *frame, int native);

#ifndef HAVE_HW_VIDEO_DISPLAY
/* Letterbox into tightly packed I420. Dimensions must be positive and even.
 * Nearest-neighbour sampling of planar, NV12 or NV21 frames. The picture
 * has the shape of aspect_w x aspect_h, or its own when those are 0. */
int video_frame_scale(const struct hw_video_frame *frame, uint8_t *output,
                      int width, int height, int aspect_w, int aspect_h);
#endif

#endif /* VIDEO_FRAME_H */
