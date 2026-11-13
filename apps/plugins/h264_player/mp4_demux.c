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
 * MP4 video demuxer - extracts H.264 video track data from MP4/M4V files.
 * Based on libm4a/demux.c box-walking pattern, with fd-based I/O and
 * video track support (vmhd + avc1/avcC parsing).
 *
 * Original demux.c copyright:
 * Copyright (c) 2005 David Hammerton
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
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
#include "plugin.h"
#include "system.h"
#include "file.h"
#include "rbendian.h"
#include "mp4_demux.h"
#include "mkv_demux.h"

#include <string.h>

/* --- Simple fd-based stream I/O --- */

struct mp4_stream {
    int fd;
    off_t pos;
    off_t size;
    bool eof;
};

/* Sequential reads of a sample table in the file */
struct table_reader {
    int fd;
    off_t pos;
    uint32_t left;               /* values not read into buf */
    uint8_t width;               /* bytes per value: 4 or 8 */
    uint8_t buf[512];
    uint32_t have, used;         /* bytes */
};

/* An MP4 header written to memory */
struct header_writer {
    uint8_t *buf;
    uint32_t pos, cap;
};

/* What a sound description tells of uncompressed audio */
struct pcm_description {
    uint32_t bits;              /* per sample */
    uint32_t frame_bytes;       /* of all channels; 0 if not given */
    uint32_t channels, rate;    /* of a version 2 description */
    uint32_t flags;             /* of 'lpcm' */
    int little;                 /* 'enda' or 'pcmC': 1 little endian */
};

static void stream_init(struct mp4_stream *s, int fd, off_t size)
{
    s->fd = fd;
    s->pos = 0;
    s->size = size;
    s->eof = false;
}

static bool stream_read(struct mp4_stream *s, void *buf, size_t len)
{
    size_t done = 0;

    if (s->pos < 0 || s->pos > s->size ||
        len > (size_t)(s->size - s->pos))
    {
        s->eof = true;
        return false;
    }

    while (done < len)
    {
        ssize_t count = rb->read(s->fd, (uint8_t *)buf + done, len - done);

        if (count <= 0)
        {
            s->eof = true;
            return false;
        }
        done += (size_t)count;
        s->pos += count;
    }
    return true;
}

static uint32_t stream_read_uint32(struct mp4_stream *s)
{
    uint8_t buf[4];
    if (!stream_read(s, buf, 4))
        return 0;
    /* big-endian */
    return ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16)
         | ((uint32_t)buf[2] << 8)  | (uint32_t)buf[3];
}

static uint16_t stream_read_uint16(struct mp4_stream *s)
{
    uint8_t buf[2];
    if (!stream_read(s, buf, 2))
        return 0;
    return ((uint16_t)buf[0] << 8) | (uint16_t)buf[1];
}

static uint8_t stream_read_uint8(struct mp4_stream *s)
{
    uint8_t b;
    if (!stream_read(s, &b, 1))
        return 0;
    return b;
}

static bool stream_read_uint32_array(struct mp4_stream *s, uint32_t *values,
                                     uint32_t count)
{
    uint32_t i;

    if (!stream_read(s, values, (size_t)count * sizeof(*values)))
        return false;
    for (i = 0; i < count; i++)
        values[i] = betoh32(values[i]);
    return true;
}

static void stream_skip(struct mp4_stream *s, size_t n)
{
    if (s->pos < 0 || s->pos > s->size ||
        n > (size_t)(s->size - s->pos))
    {
        s->eof = true;
        return;
    }
    s->pos = rb->lseek(s->fd, (off_t)n, SEEK_CUR);
    if (s->pos < 0)
        s->eof = true;
}

static off_t stream_tell(struct mp4_stream *s)
{
    return s->pos;
}

/* --- Box parsers --- */

struct mp4_parse_ctx {
    struct mp4_stream stream;
    struct mp4v_demux_res *res;
    bool found_video;    /* set when we find a video track */
    bool found_audio;    /* set when we find an audio track */
    bool in_video_trak;  /* currently inside a video trak */
    bool in_audio_trak;  /* currently inside an audio trak */
    uint16_t tkhd_dw;    /* tkhd display width (pending video confirm) */
    uint16_t tkhd_dh;    /* tkhd display height (pending video confirm) */
    /* Pending per-trak fields (committed at end of trak once type is known) */
    uint32_t pending_timescale;   /* from mdhd (parsed before hdlr) */
    uint32_t pending_lead_trim;   /* from edts/elst (parsed before mdia) */
    /* The tracks are chosen by a survey of every trak, before a second
     * walk reads the tables of the chosen ones: the first enabled track
     * of each kind that can be played, else the first disabled one.
     * Traks count from 1; 0 is none. */
    bool survey;
    uint32_t trak;                /* the trak being read */
    uint32_t video_trak, audio_trak;
    bool video_enabled, audio_enabled;
    bool trak_enabled;            /* tkhd flags of the trak being read */
    bool trak_supported;          /* its sample description */
    bool unsupported_audio;       /* a sound trak that cannot be played */
    uint32_t trak_format;         /* its first sample entry */
    uint8_t trak_object;          /* esds objectTypeIndication */
    /* Edit lists: the empty edits before the media, in the movie's
     * timescale, then the media time the one edit starts at */
    uint32_t movie_timescale;
    uint64_t pending_empty;
    uint32_t pending_media_time;
    uint64_t video_empty, audio_empty;
    uint32_t video_media_time, audio_timescale;
    /* The audio track's sample tables: where they are in the file */
    off_t a_stsz_pos, a_stsc_pos, a_stco_pos, table_pos;
    uint32_t a_stsz_default, a_stco_width;
    uint32_t a_entry_channels;    /* of its sample description */
    uint32_t a_delta;             /* the first packet's duration */
    /* The packets before the last that last a_delta from the first on,
     * and the duration of the last packet if these are all the others,
     * else 0 */
    uint32_t a_delta_count, a_last_delta;
    /* Uncompressed audio: the WAVE format tag or the AIFF-C compression
     * type, and the bits of a sample, in its header */
    uint32_t a_pcm_tag, a_pcm_bits;
    uint32_t trak_audio;          /* the audio_format it plays as */
    /* Composition offsets of the video track */
    off_t ctts_pos;
    uint32_t ctts_entries, raw_stts;
};

/* Remember the box being parsed, for the error report */
static void note_box(struct mp4_parse_ctx *ctx, uint32_t id)
{
    ctx->res->fail_box = id;
    ctx->res->fail_pos = (uint32_t)(ctx->stream.pos - 8);
}

/* n bits of an AudioSpecificConfig from bit pos on, 0 past its end */
static uint32_t asc_bits(const uint8_t *asc, uint32_t len, unsigned *pos,
                         unsigned n)
{
    uint32_t v = 0;

    while (n--)
    {
        unsigned byte = *pos / 8;

        v = v << 1 | (byte < len ? (asc[byte] >> (7 - *pos % 8)) & 1 : 0);
        (*pos)++;
    }
    return v;
}

/* The channels of the program_config_element that follows the
 * GASpecificConfig of a channelConfiguration of 0 */
static unsigned aac_pce_channels(const uint8_t *asc, uint32_t len,
                                 unsigned pos)
{
    unsigned front, side, back, lfe, channels = 0;

    if (asc_bits(asc, len, &pos, 2) & 1)    /* frameLength, coreCoder */
        pos += 14;
    pos += 1 + 4 + 2 + 4;                   /* extension, tag, object, rate */
    front = asc_bits(asc, len, &pos, 4);
    side = asc_bits(asc, len, &pos, 4);
    back = asc_bits(asc, len, &pos, 4);
    lfe = asc_bits(asc, len, &pos, 2);
    pos += 3 + 4;                           /* assoc data, valid cc */
    for (int i = 0; i < 3; i++)             /* mixdowns */
        if (asc_bits(asc, len, &pos, 1))
            pos += i == 2 ? 3 : 4;
    for (unsigned i = 0; i < front + side + back; i++)
        channels += asc_bits(asc, len, &pos, 5) >> 4 ? 2 : 1;
    channels += lfe;
    return pos <= len * 8 ? channels : 0;
}

/* An AAC AudioSpecificConfig that aac.codec decodes: low complexity, or
 * SBR or parametric stereo over it, in mono or stereo */
static bool aac_config_supported(const uint8_t *asc, uint32_t len)
{
    unsigned object, index, channels, pos;

    if (len < 2)
        return false;
    object = asc[0] >> 3;
    index = ((asc[0] & 7) << 1) | (asc[1] >> 7);
    channels = (asc[1] >> 3) & 15;
    pos = 13;
    if (index == 15)
    {
        if (len < 5)
            return false;
        channels = (asc[4] >> 3) & 15;
        pos += 24;
    }
    if (object == 5 || object == 29)
    {
        /* extensionSamplingFrequencyIndex, then the core object type */
        uint32_t bits = 0;
        unsigned skip = 4;

        if (len < (pos + 4 + 5 + 7) / 8)
            return false;
        for (unsigned i = 0; i < 4; i++)
            bits = bits << 8 | (pos / 8 + i < len ? asc[pos / 8 + i] : 0);
        bits <<= pos & 7;
        if ((bits >> 28) == 15)
            skip += 24;
        if (pos + skip + 5 > len * 8)
            return false;
        bits = 0;
        pos += skip;
        for (unsigned i = 0; i < 2; i++)
            bits = bits << 8 | (pos / 8 + i < len ? asc[pos / 8 + i] : 0);
        object = (bits >> (11 - (pos & 7))) & 31;
    }
    if (object == 2 && channels == 0 && pos == 13)
        channels = aac_pce_channels(asc, len, pos);
    return object == 2 && (channels == 1 || channels == 2);
}

/* Parse avcC box - H.264 decoder configuration record.
 * Layout: configurationVersion(1) + AVCProfileIndication(1) +
 *         profile_compatibility(1) + AVCLevelIndication(1) +
 *         lengthSizeMinusOne(1, lower 2 bits) +
 *         numSPS(1, lower 5 bits) + [spsLen(2)+spsData]... +
 *         numPPS(1) + [ppsLen(2)+ppsData]... */
static bool read_chunk_avcc(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    size_t data_len;
    uint8_t config_ver;

    if (chunk_len < 8)
        return false;
    data_len = chunk_len - 8;
    if (data_len > MP4V_MAX_CODECDATA || data_len < 7)
        return false;

    /* Read the entire avcC payload into codecdata */
    ctx->res->codecdata_len = data_len;
    if (!stream_read(&ctx->stream, ctx->res->codecdata, data_len))
        return false;

    /* Parse key fields from the buffer */
    config_ver = ctx->res->codecdata[0];
    if (config_ver != 1)
        return false;

    ctx->res->avc_profile   = ctx->res->codecdata[1];
    ctx->res->avc_level     = ctx->res->codecdata[3];
    ctx->res->nalu_len_size = (ctx->res->codecdata[4] & 0x03) + 1;
    ctx->res->num_sps       = ctx->res->codecdata[5] & 0x1F;

    /* Count PPS: skip past SPS entries to find numPPS */
    {
        size_t offset = 6;
        uint8_t i;

        for (i = 0; i < ctx->res->num_sps && offset + 2 <= data_len; i++)
        {
            uint16_t sps_len = ((uint16_t)ctx->res->codecdata[offset] << 8)
                             | ctx->res->codecdata[offset + 1];
            offset += 2 + sps_len;
        }

        if (offset < data_len)
            ctx->res->num_pps = ctx->res->codecdata[offset];
    }

    return true;
}

#if (HAVE_HW_VIDEO_DECODER & VIDEO_MPEG4)
static bool read_chunk_esds(struct mp4_parse_ctx *ctx, size_t chunk_len,
                            uint8_t *dst, uint32_t *dst_len, size_t cap);
#endif

/* Parse stsd for video: expects avc1 sample entry, or mp4v with a
 * hardware MPEG-4 decoder */
