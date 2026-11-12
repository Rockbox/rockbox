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

/*
 * Read-only Matroska index for the H.264 player. Element IDs and lacing
 * follow the Matroska specification. Packets stay in the file; only the
 * tables are kept in memory.
 */

#include "plugin.h"
#include "mkv_demux.h"
#include <limits.h>

#define MKV_EBML            0x1a45dfa3u
#define MKV_SEGMENT         0x18538067u
#define MKV_SEEKHEAD        0x114d9b74u
#define MKV_INFO            0x1549a966u
#define MKV_TIMESTAMPSCALE  0x2ad7b1u
#define MKV_TRACKS          0x1654ae6bu
#define MKV_TRACKENTRY      0xaeu
#define MKV_TRACKNUMBER     0xd7u
#define MKV_TRACKTYPE       0x83u
#define MKV_FLAGENABLED     0xb9u
#define MKV_FLAGDEFAULT     0x88u
#define MKV_DEFAULTDURATION 0x23e383u
#define MKV_CODECID         0x86u
#define MKV_CODECPRIVATE    0x63a2u
#define MKV_CODECDELAY      0x56aau
#define MKV_ENCODINGS       0x6d80u
#define MKV_VIDEO           0xe0u
#define MKV_PIXELWIDTH      0xb0u
#define MKV_PIXELHEIGHT     0xbau
#define MKV_DISPLAYWIDTH    0x54b0u
#define MKV_DISPLAYHEIGHT   0x54bau
#define MKV_AUDIO           0xe1u
#define MKV_FREQUENCY       0xb5u
#define MKV_CHANNELS        0x9fu
#define MKV_CLUSTER         0x1f43b675u
#define MKV_TIMESTAMP       0xe7u
#define MKV_SIMPLEBLOCK     0xa3u
#define MKV_BLOCKGROUP      0xa0u
#define MKV_BLOCK           0xa1u
#define MKV_REFERENCEBLOCK  0xfbu
#define MKV_DISCARDPADDING  0x75a2u
#define MKV_CUES            0x1c53bb6bu
#define MKV_ATTACHMENTS     0x1941a469u
#define MKV_CHAPTERS        0x1043a770u
#define MKV_TAGS            0x1254c367u

#define MKV_MAX_VIDEO       400000u
#define MKV_MAX_AUDIO       600000u
#define MKV_CACHE_SIZE      8192
#define MKV_AAC_FRAME       1024

#define FOURCC_AVC          MAKEFOURCC('a', 'v', 'c', '1')
#define FOURCC_MP4V         MAKEFOURCC('m', 'p', '4', 'v')
#define FOURCC_AAC          MAKEFOURCC('m', 'p', '4', 'a')
#define FOURCC_MP1          MAKEFOURCC('.', 'm', 'p', '1')
#define FOURCC_MP2          MAKEFOURCC('.', 'm', 'p', '2')
#define FOURCC_MP3          MAKEFOURCC('.', 'm', 'p', '3')

struct element
{
    uint32_t id, data, end;
    bool unknown;                   /* unknown size: up to the parent end */
};

struct reader
{
    int fd;
    uint32_t size, pos, cached, length;
    uint8_t cache[MKV_CACHE_SIZE];
};

struct track
{
    uint32_t number, type, format, width, height, dw, dh, rate, channels;
    uint64_t duration, delay;       /* nanoseconds */
    bool enabled, preferred, encoded;
    uint32_t private_size;
    uint8_t private[MP4V_MAX_CODECDATA];
};

struct context
{
    struct reader r;
    struct track video, audio;
    struct mp4v_demux_res *out;
    uint32_t scale, segment, end, video_count, audio_count, keys;
    uint32_t audio_sizes, audio_offsets;    /* table positions in prefix */
    uint8_t *prefix;
    uint32_t prefix_cap;
    int64_t first_video, first_audio, previous_video;
    bool ordered, audio_seen;
};

/* The MP4 header written for the audio track */
struct writer
{
    uint8_t *p;
    uint32_t pos, cap;
    bool error;
};

/* The sampling frequency's bits as a float of either size */
union float_bits
{
    uint32_t u;
    float f;
};

union double_bits
{
    uint64_t u;
    double f;
};

/* Used only while opening, before the audio starts; static so that the
 * read cache does not take the plugin thread's stack. */
static struct context ctx;

static bool read_bytes(struct reader *r, void *dst, uint32_t n)
{
    uint8_t *p = dst;

    if (r->pos > r->size || n > r->size - r->pos)
        return false;
    while (n)
    {
        if (r->pos < r->cached || r->pos - r->cached >= r->length)
        {
            uint32_t want = MIN((uint32_t)sizeof(r->cache),
                                r->size - r->pos);
            ssize_t got;

            if (rb->lseek(r->fd, r->pos, SEEK_SET) != (off_t)r->pos)
                return false;
            got = rb->read(r->fd, r->cache, want);
            if (got <= 0)
                return false;
            r->cached = r->pos;
            r->length = got;
        }
        uint32_t at = r->pos - r->cached;
        uint32_t take = MIN(n, r->length - at);
        rb->memcpy(p, r->cache + at, take);
        p += take;
        n -= take;
        r->pos += take;
    }
    return true;
}

