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
#include "config.h"
#include "system.h"
#include "kernel.h"
#include "s5l87xx.h"
#include "vpu-nano4g.h"

/* The H.264 decoder interrupt is level triggered: the source is cleared
 * by writing H264_IRQ_ACK. The handler also masks the line, so that a
 * source that does not clear cannot keep the CPU in the handler; it is
 * unmasked again for every slice by vpu_irq_arm(). */
#define VPU_IRQ_BIT (1 << (IRQ_H264 - 32))

static struct semaphore vpu_done;

void vpu_irq_init(void)
{
    VIC1INTENCLEAR = VPU_IRQ_BIT;
    semaphore_init(&vpu_done, 1, 0);
}

void vpu_irq_arm(void)
{
    semaphore_wait(&vpu_done, TIMEOUT_NOBLOCK);
    VIC1INTENABLE = VPU_IRQ_BIT;
}

int vpu_irq_wait(int timeout_ticks)
{
    int ret = semaphore_wait(&vpu_done, timeout_ticks);
    VIC1INTENCLEAR = VPU_IRQ_BIT;
    return ret;
}

void vpu_irq_disable(void)
{
    VIC1INTENCLEAR = VPU_IRQ_BIT;
}

void INT_IRQ35(void)
{
    H264_IRQ_ACK = 0;
    VIC1INTENCLEAR = VPU_IRQ_BIT;
    semaphore_release(&vpu_done);
}

const struct hw_video_decoder_api *target_get_hw_decoder(int codec)
{
    switch (codec)
    {
#if (HAVE_HW_VIDEO_DECODER & VIDEO_H264)
    case VIDEO_H264:
        return &vpu_h264_api;
#endif
#if (HAVE_HW_VIDEO_DECODER & VIDEO_MPEG4)
    case VIDEO_MPEG4:
        return &vpu_mpeg4_api;
#endif
    default:
        return NULL;
    }
}