static bool read_chunk_stsd_video(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    size_t size_remaining;
    uint32_t numentries, i;

    if (chunk_len < 16)
        return false;
    size_remaining = chunk_len - 8;
    /* version + flags */
    stream_read_uint32(&ctx->stream);
    size_remaining -= 4;

    numentries = stream_read_uint32(&ctx->stream);
    size_remaining -= 4;

    for (i = 0; i < numentries && size_remaining > 8; i++)
    {
        uint32_t entry_size = stream_read_uint32(&ctx->stream);
        uint32_t format = stream_read_uint32(&ctx->stream);
        uint32_t entry_remaining = entry_size - 8;

        note_box(ctx, format);

        if (entry_size <= 8 || entry_size > size_remaining)
            return false;

        /* Only the first entry is played */
        if (i == 0)
            ctx->trak_format = format;
        if (i == 0 && (format == MAKEFOURCC('a','v','c','1')
            || format == MAKEFOURCC('a','v','c','3')
            || format == MAKEFOURCC('m','p','4','v')))
        {
            if (entry_remaining < 78)
                return false;
            ctx->res->format = format;

            /* reserved(6) + data_ref_index(2) */
            stream_skip(&ctx->stream, 8);
            entry_remaining -= 8;

            /* pre-defined(2) + reserved(2) + pre-defined(12) */
            stream_skip(&ctx->stream, 16);
            entry_remaining -= 16;

            ctx->res->width = stream_read_uint16(&ctx->stream);
            ctx->res->height = stream_read_uint16(&ctx->stream);
            entry_remaining -= 4;

            /* horiz_resolution(4) + vert_resolution(4) + reserved(4) +
               frame_count(2) + compressor_name(32) + depth(2) +
               pre_defined(2) */
            stream_skip(&ctx->stream, 50);
            entry_remaining -= 50;

            /* Walk sub-boxes looking for avcC, or esds for mp4v */
            while (entry_remaining > 8)
            {
                uint32_t sub_len = stream_read_uint32(&ctx->stream);
                uint32_t sub_id  = stream_read_uint32(&ctx->stream);
                note_box(ctx, sub_id);

                if (sub_len <= 8 || sub_len > entry_remaining)
                {
                    entry_remaining -= 8;
                    break;
                }

                if (sub_id == MAKEFOURCC('a','v','c','C'))
                {
                    if (!read_chunk_avcc(ctx, sub_len))
                        return false;
                }
#if (HAVE_HW_VIDEO_DECODER & VIDEO_MPEG4)
                else if (sub_id == MAKEFOURCC('e','s','d','s') &&
                         format == MAKEFOURCC('m','p','4','v'))
                {
                    if (!read_chunk_esds(ctx, sub_len, ctx->res->codecdata,
                                         &ctx->res->codecdata_len,
                                         MP4V_MAX_CODECDATA))
                        return false;
                }
#endif
                else
                {
                    stream_skip(&ctx->stream, sub_len - 8);
                }

                entry_remaining -= sub_len;
            }

            if (entry_remaining > 0)
                stream_skip(&ctx->stream, entry_remaining);
        }
        else
        {
            /* Unknown video format, skip */
            stream_skip(&ctx->stream, entry_remaining);
        }

        size_remaining -= entry_size;
    }

    if (size_remaining > 0)
        stream_skip(&ctx->stream, size_remaining);

    if (!numentries)
        ctx->trak_format = 0;
    ctx->trak_supported = ctx->res->format != 0 &&
        ctx->trak_format == ctx->res->format;
    return !ctx->stream.eof;
}

/* Read MPEG-4 descriptor length (variable length, 7 bits per byte,
 * high bit means continue).
 * Ported from libm4a/demux.c:78-92. */
static uint32_t read_mp4_descr_length(struct mp4_stream *s)
{
    uint8_t b;
    uint8_t num_bytes = 0;
    uint32_t length = 0;

    do {
        b = stream_read_uint8(s);
        num_bytes++;
        length = (length << 7) | (b & 0x7F);
    } while ((b & 0x80) && num_bytes < 4);

    return length;
}

/* Parse esds box - extract the DecoderSpecificInfo: the AudioSpecificConfig
 * for the AAC decoder, or the VOL header of MPEG-4 Part 2 video.
 * Ported from libm4a/demux.c:95-154. */
#if (HAVE_HW_VIDEO_DECODER & VIDEO_MPEG4)
static bool read_chunk_esds(struct mp4_parse_ctx *ctx, size_t chunk_len,
                            uint8_t *dst, uint32_t *dst_len, size_t cap)
#else
static bool read_chunk_esds(struct mp4_parse_ctx *ctx, size_t chunk_len)
#endif
{
    off_t box_end;
    uint8_t tag;
    uint32_t descr_len;

    if (chunk_len < 12)
        return false;
    box_end = ctx->stream.pos + (off_t)(chunk_len - 8);

    /* version + flags */
    stream_read_uint32(&ctx->stream);

    /* ES_Descriptor (tag 0x03) */
    tag = stream_read_uint8(&ctx->stream);
    descr_len = read_mp4_descr_length(&ctx->stream);
    (void)descr_len;

    if (tag == 0x03)
    {
        /* ES_ID(2) + streamPriority(1) */
        stream_skip(&ctx->stream, 3);
    }
    else
    {
        /* Non-standard: skip 2 bytes instead */
        stream_skip(&ctx->stream, 2);
    }

    /* DecoderConfigDescriptor (tag 0x04) */
    tag = stream_read_uint8(&ctx->stream);
    descr_len = read_mp4_descr_length(&ctx->stream);
    (void)descr_len;

    if (tag != 0x04)
    {
        off_t remaining = box_end - ctx->stream.pos;

        if (remaining < 0)
            return false;
        stream_skip(&ctx->stream, (size_t)remaining);
        return !ctx->stream.eof;
    }

    /* objectTypeIndication(1) + streamType(1) + bufferSizeDB(3) +
       maxBitrate(4) + avgBitrate(4) = 13 bytes */
    ctx->trak_object = stream_read_uint8(&ctx->stream);
    stream_skip(&ctx->stream, 12);

    /* DecoderSpecificInfo (tag 0x05) = AudioSpecificConfig */
    tag = stream_read_uint8(&ctx->stream);
    descr_len = read_mp4_descr_length(&ctx->stream);

    if (tag == 0x05 && descr_len > 0)
    {
#if (HAVE_HW_VIDEO_DECODER & VIDEO_MPEG4)
        if (descr_len > cap)
            descr_len = cap;

        *dst_len = descr_len;
        stream_read(&ctx->stream, dst, descr_len);
#else
        if (descr_len > sizeof(ctx->res->audio_codecdata))
            descr_len = sizeof(ctx->res->audio_codecdata);

        ctx->res->audio_codecdata_len = descr_len;
        stream_read(&ctx->stream, ctx->res->audio_codecdata, descr_len);
#endif
    }

    /* Skip any trailing descriptors (SLConfigDescriptor etc.) */
    {
        off_t remaining = box_end - ctx->stream.pos;
        if (remaining > 0)
            stream_skip(&ctx->stream, (size_t)remaining);
    }

    return !ctx->stream.eof && ctx->stream.pos == box_end;
}

/* The sample rates up to 48 kHz the target plays */
static bool audio_rate_plays(uint32_t rate)
{
    static const uint32_t rates[] =
    {
        HW_HAVE_8_(8000,) HW_HAVE_11_(11025,) HW_HAVE_12_(12000,)
        HW_HAVE_16_(16000,) HW_HAVE_22_(22050,) HW_HAVE_24_(24000,)
        HW_HAVE_32_(32000,) HW_HAVE_44_(44100,) HW_HAVE_48_(48000,)
    };

    for (unsigned i = 0; i < ARRAYLEN(rates); i++)
        if (rates[i] == rate)
            return true;
    return false;
}

/* The integer value of an IEEE 754 double, or 0 */
static uint32_t double_integer(uint32_t hi, uint32_t lo)
{
    int exponent = (int)((hi >> 20) & 0x7ff) - 1075;
    uint64_t mantissa = ((uint64_t)(hi & 0xfffff) | 0x100000) << 32 | lo;

    if (hi >> 31 || exponent > -21 || exponent < -52 ||
        mantissa & ((UINT64_C(1) << -exponent) - 1))
        return 0;
    return mantissa >> -exponent;
}

/* A sample entry of uncompressed audio */
static bool pcm_entry(uint32_t format)
{
    static const uint32_t formats[] =
    {
        MAKEFOURCC('r','a','w',' '), MAKEFOURCC('t','w','o','s'),
        MAKEFOURCC('s','o','w','t'), MAKEFOURCC('i','n','2','4'),
        MAKEFOURCC('i','n','3','2'), MAKEFOURCC('f','l','3','2'),
        MAKEFOURCC('f','l','6','4'), MAKEFOURCC('u','l','a','w'),
        MAKEFOURCC('a','l','a','w'), MAKEFOURCC('l','p','c','m'),
        MAKEFOURCC('i','p','c','m'), MAKEFOURCC('f','p','c','m')
    };

    for (unsigned i = 0; i < ARRAYLEN(formats); i++)
        if (formats[i] == format)
            return true;
    return false;
}

/* Uncompressed audio of a sample entry, as wav.codec or aiff.codec plays
 * it: in mono or stereo, at a rate the target plays, of 8 to 32 bits a
 * sample, or 32 or 64 bits of floating point. Returns 'sowt' for a WAVE
 * header, 'twos' for an AIFF-C header, else 0. */
static uint32_t pcm_audio(struct mp4_parse_ctx *ctx, uint32_t format,
                          uint16_t version,
                          const struct pcm_description *pcm)
{
    uint32_t channels = ctx->a_entry_channels, bits = pcm->bits;
    uint32_t rate = ctx->res->audio_sample_rate;
    bool little = pcm->little == 1, sign = true, real = false;
    uint32_t tag = 1;

    if (version == 2)
    {
        channels = pcm->channels;
        rate = pcm->rate;
    }
    switch (format)
    {
        case MAKEFOURCC('r','a','w',' '):
            bits = 8;
            sign = false;
            break;
        case MAKEFOURCC('t','w','o','s'):
            little = false;
            break;
        case MAKEFOURCC('s','o','w','t'):
            little = true;
            break;
        case MAKEFOURCC('i','n','2','4'):
            bits = 24;
            break;
        case MAKEFOURCC('i','n','3','2'):
            bits = 32;
            break;
        case MAKEFOURCC('f','l','3','2'):
            bits = 32;
            real = true;
            break;
        case MAKEFOURCC('f','l','6','4'):
            bits = 64;
            real = true;
            break;
        case MAKEFOURCC('u','l','a','w'):
        case MAKEFOURCC('a','l','a','w'):
            bits = 8;
            tag = format == MAKEFOURCC('u','l','a','w') ? 7 : 6;
            little = true;
            break;
        case MAKEFOURCC('l','p','c','m'):
            /* float, big endian, signed integer, not interleaved */
            if (version != 2 || (pcm->flags & 32 && channels > 1))
                return 0;
            real = pcm->flags & 1;
            little = !(pcm->flags & 2);
            sign = pcm->flags & 4 || real;
            break;
        case MAKEFOURCC('i','p','c','m'):
        case MAKEFOURCC('f','p','c','m'):
            /* ISO sample entries of version 0 with a 'pcmC' */
            if (version != 0 || pcm->little < 0)
                return 0;
            real = format == MAKEFOURCC('f','p','c','m');
            break;
        default:
            return 0;
    }
    if (version == 2)
        bits = pcm->bits;
    if (channels < 1 || channels > 2 || !audio_rate_plays(rate) ||
        (real ? bits != 32 && bits != 64 :
                bits & 7 || bits < 8 || bits > 32 || (!sign && bits != 8)) ||
        (pcm->frame_bytes && pcm->frame_bytes != channels * bits / 8))
        return 0;
    ctx->a_entry_channels = channels;
    ctx->res->audio_sample_rate = rate;
    ctx->res->audio_block_align = channels * bits / 8;
    ctx->a_pcm_bits = bits;
    /* a WAVE header for little-endian samples, which are unsigned in 8
     * bits, and for A-law and mu-law; an AIFF-C header for the others */
    if (tag != 1 || (bits == 8 ? !sign : little))
    {
        ctx->a_pcm_tag = real ? 3 : tag;
        return MAKEFOURCC('s','o','w','t');
    }
    ctx->a_pcm_tag = !real ? MAKEFOURCC('N','O','N','E') :
                     bits == 32 ? MAKEFOURCC('f','l','3','2') :
                                  MAKEFOURCC('f','l','6','4');
    return MAKEFOURCC('t','w','o','s');
}

/* Parse stsd for audio: expects mp4a sample entry.
 * mp4a layout: reserved(6) + data_ref_index(2) + reserved(8) +
 *   channels(2) + sample_size(2) + packet_size(2) + sample_rate(4, 16.16 FP) +
 *   reserved(2) + sub-boxes (esds, etc.) */