/* EBML variable-length integer: an element ID keeps its marker bit */
static bool read_vint(struct reader *r, uint32_t end, uint64_t *v,
                      unsigned *width, bool id)
{
    unsigned n = 1, mask = 128;
    uint8_t b;

    if (r->pos >= end || !read_bytes(r, &b, 1) || !b)
        return false;
    while (!(b & mask))
    {
        n++;
        mask >>= 1;
    }
    if (n > (id ? 4u : 8u) || n - 1 > end - r->pos)
        return false;
    *v = id ? b : b & (mask - 1);
    for (unsigned i = 1; i < n; i++)
    {
        if (!read_bytes(r, &b, 1))
            return false;
        *v = (*v << 8) | b;
    }
    *width = n;
    return true;
}

static bool read_element(struct reader *r, uint32_t end, struct element *e)
{
    uint64_t id, size;
    unsigned n;

    if (!read_vint(r, end, &id, &n, true) ||
        !read_vint(r, end, &size, &n, false))
        return false;
    e->id = id;
    e->data = r->pos;
    e->unknown = size == ((UINT64_C(1) << (n * 7)) - 1);
    if (!e->unknown && size > end - r->pos)
        return false;
    e->end = e->unknown ? end : r->pos + size;
    return true;
}

static bool read_uint(struct reader *r, const struct element *e,
                      uint64_t *v)
{
    unsigned n = e->end - e->data;
    uint8_t b;

    if (!n || n > 8 || e->unknown)
        return false;
    *v = 0;
    for (unsigned i = 0; i < n; i++)
    {
        if (!read_bytes(r, &b, 1))
            return false;
        *v = (*v << 8) | b;
    }
    return true;
}

/* The sampling frequency is a float; it is converted once while opening */
static bool read_frequency(struct reader *r, const struct element *e,
                           uint32_t *rate)
{
    uint64_t bits;
    double value;

    if (!read_uint(r, e, &bits))
        return false;
    if (e->end - e->data == 4)
    {
        union float_bits v;
        v.u = bits;
        value = v.f;
    }
    else if (e->end - e->data == 8)
    {
        union double_bits v;
        v.u = bits;
        value = v.f;
    }
    else
        return false;
    if (!(value >= 8000 && value <= 192000))
        return false;
    *rate = value;
    return true;
}

static bool read_track(struct reader *r, uint32_t end, struct track *t,
                       unsigned depth)
{
    if (depth > 3)
        return false;
    while (r->pos < end)
    {
        struct element e;
        uint64_t v;

        if (!read_element(r, end, &e) || e.unknown)
            return false;
        switch (e.id)
        {
        case MKV_VIDEO:
        case MKV_AUDIO:
            if (!read_track(r, e.end, t, depth + 1))
                return false;
            break;
        case MKV_CODECID:
        {
            char codec[64];
            uint32_t n = e.end - e.data;

            if (n >= sizeof(codec))
                break;
            if (!read_bytes(r, codec, n))
                return false;
            codec[n] = '\0';
            if (!rb->strcmp(codec, "V_MPEG4/ISO/AVC"))
                t->format = FOURCC_AVC;
            else if (!rb->strcmp(codec, "V_MPEG4/ISO/SP") ||
                     !rb->strcmp(codec, "V_MPEG4/ISO/ASP"))
                t->format = FOURCC_MP4V;
            else if (!rb->strcmp(codec, "A_AAC"))
                t->format = FOURCC_AAC;
            else if (!rb->strcmp(codec, "A_MPEG/L1"))
                t->format = FOURCC_MP1;
            else if (!rb->strcmp(codec, "A_MPEG/L2"))
                t->format = FOURCC_MP2;
            else if (!rb->strcmp(codec, "A_MPEG/L3"))
                t->format = FOURCC_MP3;
            break;
        }
        case MKV_CODECPRIVATE:
            t->private_size = e.end - e.data;
            if (t->private_size > sizeof(t->private))
                t->encoded = true;
            else if (!read_bytes(r, t->private, t->private_size))
                return false;
            break;
        case MKV_ENCODINGS:
            /* compressed or encrypted packets need a decoder */
            t->encoded = true;
            break;
        case MKV_FREQUENCY:
            if (!read_frequency(r, &e, &t->rate))
                return false;
            break;
        case MKV_DEFAULTDURATION:
        case MKV_CODECDELAY:
            if (!read_uint(r, &e, &v))
                return false;
            if (e.id == MKV_DEFAULTDURATION)
                t->duration = v;
            else
                t->delay = v;
            break;
        case MKV_TRACKNUMBER:
        case MKV_TRACKTYPE:
        case MKV_PIXELWIDTH:
        case MKV_PIXELHEIGHT:
        case MKV_DISPLAYWIDTH:
        case MKV_DISPLAYHEIGHT:
        case MKV_CHANNELS:
        case MKV_FLAGENABLED:
        case MKV_FLAGDEFAULT:
            if (!read_uint(r, &e, &v) || v > UINT32_MAX)
                return false;
            switch (e.id)
            {
            case MKV_TRACKNUMBER:   t->number = v; break;
            case MKV_TRACKTYPE:     t->type = v; break;
            case MKV_PIXELWIDTH:    t->width = v; break;
            case MKV_PIXELHEIGHT:   t->height = v; break;
            case MKV_DISPLAYWIDTH:  t->dw = v; break;
            case MKV_DISPLAYHEIGHT: t->dh = v; break;
            case MKV_CHANNELS:      t->channels = v; break;
            case MKV_FLAGENABLED:   t->enabled = v != 0; break;
            case MKV_FLAGDEFAULT:   t->preferred = v != 0; break;
            }
            break;
        default:
            break;
        }
        r->pos = e.end;
    }
    return true;
}

