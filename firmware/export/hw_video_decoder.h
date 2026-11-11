/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2025-2026 David Cormier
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
#ifndef HW_VIDEO_DECODER_H
#define HW_VIDEO_DECODER_H

#include <stddef.h>
#include <stdint.h>
#include "hw_video_frame.h"

struct hw_video_decoder;

/* The container, audio, synchronization, and UI layers live in the plugin.
 * Only the target hardware decoders are exported by core, one structure
 * per codec. For VIDEO_MPEG4 (MPEG-4 Part 2), configure() takes the
 * DecoderSpecificInfo of the esds (the VOL header), decode_sample() one VOP
 * and ignores nalu_len_size. */
struct hw_video_decoder_api
{
    size_t (*buf_size)(int max_w, int max_h);
    struct hw_video_decoder *(*open)(void *buf, size_t buf_size,
                                     int max_w, int max_h);
    int (*configure)(struct hw_video_decoder *decoder,
                     const uint8_t *avcc, int avcc_len);
    int (*decode_sample)(struct hw_video_decoder *decoder,
                         const uint8_t *sample, int sample_len,
                         int nalu_len_size);
    void (*get_frame)(const struct hw_video_decoder *decoder,
                      const uint8_t **y, const uint8_t **cb,
                      const uint8_t **cr, int *w, int *h, int *stride);
    void (*close)(struct hw_video_decoder *decoder);
    /* Optional: the last picture without conversion to planar 4:2:0.
     * Returns 0, or a negative value when there is no picture. */
    int (*get_native_frame)(const struct hw_video_decoder *decoder,
                            struct hw_video_frame *frame);
    /* Optional, for decoders that hold pictures for output reordering:
     * at the end of the stream, output one held picture. Returns 1 when a
     * picture is ready for get_frame(), 0 when none is left. */
    int (*drain)(struct hw_video_decoder *decoder);
};

/* The decoder of codec (one of the VIDEO_* bits of HAVE_HW_VIDEO_DECODER),
 * or NULL if the target has none for it */
const struct hw_video_decoder_api *target_get_hw_decoder(int codec);

#endif /* HW_VIDEO_DECODER_H */