static bool read_chunk_stsd_audio(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    size_t size_remaining;
    uint32_t numentries, i;
    uint16_t version = 0;
    struct pcm_description pcm = { .little = -1 };

    if (chunk_len < 16)
        return false;
    size_remaining = chunk_len - 8;
    stream_read_uint32(&ctx->stream); /* version + flags */
    size_remaining -= 4;

    numentries = stream_read_uint32(&ctx->stream);
    size_remaining -= 4;

    for (i = 0; i < numentries && size_remaining > 8; i++)
    {
        uint32_t entry_size = stream_read_uint32(&ctx->stream);
        uint32_t format = stream_read_uint32(&ctx->stream);
        uint32_t entry_remaining = entry_size - 8;

        note_box(ctx, format);

        if (entry_size <= 8 || entry_size > size_remaining)
            return false;

        if (i == 0)
            ctx->trak_format = format;
        if (i == 0 && (format == MAKEFOURCC('m','p','4','a') ||
                       format == MAKEFOURCC('.','m','p','3') ||
                       format == MAKEFOURCC('a','l','a','c') ||
                       format == MAKEFOURCC('a','c','-','3') ||
                       format == MAKEFOURCC('f','L','a','C') ||
                       format == MAKEFOURCC('O','p','u','s') ||
                       pcm_entry(format)))
        {
            if (entry_remaining < 28)
                return false;
            ctx->res->audio_format = format;

            /* reserved(6) + data_ref_index(2) */
            stream_skip(&ctx->stream, 8);
            entry_remaining -= 8;

            /* version(2) + revision(2) + vendor(4): QuickTime sound
               description versions 1 and 2 append 16 and 36 bytes */
            version = stream_read_uint16(&ctx->stream);
            stream_skip(&ctx->stream, 6);
            entry_remaining -= 8;

            /* channelCount(2) + sampleSize(2) + compressionID(2) +
               packetSize(2) = 8 bytes */
            ctx->a_entry_channels = stream_read_uint16(&ctx->stream);
            pcm.bits = stream_read_uint16(&ctx->stream);
            stream_skip(&ctx->stream, 4);
            entry_remaining -= 8;

            /* sampleRate: 16.16 fixed-point, 4 bytes */
            {
                uint32_t sr_fp = stream_read_uint32(&ctx->stream);
                ctx->res->audio_sample_rate = sr_fp >> 16;
            }
            entry_remaining -= 4;

            if (version == 1 || version == 2)
            {
                uint32_t extra = version == 1 ? 16 : 36;

                if (entry_remaining < extra)
                    return false;
                if (version == 1)
                {
                    /* samples and bytes per packet, bytes per frame and
                     * per sample */
                    stream_skip(&ctx->stream, 8);
                    pcm.frame_bytes = stream_read_uint32(&ctx->stream);
                    stream_skip(&ctx->stream, 4);
                }
                else
                {
                    /* its size, the rate as a double, the channels, a
                     * constant, the bits, flags, then bytes and frames of
                     * a packet */
                    uint32_t hi, frames;

                    stream_skip(&ctx->stream, 4);
                    hi = stream_read_uint32(&ctx->stream);
                    pcm.rate = double_integer(hi,
                                              stream_read_uint32(&ctx->stream));
                    pcm.channels = stream_read_uint32(&ctx->stream);
                    stream_skip(&ctx->stream, 4);
                    pcm.bits = stream_read_uint32(&ctx->stream);
                    pcm.flags = stream_read_uint32(&ctx->stream);
                    pcm.frame_bytes = stream_read_uint32(&ctx->stream);
                    frames = stream_read_uint32(&ctx->stream);
                    if (frames != 1)
                        pcm.frame_bytes = UINT32_MAX;
                }
                entry_remaining -= extra;
            }

            /* Walk sub-boxes for esds */
            while (entry_remaining > 8)
            {
                uint32_t sub_len = stream_read_uint32(&ctx->stream);
                uint32_t sub_id  = stream_read_uint32(&ctx->stream);
                note_box(ctx, sub_id);

                if (sub_len <= 8 || sub_len > entry_remaining)
                {
                    entry_remaining -= 8;
                    break;
                }

                if (sub_id == MAKEFOURCC('e','s','d','s'))
                {
#if (HAVE_HW_VIDEO_DECODER & VIDEO_MPEG4)
                    if (!read_chunk_esds(ctx, sub_len,
                                         ctx->res->audio_codecdata,
                                         &ctx->res->audio_codecdata_len,
                                         sizeof(ctx->res->audio_codecdata)))
#else
                    if (!read_chunk_esds(ctx, sub_len))
#endif
                        return false;
                }
                else if (sub_id == MAKEFOURCC('w','a','v','e'))
                {
                    /* QuickTime keeps esds inside wave: walk its children */
                    entry_remaining -= 8;
                    continue;
                }
                else if (sub_id == MAKEFOURCC('a','l','a','c') &&
                         sub_len == 36)
                {
                    /* the ALAC configuration atom, as aac.codec's demuxer
                     * hands it to alac.codec */
                    rb->memcpy(ctx->res->audio_codecdata, "\0\0\0$alac", 8);
                    if (!stream_read(&ctx->stream,
                                     ctx->res->audio_codecdata + 8, 28))
                        return false;
                    ctx->res->audio_codecdata_len = 36;
                }
                else if (sub_id == MAKEFOURCC('d','f','L','a') &&
                         sub_len >= 8 + 4 + 4 + 34)
                {
                    /* version and flags, then FLAC metadata blocks, the
                     * first one STREAMINFO: in front of the frames, as
                     * the only block, it starts the stream for
                     * flac.codec */
                    uint8_t *c = ctx->res->audio_codecdata;

                    stream_read_uint32(&ctx->stream);
                    rb->memcpy(c, "fLaC", 4);
                    if (!stream_read(&ctx->stream, c + 4, 4 + 34))
                        return false;
                    ctx->res->audio_codecdata_len = 0;
                    if ((c[4] & 0x7f) == 0 && c[5] == 0 && c[6] == 0 &&
                        c[7] == 34)
                    {
                        c[4] = 0x80;
                        ctx->res->audio_codecdata_len = 4 + 4 + 34;
                    }
                    stream_skip(&ctx->stream, sub_len - 8 - 4 - 4 - 34);
                }
                else if (sub_id == MAKEFOURCC('d','O','p','s') &&
                         sub_len > 8 + 10 &&
                         sub_len <= 8 + sizeof(ctx->res->audio_codecdata))
                {
                    /* the Opus identification header, in big endian */
                    ctx->res->audio_codecdata_len = sub_len - 8;
                    if (!stream_read(&ctx->stream, ctx->res->audio_codecdata,
                                     sub_len - 8))
                        return false;
                }
                else if (sub_id == MAKEFOURCC('e','n','d','a') &&
                         sub_len == 10)
                {
                    /* QuickTime's byte order of the samples */
                    pcm.little = stream_read_uint16(&ctx->stream) != 0;
                }
                else if (sub_id == MAKEFOURCC('p','c','m','C') &&
                         sub_len == 14)
                {
                    /* ISO PCM: version and flags, format flags (bit 0:
                     * little endian), bits of a sample */
                    stream_read_uint32(&ctx->stream);
                    pcm.little = stream_read_uint8(&ctx->stream) & 1;
                    pcm.bits = stream_read_uint8(&ctx->stream);
                }
                else
                {
                    stream_skip(&ctx->stream, sub_len - 8);
                }

                entry_remaining -= sub_len;
            }

            if (entry_remaining > 0)
                stream_skip(&ctx->stream, entry_remaining);
        }
        else
        {
            stream_skip(&ctx->stream, entry_remaining);
        }

        size_remaining -= entry_size;
    }

    if (size_remaining > 0)
        stream_skip(&ctx->stream, size_remaining);

    (void)version;
    ctx->trak_audio = 0;
    if (ctx->trak_format == MAKEFOURCC('m','p','4','a') &&
        (ctx->trak_object == 0x40 || ctx->trak_object == 0x67) &&
        aac_config_supported(ctx->res->audio_codecdata,
                             ctx->res->audio_codecdata_len))
        ctx->trak_audio = MAKEFOURCC('m','p','4','a');
    /* MPEG-1 and MPEG-2 audio; the layer is in the frames */
    else if ((ctx->trak_format == MAKEFOURCC('m','p','4','a') &&
              (ctx->trak_object == 0x6b || ctx->trak_object == 0x69)) ||
             ctx->trak_format == MAKEFOURCC('.','m','p','3'))
        ctx->trak_audio = MAKEFOURCC('.','m','p','3');
    /* AC-3, which a52.codec mixes down to stereo; not E-AC-3 */
    else if (ctx->trak_format == MAKEFOURCC('a','c','-','3') ||
             (ctx->trak_format == MAKEFOURCC('m','p','4','a') &&
              ctx->trak_object == 0xa5))
        ctx->trak_audio = MAKEFOURCC('a','c','-','3');
    /* ALAC of up to 4096 samples per frame, in mono or stereo, of 16 or
     * 24 bits: what alac.codec decodes */
    else if (pcm_entry(ctx->trak_format))
        ctx->trak_audio = pcm_audio(ctx, ctx->trak_format, version, &pcm);
    /* FLAC of a fixed block size of up to 8192 samples, in mono or
     * stereo, of up to 24 bits, at a rate the target plays */
    else if (ctx->trak_format == MAKEFOURCC('f','L','a','C') &&
             ctx->res->audio_codecdata_len == 42)
    {
        const uint8_t *c = ctx->res->audio_codecdata + 8;
        uint32_t block = c[0] << 8 | c[1], largest = c[2] << 8 | c[3];
        uint32_t rate = (uint32_t)c[10] << 12 | c[11] << 4 | c[12] >> 4;
        uint32_t channels = ((c[12] >> 1) & 7) + 1;
        uint32_t bits = ((c[12] & 1) << 4 | c[13] >> 4) + 1;

        if (block >= 16 && block <= 8192 && block == largest &&
            channels <= 2 && bits <= 24 && audio_rate_plays(rate))
        {
            ctx->trak_audio = MAKEFOURCC('f','L','a','C');
            ctx->res->audio_sample_rate = rate;
            ctx->a_entry_channels = channels;
        }
    }
    else if (ctx->trak_format == MAKEFOURCC('a','l','a','c') &&
             ctx->res->audio_codecdata_len == 36)
    {
        const uint8_t *c = ctx->res->audio_codecdata + 12;
        uint32_t frame = (uint32_t)c[0] << 24 | c[1] << 16 | c[2] << 8 |
                         c[3];
        uint32_t rate = (uint32_t)c[20] << 24 | c[21] << 16 | c[22] << 8 |
                        c[23];

        if (frame && frame <= 4096 && (c[5] == 16 || c[5] == 24) &&
            (c[9] == 1 || c[9] == 2) && rate)
        {
            ctx->trak_audio = MAKEFOURCC('a','l','a','c');
            ctx->res->audio_sample_rate = rate;
            ctx->a_entry_channels = c[9];
        }
    }
    /* Opus of one stream, in mono or stereo, as opus.codec decodes it */
    else if (ctx->trak_format == MAKEFOURCC('O','p','u','s'))
    {
        const uint8_t *c = ctx->res->audio_codecdata;
        uint32_t len = ctx->res->audio_codecdata_len, channels = c[1];

        if (len >= 11 && c[0] == 0 && (channels == 1 || channels == 2) &&
            (c[10] == 0 ? len == 11 :
             c[10] == 1 && len == 13 + channels && c[11] == 1 &&
             c[12] == channels - 1 && c[13] == 0 &&
             (channels == 1 || c[14] == 1)))
        {
            ctx->trak_audio = MAKEFOURCC('O','p','u','s');
            ctx->res->audio_sample_rate = 48000;
            ctx->a_entry_channels = channels;
        }
    }
    ctx->trak_supported = ctx->trak_audio;
    return !ctx->stream.eof;
}

static bool read_chunk_stsz_audio(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    size_t size_remaining;
    uint32_t default_size;
    uint32_t numsizes;

    if (chunk_len < 20)
        return false;
    size_remaining = chunk_len - 8;

    stream_read_uint32(&ctx->stream);
    size_remaining -= 4;

    default_size = stream_read_uint32(&ctx->stream);
    size_remaining -= 4;

    numsizes = stream_read_uint32(&ctx->stream);
    size_remaining -= 4;

    if (default_size == 0 && numsizes > size_remaining / 4)
        return false;
    ctx->res->audio_num_samples = numsizes;
    ctx->a_stsz_default = default_size;
    ctx->a_stsz_pos = ctx->stream.pos;
    stream_skip(&ctx->stream, size_remaining);
    return !ctx->stream.eof;
}

static bool read_audio_table_count(struct mp4_parse_ctx *ctx,
                                   size_t chunk_len, size_t entry_size,
                                   uint32_t *count)
{
    size_t size_remaining;
    uint32_t numentries;

    if (chunk_len < 16)
        return false;
    size_remaining = chunk_len - 8;
    stream_read_uint32(&ctx->stream);
    size_remaining -= 4;
    numentries = stream_read_uint32(&ctx->stream);
    size_remaining -= 4;
    if (entry_size == 0 || numentries > size_remaining / entry_size)
        return false;
    *count = numentries;
    ctx->table_pos = ctx->stream.pos;
    stream_skip(&ctx->stream, size_remaining);
    return !ctx->stream.eof;
}

static bool read_chunk_stsc_audio(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    bool ok = read_audio_table_count(ctx, chunk_len, 12,
                                     &ctx->res->audio_num_stsc);

    ctx->a_stsc_pos = ctx->table_pos;
    return ok;
}

static bool read_chunk_stco_audio(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    bool ok = read_audio_table_count(ctx, chunk_len, 4,
                                     &ctx->res->audio_num_stco);

    ctx->a_stco_pos = ctx->table_pos;
    ctx->a_stco_width = 4;
    return ok;
}