static bool top_level(uint32_t id)
{
    return id == MKV_CLUSTER || id == MKV_TRACKS || id == MKV_INFO ||
           id == MKV_CUES || id == MKV_SEEKHEAD || id == MKV_ATTACHMENTS ||
           id == MKV_CHAPTERS || id == MKV_TAGS;
}

/* A cluster of unknown size ends at the next top-level element */
static bool skip_cluster(struct reader *r, const struct element *cluster)
{
    if (!cluster->unknown)
    {
        r->pos = cluster->end;
        return true;
    }
    while (r->pos < cluster->end)
    {
        uint32_t at = r->pos;
        struct element e;

        if (!read_element(r, cluster->end, &e))
            return false;
        if (top_level(e.id))
        {
            r->pos = at;
            return true;
        }
        if (e.unknown)
            return false;
        r->pos = e.end;
    }
    return true;
}

static bool read_tracks(struct context *c, const struct element *tracks)
{
    struct reader *r = &c->r;

    while (r->pos < tracks->end)
    {
        struct element entry;

        if (!read_element(r, tracks->end, &entry) || entry.unknown)
            return false;
        if (entry.id == MKV_TRACKENTRY)
        {
            struct track t;

            rb->memset(&t, 0, sizeof(t));
            t.enabled = t.preferred = true;
            t.rate = 8000;
            t.channels = 1;
            if (!read_track(r, entry.end, &t, 0))
                return false;
            if (t.enabled && t.type == 2)
                c->audio_seen = true;
            if (t.enabled && !t.encoded && t.number && t.format)
            {
                struct track *dst = t.type == 1 ? &c->video :
                                    t.type == 2 ? &c->audio : NULL;

                /* the first track, or the first default one */
                if (dst && (!dst->number || (!dst->preferred && t.preferred)))
                    *dst = t;
            }
        }
        r->pos = entry.end;
    }
    return true;
}

/* Tracks and the timestamp scale, skipping the clusters */
static bool read_metadata(struct context *c)
{
    struct reader *r = &c->r;

    while (r->pos < c->end)
    {
        struct element e;

        if (!read_element(r, c->end, &e))
            return false;
        if (e.id == MKV_CLUSTER)
        {
            if (!skip_cluster(r, &e))
                return false;
            continue;
        }
        if (e.unknown)
            return false;
        if (e.id == MKV_TRACKS)
        {
            if (!read_tracks(c, &e))
                return false;
        }
        else if (e.id == MKV_INFO)
        {
            while (r->pos < e.end)
            {
                struct element field;
                uint64_t scale;

                if (!read_element(r, e.end, &field) || field.unknown)
                    return false;
                if (field.id == MKV_TIMESTAMPSCALE)
                {
                    if (!read_uint(r, &field, &scale) || !scale ||
                        scale > 1000000000u)
                        return false;
                    c->scale = scale;
                }
                r->pos = field.end;
            }
        }
        r->pos = e.end;
    }
    return c->video.number && c->video.width && c->video.height &&
           c->video.width <= 4096 && c->video.height <= 4096;
}

static void put_be32(uint8_t *p, uint32_t n)
{
    p[0] = n >> 24;
    p[1] = n >> 16;
    p[2] = n >> 8;
    p[3] = n;
}

/* The MP4 header of the audio track. With a NULL buffer only its size is
 * counted. stco points past the header into the unchanged Matroska file;
 * the AAC codec's chunk index skips the data between the packets. */
static void put(struct writer *w, uint32_t value, unsigned n)
{
    if (w->pos > UINT32_MAX - n || (w->p && w->pos + n > w->cap))
    {
        w->error = true;
        return;
    }
    for (unsigned i = n; i; i--)
    {
        if (w->p)
            w->p[w->pos] = value >> ((i - 1) * 8);
        w->pos++;
    }
}

