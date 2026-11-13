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
 * H.264 player MP4 demuxer - extracts video track data from MP4/M4V files.
 * Forked from libm4a/demux.c, adapted for fd-based I/O and video tracks.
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
#ifndef MP4_DEMUX_H
#define MP4_DEMUX_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Max SPS/PPS codec data from avcC box */
#define MP4V_MAX_CODECDATA  512


#ifndef MAKEFOURCC
#define MAKEFOURCC(ch0, ch1, ch2, ch3) ( \
    ( (int32_t)(char)(ch0) << 24 ) | \
    ( (int32_t)(char)(ch1) << 16 ) | \
    ( (int32_t)(char)(ch2) << 8 ) | \
    ( (int32_t)(char)(ch3) ) )
#endif

struct mp4v_stts_entry {
    uint32_t sample_count;
    uint32_t sample_delta;
};

struct mp4v_stsc_entry {
    uint32_t first_chunk;
    uint32_t samples_per_chunk;
    uint32_t sample_desc_index;
};

struct mp4v_demux_res {
    /* Video format */
    uint32_t format;         /* fourcc: 'avc1', 'mp4v' etc. */
    uint16_t width;          /* coded width from avc1 sample entry */
    uint16_t height;         /* coded height from avc1 sample entry */
    uint16_t display_width;  /* display width from tkhd (PAR-adjusted) */
    uint16_t display_height; /* display height from tkhd */
    uint32_t timescale;      /* from mdhd */

    /* avcC decoder config (SPS + PPS), or for mp4v the esds
     * DecoderSpecificInfo (VOL header) */
    uint8_t  avc_profile;
    uint8_t  avc_level;
    uint8_t  nalu_len_size;  /* length field size (1-4 bytes, typically 4) */
    uint8_t  num_sps;
    uint8_t  num_pps;
    uint32_t codecdata_len;
    uint8_t  codecdata[MP4V_MAX_CODECDATA]; /* raw avcC / VOL data */

    /* Sample sizes (stsz) */
    uint32_t num_samples;
    uint32_t *sample_sizes;  /* caller-provided buffer */
    uint32_t sample_sizes_cap;

    /* Time-to-sample (stts) */
    uint32_t num_stts;
    struct mp4v_stts_entry *stts;    /* caller-provided buffer */
    uint32_t stts_cap;

    /* Sample-to-chunk (stsc) */
    uint32_t num_stsc;
    struct mp4v_stsc_entry *stsc;    /* caller-provided buffer */
    uint32_t stsc_cap;

    /* Chunk offsets (stco) */
    uint32_t num_stco;
    uint32_t *chunk_offsets;  /* caller-provided buffer */
    uint32_t chunk_offsets_cap;

    /* Sync samples / keyframes (stss) */
    uint32_t num_stss;
    uint32_t *sync_samples;  /* caller-provided buffer */
    uint32_t sync_samples_cap;

    /* File and mdat location */
    uint32_t file_size;
    uint32_t mdat_offset;
    uint32_t mdat_len;

    /* Audio track (populated when mp4a trak found) */
    uint32_t audio_format;          /* fourcc: 'mp4a' or 0 if no audio */
    uint32_t audio_sample_rate;     /* from mp4a sample entry */
    uint8_t  audio_codecdata[64];   /* AudioSpecificConfig from esds */
    uint32_t audio_codecdata_len;
    uint32_t audio_lead_trim;       /* encoder priming from edts/elst */

    /* Audio table counts used to size aac.codec's workspace. The AAC codec
     * parses its own table data from the file. */
    uint32_t audio_num_samples;
    uint32_t audio_num_stsc;
    uint32_t audio_num_stco;

    /* On failure: the box being parsed (0: no supported video track)
     * and the file offset of its header */
    uint32_t fail_box;
    uint32_t fail_pos;