static bool read_chunk_co64_audio(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    bool ok = read_audio_table_count(ctx, chunk_len, 8,
                                     &ctx->res->audio_num_stco);

    ctx->a_stco_pos = ctx->table_pos;
    ctx->a_stco_width = 8;
    return ok;
}

/* Audio sample table container */
static bool read_chunk_stbl_audio(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    size_t size_remaining = chunk_len - 8;

    while (size_remaining >= 8)
    {
        uint32_t sub_len = stream_read_uint32(&ctx->stream);
        uint32_t sub_id  = stream_read_uint32(&ctx->stream);
        note_box(ctx, sub_id);

        if (sub_len < 8 || sub_len > size_remaining)
            return false;

        /* the survey reads only the sample description */
        if (ctx->survey && sub_id != MAKEFOURCC('s','t','s','d'))
            sub_id = 0;
        switch (sub_id)
        {
            case MAKEFOURCC('s','t','s','d'):
                if (!read_chunk_stsd_audio(ctx, sub_len))
                    return false;
                break;
            case MAKEFOURCC('s','t','s','z'):
                if (!read_chunk_stsz_audio(ctx, sub_len))
                    return false;
                break;
            case MAKEFOURCC('s','t','s','c'):
                if (!read_chunk_stsc_audio(ctx, sub_len))
                    return false;
                break;
            case MAKEFOURCC('s','t','c','o'):
                if (!read_chunk_stco_audio(ctx, sub_len))
                    return false;
                break;
            case MAKEFOURCC('c','o','6','4'):
                if (!read_chunk_co64_audio(ctx, sub_len))
                    return false;
                break;
            case MAKEFOURCC('s','t','t','s'):
            {
                /* the duration of the first packet, and whether all but
                 * the last one last as long */
                uint32_t entries, count;

                ctx->a_delta = ctx->a_delta_count = ctx->a_last_delta = 0;
                if (sub_len < 24)
                {
                    stream_skip(&ctx->stream, sub_len - 8);
                    break;
                }
                stream_read_uint32(&ctx->stream);
                entries = stream_read_uint32(&ctx->stream);
                count = stream_read_uint32(&ctx->stream);
                ctx->a_delta = stream_read_uint32(&ctx->stream);
                if (!entries)
                    ctx->a_delta = 0;
                else if (entries == 1 && count)
                {
                    ctx->a_delta_count = count - 1;
                    ctx->a_last_delta = ctx->a_delta;
                }
                else if (entries == 2 && sub_len >= 32)
                {
                    ctx->a_delta_count = count;
                    if (stream_read_uint32(&ctx->stream) == 1)
                        ctx->a_last_delta = stream_read_uint32(&ctx->stream);
                    else
                        stream_skip(&ctx->stream, 4);
                    stream_skip(&ctx->stream, sub_len - 32);
                    break;
                }
                stream_skip(&ctx->stream, sub_len - 24);
                break;
            }
            /* No stss for audio; all AAC frames are sync samples */
            default:
                stream_skip(&ctx->stream, sub_len - 8);
                break;
        }

        size_remaining -= sub_len;
    }

    return !ctx->stream.eof && size_remaining == 0;
}

/* stts - time-to-sample table */
static bool read_chunk_stts(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    size_t size_remaining;
    uint32_t numentries, i, fill;

    if (chunk_len < 16)
        return false;
    size_remaining = chunk_len - 8;
    stream_read_uint32(&ctx->stream); /* version + flags */
    size_remaining -= 4;

    numentries = stream_read_uint32(&ctx->stream);
    size_remaining -= 4;

    if (numentries > size_remaining / 8)
        return false;

    ctx->res->num_stts = numentries;
    fill = ctx->res->stts == NULL ? 0 : MIN(numentries, ctx->res->stts_cap);
    if (!stream_read(&ctx->stream, ctx->res->stts,
                     (size_t)fill * sizeof(ctx->res->stts[0])))
        return false;
    size_remaining -= (size_t)fill * 8;
    for (i = 0; i < fill; i++)
    {
        ctx->res->stts[i].sample_count =
            betoh32(ctx->res->stts[i].sample_count);
        ctx->res->stts[i].sample_delta =
            betoh32(ctx->res->stts[i].sample_delta);
    }

    if (size_remaining > 0)
        stream_skip(&ctx->stream, size_remaining);

    return true;
}

/* stsz - sample sizes */
static bool read_chunk_stsz(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    size_t size_remaining;
    uint32_t default_size, numsizes, i;

    if (chunk_len < 20)
        return false;
    size_remaining = chunk_len - 8;
    stream_read_uint32(&ctx->stream); /* version + flags */
    size_remaining -= 4;

    default_size = stream_read_uint32(&ctx->stream);
    size_remaining -= 4;

    numsizes = stream_read_uint32(&ctx->stream);
    size_remaining -= 4;

    if (default_size == 0 && numsizes > size_remaining / 4)
        return false;
    ctx->res->num_samples = numsizes;

    if (default_size != 0)
    {
        /* All samples same size */
        uint32_t cap = ctx->res->sample_sizes == NULL ? 0 :
            MIN(numsizes, ctx->res->sample_sizes_cap);
        for (i = 0; i < cap; i++)
            ctx->res->sample_sizes[i] = default_size;

        if (size_remaining > 0)
            stream_skip(&ctx->stream, size_remaining);
        return true;
    }

    /* Variable sample sizes */
    {
        uint32_t cap = ctx->res->sample_sizes == NULL ? 0 :
            MIN(numsizes, ctx->res->sample_sizes_cap);
        if (!stream_read_uint32_array(&ctx->stream,
                                      ctx->res->sample_sizes, cap))
            return false;
        size_remaining -= (size_t)cap * 4;
        /* Skip remaining if we hit our cap */
        if (numsizes > cap)
        {
            size_t skip = (size_t)(numsizes - cap) * 4;

            stream_skip(&ctx->stream, skip);
            size_remaining -= skip;
        }
    }

    if (size_remaining > 0)
        stream_skip(&ctx->stream, size_remaining);

    return true;
}

/* stsc - sample-to-chunk table */
static bool read_chunk_stsc(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    size_t size_remaining;
    uint32_t numentries, i, fill;

    if (chunk_len < 16)
        return false;
    size_remaining = chunk_len - 8;
    stream_read_uint32(&ctx->stream); /* version + flags */
    size_remaining -= 4;

    numentries = stream_read_uint32(&ctx->stream);
    size_remaining -= 4;

    if (numentries > size_remaining / 12)
        return false;
    ctx->res->num_stsc = numentries;
    fill = ctx->res->stsc == NULL ? 0 :
        MIN(numentries, ctx->res->stsc_cap);

    if (!stream_read(&ctx->stream, ctx->res->stsc,
                     (size_t)fill * sizeof(ctx->res->stsc[0])))
        return false;
    size_remaining -= (size_t)fill * 12;
    for (i = 0; i < fill; i++)
    {
        ctx->res->stsc[i].first_chunk =
            betoh32(ctx->res->stsc[i].first_chunk);
        ctx->res->stsc[i].samples_per_chunk =
            betoh32(ctx->res->stsc[i].samples_per_chunk);
        ctx->res->stsc[i].sample_desc_index =
            betoh32(ctx->res->stsc[i].sample_desc_index);
    }

    if (numentries > fill)
    {
        size_t skip = (size_t)(numentries - fill) * 12;

        stream_skip(&ctx->stream, skip);
        size_remaining -= skip;
    }

    if (size_remaining > 0)
        stream_skip(&ctx->stream, size_remaining);

    return true;
}

/* stco - chunk offset table */
static bool read_chunk_stco(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    size_t size_remaining;
    uint32_t numentries, cap;

    if (chunk_len < 16)
        return false;
    size_remaining = chunk_len - 8;
    stream_read_uint32(&ctx->stream); /* version + flags */
    size_remaining -= 4;

    numentries = stream_read_uint32(&ctx->stream);
    size_remaining -= 4;

    if (numentries > size_remaining / 4)
        return false;
    ctx->res->num_stco = numentries; /* real count from file */
    cap = ctx->res->chunk_offsets == NULL ? 0 :
        MIN(numentries, ctx->res->chunk_offsets_cap);

    if (!stream_read_uint32_array(&ctx->stream,
                                  ctx->res->chunk_offsets, cap))
        return false;
    size_remaining -= (size_t)cap * 4;

    if (numentries > cap)
    {
        size_t skip = (size_t)(numentries - cap) * 4;

        stream_skip(&ctx->stream, skip);
        size_remaining -= skip;
    }

    if (size_remaining > 0)
        stream_skip(&ctx->stream, size_remaining);

    return true;
}

/* co64 - 64-bit chunk offset table (for files >4GB).
 * Reads 64-bit offsets but truncates to 32-bit.
 * Files with chunk offsets >4GB are not supported. */
static bool read_chunk_co64(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    size_t size_remaining;
    uint32_t numentries, i, cap;

    if (chunk_len < 16)
        return false;
    size_remaining = chunk_len - 8;
    stream_read_uint32(&ctx->stream); /* version + flags */
    size_remaining -= 4;

    numentries = stream_read_uint32(&ctx->stream);
    size_remaining -= 4;

    if (numentries > size_remaining / 8)
        return false;
    ctx->res->num_stco = numentries; /* real count from file */
    cap = ctx->res->chunk_offsets == NULL ? 0 :
        MIN(numentries, ctx->res->chunk_offsets_cap);

    for (i = 0; i < cap; i++)
    {
        uint32_t hi = stream_read_uint32(&ctx->stream);
        uint32_t lo = stream_read_uint32(&ctx->stream);
        if (hi != 0)
            return false;
        ctx->res->chunk_offsets[i] = lo;
        size_remaining -= 8;
    }

    if (numentries > cap)
    {
        size_t skip = (size_t)(numentries - cap) * 8;

        stream_skip(&ctx->stream, skip);
        size_remaining -= skip;
    }

    if (size_remaining > 0)
        stream_skip(&ctx->stream, size_remaining);

    return true;
}

/* stss - sync sample (keyframe) table */
static bool read_chunk_stss(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    size_t size_remaining;
    uint32_t numentries;
    uint32_t cap;

    if (chunk_len < 16)
        return false;
    size_remaining = chunk_len - 8;
    stream_read_uint32(&ctx->stream); /* version + flags */
    size_remaining -= 4;

    numentries = stream_read_uint32(&ctx->stream);
    size_remaining -= 4;

    if (numentries > size_remaining / 4)
        return false;
    ctx->res->num_stss = numentries;
    cap = ctx->res->sync_samples == NULL ? 0 :
        MIN(numentries, ctx->res->sync_samples_cap);

    if (!stream_read_uint32_array(&ctx->stream,
                                  ctx->res->sync_samples, cap))
        return false;
    size_remaining -= (size_t)cap * 4;

    if (numentries > cap)
    {
        size_t skip = (size_t)(numentries - cap) * 4;

        stream_skip(&ctx->stream, skip);
        size_remaining -= skip;
    }

    if (size_remaining > 0)
        stream_skip(&ctx->stream, size_remaining);

    return true;
}

/* stbl - sample table container */
static bool read_chunk_stbl(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    size_t size_remaining = chunk_len - 8;

    while (size_remaining >= 8)
    {
        uint32_t sub_len = stream_read_uint32(&ctx->stream);
        uint32_t sub_id  = stream_read_uint32(&ctx->stream);
        note_box(ctx, sub_id);

        if (sub_len < 8 || sub_len > size_remaining)
            return false;

        if (ctx->survey && sub_id != MAKEFOURCC('s','t','s','d'))
            sub_id = 0;
        switch (sub_id)
        {
            case MAKEFOURCC('s','t','s','d'):
                if (!read_chunk_stsd_video(ctx, sub_len))
                    return false;
                break;
            case MAKEFOURCC('s','t','t','s'):
                if (!read_chunk_stts(ctx, sub_len))
                    return false;
                break;
            case MAKEFOURCC('s','t','s','z'):
                if (!read_chunk_stsz(ctx, sub_len))
                    return false;
                break;
            case MAKEFOURCC('s','t','s','c'):
                if (!read_chunk_stsc(ctx, sub_len))
                    return false;
                break;
            case MAKEFOURCC('s','t','c','o'):
                if (!read_chunk_stco(ctx, sub_len))
                    return false;
                break;
            case MAKEFOURCC('c','o','6','4'):
                if (!read_chunk_co64(ctx, sub_len))
                    return false;
                break;
            case MAKEFOURCC('s','t','s','s'):
                if (!read_chunk_stss(ctx, sub_len))
                    return false;
                break;
            case MAKEFOURCC('c','t','t','s'):
                /* read once the other tables are */
                stream_read_uint32(&ctx->stream);
                ctx->ctts_entries = stream_read_uint32(&ctx->stream);
                ctx->ctts_pos = ctx->stream.pos;
                if (sub_len < 16 ||
                    ctx->ctts_entries > (sub_len - 16) / 8)
                    return false;
                stream_skip(&ctx->stream, sub_len - 16);
                break;
            default:
                stream_skip(&ctx->stream, sub_len - 8);
                break;
        }

        size_remaining -= sub_len;
    }

    return !ctx->stream.eof && size_remaining == 0;
}