static void put_zeros(struct writer *w, unsigned n)
{
    if (w->pos > UINT32_MAX - n || (w->p && n > w->cap - w->pos))
    {
        w->error = true;
        return;
    }
    if (w->p)
        rb->memset(w->p + w->pos, 0, n);
    w->pos += n;
}

static uint32_t open_box(struct writer *w, char a, char b, char c, char d)
{
    uint32_t start = w->pos;

    put(w, 0, 4);
    put(w, MAKEFOURCC(a, b, c, d), 4);
    return start;
}

static void close_box(struct writer *w, uint32_t start)
{
    if (w->p && !w->error)
        put_be32(w->p + start, w->pos - start);
}

static void put_matrix(struct writer *w)
{
    for (unsigned i = 0; i < 9; i++)
        put(w, i == 8 ? 0x40000000 : (i == 0 || i == 4) ? 0x10000 : 0, 4);
}

static uint32_t audio_header(struct context *c, uint8_t *buffer,
                             uint32_t cap)
{
    struct writer w = { buffer, 0, cap, false };
    const struct track *a = &c->audio;
    uint32_t n = c->audio_count, rate = a->rate;
    uint32_t moov, trak, mdia, minf, dinf, url, stbl, entry, esds, s;

    s = open_box(&w, 'f', 't', 'y', 'p');
    put(&w, MAKEFOURCC('M', '4', 'A', ' '), 4);
    put(&w, 0, 4);
    put(&w, MAKEFOURCC('i', 's', 'o', 'm'), 4);
    close_box(&w, s);

    moov = open_box(&w, 'm', 'o', 'o', 'v');
    s = open_box(&w, 'm', 'v', 'h', 'd');
    put_zeros(&w, 12);
    put(&w, rate, 4);
    put(&w, n * MKV_AAC_FRAME, 4);
    put(&w, 0x10000, 4);
    put(&w, 0x100, 2);
    put_zeros(&w, 10);
    put_matrix(&w);
    put_zeros(&w, 24);
    put(&w, 2, 4);
    close_box(&w, s);

    trak = open_box(&w, 't', 'r', 'a', 'k');
    s = open_box(&w, 't', 'k', 'h', 'd');
    put(&w, 7, 4);
    put_zeros(&w, 8);
    put(&w, 1, 4);
    put(&w, 0, 4);
    put(&w, n * MKV_AAC_FRAME, 4);
    put_zeros(&w, 12);
    put(&w, 0x100, 2);
    put_zeros(&w, 2);
    put_matrix(&w);
    put_zeros(&w, 8);
    close_box(&w, s);

    mdia = open_box(&w, 'm', 'd', 'i', 'a');
    s = open_box(&w, 'm', 'd', 'h', 'd');
    put_zeros(&w, 12);
    put(&w, rate, 4);
    put(&w, n * MKV_AAC_FRAME, 4);
    put(&w, 0x55c4, 2);
    put_zeros(&w, 2);
    close_box(&w, s);
    s = open_box(&w, 'h', 'd', 'l', 'r');
    put_zeros(&w, 8);
    put(&w, MAKEFOURCC('s', 'o', 'u', 'n'), 4);
    put_zeros(&w, 12);
    put(&w, 0, 1);
    close_box(&w, s);

    minf = open_box(&w, 'm', 'i', 'n', 'f');
    s = open_box(&w, 's', 'm', 'h', 'd');
    put_zeros(&w, 8);
    close_box(&w, s);
    dinf = open_box(&w, 'd', 'i', 'n', 'f');
    s = open_box(&w, 'd', 'r', 'e', 'f');
    put_zeros(&w, 4);
    put(&w, 1, 4);
    url = open_box(&w, 'u', 'r', 'l', ' ');
    put(&w, 1, 4);
    close_box(&w, url);
    close_box(&w, s);
    close_box(&w, dinf);

    stbl = open_box(&w, 's', 't', 'b', 'l');
    s = open_box(&w, 's', 't', 's', 'd');
    put_zeros(&w, 4);
    put(&w, 1, 4);
    entry = open_box(&w, 'm', 'p', '4', 'a');
    put_zeros(&w, 6);
    put(&w, 1, 2);
    put_zeros(&w, 8);
    put(&w, a->channels, 2);
    put(&w, 16, 2);
    put_zeros(&w, 4);
    put(&w, rate << 16, 4);
    esds = open_box(&w, 'e', 's', 'd', 's');
    put_zeros(&w, 4);
    /* ES_Descriptor, DecoderConfigDescriptor (AAC audio stream),
     * DecoderSpecificInfo (the CodecPrivate AudioSpecificConfig) and
     * SLConfigDescriptor */
    put(&w, 3, 1);
    put(&w, 23 + a->private_size, 1);
    put(&w, 1, 2);
    put(&w, 0, 1);
    put(&w, 4, 1);
    put(&w, 15 + a->private_size, 1);
    put(&w, 0x40, 1);
    put(&w, 0x15, 1);
    put_zeros(&w, 11);
    put(&w, 5, 1);
    put(&w, a->private_size, 1);
    for (unsigned i = 0; i < a->private_size; i++)
        put(&w, a->private[i], 1);
    put(&w, 6, 1);
    put(&w, 1, 1);
    put(&w, 2, 1);
    close_box(&w, esds);
    close_box(&w, entry);
    close_box(&w, s);

    /* one packet per chunk, every packet one AAC frame */
    s = open_box(&w, 's', 't', 't', 's');
    put_zeros(&w, 4);
    put(&w, 1, 4);
    put(&w, n, 4);
    put(&w, MKV_AAC_FRAME, 4);
    close_box(&w, s);
    s = open_box(&w, 's', 't', 's', 'c');
    put_zeros(&w, 4);
    put(&w, 1, 4);
    put(&w, 1, 4);
    put(&w, 1, 4);
    put(&w, 1, 4);
    close_box(&w, s);
    s = open_box(&w, 's', 't', 's', 'z');
    put_zeros(&w, 8);
    put(&w, n, 4);
    c->audio_sizes = w.pos;
    put_zeros(&w, n * 4);
    close_box(&w, s);
    s = open_box(&w, 's', 't', 'c', 'o');
    put_zeros(&w, 4);
    put(&w, n, 4);
    c->audio_offsets = w.pos;
    put_zeros(&w, n * 4);
    close_box(&w, s);
    close_box(&w, stbl);
    close_box(&w, minf);
    close_box(&w, mdia);
    close_box(&w, trak);
    close_box(&w, moov);

    /* the file follows as the media data */
    put(&w, c->r.size + 8u, 4);
    put(&w, MAKEFOURCC('m', 'd', 'a', 't'), 4);
    return w.error ? 0 : w.pos;
}

