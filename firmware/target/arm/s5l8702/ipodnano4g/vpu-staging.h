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
#ifndef VPU_STAGING_H
#define VPU_STAGING_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Copy a packet and retain a fully zeroed DMA lookahead area. The caller
 * owns size + padding bytes and commits that entire range after this call.
 * previous is initially zero; thereafter only this helper may write dst,
 * and padding must stay constant. Packet sizes are positive and bounded.
 * Reuse zeros from the preceding tail without narrowing the DMA margin. */
static inline void vpu_stage_packet(uint8_t *dst, const uint8_t *src,
                                    size_t size, size_t padding, size_t *previous)
{
    size_t at = size, bytes = padding;
    if (*previous) {
        if (size >= *previous) {
            size_t growth = size - *previous;
            if (growth < padding) {
                at = *previous + padding;
                bytes = growth;
            }
        } else {
            size_t shrink = *previous - size;
            if (shrink < padding) bytes = shrink;
        }
    }
    memcpy(dst, src, size);
    if (bytes) memset(dst + at, 0, bytes);
    *previous = size;
}
#endif