/* minf - accepts vmhd (video) instead of smhd (audio) */
static bool read_chunk_minf(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    size_t size_remaining = chunk_len - 8;

    /* Walk sub-boxes, look for vmhd to confirm video, then find stbl */
    while (size_remaining >= 8)
    {
        uint32_t sub_len = stream_read_uint32(&ctx->stream);
        uint32_t sub_id  = stream_read_uint32(&ctx->stream);
        note_box(ctx, sub_id);

        if (sub_len < 8 || sub_len > size_remaining)
            return false;

        switch (sub_id)
        {
            case MAKEFOURCC('v','m','h','d'):
                /* Video media header confirms this is a video track */
                ctx->in_video_trak = true;
                stream_skip(&ctx->stream, sub_len - 8);
                break;
            case MAKEFOURCC('s','m','h','d'):
                /* Sound media header confirms this is an audio track */
                ctx->in_video_trak = false;
                ctx->in_audio_trak = true;
                stream_skip(&ctx->stream, sub_len - 8);
                break;
            case MAKEFOURCC('s','t','b','l'):
                if (ctx->in_video_trak)
                {
                    if (!read_chunk_stbl(ctx, sub_len))
                        return false;
                }
                else if (ctx->in_audio_trak)
                {
                    if (!read_chunk_stbl_audio(ctx, sub_len))
                        return false;
                }
                else
                {
                    stream_skip(&ctx->stream, sub_len - 8);
                }
                break;
            default:
                stream_skip(&ctx->stream, sub_len - 8);
                break;
        }

        size_remaining -= sub_len;
    }

    return !ctx->stream.eof && size_remaining == 0;
}

/* mdhd - media header (extract timescale) */
static bool read_chunk_mdhd(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    size_t size_remaining;
    uint32_t version;

    if (chunk_len < 28)
        return false;
    size_remaining = chunk_len - 8;
    version = stream_read_uint32(&ctx->stream); /* version + flags */
    size_remaining -= 4;

    {
        uint32_t ts;

        if ((version >> 24) == 0)
        {
            /* Version 0: 4-byte fields */
            stream_skip(&ctx->stream, 4); /* creation_time */
            stream_skip(&ctx->stream, 4); /* modification_time */
            ts = stream_read_uint32(&ctx->stream);
            stream_skip(&ctx->stream, 4); /* duration */
            size_remaining -= 16;
        }
        else if ((version >> 24) == 1)
        {
            if (chunk_len < 40)
                return false;
            /* Version 1: 8-byte fields */
            stream_skip(&ctx->stream, 8); /* creation_time */
            stream_skip(&ctx->stream, 8); /* modification_time */
            ts = stream_read_uint32(&ctx->stream);
            stream_skip(&ctx->stream, 8); /* duration */
            size_remaining -= 28;
        }
        else
        {
            return false;
        }

        /* Save pending; commit at end of trak once type is known.
         * mdhd comes before hdlr in mdia, so track type isn't known yet. */
        ctx->pending_timescale = ts;
    }

    if (size_remaining > 0)
        stream_skip(&ctx->stream, size_remaining);

    return true;
}

/* hdlr - handler reference (check for 'vide') */
static bool read_chunk_hdlr(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    size_t size_remaining;
    uint32_t handler_type;

    if (chunk_len < 20)
        return false;
    size_remaining = chunk_len - 8;
    stream_read_uint32(&ctx->stream); /* version + flags */
    stream_read_uint32(&ctx->stream); /* pre_defined */
    handler_type = stream_read_uint32(&ctx->stream);
    size_remaining -= 12;

    ctx->in_video_trak = false;
    ctx->in_audio_trak = false;

    if (handler_type == MAKEFOURCC('v','i','d','e'))
        ctx->in_video_trak = true;
    else if (handler_type == MAKEFOURCC('s','o','u','n'))
        ctx->in_audio_trak = true;

    if (size_remaining > 0)
        stream_skip(&ctx->stream, size_remaining);

    return true;
}

/* mdia - media container */
static bool read_chunk_mdia(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    size_t size_remaining = chunk_len - 8;

    while (size_remaining >= 8)
    {
        uint32_t sub_len = stream_read_uint32(&ctx->stream);
        uint32_t sub_id  = stream_read_uint32(&ctx->stream);
        note_box(ctx, sub_id);

        if (sub_len < 8 || sub_len > size_remaining)
            return false;

        switch (sub_id)
        {
            case MAKEFOURCC('m','d','h','d'):
                if (!read_chunk_mdhd(ctx, sub_len))
                    return false;
                break;
            case MAKEFOURCC('h','d','l','r'):
                if (!read_chunk_hdlr(ctx, sub_len))
                    return false;
                break;
            case MAKEFOURCC('m','i','n','f'):
                if (!read_chunk_minf(ctx, sub_len))
                    return false;
                break;
            default:
                stream_skip(&ctx->stream, sub_len - 8);
                break;
        }

        size_remaining -= sub_len;
    }

    return !ctx->stream.eof && size_remaining == 0;
}

/* tkhd - track header (extract display width/height for PAR) */
static bool read_chunk_tkhd(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    size_t size_remaining;
    uint32_t version;
    uint32_t dw_fp, dh_fp; /* 16.16 fixed-point display dimensions */

    if (chunk_len < 92)
        return false;
    size_remaining = chunk_len - 8;
    version = stream_read_uint32(&ctx->stream); /* version + flags */
    size_remaining -= 4;

    ctx->trak_enabled = version & 1;
    if ((version >> 24) == 0)
    {
        /* Version 0: creation(4)+modification(4)+track_id(4)+reserved(4)+
           duration(4) = 20 bytes, then reserved(8)+layer(2)+alt_group(2)+
           volume(2)+reserved(2)+matrix(36)+width(4)+height(4) = 56 bytes */
        stream_skip(&ctx->stream, 20 + 8 + 2 + 2 + 2 + 2 + 36);
        size_remaining -= 20 + 8 + 2 + 2 + 2 + 2 + 36;
    }
    else if ((version >> 24) == 1)
    {
        if (chunk_len < 104)
            return false;
        /* Version 1: creation(8)+modification(8)+track_id(4)+reserved(4)+
           duration(8) = 32 bytes */
        stream_skip(&ctx->stream, 32 + 8 + 2 + 2 + 2 + 2 + 36);
        size_remaining -= 32 + 8 + 2 + 2 + 2 + 2 + 36;
    }
    else
    {
        return false;
    }

    dw_fp = stream_read_uint32(&ctx->stream); /* width in 16.16 */
    dh_fp = stream_read_uint32(&ctx->stream); /* height in 16.16 */
    size_remaining -= 8;

    /* Commit to res only after mdia confirms video */
    ctx->tkhd_dw = (uint16_t)(dw_fp >> 16);
    ctx->tkhd_dh = (uint16_t)(dh_fp >> 16);

    if (size_remaining > 0)
        stream_skip(&ctx->stream, size_remaining);

    return true;
}

/* edts/elst - edit list (extract media_time for encoder priming offset) */
/* An edit list that plays the media once at its rate after empty edits:
 * the media time of that edit is the track's start, in the media; any
 * other list cannot be followed */
static bool read_chunk_elst(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    uint32_t version, count, i;
    size_t entry_size;
    bool media = false;

    if (chunk_len < 16)
        return false;
    version = stream_read_uint32(&ctx->stream) >> 24;
    count = stream_read_uint32(&ctx->stream);
    entry_size = version == 0 ? 12 : 20;
    if (version > 1 || count > (chunk_len - 16) / entry_size)
        return false;
    for (i = 0; i < count; i++)
    {
        uint64_t duration;
        int64_t time;

        if (version == 0)
        {
            duration = stream_read_uint32(&ctx->stream);
            time = (int32_t)stream_read_uint32(&ctx->stream);
        }
        else
        {
            duration = (uint64_t)stream_read_uint32(&ctx->stream) << 32;
            duration |= stream_read_uint32(&ctx->stream);
            time = (int64_t)((uint64_t)stream_read_uint32(&ctx->stream)
                             << 32);
            time |= stream_read_uint32(&ctx->stream);
        }
        stream_skip(&ctx->stream, 4); /* media_rate */
        if (time == -1)
        {
            /* empty: before the media, or after it, where it ends */
            if (!media)
                ctx->pending_empty += duration;
        }
        else if (!media && time >= 0 && time <= UINT32_MAX)
        {
            /* the first media edit; later ones and its rate are not
             * followed */
            media = true;
            ctx->pending_media_time = time;
        }
    }
    stream_skip(&ctx->stream, chunk_len - 16 - count * entry_size);
    return !ctx->stream.eof;
}

/* edts container: walk for elst */
static bool read_chunk_edts(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    size_t size_remaining = chunk_len - 8;

    while (size_remaining >= 8)
    {
        uint32_t sub_len = stream_read_uint32(&ctx->stream);
        uint32_t sub_id  = stream_read_uint32(&ctx->stream);
        note_box(ctx, sub_id);

        if (sub_len < 8 || sub_len > size_remaining)
            return false;

        if (sub_id == MAKEFOURCC('e','l','s','t'))
        {
            if (!read_chunk_elst(ctx, sub_len))
                return false;
        }
        else
        {
            stream_skip(&ctx->stream, sub_len - 8);
        }

        size_remaining -= sub_len;
    }

    return !ctx->stream.eof && size_remaining == 0;
}

/* Note what the survey found in a trak: choose it if it can be played */
static void survey_trak(struct mp4_parse_ctx *ctx)
{
    bool video = ctx->in_video_trak;
    uint32_t *chosen = video ? &ctx->video_trak : &ctx->audio_trak;
    bool *enabled = video ? &ctx->video_enabled : &ctx->audio_enabled;

    if (!video && !ctx->in_audio_trak)
        return;
    if (!ctx->trak_supported)
    {
        if (!video)
            ctx->unsupported_audio = true;
        return;
    }
    if (!*chosen || (ctx->trak_enabled && !*enabled))
    {
        *chosen = ctx->trak;
        *enabled = ctx->trak_enabled;
    }
}

/* trak - track container */
static bool read_chunk_trak(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    size_t size_remaining = chunk_len - 8;

    /* Reset per-track state (pending fields MUST be reset to prevent
     * stale values from one trak leaking into the next) */
    ctx->in_video_trak = false;
    ctx->in_audio_trak = false;
    ctx->pending_timescale = 0;
    ctx->pending_lead_trim = 0;
    ctx->pending_empty = 0;
    ctx->pending_media_time = 0;
    ctx->tkhd_dw = 0;
    ctx->tkhd_dh = 0;
    ctx->trak_enabled = ctx->trak_supported = false;
    ctx->trak_format = 0;
    ctx->trak_object = 0;

    while (size_remaining >= 8)
    {
        uint32_t sub_len = stream_read_uint32(&ctx->stream);
        uint32_t sub_id  = stream_read_uint32(&ctx->stream);
        note_box(ctx, sub_id);

        if (sub_len < 8 || sub_len > size_remaining)
            return false;

        switch (sub_id)
        {
            case MAKEFOURCC('t','k','h','d'):
                if (!read_chunk_tkhd(ctx, sub_len))
                    return false;
                break;
            case MAKEFOURCC('m','d','i','a'):
                if (!read_chunk_mdia(ctx, sub_len))
                    return false;
                break;
            case MAKEFOURCC('e','d','t','s'):
                /* edts comes before mdia, so the track type is unknown.
                 * Parse unconditionally, save to pending_lead_trim.
                 * Committed to audio_lead_trim at end of trak. */
                if (!read_chunk_edts(ctx, sub_len))
                    return false;
                break;
            default:
                stream_skip(&ctx->stream, sub_len - 8);
                break;
        }

        size_remaining -= sub_len;
    }

    if (ctx->survey)
    {
        survey_trak(ctx);
        return !ctx->stream.eof && size_remaining == 0;
    }
    /* Commit pending per-trak fields now that track type is known.
     * mdhd timescale and edts/elst are parsed before hdlr identifies
     * the track type, so they were saved to pending fields above. */
    if (ctx->in_video_trak && ctx->res->format != 0)
    {
        ctx->found_video = true;
        ctx->res->display_width = ctx->tkhd_dw;
        ctx->res->display_height = ctx->tkhd_dh;
        ctx->res->timescale = ctx->pending_timescale;
        ctx->video_empty = ctx->pending_empty;
        ctx->video_media_time = ctx->pending_media_time;
        /* Presentation times need an entry per sample */
        if (ctx->ctts_entries)
        {
            ctx->raw_stts = ctx->res->num_stts;
            ctx->res->num_stts = ctx->res->num_samples;
        }
    }

    if (ctx->in_audio_trak && ctx->res->audio_format != 0)
    {
        ctx->found_audio = true;
        ctx->audio_empty = ctx->pending_empty;
        ctx->audio_timescale = ctx->pending_timescale;
        ctx->res->audio_lead_trim = ctx->pending_media_time;
        ctx->res->audio_format = ctx->trak_audio;
    }

    return !ctx->stream.eof && size_remaining == 0;
}