/* The audio index: the MP4 header of an AAC track, or the packet table of
 * an MPEG audio track, which add_packet() fills */
static uint32_t audio_index(struct context *c, uint8_t *buffer, uint32_t cap)
{
    uint64_t size = (c->audio_count + UINT64_C(1)) *
                    sizeof(struct mp4v_audio_packet);

    if (c->audio.format == FOURCC_AAC)
        return audio_header(c, buffer, cap);
    return size > UINT32_MAX || (buffer && size > cap) ? 0 : size;
}

/* Samples per audio packet: one AAC or MPEG audio frame */
static uint32_t frame_samples(const struct track *a)
{
    if (a->format == FOURCC_AAC)
        return MKV_AAC_FRAME;
    if (a->format == FOURCC_MP1)
        return 384;
    /* MPEG-2 and 2.5 layer III frames are half as long */
    return a->format == FOURCC_MP3 && a->rate < 32000 ? 576 : 1152;
}

static bool add_packet(struct context *c, bool video, uint32_t pos,
                       uint32_t size, int64_t ms, bool key)
{
    struct mp4v_demux_res *d = c->out;

    if (!size || size > (video ? 512u * 1024u : 8192u))
        return false;
    if (video)
    {
        uint32_t n = c->video_count++;

        if (n >= MKV_MAX_VIDEO)
            return false;
        if (ms < c->first_video)
            c->first_video = ms;
        if (n && ms < c->previous_video)
            c->ordered = false;
        c->previous_video = ms;
        if (n < d->sample_sizes_cap)
            d->sample_sizes[n] = size;
        if (n < d->chunk_offsets_cap)
            d->chunk_offsets[n] = pos;
        /* the timestamp for now, made durations once all are read */
        if (n < d->stts_cap)
        {
            d->stts[n].sample_count = (uint64_t)ms;
            d->stts[n].sample_delta = (uint64_t)ms >> 32;
        }
        if (key)
        {
            if (c->keys < d->sync_samples_cap)
                d->sync_samples[c->keys] = n + 1;
            c->keys++;
        }
    }
    else
    {
        uint32_t n;
        int64_t expected;

        /* only the last packet may be trimmed */
        if (d->audio_tail_trim)
            d->audio_unsupported = true;
        n = c->audio_count++;
        if (n >= MKV_MAX_AUDIO)
            return false;
        if (!n)
            c->first_audio = ms;
        /* The MP4 view describes continuous packets: a real timestamp
         * discontinuity would play out of sync. Allow 2 ms for container
         * and lacing rounding. */
        expected = c->first_audio +
                   (uint64_t)n * frame_samples(&c->audio) * 1000u /
                   c->audio.rate;
        if (ms < expected - 2 || ms > expected + 2)
            d->audio_unsupported = true;
        if (c->prefix && c->audio.format != FOURCC_AAC)
        {
            /* the packet, and the stream size after it */
            struct mp4v_audio_packet *p = (void *)c->prefix;

            if ((uint64_t)(n + 2) * sizeof(*p) > c->prefix_cap)
                return false;
            if (!n)
                p[0].start = 0;
            p[n].offset = pos;
            p[n + 1].offset = pos + size;
            p[n + 1].start = p[n].start + size;
        }
        else if (c->prefix)
        {
            if (c->audio_offsets + (uint64_t)(n + 1) * 4 > c->prefix_cap)
                return false;
            put_be32(c->prefix + c->audio_sizes + n * 4, size);
            put_be32(c->prefix + c->audio_offsets + n * 4,
                     d->audio_prefix_size + pos);
        }
    }
    return true;
}

