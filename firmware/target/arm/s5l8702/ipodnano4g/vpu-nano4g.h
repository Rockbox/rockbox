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
#ifndef VPU_NANO4G_H
#define VPU_NANO4G_H

#include "hw_video_decoder.h"

#if (HAVE_HW_VIDEO_DECODER & VIDEO_H264)
/* The H.264 decoder, which target_get_hw_decoder() returns */
extern const struct hw_video_decoder_api vpu_h264_api;
#endif
#if (HAVE_HW_VIDEO_DECODER & VIDEO_MPEG4)
/* The MPEG-4 Part 2 decoder, likewise */
extern const struct hw_video_decoder_api vpu_mpeg4_api;
#endif

/* Completion interrupt of the S5L8720 H.264 slice decoder (IRQ_H264).
 * The decoder raises it once at the end of every slice. */

/* Set up the completion semaphore and leave the interrupt masked. */
void vpu_irq_init(void);

/* Drop a stale completion and unmask the interrupt. Call right before
 * starting a slice. */
void vpu_irq_arm(void);

/* Block until the slice completes or timeout_ticks pass, then mask the
 * interrupt. Returns OBJ_WAIT_SUCCEEDED or OBJ_WAIT_TIMEDOUT. */
int vpu_irq_wait(int timeout_ticks);

/* Mask the interrupt. */
void vpu_irq_disable(void);

#endif /* VPU_NANO4G_H */