/* moov - movie container */
static bool walk_moov(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    size_t size_remaining = chunk_len - 8;

    while (size_remaining >= 8)
    {
        uint32_t sub_len = stream_read_uint32(&ctx->stream);
        uint32_t sub_id  = stream_read_uint32(&ctx->stream);
        note_box(ctx, sub_id);

        if (sub_len < 8 || sub_len > size_remaining)
            return false;

        switch (sub_id)
        {
            case MAKEFOURCC('t','r','a','k'):
                ctx->trak++;
                if (ctx->survey || ctx->trak == ctx->video_trak ||
                    ctx->trak == ctx->audio_trak)
                {
                    if (!read_chunk_trak(ctx, sub_len))
                        return false;
                }
                else
                {
                    stream_skip(&ctx->stream, sub_len - 8);
                }
                break;
            case MAKEFOURCC('m','v','h','d'):
                /* the timescale of empty edits */
                if (sub_len >= 32)
                {
                    bool v1 = stream_read_uint32(&ctx->stream) >> 24 == 1;

                    stream_skip(&ctx->stream, v1 ? 16 : 8);
                    ctx->movie_timescale = stream_read_uint32(&ctx->stream);
                    stream_skip(&ctx->stream, sub_len - (v1 ? 32 : 24));
                }
                else
                    stream_skip(&ctx->stream, sub_len - 8);
                break;
            default:
                stream_skip(&ctx->stream, sub_len - 8);
                break;
        }

        size_remaining -= sub_len;
    }

    return !ctx->stream.eof && size_remaining == 0;
}

/* Survey the traks, then read the chosen ones */
static bool read_chunk_moov(struct mp4_parse_ctx *ctx, size_t chunk_len)
{
    struct mp4v_demux_res *res = ctx->res;
    off_t start = ctx->stream.pos;

    ctx->survey = true;
    if (!walk_moov(ctx, chunk_len))
        return false;
    ctx->survey = false;
    ctx->trak = 0;
    /* forget the sample descriptions of the survey */
    res->format = res->audio_format = 0;
    res->width = res->height = 0;
    res->codecdata_len = res->audio_codecdata_len = 0;
    res->avc_profile = res->avc_level = res->nalu_len_size = 0;
    res->num_sps = res->num_pps = 0;
    res->audio_sample_rate = 0;
    res->audio_block_align = 0;
    res->audio_unsupported = ctx->unsupported_audio && !ctx->audio_trak;
    if (rb->lseek(ctx->stream.fd, start, SEEK_SET) != start)
        return false;
    ctx->stream.pos = start;
    return walk_moov(ctx, chunk_len);
}

/* A presentation time kept in an stts entry */
static int64_t entry_time(const struct mp4v_stts_entry *e)
{
    return (int64_t)((uint64_t)e->sample_delta << 32 | e->sample_count);
}

static int compare_time(const void *a, const void *b)
{
    int64_t x = entry_time(a), y = entry_time(b);

    return x < y ? -1 : x > y;
}

/* Turn the stts table into the durations of the pictures in the order
 * the decoder outputs them, presentation order, and return the earliest
 * presentation time */
static bool composition_times(struct mp4_parse_ctx *ctx, int64_t *first)
{
    struct mp4v_demux_res *res = ctx->res;
    struct mp4v_stts_entry *t = res->stts;
    uint32_t n = res->num_samples, raw = ctx->raw_stts, k = n, left = 0;
    uint32_t entries = ctx->ctts_entries, last, have = 0, used = 0;
    int32_t offset = 0;
    uint64_t dts = 0;
    uint8_t buf[512];

    if (res->stts_cap < n || !raw || raw > n)
        return false;
    last = t[raw - 1].sample_delta;
    /* one duration per sample, expanded from the end */
    for (uint32_t i = raw; i-- > 0; )
    {
        uint32_t count = t[i].sample_count, delta = t[i].sample_delta;

        if (count > k - i)
            return false;
        while (count--)
            t[--k].sample_delta = delta;
    }
    if (k != 0 ||
        rb->lseek(ctx->stream.fd, ctx->ctts_pos, SEEK_SET) != ctx->ctts_pos)
        return false;
    ctx->stream.pos = ctx->ctts_pos;
    for (k = 0; k < n; k++)
    {
        int64_t pts;

        while (!left)
        {
            if (used == have)
            {
                have = MIN(entries, sizeof(buf) / 8);
                if (!have || !stream_read(&ctx->stream, buf, have * 8))
                    return false;
                entries -= have;
                used = 0;
            }
            left = (uint32_t)buf[used * 8] << 24 | buf[used * 8 + 1] << 16 |
                   buf[used * 8 + 2] << 8 | buf[used * 8 + 3];
            offset = (int32_t)((uint32_t)buf[used * 8 + 4] << 24 |
                               buf[used * 8 + 5] << 16 |
                               buf[used * 8 + 6] << 8 | buf[used * 8 + 7]);
            used++;
        }
        left--;
        pts = (int64_t)dts + offset;
        dts += t[k].sample_delta;
        t[k].sample_count = (uint32_t)pts;
        t[k].sample_delta = (uint32_t)((uint64_t)pts >> 32);
    }
    rb->qsort(t, n, sizeof(*t), compare_time);
    *first = entry_time(&t[0]);
    for (k = 0; k < n; k++)
    {
        int64_t delta = k + 1 < n ? entry_time(&t[k + 1]) -
                                    entry_time(&t[k]) : last;

        if (delta <= 0 || delta > UINT32_MAX)
            return false;
        t[k].sample_count = 1;
        t[k].sample_delta = delta;
    }
    return true;
}

/* The tracks' starts on the movie timeline: the empty edits, then the
 * earliest presentation of the media from the time its edit starts at.
 * The earlier track starts the timeline. */
static bool track_starts(struct mp4_parse_ctx *ctx)
{
    struct mp4v_demux_res *res = ctx->res;
    uint32_t movie = ctx->movie_timescale;
    int64_t first = 0, video, audio, base;

    if (ctx->ctts_entries && res->stts &&
        !composition_times(ctx, &first))
        return false;
    video = (movie ? (int64_t)(ctx->video_empty * 1000 / movie) : 0) +
            (first - (int64_t)ctx->video_media_time) * 1000 /
            (int64_t)MAX(res->timescale, 1u);
    audio = movie ? (int64_t)(ctx->audio_empty * 1000 / movie) : 0;
    base = ctx->found_audio ? MIN(video, audio) : video;
    if (video - base > UINT32_MAX || audio - base > UINT32_MAX)
        return false;
    res->start_ms = video - base;
    if (ctx->found_audio)
    {
        res->audio_start_ms = audio - base;
        /* the edit's media time is in the track's timescale */
        if (ctx->audio_timescale)
            res->audio_lead_trim = (uint64_t)res->audio_lead_trim *
                                   res->audio_sample_rate /
                                   ctx->audio_timescale;
    }
    return true;
}

static bool table_init(struct table_reader *t, int fd, off_t pos,
                       uint32_t count, unsigned width)
{
    t->fd = fd;
    t->pos = pos;
    t->left = count;
    t->width = width;
    t->have = t->used = 0;
    return pos > 0;
}