/* A SimpleBlock, or the Block of a BlockGroup, with its lacing */
static bool read_block(struct context *c, const struct element *e,
                       uint64_t cluster, bool key)
{
    struct reader *r = &c->r;
    const struct track *t;
    uint64_t track, duration, sum = 0;
    uint32_t sizes[256], left;
    unsigned width, lace, count = 1;
    int16_t relative;
    int64_t ns;
    uint8_t b[3];
    bool video;

    if (!read_vint(r, e->end, &track, &width, false) || !track ||
        e->end - r->pos < 3 || !read_bytes(r, b, 3))
        return false;
    video = track == c->video.number;
    if (!video && track != c->audio.number)
        return true;
    relative = (uint16_t)b[0] << 8 | b[1];
    if (cluster > (uint64_t)(INT64_MAX / c->scale - 32768))
        return false;
    ns = ((int64_t)cluster + relative) * c->scale;
    if (e->id == MKV_SIMPLEBLOCK)
        key = (b[2] & 0x80) != 0;
    lace = (b[2] >> 1) & 3;
    if (lace)
    {
        uint8_t n;

        if (r->pos >= e->end || !read_bytes(r, &n, 1))
            return false;
        count = n + 1;
    }
    if (lace == 1)                          /* Xiph lacing */
    {
        for (unsigned i = 0; i + 1 < count; i++)
        {
            uint32_t size = 0;
            uint8_t n;

            do
            {
                if (r->pos >= e->end || !read_bytes(r, &n, 1) ||
                    size > UINT32_MAX - n)
                    return false;
                size += n;
            } while (n == 255);
            sizes[i] = size;
            sum += size;
        }
    }
    else if (lace == 3 && count > 1)        /* EBML lacing */
    {
        uint64_t v;

        if (!read_vint(r, e->end, &v, &width, false) || v > UINT32_MAX)
            return false;
        sizes[0] = v;
        sum = v;
        for (unsigned i = 1; i + 1 < count; i++)
        {
            int64_t size;

            if (!read_vint(r, e->end, &v, &width, false))
                return false;
            size = sizes[i - 1] + (int64_t)v -
                   ((INT64_C(1) << (width * 7 - 1)) - 1);
            if (size <= 0 || size > UINT32_MAX)
                return false;
            sizes[i] = size;
            sum += size;
        }
    }
    left = e->end - r->pos;
    if (lace == 2)                          /* fixed-size lacing */
    {
        if (left % count)
            return false;
        for (unsigned i = 0; i < count; i++)
            sizes[i] = left / count;
    }
    else
    {
        if (sum >= left)
            return false;
        sizes[count - 1] = left - sum;
    }
    t = video ? &c->video : &c->audio;
    duration = t->duration;
    if (!duration && !video)
        duration = UINT64_C(1000000000) * frame_samples(t) / t->rate;
    if (count > 1 && !duration)
        return false;
    if (duration > UINT32_MAX * UINT64_C(1000000))
        return false;
    if (ns > INT64_MAX - (int64_t)(count - 1) * (int64_t)duration)
        return false;
    for (unsigned i = 0; i < count; i++)
    {
        if (!add_packet(c, video, r->pos, sizes[i],
                        (ns + (int64_t)i * (int64_t)duration) / 1000000,
                        key))
            return false;
        r->pos += sizes[i];
    }
    return r->pos == e->end;
}

static bool read_block_group(struct context *c, const struct element *e,
                             uint64_t timestamp)
{
    struct reader *r = &c->r;
    struct element payload = { 0 };
    int64_t padding = 0;
    uint32_t before;
    bool key = true;

    while (r->pos < e->end)
    {
        struct element child;

        if (!read_element(r, e->end, &child) || child.unknown)
            return false;
        if (child.id == MKV_BLOCK)
            payload = child;
        else if (child.id == MKV_REFERENCEBLOCK)
            key = false;
        else if (child.id == MKV_DISCARDPADDING)
        {
            uint64_t v;
            unsigned bits;

            if (!read_uint(r, &child, &v))
                return false;
            bits = (child.end - child.data) * 8;    /* signed */
            padding = bits == 64 ? (int64_t)v :
                      (int64_t)(v << (64 - bits)) >> (64 - bits);
        }
        r->pos = child.end;
    }
    if (!payload.id)
        return true;
    before = c->audio_count;
    r->pos = payload.data;
    if (!read_block(c, &payload, timestamp, key))
        return false;
    if (c->audio_count != before && padding < 0)
        c->out->audio_unsupported = true;
    if (c->audio_count != before && padding > 0)
    {
        if ((uint64_t)padding >
            UINT64_C(1000000000) * frame_samples(&c->audio) / c->audio.rate)
            return false;
        c->out->audio_tail_trim =
            (uint64_t)padding * c->audio.rate / 1000000000;
    }
    return true;
}

