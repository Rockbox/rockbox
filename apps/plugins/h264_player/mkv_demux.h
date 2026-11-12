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
#ifndef MKV_DEMUX_H
#define MKV_DEMUX_H

#include "mp4_demux.h"

/* Index a Matroska file into the same tables as mp4v_demux_open(), with
 * the same two passes: a probing pass with one-entry buffers counts the
 * tables, the second fills them. The video timestamps go to the stts table
 * in milliseconds (timescale 1000).
 *
 * An AAC audio track is described by an MP4 header in memory (moov, stsz
 * and stco of every audio packet, then an mdat header) that the AAC codec
 * reads in front of the unchanged file: audio_prefix of audio_prefix_size
 * bytes, the size the probing pass returns. The probing pass takes NULL.
 * For an MPEG audio track (layer I, II or III) the same buffer holds the
 * packet table described with audio_frame_samples instead.
 *
 * Returns 0 on success, -1 on error. */
int mkv_demux_open(const char *path, struct mp4v_demux_res *res,
                   uint32_t *sizes, uint32_t sizes_cap,
                   uint32_t *offsets, uint32_t offsets_cap,
                   struct mp4v_stsc_entry *chunks, uint32_t chunks_cap,
                   uint32_t *sync, uint32_t sync_cap,
                   struct mp4v_stts_entry *times, uint32_t times_cap,
                   uint8_t *audio_prefix, uint32_t audio_cap);

#endif /* MKV_DEMUX_H */