/* The next value of the table; 64-bit values must fit 32 bits */
static bool table_next(struct table_reader *t, uint32_t *value)
{
    const uint8_t *p;

    if (t->used == t->have)
    {
        uint32_t n = MIN(t->left, sizeof(t->buf) / t->width);

        if (!n || rb->lseek(t->fd, t->pos, SEEK_SET) != t->pos ||
            rb->read(t->fd, t->buf, n * t->width) != (ssize_t)(n * t->width))
            return false;
        t->left -= n;
        t->pos += n * t->width;
        t->have = n * t->width;
        t->used = 0;
    }
    p = t->buf + t->used;
    t->used += t->width;
    if (t->width == 8)
    {
        if (p[0] | p[1] | p[2] | p[3])
            return false;
        p += 4;
    }
    *value = (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
    return true;
}

/* The audio packets in the order of the stream: their file offsets, and
 * their positions in the stream that starts with the header */
static bool audio_packet_table(struct mp4_parse_ctx *ctx,
                               struct mp4v_audio_packet *p, uint32_t header)
{
    struct mp4v_demux_res *res = ctx->res;
    struct table_reader sizes, chunks, offsets;
    uint32_t n = res->audio_num_samples, k = 0, runs, chunk, next = 0;
    uint32_t per_chunk = 0, value, size = ctx->a_stsz_default;
    uint64_t start = header;
    int fd = ctx->stream.fd;

    if (!table_init(&chunks, fd, ctx->a_stsc_pos, res->audio_num_stsc * 3,
                    4) ||
        !table_init(&offsets, fd, ctx->a_stco_pos, res->audio_num_stco,
                    ctx->a_stco_width) ||
        !table_init(&sizes, fd, ctx->a_stsz_pos, size ? 0 : n, 4))
        return false;
    runs = res->audio_num_stsc;
    /* stsc runs: first chunk, samples per chunk, description */
    for (chunk = 1; chunk <= res->audio_num_stco && k < n; chunk++)
    {
        uint32_t offset;

        if (chunk == 1 || chunk == next)
        {
            uint32_t desc;
            struct table_reader peek;

            if (!runs || !table_next(&chunks, &value) ||
                !table_next(&chunks, &per_chunk) ||
                !table_next(&chunks, &desc) || value != chunk)
                return false;
            next = 0;
            if (--runs)
            {
                peek = chunks;
                if (!table_next(&peek, &next) || next <= chunk)
                    return false;
            }
        }
        if (!table_next(&offsets, &offset))
            return false;
        if (res->audio_block_align)
        {
            /* uncompressed: an entry for the frames of each chunk */
            uint64_t bytes = (uint64_t)per_chunk * res->audio_block_align;

            if (!per_chunk || offset + bytes > res->file_size)
                return false;
            p[chunk - 1].offset = offset;
            p[chunk - 1].start = start;
            start += bytes;
            k += per_chunk;
            continue;
        }
        for (uint32_t j = 0; j < per_chunk && k < n; j++, k++)
        {
            if (!ctx->a_stsz_default && !table_next(&sizes, &size))
                return false;
            if (!size || size > 65536 ||
                (uint64_t)offset + size > res->file_size)
                return false;
            p[k].offset = offset;
            p[k].start = start;
            offset += size;
            start += size;
            if (res->audio_format == MAKEFOURCC('O','p','u','s'))
            {
                /* in an Ogg page of its own, which opus.codec takes */
                if (size > 61440)
                    return false;
                start += 27 + size / 255 + 1;
            }
        }
    }
    if (k != n || start > INT32_MAX)
        return false;
    if (res->audio_block_align)
    {
        /* every chunk holds frames */
        if (chunk != res->audio_num_stco + 1)
            return false;
        n = res->audio_num_stco;
    }
    p[n].offset = 0;
    p[n].start = start;
    return true;
}

static void put_bytes(struct header_writer *w, uint32_t value, unsigned n)
{
    while (n--)
    {
        if (w->buf && w->pos < w->cap)
            w->buf[w->pos] = value >> (8 * n);
        w->pos++;
    }
}

static void put_le(struct header_writer *w, uint32_t value, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
    {
        if (w->buf && w->pos < w->cap)
            w->buf[w->pos] = value >> (8 * i);
        w->pos++;
    }
}

static uint32_t box_open(struct header_writer *w, uint32_t type)
{
    uint32_t start = w->pos;

    put_bytes(w, 0, 4);
    put_bytes(w, type, 4);
    return start;
}

static void box_close(struct header_writer *w, uint32_t start)
{
    if (w->buf && start + 4 <= w->cap)
    {
        uint32_t n = w->pos - start;

        w->buf[start] = n >> 24;
        w->buf[start + 1] = n >> 16;
        w->buf[start + 2] = n >> 8;
        w->buf[start + 3] = n;
    }
}

/* The MP4 header the audio codec reads in front of the packet stream: one
 * sound track of version 0 sample description, AAC or ALAC, all packets
 * in one chunk of one frame each. With a NULL buffer only its size is
 * returned. */
static uint32_t audio_header(struct mp4_parse_ctx *ctx,
                             const struct mp4v_audio_packet *p,
                             uint8_t *buf, uint32_t cap)
{
    struct mp4v_demux_res *res = ctx->res;
    struct header_writer w = { buf, 0, cap };
    uint32_t n = res->audio_num_samples, len = res->audio_codecdata_len;
    uint32_t moov, trak, mdia, minf, stbl, box, entry, esds;
    bool alac = res->audio_format == MAKEFOURCC('a','l','a','c');

    moov = box_open(&w, MAKEFOURCC('m','o','o','v'));
    trak = box_open(&w, MAKEFOURCC('t','r','a','k'));
    mdia = box_open(&w, MAKEFOURCC('m','d','i','a'));
    minf = box_open(&w, MAKEFOURCC('m','i','n','f'));
    box = box_open(&w, MAKEFOURCC('s','m','h','d'));
    put_bytes(&w, 0, 8);
    box_close(&w, box);
    stbl = box_open(&w, MAKEFOURCC('s','t','b','l'));
    box = box_open(&w, MAKEFOURCC('s','t','s','d'));
    put_bytes(&w, 0, 4);
    put_bytes(&w, 1, 4);
    entry = box_open(&w, res->audio_format);
    put_bytes(&w, 0, 6);
    put_bytes(&w, 1, 2);                /* data reference */
    put_bytes(&w, 0, 8);
    put_bytes(&w, ctx->a_entry_channels, 2);
    put_bytes(&w, 16, 2);
    put_bytes(&w, 0, 4);
    put_bytes(&w, res->audio_sample_rate << 16, 4);
    if (alac)
    {
        /* the configuration atom */
        for (uint32_t i = 0; i < len; i++)
            put_bytes(&w, res->audio_codecdata[i], 1);
    }
    else
    {
        /* ES_Descriptor, DecoderConfigDescriptor (MPEG-4 audio),
         * DecoderSpecificInfo and SLConfigDescriptor */
        esds = box_open(&w, MAKEFOURCC('e','s','d','s'));
        put_bytes(&w, 0, 4);
        put_bytes(&w, 3, 1);
        put_bytes(&w, 23 + len, 1);
        put_bytes(&w, 1, 2);
        put_bytes(&w, 0, 1);
        put_bytes(&w, 4, 1);
        put_bytes(&w, 15 + len, 1);
        put_bytes(&w, 0x40, 1);
        put_bytes(&w, 0x15, 1);
        put_bytes(&w, 0, 11);
        put_bytes(&w, 5, 1);
        put_bytes(&w, len, 1);
        for (uint32_t i = 0; i < len; i++)
            put_bytes(&w, res->audio_codecdata[i], 1);
        put_bytes(&w, 6, 1);
        put_bytes(&w, 1, 1);
        put_bytes(&w, 2, 1);
        box_close(&w, esds);
    }
    box_close(&w, entry);
    box_close(&w, box);
    /* the frames follow each other without gaps */
    box = box_open(&w, MAKEFOURCC('s','t','t','s'));
    put_bytes(&w, 0, 4);
    put_bytes(&w, 1, 4);
    put_bytes(&w, n, 4);
    put_bytes(&w, alac ? (uint32_t)res->audio_codecdata[12] << 24 |
                         res->audio_codecdata[13] << 16 |
                         res->audio_codecdata[14] << 8 |
                         res->audio_codecdata[15] : 1024, 4);
    box_close(&w, box);
    box = box_open(&w, MAKEFOURCC('s','t','s','c'));
    put_bytes(&w, 0, 4);
    put_bytes(&w, 1, 4);
    put_bytes(&w, 1, 4);
    put_bytes(&w, n, 4);
    put_bytes(&w, 1, 4);
    box_close(&w, box);
    box = box_open(&w, MAKEFOURCC('s','t','s','z'));
    put_bytes(&w, 0, 8);
    put_bytes(&w, n, 4);
    for (uint32_t i = 0; i < n; i++)
        put_bytes(&w, p ? p[i + 1].start - p[i].start : 0, 4);
    box_close(&w, box);
    box = box_open(&w, MAKEFOURCC('s','t','c','o'));
    put_bytes(&w, 0, 4);
    put_bytes(&w, 1, 4);
    put_bytes(&w, p ? p[0].start : 0, 4);
    box_close(&w, box);
    box_close(&w, stbl);
    box_close(&w, minf);
    box_close(&w, mdia);
    box_close(&w, trak);
    box_close(&w, moov);
    put_bytes(&w, p ? p[n].start - p[0].start + 8 : 0, 4);
    put_bytes(&w, MAKEFOURCC('m','d','a','t'), 4);
    return w.pos;
}

/* The header in front of the chunks of uncompressed audio: a WAVE header
 * for wav.codec or an AIFF-C header for aiff.codec. With a NULL buffer
 * only its size is returned. */
static uint32_t pcm_header(struct mp4_parse_ctx *ctx,
                           const struct mp4v_audio_packet *p,
                           uint8_t *buf, uint32_t cap)
{
    struct mp4v_demux_res *res = ctx->res;
    struct header_writer w = { buf, 0, cap };
    uint32_t data = p ? p[res->audio_num_stco].start - p[0].start : 0;
    uint32_t rate = res->audio_sample_rate, block = res->audio_block_align;
    unsigned exponent = 0;

    if (res->audio_format == MAKEFOURCC('s','o','w','t'))
    {
        put_bytes(&w, MAKEFOURCC('R','I','F','F'), 4);
        put_le(&w, 36 + data, 4);
        put_bytes(&w, MAKEFOURCC('W','A','V','E'), 4);
        put_bytes(&w, MAKEFOURCC('f','m','t',' '), 4);
        put_le(&w, 16, 4);
        put_le(&w, ctx->a_pcm_tag, 2);
        put_le(&w, ctx->a_entry_channels, 2);
        put_le(&w, rate, 4);
        put_le(&w, rate * block, 4);
        put_le(&w, block, 2);
        put_le(&w, ctx->a_pcm_bits, 2);
        put_bytes(&w, MAKEFOURCC('d','a','t','a'), 4);
        put_le(&w, data, 4);
        return w.pos;
    }
    /* COMM: the channels, frames, bits, the rate as an 80-bit extended
     * float, and the compression type with an empty name; SSND: no
     * offset or block size */
    while (rate >> (exponent + 1))
        exponent++;
    put_bytes(&w, MAKEFOURCC('F','O','R','M'), 4);
    put_bytes(&w, 4 + 32 + 16 + data, 4);
    put_bytes(&w, MAKEFOURCC('A','I','F','C'), 4);
    put_bytes(&w, MAKEFOURCC('C','O','M','M'), 4);
    put_bytes(&w, 24, 4);
    put_bytes(&w, ctx->a_entry_channels, 2);
    put_bytes(&w, data / block, 4);
    put_bytes(&w, ctx->a_pcm_bits, 2);
    put_bytes(&w, 0x3fff + exponent, 2);
    put_bytes(&w, rate << (31 - exponent), 4);
    put_bytes(&w, 0, 4);
    put_bytes(&w, ctx->a_pcm_tag, 4);
    put_bytes(&w, 0, 2);
    put_bytes(&w, MAKEFOURCC('S','S','N','D'), 4);
    put_bytes(&w, 8 + data, 4);
    put_bytes(&w, 0, 8);
    return w.pos;
}

/* The Ogg pages in front of the Opus packets: the identification header,
 * from 'dOps', and an empty comment header. With a NULL buffer only
 * their size is returned. */
static uint32_t opus_header(struct mp4_parse_ctx *ctx, uint8_t *buf,
                            uint32_t cap)
{
    const uint8_t *c = ctx->res->audio_codecdata;
    uint32_t len = ctx->res->audio_codecdata_len, page;
    struct header_writer w = { buf, 0, cap };

    for (unsigned i = 0; i < 2; i++)
    {
        /* the capture pattern, version, first page flag, granule
         * position, serial number, page number, CRC and the lacing of
         * one packet */
        page = w.pos;
        put_bytes(&w, MAKEFOURCC('O','g','g','S'), 4);
        put_bytes(&w, 0, 1);
        put_bytes(&w, i ? 0 : 2, 1);
        put_bytes(&w, 0, 8);
        put_le(&w, 1, 4);
        put_le(&w, i, 4);
        put_bytes(&w, 0, 4);
        put_bytes(&w, 1, 1);
        if (i == 0)
        {
            /* version 1, channels, pre-skip, input rate, output gain,
             * mapping family and its table */
            put_bytes(&w, 8 + len, 1);
            put_bytes(&w, MAKEFOURCC('O','p','u','s'), 4);
            put_bytes(&w, MAKEFOURCC('H','e','a','d'), 4);
            put_bytes(&w, 1, 1);
            put_bytes(&w, c[1], 1);
            put_le(&w, c[2] << 8 | c[3], 2);
            put_le(&w, (uint32_t)c[4] << 24 | c[5] << 16 | c[6] << 8 | c[7],
                   4);
            put_le(&w, c[8] << 8 | c[9], 2);
            for (uint32_t j = 10; j < len; j++)
                put_bytes(&w, c[j], 1);
        }
        else
        {
            /* no vendor string, no comments */
            put_bytes(&w, 16, 1);
            put_bytes(&w, MAKEFOURCC('O','p','u','s'), 4);
            put_bytes(&w, MAKEFOURCC('T','a','g','s'), 4);
            put_bytes(&w, 0, 8);
        }
        if (buf && w.pos <= cap)
        {
            uint32_t crc = rb->crc_32(buf + page, w.pos - page, 0);

            for (unsigned j = 0; j < 4; j++)
                buf[page + 22 + j] = crc >> (8 * j);
        }
    }
    return w.pos;
}

/* The layer and frame length of MPEG audio from its first frame header,
 * which must agree with the track's rate and packet durations */
static bool mpeg_audio_layer(struct mp4_parse_ctx *ctx, uint32_t offset)
{
    static const uint32_t rates[3] = { 44100, 48000, 32000 };
    struct mp4v_demux_res *res = ctx->res;
    uint8_t h[4];
    unsigned version, layer, index;
    uint32_t rate, samples;

    if (rb->lseek(ctx->stream.fd, offset, SEEK_SET) != (off_t)offset ||
        rb->read(ctx->stream.fd, h, 4) != 4 ||
        h[0] != 0xff || (h[1] & 0xe0) != 0xe0)
        return false;
    version = (h[1] >> 3) & 3;              /* 3: MPEG-1, 2: 2, 0: 2.5 */
    layer = 4 - ((h[1] >> 1) & 3);
    index = (h[2] >> 2) & 3;
    if (version == 1 || layer == 4 || index == 3)
        return false;
    rate = rates[index] >> (version == 3 ? 0 : version == 2 ? 1 : 2);
    samples = layer == 1 ? 384 : layer == 2 || version == 3 ? 1152 : 576;
    if (ctx->audio_timescale && ctx->a_delta &&
        (uint64_t)ctx->a_delta * rate != (uint64_t)samples *
                                          ctx->audio_timescale)
        return false;
    res->audio_format = MAKEFOURCC('.','m','p','0' + layer);
    res->audio_sample_rate = rate;
    res->audio_frame_samples = samples;
    return true;
}

/* Packets of frames of one duration, frame samples at the track's rate,
 * but for the last one, which may be shorter: note the frame and the
 * samples trimmed from the last */
static bool steady_frames(struct mp4_parse_ctx *ctx, uint32_t frame)
{
    struct mp4v_demux_res *res = ctx->res;
    uint32_t scale = ctx->audio_timescale;
    uint64_t last = (uint64_t)ctx->a_last_delta * res->audio_sample_rate;

    if (!scale || ctx->a_delta_count + 1 != res->audio_num_samples ||
        (uint64_t)ctx->a_delta * res->audio_sample_rate !=
        (uint64_t)frame * scale ||
        !last || last % scale || last / scale > frame)
        return false;
    res->audio_frame_samples = frame;
    res->audio_tail_trim = frame - last / scale;
    return true;
}

/* The audio index in audio_prefix: the packet table, then the header.
 * With a NULL buffer only its size is set. */
static bool audio_index(struct mp4_parse_ctx *ctx, uint8_t *buf,
                        uint32_t cap)
{
    struct mp4v_demux_res *res = ctx->res;
    uint32_t block = res->audio_block_align;
    /* an entry for each chunk of uncompressed audio */
    uint32_t entries = block ? res->audio_num_stco : res->audio_num_samples;
    uint64_t table = (entries + UINT64_C(1)) *
                     sizeof(struct mp4v_audio_packet);
    bool ac3 = res->audio_format == MAKEFOURCC('a','c','-','3');
    bool mpeg = res->audio_format == MAKEFOURCC('.','m','p','3') || ac3;
    /* FLAC: the stream header, then the frames, of the block size */
    bool flac = res->audio_format == MAKEFOURCC('f','L','a','C');
    /* Opus: the header pages, then a page for each packet, all lasting
     * as long but for the last one */
    bool opus = res->audio_format == MAKEFOURCC('O','p','u','s');
    const uint8_t *c = res->audio_codecdata;
    uint32_t header = mpeg ? 0 : block ? pcm_header(ctx, NULL, NULL, 0) :
                      flac ? res->audio_codecdata_len :
                      opus ? opus_header(ctx, NULL, 0) :
                      audio_header(ctx, NULL, NULL, 0);
    struct mp4v_audio_packet *p = (void *)buf;

    if (!res->audio_num_samples || table + header > UINT32_MAX / 2 ||
        (flac && !steady_frames(ctx, c[8] << 8 | c[9])) ||
        (opus && (!ctx->audio_timescale ||
                  !steady_frames(ctx, (uint64_t)ctx->a_delta * 48000 /
                                      ctx->audio_timescale))))
        return false;
    /* a sample is a frame, of the sample size or, in old QuickTime
     * movies, of size 1; aiff.codec reads the header with 1 KiB */
    if (block &&
        ((ctx->a_stsz_default != block && ctx->a_stsz_default != 1) ||
         (uint64_t)res->audio_num_samples * block < 1024 ||
         (ctx->audio_timescale && ctx->a_delta &&
          (uint64_t)ctx->a_delta * res->audio_sample_rate !=
          ctx->audio_timescale)))
        return false;
    if (mpeg)
    {
        /* each packet one frame, read through mpa.codec or, of AC-3,
         * 1536 samples, through a52.codec; the second pass reads the
         * layer of MPEG audio from the first frame */
        res->audio_frame_samples = ac3 ? 1536 : 1152;
        res->audio_prefix_size = table;
        if (!buf)
            return true;
        if (cap != table || !audio_packet_table(ctx, p, 0) ||
            (!ac3 && !mpeg_audio_layer(ctx, p[0].offset)) ||
            (ac3 && ctx->audio_timescale && ctx->a_delta &&
             (uint64_t)ctx->a_delta * res->audio_sample_rate !=
             1536ull * ctx->audio_timescale))
            return false;
        res->audio_prefix = buf;
        return true;
    }
    res->audio_table = true;
    res->audio_header_size = header;
    res->audio_prefix_size = table + header;
    if (!buf)
    {
        res->audio_num_samples = entries;
        return true;
    }
    if (cap != res->audio_prefix_size ||
        !audio_packet_table(ctx, p, header))
        return false;
    res->audio_prefix = buf;
    if (block)
    {
        pcm_header(ctx, p, buf + table, header);
        res->audio_num_samples = entries;
        return true;
    }
    if (flac)
    {
        rb->memcpy(buf + table, c, header);
        return true;
    }
    if (opus)
    {
        opus_header(ctx, buf + table, header);
        return true;
    }
    audio_header(ctx, p, buf + table, header);
    /* the codec reads one chunk */
    res->audio_num_stco = res->audio_num_stsc = 1;
    return true;
}

int mp4v_demux_open(const char *filepath,
                    struct mp4v_demux_res *res,
                    uint32_t *sample_buf, uint32_t sample_cap,
                    uint32_t *chunk_buf, uint32_t chunk_cap,
                    struct mp4v_stsc_entry *stsc_buf, uint32_t stsc_cap,
                    uint32_t *sync_buf, uint32_t sync_cap,
                    struct mp4v_stts_entry *stts_buf, uint32_t stts_cap,
                    uint8_t *audio_prefix, uint32_t audio_cap)
{
    struct mp4_parse_ctx ctx;
    off_t file_size;
    int fd;

    if (filepath == NULL || res == NULL)
        return -1;
    fd = rb->open(filepath, O_RDONLY);
    if (fd < 0)
        return -1;
    file_size = rb->ffilesize(fd);
    if (file_size <= 0 || (uint64_t)file_size > UINT32_MAX)
    {
        rb->close(fd);
        return -1;
    }
    {
        /* A Matroska file starts with the EBML header ID */
        uint8_t magic[4];

        if (rb->read(fd, magic, sizeof(magic)) == sizeof(magic) &&
            magic[0] == 0x1a && magic[1] == 0x45 &&
            magic[2] == 0xdf && magic[3] == 0xa3)
        {
            rb->close(fd);
            return mkv_demux_open(filepath, res, sample_buf, sample_cap,
                                  chunk_buf, chunk_cap, stsc_buf, stsc_cap,
                                  sync_buf, sync_cap, stts_buf, stts_cap,
                                  audio_prefix, audio_cap);
        }
        if (rb->lseek(fd, 0, SEEK_SET) != 0)
        {
            rb->close(fd);
            return -1;
        }
    }

    rb->memset(res, 0, sizeof(*res));
    res->sample_sizes = sample_buf;
    res->sample_sizes_cap = sample_cap;
    res->chunk_offsets = chunk_buf;
    res->chunk_offsets_cap = chunk_cap;
    res->stsc = stsc_buf;
    res->stsc_cap = stsc_cap;
    res->sync_samples = sync_buf;
    res->sync_samples_cap = sync_cap;
    res->stts = stts_buf;
    res->stts_cap = stts_cap;
    res->file_size = (uint32_t)file_size;

    rb->memset(&ctx, 0, sizeof(ctx));
    stream_init(&ctx.stream, fd, file_size);
    ctx.res = res;

    /* Walk top-level boxes */
    while (ctx.stream.pos < file_size && !ctx.stream.eof)
    {
        uint32_t chunk_len = stream_read_uint32(&ctx.stream);
        uint32_t chunk_id;

        if (ctx.stream.eof)
            break;

        chunk_id = stream_read_uint32(&ctx.stream);
        note_box(&ctx, chunk_id);
        /* Size 1: a 64-bit size follows the type. Size 0: the box runs to
         * the end of the file. Below, chunk_len - 8 is the payload. */
        if (chunk_len == 1)
        {
            uint32_t hi = stream_read_uint32(&ctx.stream);
            uint32_t lo = stream_read_uint32(&ctx.stream);

            chunk_len = hi == 0 && lo >= 16 ? lo - 8 : 0;
        }
        else if (chunk_len == 0)
            chunk_len = (uint32_t)(file_size - ctx.stream.pos) + 8;

        if (chunk_len < 8)
        {
            rb->close(fd);
            return -1;
        }

        if (ctx.stream.eof ||
            chunk_len - 8 > (uint32_t)(file_size - ctx.stream.pos))
        {
            rb->close(fd);
            return -1;
        }

        switch (chunk_id)
        {
            case MAKEFOURCC('f','t','y','p'):
                stream_skip(&ctx.stream, chunk_len - 8);
                break;
            case MAKEFOURCC('m','o','o','v'):
                if (!read_chunk_moov(&ctx, chunk_len))
                {
                    rb->close(fd);
                    return -1;
                }
                break;
            case MAKEFOURCC('m','d','a','t'):
                if (chunk_len > 8)
                {
                    res->mdat_offset = (uint32_t)stream_tell(&ctx.stream);
                    res->mdat_len = chunk_len - 8;
                }
                /* If we already found everything we need, we're done */
                if (ctx.found_video && ctx.found_audio)
                    goto done;
                stream_skip(&ctx.stream, chunk_len - 8);
                break;
            default:
                stream_skip(&ctx.stream, chunk_len - 8);
                break;
        }
    }

done:
    if (!ctx.stream.eof && ctx.found_video && !track_starts(&ctx))
        ctx.stream.eof = true;
    /* An audio index that cannot be made leaves the video alone */
    if (!ctx.stream.eof && ctx.found_audio && !res->audio_unsupported &&
        !audio_index(&ctx, audio_prefix, audio_cap))
        res->audio_unsupported = true;
    rb->close(fd);

    if (ctx.stream.eof || !ctx.found_video || res->format == 0)
    {
        if (!ctx.stream.eof)
            res->fail_box = 0; /* parsed, but no supported video track */
        return -1;
    }

    return 0;
}

static int sample_offset(const struct mp4v_demux_res *res,
                         struct mp4v_sample_cursor *cursor,
                         uint32_t sample_index,
                         uint32_t *offset_out,
                         uint32_t *size_out)
{
    uint32_t chunk_index = 0;
    uint32_t sample_in_chunk = 0;
    uint64_t samples_so_far = 0;
    uint64_t chunk_offset;
    uint32_t i;
    bool found = false;

    if (res == NULL || offset_out == NULL || size_out == NULL ||
        res->sample_sizes == NULL || res->chunk_offsets == NULL ||
        res->stsc == NULL || sample_index >= res->num_samples ||
        sample_index >= res->sample_sizes_cap ||
        res->num_stsc > res->stsc_cap ||
        res->num_stco > res->chunk_offsets_cap)
        return -1;

    *size_out = res->sample_sizes[sample_index];

    /* Walk stsc to find which chunk contains this sample */
    for (i = 0; i < res->num_stsc; i++)
    {
        uint32_t first_chunk;
        uint32_t spc = res->stsc[i].samples_per_chunk;
        uint32_t next_first;

        if (res->stsc[i].first_chunk == 0 || spc == 0)
            return -1;
        first_chunk = res->stsc[i].first_chunk - 1;
        if (i + 1 < res->num_stsc)
        {
            if (res->stsc[i + 1].first_chunk == 0)
                return -1;
            next_first = res->stsc[i + 1].first_chunk - 1;
        }
        else
            next_first = res->num_stco;

        if (next_first <= first_chunk || next_first > res->num_stco)
            return -1;
        uint32_t chunks_in_run = next_first - first_chunk;
        uint64_t samples_in_run = (uint64_t)chunks_in_run * spc;

        if (samples_so_far + samples_in_run > sample_index)
        {
            /* Sample is within this stsc run */
            uint32_t sample_offset_in_run = sample_index - samples_so_far;
            chunk_index = first_chunk + (sample_offset_in_run / spc);
            sample_in_chunk = sample_offset_in_run % spc;
            found = true;
            break;
        }

        samples_so_far += samples_in_run;
    }

    if (!found || chunk_index >= res->num_stco)
        return -1;

    /* Get the chunk's file offset */
    chunk_offset = res->chunk_offsets[chunk_index];

    /* Add offsets for preceding samples within this chunk */
    {
        uint32_t first_sample_in_chunk = sample_index - sample_in_chunk;
        uint32_t j;

        for (j = 0; j < sample_in_chunk; j++)
        {
            uint32_t index = first_sample_in_chunk + j;

            if (index >= res->num_samples || index >= res->sample_sizes_cap)
                return -1;
            chunk_offset += res->sample_sizes[index];
        }
    }

    if (chunk_offset > UINT32_MAX ||
        chunk_offset + *size_out > res->file_size)
        return -1;
    *offset_out = (uint32_t)chunk_offset;
    if (cursor)
        *cursor = (struct mp4v_sample_cursor){res, sample_index, i,
                      chunk_index, sample_in_chunk, *offset_out, *size_out};
    return 0;
}

int mp4v_get_sample_offset(const struct mp4v_demux_res *res,
                           uint32_t sample_index, uint32_t *offset, uint32_t *size)
{
    return sample_offset(res, NULL, sample_index, offset, size);
}

int mp4v_get_sample_cached(const struct mp4v_demux_res *res,
                          struct mp4v_sample_cursor *cursor, uint32_t sample,
                          uint32_t *offset, uint32_t *size)
{
    if (!res || !cursor || !offset || !size) return -1;
    if (cursor->owner != res || cursor->sample == UINT32_MAX ||
        sample != cursor->sample + 1)
        return sample_offset(res, cursor, sample, offset, size);
    if (!res->sample_sizes || !res->stsc || !res->chunk_offsets ||
        sample >= res->num_samples || sample >= res->sample_sizes_cap ||
        cursor->run >= res->num_stsc || res->num_stsc > res->stsc_cap ||
        res->num_stco > res->chunk_offsets_cap)
        return -1;
    struct mp4v_sample_cursor next = *cursor;
    uint64_t position = (uint64_t)next.offset + next.size;
    next.in_chunk++;
    if (next.in_chunk >= res->stsc[next.run].samples_per_chunk)
    {
        next.in_chunk = 0;
        if (++next.chunk >= res->num_stco) return -1;
        if (next.run + 1 < res->num_stsc &&
            res->stsc[next.run + 1].first_chunk == next.chunk + 1)
            next.run++;
        if (!res->stsc[next.run].samples_per_chunk) return -1;
        position = res->chunk_offsets[next.chunk];
    }
    next.size = res->sample_sizes[sample];
    if (position + next.size > res->file_size || position > UINT32_MAX)
        return -1;
    next.sample = sample;
    next.offset = position;
    *offset = next.offset;
    *size = next.size;
    *cursor = next;
    return 0;
}

bool mp4v_is_keyframe(const struct mp4v_demux_res *res,
                      uint32_t sample_index)
{
    uint32_t i;
    uint32_t sample_num = sample_index + 1; /* stss is 1-based */

    /* No stss table means all samples are sync samples */
    if (res->num_stss == 0)
        return true;
    if (res->sync_samples == NULL ||
        res->sync_samples_cap < res->num_stss)
        return false;

    for (i = 0; i < res->num_stss; i++)
    {
        if (res->sync_samples[i] == sample_num)
            return true;
        if (res->sync_samples[i] > sample_num)
            break;
    }

    return false;
}