static bool read_clusters(struct context *c)
{
    struct reader *r = &c->r;

    r->pos = c->segment;
    while (r->pos < c->end)
    {
        struct element cluster;
        uint64_t timestamp = 0;

        if (!read_element(r, c->end, &cluster))
            return false;
        if (cluster.id != MKV_CLUSTER)
        {
            if (cluster.unknown)
                return false;
            r->pos = cluster.end;
            continue;
        }
        while (r->pos < cluster.end)
        {
            uint32_t at = r->pos;
            struct element e;

            if (!read_element(r, cluster.end, &e))
                return false;
            if (cluster.unknown && top_level(e.id))
            {
                r->pos = at;
                break;
            }
            if (e.unknown)
                return false;
            if (e.id == MKV_TIMESTAMP)
            {
                if (!read_uint(r, &e, &timestamp))
                    return false;
            }
            else if (e.id == MKV_SIMPLEBLOCK)
            {
                if (!read_block(c, &e, timestamp, false))
                    return false;
            }
            else if (e.id == MKV_BLOCKGROUP)
            {
                if (!read_block_group(c, &e, timestamp))
                    return false;
            }
            r->pos = e.end;
        }
    }
    return c->video_count && c->keys;
}

static int64_t raw_time(const struct mp4v_stts_entry *e)
{
    return (int64_t)((uint64_t)e->sample_delta << 32 | e->sample_count);
}

static int compare_time(const void *a, const void *b)
{
    int64_t x = raw_time(a), y = raw_time(b);

    return x < y ? -1 : x > y;
}

/* What the MP4 view can describe: AAC-LC with 1024-sample frames at the
 * track's own rate, without an SBR extension */
static bool aac_supported(const struct track *a)
{
    static const uint32_t rates[] = {
        96000, 88200, 64000, 48000, 44100, 32000, 24000,
        22050, 16000, 12000, 11025, 8000, 7350
    };
    unsigned object = a->private[0] >> 3;
    unsigned index = ((a->private[0] & 7) << 1) | (a->private[1] >> 7);

    if (object != 2 || index >= ARRAYLEN(rates) || rates[index] != a->rate ||
        (a->private[1] & 4))
        return false;
    /* backward-compatible SBR extension after the GASpecificConfig */
    if (a->private_size >= 5 && a->private[2] == 0x56 &&
        a->private[3] == 0xe5 && (a->private[4] & 0x80))
        return false;
    return true;
}