    /* Matroska (mkv_demux.c). The tracks may start at different times:
     * start_ms and audio_start_ms are their first presentations on the
     * movie timeline. The AAC codec reads the audio through an MP4 header
     * in memory, audio_prefix, in front of the unchanged file; the caller
     * owns it for the whole playback. */
    bool matroska;
    bool audio_unsupported;     /* an audio track that cannot be played */
    uint32_t start_ms;
    uint32_t audio_start_ms;
    uint32_t audio_tail_trim;   /* samples trimmed from the last packet */
    uint32_t audio_prefix_size;
    const uint8_t *audio_prefix;
    /* MPEG audio ('.mp1', '.mp2' or '.mp3'): samples per packet, each one
     * frame. audio_prefix then holds audio_num_samples + 1 entries of
     * struct mp4v_audio_packet, and the MPEG audio codec reads the packets
     * as one stream. */
    uint32_t audio_frame_samples;
    /* An MP4 audio track: audio_prefix holds the packet table, then an MP4
     * header of audio_header_size bytes for aac.codec, which reads the
     * header and the packets as one stream. For FLAC ('fLaC') the header
     * is the stream's STREAMINFO, and audio_frame_samples the block size
     * of each packet. For Opus ('Opus') it is the Ogg pages of the
     * identification and comment headers, each packet follows in an Ogg
     * page of its own, and audio_frame_samples is the packets' duration
     * at 48 kHz. */
    bool audio_table;
    uint32_t audio_header_size;
    /* Uncompressed audio, played by wav.codec ('sowt': little-endian,
     * unsigned 8-bit, A-law or mu-law samples behind a WAVE header) or by
     * aiff.codec ('twos': big-endian or signed 8-bit samples behind an
     * AIFF-C header): the bytes of a frame of all channels. The table in
     * audio_prefix then has an entry for each chunk, and
     * audio_num_samples counts the chunks. */
    uint32_t audio_block_align;
};

/* A packet's position in the file and in the stream of all packets; the
 * last entry holds the stream size */
struct mp4v_audio_packet {
    uint32_t offset;
    uint32_t start;
};

/* Open and parse an MP4 file, extracting video and audio tracks.
 *
 * filepath:         path to the .mp4/.m4v file
 * res:              output struct (caller allocates)
 * sample_buf:       buffer for video sample_sizes array
 * sample_cap:       number of uint32_t entries in sample_buf
 * chunk_buf:        buffer for video chunk_offsets array
 * chunk_cap:        number of uint32_t entries in chunk_buf
 * stsc_buf:         buffer for video sample-to-chunk entries
 * stsc_cap:         number of entries in stsc_buf
 * sync_buf:         buffer for video sync-sample entries
 * sync_cap:         number of entries in sync_buf
 * stts_buf:         buffer for video time-to-sample entries
 * stts_cap:         number of entries in stts_buf
 * audio_prefix:     buffer for the audio index, audio_prefix_size bytes
 *                   from the first pass, or NULL in it
 *
 * Returns 0 on success (video found), -1 on error.
 * Audio track is optional; check res->audio_format != 0. */
int mp4v_demux_open(const char *filepath,
                    struct mp4v_demux_res *res,
                    uint32_t *sample_buf, uint32_t sample_cap,
                    uint32_t *chunk_buf, uint32_t chunk_cap,
                    struct mp4v_stsc_entry *stsc_buf, uint32_t stsc_cap,
                    uint32_t *sync_buf, uint32_t sync_cap,
                    struct mp4v_stts_entry *stts_buf, uint32_t stts_cap,
                    uint8_t *audio_prefix, uint32_t audio_cap);

/* Get the file offset and size of video sample N (0-based).
 * Returns 0 on success, -1 on error. */
int mp4v_get_sample_offset(const struct mp4v_demux_res *res,
                           uint32_t sample_index,
                           uint32_t *offset_out,
                           uint32_t *size_out);

/* A caller-owned sequential cursor avoids rescanning stsc and summing the
 * same chunk prefixes for every picture. Zero-initialize after opening. */
struct mp4v_sample_cursor {
    const struct mp4v_demux_res *owner;
    uint32_t sample, run, chunk, in_chunk, offset, size;
};
int mp4v_get_sample_cached(const struct mp4v_demux_res *res,
                          struct mp4v_sample_cursor *cursor, uint32_t sample,
                          uint32_t *offset, uint32_t *size);

/* Check if video sample N is a keyframe (sync sample).
 * Returns true if it's a keyframe or if no stss table exists
 * (meaning all samples are sync samples). */
bool mp4v_is_keyframe(const struct mp4v_demux_res *res,
                      uint32_t sample_index);

#endif /* MP4_DEMUX_H */