int mkv_demux_open(const char *path, struct mp4v_demux_res *d,
                   uint32_t *sizes, uint32_t sizes_cap,
                   uint32_t *offsets, uint32_t offsets_cap,
                   struct mp4v_stsc_entry *chunks, uint32_t chunks_cap,
                   uint32_t *sync, uint32_t sync_cap,
                   struct mp4v_stts_entry *times, uint32_t times_cap,
                   uint8_t *prefix, uint32_t prefix_cap)
{
    struct context *c = &ctx;
    struct reader *r = &c->r;
    struct track *v = &c->video, *a = &c->audio;
    struct element e;
    int64_t base;
    off_t size;
    int result = -1;

    if (!path || !d || (sizes_cap && !sizes) || (offsets_cap && !offsets) ||
        (chunks_cap && !chunks) || (sync_cap && !sync) ||
        (times_cap && !times))
        return -1;
    rb->memset(c, 0, sizeof(*c));
    rb->memset(d, 0, sizeof(*d));
    c->out = d;
    c->scale = 1000000;
    c->first_video = c->first_audio = INT64_MAX;
    c->ordered = true;
    d->matroska = true;
    d->sample_sizes = sizes;
    d->sample_sizes_cap = sizes_cap;
    d->chunk_offsets = offsets;
    d->chunk_offsets_cap = offsets_cap;
    d->stsc = chunks;
    d->stsc_cap = chunks_cap;
    d->sync_samples = sync;
    d->sync_samples_cap = sync_cap;
    d->stts = times;
    d->stts_cap = times_cap;
    r->fd = rb->open(path, O_RDONLY);
    if (r->fd < 0)
        return -1;
    size = rb->ffilesize(r->fd);
    if (size <= 0 || (uint64_t)size > UINT32_MAX - 8u)
        goto done;
    d->file_size = r->size = size;

    if (!read_element(r, r->size, &e) || e.id != MKV_EBML || e.unknown)
        goto done;
    r->pos = e.end;
    while (r->pos < r->size)
    {
        if (!read_element(r, r->size, &e))
            goto done;
        if (e.id == MKV_SEGMENT)
            break;
        if (e.unknown)
            goto done;
        r->pos = e.end;
    }
    if (e.id != MKV_SEGMENT)
        goto done;
    c->segment = e.data;
    c->end = e.end;
    if (!read_metadata(c))
        goto done;

    d->audio_unsupported = c->audio_seen && !a->number;
    d->format = v->format;
    d->width = v->width;
    d->height = v->height;
    d->display_width = v->dw ? v->dw : v->width;
    d->display_height = v->dh ? v->dh : v->height;
    d->codecdata_len = v->private_size;
    rb->memcpy(d->codecdata, v->private, v->private_size);
    if (d->format == FOURCC_AVC)
    {
        /* AVCDecoderConfigurationRecord */
        if (v->private_size < 7 || v->private[0] != 1)
            goto done;
        d->avc_profile = v->private[1];
        d->avc_level = v->private[3];
        d->nalu_len_size = 1 + (v->private[4] & 3);
    }
    if (a->number)
    {
        bool aac = a->format == FOURCC_AAC;

        if ((aac && (a->private_size < 2 ||
                     a->private_size > sizeof(d->audio_codecdata))) ||
            a->channels > 8 || a->delay > UINT32_MAX)
            goto done;
        if (aac && !aac_supported(a))
            d->audio_unsupported = true;
        d->audio_format = a->format;
        d->audio_sample_rate = a->rate;
        if (aac)
        {
            d->audio_codecdata_len = a->private_size;
            rb->memcpy(d->audio_codecdata, a->private, a->private_size);
        }
        else
            d->audio_frame_samples = frame_samples(a);
        d->audio_lead_trim = a->delay * a->rate / 1000000000;
    }
    if (prefix)
    {
        /* The size from the probing pass gives the packet count: fill the
         * header tables in place while the clusters are read. */
        uint32_t fixed = audio_index(c, NULL, 0);

        if (prefix_cap < fixed || (prefix_cap - fixed) % 8)
            goto done;
        c->audio_count = (prefix_cap - fixed) / 8;
        if (!c->audio_count || c->audio_count > MKV_MAX_AUDIO)
            goto done;
        d->audio_prefix_size = audio_index(c, prefix, prefix_cap);
        if (!d->audio_prefix_size)
            goto done;
        c->prefix = prefix;
        c->prefix_cap = prefix_cap;
        c->video_count = c->audio_count = c->keys = 0;
    }
    if (!read_clusters(c))
        goto done;

    d->num_samples = d->num_stco = d->num_stts = c->video_count;
    d->num_stsc = 1;
    d->num_stss = c->keys;
    d->timescale = 1000;
    if (chunks_cap)
    {
        chunks[0].first_chunk = 1;
        chunks[0].samples_per_chunk = 1;
        chunks[0].sample_desc_index = 1;
    }
    /* The earlier track starts the timeline */
    base = MIN(c->first_video, c->first_audio);
    if (c->first_video - base > UINT32_MAX)
        goto done;
    d->start_ms = c->first_video - base;
    if (c->audio_count)
    {
        if (c->first_audio - base > UINT32_MAX)
            goto done;
        d->audio_start_ms = c->first_audio - base;
        d->audio_num_samples = d->audio_num_stco = c->audio_count;
        d->audio_num_stsc = 1;
        d->audio_prefix_size = audio_index(c, NULL, 0);
        if (!d->audio_prefix_size ||
            d->audio_prefix_size > UINT32_MAX - r->size)
            goto done;
        if (prefix && prefix_cap != d->audio_prefix_size)
            goto done;
        d->audio_prefix = prefix;
        /* the AAC codec's packet offsets are signed 32-bit */
        if ((uint64_t)d->audio_prefix_size + r->size > INT32_MAX)
            d->audio_unsupported = true;
    }
    if (times_cap >= c->video_count)
    {
        /* Timestamps in presentation order, then the durations between
         * them; the last one lasts the default duration or as long as
         * the one before it. */
        int64_t fallback = v->duration / 1000000;

        if (!c->ordered)
            rb->qsort(times, c->video_count, sizeof(*times), compare_time);
        if (!fallback && c->video_count > 1)
            fallback = raw_time(&times[c->video_count - 1]) -
                       raw_time(&times[c->video_count - 2]);
        if (fallback <= 0)
            fallback = 33;
        for (unsigned i = 0; i < c->video_count; i++)
        {
            int64_t delta = i + 1 < c->video_count ?
                raw_time(&times[i + 1]) - raw_time(&times[i]) : fallback;

            if (delta < 0 || delta > UINT32_MAX)
                goto done;
            times[i].sample_count = 1;
            times[i].sample_delta = delta;
        }
    }
    result = 0;
done:
    if (result)
    {
        d->fail_box = MAKEFOURCC('M', 'K', 'V', ' ');
        d->fail_pos = r->pos;
    }
    rb->close(r->fd);
    return result;
}
