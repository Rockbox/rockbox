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

/*
 * S5L8702 hardware H.264 player.
 *
 * This is deliberately a narrow production contract: non-fragmented MP4/M4V,
 * the measured iTunes 9.2.1 Constrained Baseline syntax (Level 1.3 or 3.0,
 * one or two advertised reference pictures and ordered slices),
 * <= 640x480, <= 30 fps, with optional AAC-LC audio.
 *
 * Copyright (C) 2025-2026 David Cormier
 */

#include "plugin.h"
#include "backlight.h"
#include "button.h"
#include "crc32.h"
#include "dir.h"
#include "file.h"
#include "font.h"
#include "kernel.h"
#include "lang.h"
#include "lcd.h"
#include "menu.h"
#include "misc.h"
#include "mp4_demux.h"
#include "pcmbuf.h"
#include "rbpaths.h"
#include "settings.h"
#include "sound.h"
#include "splash.h"
#include "system.h"
#include "video_audio.h"
#include "video_pcm.h"
#include "video_playback.h"
#include "lib/helper.h"
#include "video_frame.h"
#include "lib/configfile.h"
#include "mkv_demux.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define VIDEO_MAX_WIDTH          640
#define VIDEO_MAX_HEIGHT         480
#define VIDEO_MAX_LEVEL          30
/* Samples decoded ahead of the picture output (B-frame reordering) */
#define VIDEO_PTS_RING           32
#ifdef IPOD_NANO4G
/* Presentation dropping handles high-rate input; decoding is not bounded
 * by a frame rate. */
#define VIDEO_MAX_FPS            240
#else
#define VIDEO_MAX_FPS            30
#endif
#define VIDEO_MAX_SAMPLES        400000u
#define VIDEO_MAX_AUDIO_SAMPLES  600000u
#define VIDEO_READ_BUFFER        (512u * 1024u)
/* Read in front of the packets in pieces of this size while waiting */
#define VIDEO_READ_AHEAD_STEP    (16u * 1024u)
#define VIDEO_OUTPUT_BUFFER      (LCD_WIDTH * LCD_HEIGHT * 3u / 2u)
#define VIDEO_PCM_BUFFER         (256u * 1024u)
#define VIDEO_OSD_SHOW_TICKS     (HZ * 4)
#define VIDEO_RESUME_MAGIC       0x48323634u
#define VIDEO_RESUME_FILE        PLUGIN_APPS_DATA_DIR \
                                 "/h264-resume-%08lx.dat"

/* Video is drawn in landscape orientation. Like mpegplayer, treat a
 * portrait display as a landscape screen; lcd_blit_yuv() turns it. */
#if LCD_WIDTH >= LCD_HEIGHT
#define SCREEN_W                 LCD_WIDTH
#define SCREEN_H                 LCD_HEIGHT
#else
#define SCREEN_W                 LCD_HEIGHT
#define SCREEN_H                 LCD_WIDTH
#endif

enum video_input_action
{
    VIDEO_INPUT_NONE = 0,
    VIDEO_INPUT_EXIT,
    VIDEO_INPUT_USB,
    VIDEO_INPUT_MENU,
    VIDEO_INPUT_SEEK_BACK,
    VIDEO_INPUT_SEEK_FORWARD,
};

struct video_resume_record
{
    uint32_t magic;
    uint32_t path_crc;
    int32_t frame;
    int32_t total_frames;
};

struct video_pool
{
    uint8_t *cursor;
    uint8_t *end;
};

struct video_timing
{
    uint32_t run;
    uint32_t in_run;
    uint64_t ticks;
};

/* Read ahead into the existing packet allocation. The decoder copies inputs
 * to its aligned, guarded DMA staging area before this cache can be reused.
 * The buffer holds the file from offset, count bytes; used is the end of the
 * last packet returned. */
struct video_read_cache
{
    uint8_t *buffer;
    uint32_t capacity, file_size, offset, count, used;
};

/* The display shape of pictures with non-square samples, or 0 */
static int video_aspect_w, video_aspect_h;
#ifdef HAVE_HW_VIDEO_DISPLAY
static int video_flip; /* hardware picture turned by 180 degrees */
static struct configdata video_config[] = {
    { TYPE_INT, 0, 1, { .int_p = &video_flip }, "flip hardware video", NULL },
};
#define VIDEO_CONFIG "h264-player.cfg"
#endif

static const uint8_t *video_read_packet(struct video_read_cache *cache,
                                       int fd, uint32_t offset, uint32_t size)
{
    if (!cache || !cache->buffer || !size || size > cache->capacity || offset > cache->file_size ||
        size > cache->file_size - offset)
        return NULL;
    if (offset >= cache->offset && offset - cache->offset <= cache->count &&
        size <= cache->count - (offset - cache->offset))
    {
        cache->used = MAX(cache->used, offset - cache->offset + size);
        return cache->buffer + offset - cache->offset;
    }
    uint32_t count = MAX(size, 64u * 1024u);
    count = MIN(count, cache->capacity);
    count = MIN(count, cache->file_size - offset);
    /* The part of the packet already read moves to the front; the file is
     * read on from where the cache ends. */
    uint32_t keep = 0;
    if (cache->count && offset >= cache->offset &&
        offset - cache->offset <= cache->count)
    {
        keep = cache->count - (offset - cache->offset);
        rb->memmove(cache->buffer, cache->buffer + (offset - cache->offset), keep);
    }
    else if ((!cache->count || offset != cache->offset + cache->count) &&
             rb->lseek(fd, offset, SEEK_SET) < 0)
        return NULL;
    cache->offset = offset;
    cache->count = keep;
    cache->used = 0;
    while (cache->count < count)
    {
        ssize_t got = rb->read(fd, cache->buffer + cache->count, count - cache->count);
        if (got <= 0) { cache->count = 0; return NULL; }
        cache->count += got;
    }
    cache->used = size;
    return cache->buffer;
}

/* While the player waits, read up to step bytes more in front of the last
 * packet when less than half the buffer is left unread. Packets returned
 * before are no longer valid. Returns the bytes read. */
static uint32_t video_read_ahead(struct video_read_cache *cache, int fd,
                                 uint32_t step)
{
    if (!cache || !cache->buffer || !cache->count || fd < 0)
        return 0;
    uint32_t end = cache->offset + cache->count;
    uint32_t unread = cache->count - cache->used;
    if (end >= cache->file_size || unread >= cache->capacity / 2)
        return 0;
    if (cache->capacity - cache->count < step)
    {
        rb->memmove(cache->buffer, cache->buffer + cache->used, unread);
        cache->offset += cache->used;
        cache->count = unread;
        cache->used = 0;
    }
    step = MIN(step, cache->capacity - cache->count);
    step = MIN(step, cache->file_size - end);
    ssize_t got = rb->read(fd, cache->buffer + cache->count, step);
    if (got <= 0)
    {
        cache->count = 0;       /* the next packet seeks */
        return 0;
    }
    cache->count += got;
    return got;
}

/* Drop presentation only: reference pictures must still reach the decoder.
 * Keep the first/last picture and refresh at least every quarter second when
 * decoding itself cannot keep up. Timestamps are relative to the media. */
static bool video_schedule_drop(uint32_t end_ms, uint32_t clock_ms,
                                uint32_t last_present_ms,
                                bool have_frame, bool last_frame)
{
    return have_frame && !last_frame && clock_ms >= end_ms &&
           clock_ms >= last_present_ms && clock_ms - last_present_ms < 250;
}

static void *video_pool_take(struct video_pool *pool, size_t size,
                             size_t alignment)
{
    uintptr_t current;
    uintptr_t aligned;

    if (pool == NULL || alignment == 0)
        return NULL;
    current = (uintptr_t)pool->cursor;
    aligned = (current + alignment - 1) & ~(uintptr_t)(alignment - 1);
    if (aligned < current || aligned > (uintptr_t)pool->end ||
        size > (size_t)(pool->end - (uint8_t *)aligned))
        return NULL;
    pool->cursor = (uint8_t *)aligned + size;
    return (void *)aligned;
}

static bool video_tables_sane(const struct mp4v_demux_res *demux)
{
    uint64_t timed_samples = 0, ticks = 0;
    uint32_t i;
    bool video_sane =
        demux->num_samples > 0 &&
        demux->num_samples <= VIDEO_MAX_SAMPLES &&
        demux->num_stco > 0 &&
        demux->num_stco <= demux->num_samples &&
        demux->num_stsc > 0 &&
        demux->num_stsc <= demux->num_stco &&
        demux->num_stts > 0 &&
        demux->num_stss <= demux->num_samples &&
        demux->timescale > 0;
    bool audio_sane =
        (demux->audio_num_samples == 0 &&
         demux->audio_num_stco == 0 && demux->audio_num_stsc == 0) ||
        (demux->audio_num_samples > 0 &&
         demux->audio_num_samples <= VIDEO_MAX_AUDIO_SAMPLES &&
         demux->audio_num_stco > 0 &&
         demux->audio_num_stco <= demux->audio_num_samples &&
         demux->audio_num_stsc > 0 &&
         demux->audio_num_stsc <= demux->audio_num_stco);

    if (!video_sane || !audio_sane)
        return false;
    /* The first, probing pass reads no stts entries */
    if (demux->stts == NULL)
        return true;
    for (i = 0; i < demux->num_stts; i++)
    {
        /* Matroska pictures may share a timestamp */
        if (demux->stts[i].sample_count == 0 ||
            (!demux->matroska && demux->stts[i].sample_delta == 0))
            return false;
        timed_samples += demux->stts[i].sample_count;
        if (timed_samples > demux->num_samples)
            return false;
        ticks += (uint64_t)demux->stts[i].sample_count *
                 demux->stts[i].sample_delta;
    }
    /* Variable frame rate files have single frames faster than the limit;
     * only the average rate must stay within it */
    return timed_samples == demux->num_samples &&
           ticks * VIDEO_MAX_FPS >= (uint64_t)demux->timescale *
                                    demux->num_samples;
}

/* Validate the actual video mapping after the second, full table pass.  The
 * old independent stco/stsc caps rejected long files authored by iTunes,
 * whose normal layout is one video sample per chunk and may therefore have
 * hundreds of thousands of chunks.  The MP4 relationships themselves give
 * tighter bounds: every chunk contains samples and every stsc run starts at
 * a real chunk. */
static bool video_stsc_sane(const struct mp4v_demux_res *demux)
{
    uint64_t mapped_samples = 0;
    uint32_t i;

    if (demux->stsc == NULL || demux->num_stsc == 0 ||
        demux->stsc_cap < demux->num_stsc ||
        demux->sample_sizes == NULL ||
        demux->sample_sizes_cap < demux->num_samples ||
        demux->chunk_offsets == NULL ||
        demux->chunk_offsets_cap < demux->num_stco ||
        (demux->num_stss > 0 &&
         (demux->sync_samples == NULL ||
          demux->sync_samples_cap < demux->num_stss)))
        return false;
    for (i = 0; i < demux->num_stsc; i++)
    {
        const struct mp4v_stsc_entry *entry = &demux->stsc[i];
        uint32_t next_chunk = i + 1 < demux->num_stsc ?
            demux->stsc[i + 1].first_chunk : demux->num_stco + 1;

        if ((i == 0 && entry->first_chunk != 1) ||
            entry->first_chunk == 0 || entry->first_chunk > demux->num_stco ||
            next_chunk <= entry->first_chunk ||
            next_chunk > demux->num_stco + 1 ||
            entry->samples_per_chunk == 0 || entry->sample_desc_index == 0)
            return false;
        mapped_samples +=
            (uint64_t)(next_chunk - entry->first_chunk) *
            entry->samples_per_chunk;
        if (mapped_samples > demux->num_samples)
            return false;
    }
    if (mapped_samples != demux->num_samples)
        return false;
    for (i = 0; i < demux->num_stss; i++)
    {
        if (demux->sync_samples[i] == 0 ||
            demux->sync_samples[i] > demux->num_samples ||
            (i > 0 && demux->sync_samples[i] <=
                      demux->sync_samples[i - 1]))
            return false;
    }
    return true;
}

static uint32_t video_pts_ms(const struct mp4v_demux_res *demux,
                             const struct video_timing *timing)
{
    if (demux->timescale == 0)
        return 0;
    return demux->start_ms +
           (uint32_t)(timing->ticks * 1000u / demux->timescale);
}

static void video_timing_advance(const struct mp4v_demux_res *demux,
                                 struct video_timing *timing)
{
    const struct mp4v_stts_entry *entry;

    if (timing->run >= demux->num_stts)
        return;
    entry = &demux->stts[timing->run];
    timing->ticks += entry->sample_delta;
    timing->in_run++;
    if (timing->in_run >= entry->sample_count)
    {
        timing->run++;
        timing->in_run = 0;
    }
}

static uint32_t video_duration_ms(const struct mp4v_demux_res *demux)
{
    uint64_t ticks = 0;
    uint32_t i;

    if (demux->timescale == 0)
        return 0;
    for (i = 0; i < demux->num_stts; i++)
        ticks += (uint64_t)demux->stts[i].sample_count *
                 demux->stts[i].sample_delta;
    return demux->start_ms + (uint32_t)(ticks * 1000u / demux->timescale);
}

static void video_timing_for_sample(const struct mp4v_demux_res *demux,
                                    uint32_t sample,
                                    struct video_timing *timing)
{
    uint32_t remaining = sample;

    rb->memset(timing, 0, sizeof(*timing));
    while (timing->run < demux->num_stts)
    {
        const struct mp4v_stts_entry *entry =
            &demux->stts[timing->run];

        if (remaining < entry->sample_count)
        {
            timing->in_run = remaining;
            timing->ticks += (uint64_t)remaining * entry->sample_delta;
            return;
        }
        timing->ticks += (uint64_t)entry->sample_count *
                         entry->sample_delta;
        remaining -= entry->sample_count;
        timing->run++;
    }
}

static uint32_t video_sample_for_ms(const struct mp4v_demux_res *demux,
                                    uint32_t target_ms,
                                    struct video_timing *timing)
{
    uint64_t target_ticks;
    uint64_t ticks = 0;
    uint32_t sample = 0;
    uint32_t run;

    if (demux->timescale == 0)
    {
        rb->memset(timing, 0, sizeof(*timing));
        return 0;
    }
    target_ticks = (uint64_t)(target_ms > demux->start_ms ?
                              target_ms - demux->start_ms : 0) *
                   demux->timescale / 1000u;
    for (run = 0; run < demux->num_stts; run++)
    {
        const struct mp4v_stts_entry *entry = &demux->stts[run];
        uint64_t run_ticks = (uint64_t)entry->sample_count *
                             entry->sample_delta;

        if (target_ticks < ticks + run_ticks)
        {
            uint32_t in_run = entry->sample_delta == 0 ? 0 :
                (uint32_t)((target_ticks - ticks) / entry->sample_delta);

            if (in_run >= entry->sample_count)
                in_run = entry->sample_count - 1;
            sample += in_run;
            break;
        }
        ticks += run_ticks;
        sample += entry->sample_count;
    }
    if (sample >= demux->num_samples)
        sample = demux->num_samples - 1;
    while (sample > 0 && !mp4v_is_keyframe(demux, sample))
        sample--;
    video_timing_for_sample(demux, sample, timing);
    return sample;
}

static void video_resume_filename(const char *path, char *filename,
                                  size_t size, uint32_t *crc_out)
{
    uint32_t crc = rb->crc_32(path, rb->strlen(path), 0xffffffff);

    rb->snprintf(filename, size, VIDEO_RESUME_FILE, (unsigned long)crc);
    if (crc_out != NULL)
        *crc_out = crc;
}

static uint32_t video_resume_load(const char *path, uint32_t total_samples)
{
    struct video_resume_record record;
    char filename[MAX_PATH];
    uint32_t crc;
    int fd;

    video_resume_filename(path, filename, sizeof(filename), &crc);
    fd = rb->open(filename, O_RDONLY);
    if (fd < 0)
        return 0;
    if (rb->read(fd, &record, sizeof(record)) != sizeof(record))
    {
        rb->close(fd);
        return 0;
    }
    rb->close(fd);
    if (record.magic != VIDEO_RESUME_MAGIC || record.path_crc != crc ||
        record.total_frames != (int32_t)total_samples || record.frame <= 0 ||
        record.frame >= (int32_t)(total_samples * 95u / 100u))
        return 0;
    return (uint32_t)record.frame;
}

static void video_resume_save(const char *path, uint32_t sample,
                              uint32_t total_samples)
{
    struct video_resume_record record;
    char filename[MAX_PATH];
    uint32_t crc;
    int fd;

    video_resume_filename(path, filename, sizeof(filename), &crc);
    if (sample == 0 || sample >= total_samples * 95u / 100u)
    {
        rb->remove(filename);
        return;
    }
    rb->mkdir(PLUGIN_APPS_DATA_DIR);
    record.magic = VIDEO_RESUME_MAGIC;
    record.path_crc = crc;
    record.frame = (int32_t)sample;
    record.total_frames = (int32_t)total_samples;
    fd = rb->open(filename, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return;
    (void)rb->write(fd, &record, sizeof(record));
    rb->close(fd);
}

static void video_resume_clear(const char *path)
{
    char filename[MAX_PATH];

    video_resume_filename(path, filename, sizeof(filename), NULL);
    rb->remove(filename);
}

static void video_volume_change(int delta)
{
    int minimum = rb->sound_min(SOUND_VOLUME);
    int maximum = rb->sound_max(SOUND_VOLUME);
    int volume = rb->global_status->volume + delta;

    if (volume < minimum)
        volume = minimum;
    if (volume > maximum)
        volume = maximum;
    if (volume != rb->global_status->volume)
        rb->sound_set(SOUND_VOLUME, volume);
}

static void video_set_paused(bool pause, bool *paused, long *start_tick,
                             long *pause_started, bool have_audio,
                             bool *cpu_boosted)
{
    if (pause == *paused)
        return;
    if (pause)
    {
        *paused = true;
        *pause_started = (*rb->current_tick);
        if (have_audio)
        {
            video_audio_pause();
            video_pcm_pause(true);
        }
        if (*cpu_boosted)
        {
            rb->cpu_boost(false);
            *cpu_boosted = false;
        }
    }
    else
    {
        if (!*cpu_boosted)
        {
            rb->cpu_boost(true);
            *cpu_boosted = true;
        }
        *paused = false;
        *start_tick += (*rb->current_tick) - *pause_started;
        if (have_audio)
        {
            video_audio_resume();
            video_pcm_pause(false);
        }
    }
}

static enum video_input_action video_input(bool *paused, long *start_tick,
                                           long *pause_started,
                                           bool have_audio,
                                           bool *cpu_boosted,
                                           long *overlay_until,
                                           bool *redraw)
{
    int action = rb->get_action(CONTEXT_WPS, TIMEOUT_NOBLOCK);

    *redraw = false;
    if (action == ACTION_NONE)
        return VIDEO_INPUT_NONE;
    if (action == ACTION_WPS_MENU)
        return VIDEO_INPUT_MENU;
    if (action == ACTION_WPS_STOP)
        return VIDEO_INPUT_EXIT;
    if (action == ACTION_WPS_VOLUP)
    {
        video_volume_change(1);
        *overlay_until = (*rb->current_tick) + VIDEO_OSD_SHOW_TICKS;
        *redraw = true;
        return VIDEO_INPUT_NONE;
    }
    if (action == ACTION_WPS_VOLDOWN)
    {
        video_volume_change(-1);
        *overlay_until = (*rb->current_tick) + VIDEO_OSD_SHOW_TICKS;
        *redraw = true;
        return VIDEO_INPUT_NONE;
    }
    if (action == ACTION_WPS_SKIPPREV || action == ACTION_WPS_SEEKBACK)
        return VIDEO_INPUT_SEEK_BACK;
    if (action == ACTION_WPS_SKIPNEXT || action == ACTION_WPS_SEEKFWD)
        return VIDEO_INPUT_SEEK_FORWARD;
    if (action == ACTION_WPS_PLAY)
    {
        video_set_paused(!*paused, paused, start_tick, pause_started,
                         have_audio, cpu_boosted);
        *overlay_until = (*rb->current_tick) + VIDEO_OSD_SHOW_TICKS;
        *redraw = true;
    }
    if (rb->default_event_handler(action) == SYS_USB_CONNECTED)
        return VIDEO_INPUT_USB;
    return VIDEO_INPUT_NONE;
}

enum video_menu_item
{
    VIDEO_MENU_RESUME = 0,
    VIDEO_MENU_QUIT,
#ifdef HAVE_HW_VIDEO_DISPLAY
    VIDEO_MENU_FLIP,
#endif
};

#ifdef HAVE_HW_VIDEO_DISPLAY
/* Pass the saved orientation to a display that can turn its picture. */
static void video_apply_flip(void)
{
    if (rb->hw_video_display->set_flip)
        rb->hw_video_display->set_flip(video_flip);
}
#endif

static enum video_input_action video_show_menu(
    bool *paused, long *start_tick, long *pause_started, bool have_audio,
    bool *cpu_boosted, long *overlay_until, bool *redraw)
{
    bool resume_after = !*paused;
    int selection;

    MENUITEM_STRINGLIST(menu, "H.264 Player", NULL,
                        ID2P(LANG_RESUME_PLAYBACK),
                        ID2P(LANG_MENU_QUIT)
#ifdef HAVE_HW_VIDEO_DISPLAY
                        , ID2P(LANG_H264_HARDWARE_VIDEO_SIDE)
#endif
                        );

    video_set_paused(true, paused, start_tick, pause_started, have_audio,
                     cpu_boosted);
    rb->button_clear_queue();
    selection = rb->do_menu(&menu, NULL, NULL, false);
    rb->button_clear_queue();
    if (selection == MENU_ATTACHED_USB)
        return VIDEO_INPUT_USB;
    if (selection == VIDEO_MENU_QUIT)
        return VIDEO_INPUT_EXIT;
#ifdef HAVE_HW_VIDEO_DISPLAY
    if (selection == VIDEO_MENU_FLIP)
    {
        static const struct opt_items flip_options[] = {
            { STR(LANG_LEFT) },
            { STR(LANG_RIGHT) }
        };
        bool usb = rb->set_option(rb->str(LANG_H264_HARDWARE_VIDEO_SIDE),
                                  &video_flip, RB_INT, flip_options, 2,
                                  NULL);
        configfile_save(VIDEO_CONFIG, video_config, ARRAYLEN(video_config), 1);
        video_apply_flip();
        if (usb)
            return VIDEO_INPUT_USB;
    }
#endif
    if (resume_after)
        video_set_paused(false, paused, start_tick, pause_started,
                         have_audio, cpu_boosted);
    *overlay_until = (*rb->current_tick) + VIDEO_OSD_SHOW_TICKS;
    *redraw = true;
    return VIDEO_INPUT_NONE;
}


static uint8_t video_clamp_yuv(int value)
{
    if (value < 0)
        return 0;
    if (value > 255)
        return 255;
    return (uint8_t)value;
}

static void video_yuv_color(int red, int green, int blue,
                            uint8_t *y, uint8_t *u, uint8_t *v)
{
    *y = video_clamp_yuv(
        ((66 * red + 129 * green + 25 * blue + 128) >> 8) + 16);
    *u = video_clamp_yuv(
        ((-38 * red - 74 * green + 112 * blue + 128) >> 8) + 128);
    *v = video_clamp_yuv(
        ((112 * red - 94 * green - 18 * blue + 128) >> 8) + 128);
}

static void video_yuv_pixel(uint8_t * const *planes, int x, int y,
                            int red, int green, int blue)
{
    uint8_t py;
    uint8_t pu;
    uint8_t pv;

    if (x < 0 || x >= SCREEN_W || y < 0 || y >= SCREEN_H)
        return;
    video_yuv_color(red, green, blue, &py, &pu, &pv);
    planes[0][y * SCREEN_W + x] = py;
    planes[1][(y / 2) * (SCREEN_W / 2) + x / 2] = pu;
    planes[2][(y / 2) * (SCREEN_W / 2) + x / 2] = pv;
}

static void video_yuv_rect(uint8_t * const *planes, int x, int y,
                           int width, int height,
                           int red, int green, int blue)
{
    int row;
    int column;

    for (row = MAX(0, y); row < MIN(SCREEN_H, y + height); row++)
        for (column = MAX(0, x);
             column < MIN(SCREEN_W, x + width); column++)
            video_yuv_pixel(planes, column, row, red, green, blue);
}

static int video_yuv_text_width(const char *text)
{
    struct font *font = rb->font_get(FONT_SYSFIXED);
    int width = 0;

    if (font == NULL)
        return 0;
    while (*text != '\0')
        width += rb->font_get_width(font, (unsigned char)*text++);
    return width;
}

static void video_yuv_text(uint8_t * const *planes, int x, int y,
                           const char *text,
                           int red, int green, int blue)
{
    struct font *font = rb->font_get(FONT_SYSFIXED);

    if (font == NULL || font->depth != 0)
        return;
    while (*text != '\0' && x < SCREEN_W)
    {
        unsigned char ch = *text++;
        int glyph_width = rb->font_get_width(font, ch);
        const unsigned char *bits = rb->font_get_bits(font, ch);
        int column;

        for (column = 0; column < glyph_width; column++)
        {
            const unsigned char *source = bits + column;
            int row;

            for (row = 0; row < (int)font->height; row++)
                if (source[(row >> 3) * glyph_width] &
                    (1u << (row & 7)))
                    video_yuv_pixel(planes, x + column, y + row,
                                    red, green, blue);
        }
        x += glyph_width;
    }
}

static void video_time_text(uint32_t milliseconds, char *text, size_t size)
{
    uint32_t seconds = milliseconds / 1000u;

    if (seconds >= 3600u)
        rb->snprintf(text, size, "%lu:%02lu:%02lu",
                 (unsigned long)(seconds / 3600u),
                 (unsigned long)((seconds / 60u) % 60u),
                 (unsigned long)(seconds % 60u));
    else
        rb->snprintf(text, size, "%lu:%02lu",
                 (unsigned long)(seconds / 60u),
                 (unsigned long)(seconds % 60u));
}

static void video_draw_status_icon(uint8_t * const *planes, int x, int y,
                                   bool paused)
{
    int row;

    if (paused)
    {
        video_yuv_rect(planes, x, y, 2, 9, 255, 255, 255);
        video_yuv_rect(planes, x + 5, y, 2, 9, 255, 255, 255);
        return;
    }
    for (row = 0; row < 9; row++)
    {
        int width = row <= 4 ? row + 1 : 9 - row;

        video_yuv_rect(planes, x, y + row, width, 1, 255, 255, 255);
    }
}

static void video_draw_overlay(uint8_t * const *planes, bool paused,
                               uint32_t position_ms, uint32_t duration_ms,
                               bool visible)
{
    char current[20];
    char duration[20];
    char volume[20];
    char minimum_volume[20];
    const char *unit = rb->sound_unit(SOUND_VOLUME);
    int top = SCREEN_H - 34;
    int bar_x = 2;
    int bar_y = top + 21;
    int bar_height = 8;
    int volume_right = SCREEN_W - 2;
    int volume_field_width;
    int volume_width;
    int space_width;
    int bar_width;
    int fill_width;
    int duration_width;

    if (!visible)
        return;

    video_time_text(position_ms, current, sizeof(current));
    video_time_text(duration_ms, duration, sizeof(duration));
    rb->snprintf(volume, sizeof(volume), "%d%s",
             rb->sound_val2phys(SOUND_VOLUME, rb->global_status->volume), unit);
    rb->snprintf(minimum_volume, sizeof(minimum_volume), "%d%s",
             rb->sound_val2phys(SOUND_VOLUME,
                                rb->sound_min(SOUND_VOLUME)), unit);
    volume_field_width = video_yuv_text_width(minimum_volume);
    volume_width = video_yuv_text_width(volume);
    space_width = video_yuv_text_width(" ");
    bar_width = volume_right - volume_field_width - space_width - bar_x;
    fill_width = duration_ms == 0 ? 0 :
        (int)((uint64_t)MIN(position_ms, duration_ms) *
              (bar_width - 2) / duration_ms);
    duration_width = video_yuv_text_width(duration);

    /* Match MPEG player's raised purple OSD and element placement. */
    video_yuv_rect(planes, 0, top, SCREEN_W, 34, 115, 117, 189);
    video_yuv_rect(planes, 0, top, SCREEN_W, 1, 220, 221, 239);
    video_yuv_rect(planes, 0, top + 1, SCREEN_W, 1, 159, 160, 210);
    video_yuv_rect(planes, 0, SCREEN_H - 2, SCREEN_W, 1, 93, 95, 153);
    video_yuv_rect(planes, 0, SCREEN_H - 1, SCREEN_W, 1, 57, 58, 94);
    video_yuv_text(planes, bar_x, top + 6, current, 255, 255, 255);
    video_yuv_text(planes, bar_x + bar_width - duration_width, top + 6,
                   duration, 255, 255, 255);
    video_draw_status_icon(planes,
                           bar_x + (bar_width - 7) / 2,
                           top + 5, paused);
    video_yuv_rect(planes, bar_x, bar_y, bar_width, bar_height,
                   255, 255, 255);
    video_yuv_rect(planes, bar_x + 1, bar_y + 1,
                   bar_width - 2, bar_height - 2, 0, 0, 0);
    video_yuv_rect(planes, bar_x + 1, bar_y + 1,
                   fill_width, bar_height - 2, 255, 255, 255);
    video_yuv_text(planes, volume_right - volume_width, bar_y,
                   volume, 255, 255, 255);
}

/* The hardware decoder and the codec of the video track: H.264 or
 * MPEG-4 Part 2 */
static const struct hw_video_decoder_api *vdec;
#if (HAVE_HW_VIDEO_DECODER & VIDEO_MPEG4)
static int vcodec;
#else
#define vcodec VIDEO_H264
#endif

#ifdef HAVE_HW_VIDEO_DISPLAY
/* Fit the frame to the screen and start its transfer, once the previous
 * transfer has finished. The transfer runs on while the next picture is
 * decoded; a decoder keeps its last output picture until the next one. */
static void video_display_hardware(const struct hw_video_frame *frame)
{
    const struct hw_video_display_api *hw = rb->hw_video_display;
    int w, h, aspect_w, aspect_h;

    if (frame->width < 2 || frame->height < 2 ||
        frame->width > 4096 || frame->height > 4096 || hw->finish() < 0)
        return;
    aspect_w = video_aspect_w ? video_aspect_w : frame->width;
    aspect_h = video_aspect_w ? video_aspect_h : frame->height;
    w = SCREEN_W;
    h = aspect_h * SCREEN_W / aspect_w;
    if (h > SCREEN_H)
    {
        h = SCREEN_H;
        w = aspect_w * SCREEN_H / aspect_h;
    }
    w &= ~1;
    h &= ~1;
    hw->present(frame, ((SCREEN_W - w) / 2) & ~1,
                ((SCREEN_H - h) / 2) & ~1, w, h);
}

/* The OSD's rows of the landscape screen, as an RGB565 strip the hardware
 * display shows over the video. */
#define OSD_ROWS 34
static uint16_t osd_strip[SCREEN_W * OSD_ROWS] __attribute__((aligned(32)));

static inline int osd_clip(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

/* Draw the OSD into 'scaled' (only its bottom rows are touched) and
 * convert those rows to the strip, or remove the strip. */
static void video_hw_overlay(uint8_t *scaled, bool paused,
                             uint32_t position_ms, uint32_t duration_ms,
                             bool visible)
{
    const struct hw_video_display_api *hw = rb->hw_video_display;
    unsigned char *planes[3] = { scaled, scaled + SCREEN_W * SCREEN_H,
                                 scaled + SCREEN_W * SCREEN_H * 5 / 4 };
    int top = SCREEN_H - OSD_ROWS;

    if (!hw->set_overlay)
        return;
    if (!visible)
    {
        hw->set_overlay(NULL, 0, 0);
        return;
    }
    video_draw_overlay(planes, paused, position_ms, duration_ms, true);
    for (int y = 0; y < OSD_ROWS; y++)
    {
        const uint8_t *py = planes[0] + (top + y) * SCREEN_W;
        const uint8_t *pu = planes[1] + (top + y) / 2 * (SCREEN_W / 2);
        const uint8_t *pv = planes[2] + (top + y) / 2 * (SCREEN_W / 2);
        uint16_t *out = osd_strip + y * SCREEN_W;
        for (int x = 0; x < SCREEN_W; x++)
        {
            /* BT.601 limited range */
            int c = (py[x] - 16) * 298, d = pu[x / 2] - 128;
            int e = pv[x / 2] - 128;
            int r = osd_clip((c + 409 * e + 128) >> 8);
            int g = osd_clip((c - 100 * d - 208 * e + 128) >> 8);
            int b = osd_clip((c + 516 * d + 128) >> 8);
            out[x] = (r >> 3) << 11 | (g >> 2) << 5 | b >> 3;
        }
    }
    hw->set_overlay(osd_strip, top, OSD_ROWS);
}

/* Wait for the last transfer before its frame goes away */
static void video_display_finish(void)
{
    rb->hw_video_display->finish();
}
#endif

static void video_draw_frame(const struct hw_video_frame *frame,
                             uint8_t *scaled, bool paused,
                             uint32_t position_ms, uint32_t duration_ms,
                             bool overlay_visible)
{
#ifdef HAVE_HW_VIDEO_DISPLAY
    /* The on-screen display goes over the hardware video as an overlay
     * strip where the display has one. A frame the display refuses is not
     * shown. */
    video_hw_overlay(scaled, paused, position_ms, duration_ms,
                     overlay_visible);
    video_display_hardware(frame);
#else
    unsigned char *planes[3];

    if (video_frame_scale(frame, scaled, SCREEN_W, SCREEN_H,
                          video_aspect_w, video_aspect_h) < 0)
        return;
    planes[0] = scaled;
    planes[1] = scaled + SCREEN_W * SCREEN_H;
    planes[2] = planes[1] + SCREEN_W * SCREEN_H / 4;
    video_draw_overlay(planes, paused, position_ms, duration_ms,
                       overlay_visible);
    rb->lcd_blit_yuv(planes, 0, 0, SCREEN_W, 0, 0,
                 SCREEN_W, SCREEN_H);
#endif
}

static void video_redraw_frame(struct hw_video_decoder *decoder,
                               uint8_t *scaled, bool paused,
                               uint32_t position_ms, uint32_t duration_ms,
                               bool overlay_visible)
{
    struct hw_video_frame frame;

    if (video_frame_acquire(vdec, decoder, &frame, 1) < 0)
        return;
    video_draw_frame(&frame, scaled, paused, position_ms, duration_ms,
                     overlay_visible);
}

#if defined(HAVE_LCD_ENABLE) || defined(HAVE_LCD_SLEEP)
/* The backlight thread wakes the LCD asynchronously. Pictures drawn before
 * it is awake are lost, so wait for it before the first one. */
static bool video_display_wake(void)
{
    rb->backlight_on();
    for (int i = 0; i < 2 * HZ && !rb->lcd_active(); i++)
        rb->sleep(1);
    return rb->lcd_active();
}
#endif

int video_h264_play(const char *filepath, void *buffer, size_t buffer_size)
{
    static struct mp4v_demux_res demux;
    static uint32_t probe_video_sample[1];
    static uint32_t probe_video_chunk[1];
    static uint32_t probe_video_sync[1];
    struct video_pool pool;
    struct video_timing timing;
    /* Playback draws on black; restore the caller's text colour after it. */
    unsigned foreground = rb->lcd_get_foreground();
    struct mp4v_sample_cursor sample_cursor = {0};
    struct video_read_cache input_cache = {0};
    uint32_t pts_ring[VIDEO_PTS_RING];
    uint32_t lead = 0;                  /* samples decoded ahead of output */
    uint32_t displayed_end_ms = 0;
    uint32_t last_present_clock_ms = 0;
    struct hw_video_decoder *decoder = NULL;
    struct mp4v_stsc_entry *video_stsc;
    uint32_t *video_samples;
    uint32_t *video_chunks;
    uint32_t *video_sync;
    struct mp4v_stts_entry *video_stts;
    uint8_t *audio_prefix = NULL;
    int parsed;
    bool audio_failure_shown = false;
    uint8_t *decoder_buffer;
    uint8_t *read_buffer;
    uint8_t *scale_buffer;
    void *audio_codec_workspace;
    void *pcm_buffer;
    size_t decoder_size;
    size_t audio_codec_workspace_size;
    int video_fd = -1;
    uint32_t duration_ms;
    uint32_t displayed_ms = 0;
    uint32_t sample = 0;
    uint32_t last_sample = 0;
    long start_tick;
    long pause_started = 0;
    long overlay_until;
    bool paused = false;
    bool cpu_boosted = false;
    bool have_audio = false;
    bool have_frame = false;
    bool overlay_drawn = false;
    bool audio_master = false;
    enum video_input_action action = VIDEO_INPUT_NONE;
    int result = -1;

    if (filepath == NULL || filepath[0] == '\0' || buffer == NULL ||
        buffer_size == 0)
        return -1;

    rb->splash(0, "Loading video...");
#ifdef HAVE_HW_VIDEO_DISPLAY
    video_flip = 0;
    configfile_load(VIDEO_CONFIG, video_config, ARRAYLEN(video_config), 1);
    video_apply_flip();
#endif
    rb->cpu_boost(true);
    cpu_boosted = true;
    /* Keep the screen on while the movie loads and plays */
    backlight_ignore_timeout();
#if defined(HAVE_LCD_ENABLE) || defined(HAVE_LCD_SLEEP)
    if (!video_display_wake())
    {
        rb->splashf(HZ * 2, ID2P(LANG_ERROR_FORMATSTR), "LCD did not wake");
        goto cleanup;
    }
#endif
    rb->memset(&demux, 0, sizeof(demux));
    if (mp4v_demux_open(filepath, &demux,
                        probe_video_sample, 1,
                        probe_video_chunk, 1, NULL, 0,
                        probe_video_sync, 1,
                        NULL, 0, NULL, 0) < 0)
    {
        if (demux.file_size == 0)
            rb->splashf(HZ * 2, ID2P(LANG_ERROR_FORMATSTR),
                        "Cannot read video file");
        else if (demux.fail_box == 0 && !demux.matroska)
            result = 3; /* the caller plays it as audio */
        else if (demux.fail_box == 0)
        {
            rb->splashf(HZ * 2, ID2P(LANG_ERROR_FORMATSTR),
                        "No supported video track");
            result = 0; /* not an error: back to the browser */
        }
        else
            error_splashf(HZ * 2, "Cannot read movie at %c%c%c%c (0x%lx)",
                          (int)(demux.fail_box >> 24) & 0xff,
                          (int)(demux.fail_box >> 16) & 0xff,
                          (int)(demux.fail_box >> 8) & 0xff,
                          (int)demux.fail_box & 0xff,
                          (unsigned long)demux.fail_pos);
        goto cleanup;
    }
#if (HAVE_HW_VIDEO_DECODER & VIDEO_MPEG4)
    vcodec = VIDEO_H264;
    if (demux.format == MAKEFOURCC('m', 'p', '4', 'v'))
        vcodec = VIDEO_MPEG4;
#endif
#ifndef IPOD_NANO4G
    /* The iPod 6G decoder's limits; the Nano 4G's takes every profile */
    if (vcodec == VIDEO_H264 &&
        (demux.format != MAKEFOURCC('a', 'v', 'c', '1') ||
         demux.avc_profile != 66 || demux.avc_level > VIDEO_MAX_LEVEL ||
         demux.width == 0 || demux.height == 0 ||
         demux.width > VIDEO_MAX_WIDTH || demux.height > VIDEO_MAX_HEIGHT ||
         demux.nalu_len_size < 1 || demux.nalu_len_size > 4))
    {
        rb->splashf(HZ * 3, ID2P(LANG_ERROR_FORMATSTR),
                    "Need H.264 Baseline <= L3.0\nMax 640x480");
        result = 0;
        goto cleanup;
    }
#endif
    vdec = rb->get_hw_decoder(vcodec);
    if (vdec == NULL || demux.width == 0 || demux.height == 0)
    {
        rb->splashf(HZ * 2, ID2P(LANG_ERROR_FORMATSTR),
                    vcodec == VIDEO_H264 ?
                    "H.264 decoder init failed" :
                    "MPEG-4 Simple Profile only");
        result = 0;
        goto cleanup;
    }
    if (!video_tables_sane(&demux))
    {
        rb->splashf(HZ * 3, ID2P(LANG_ERROR_FORMATSTR),
                    "Movie tables exceed safe limit");
        result = 0;
        goto cleanup;
    }

    pool.cursor = buffer;
    pool.end = (uint8_t *)buffer + buffer_size;
    video_samples = video_pool_take(
        &pool, demux.num_samples * sizeof(*video_samples), 32);
    video_chunks = video_pool_take(
        &pool, demux.num_stco * sizeof(*video_chunks), 32);
    video_stsc = video_pool_take(
        &pool, demux.num_stsc * sizeof(*video_stsc), 32);
    video_sync = demux.num_stss > 0 ? video_pool_take(
        &pool, demux.num_stss * sizeof(*video_sync), 32) : NULL;
    video_stts = video_pool_take(
        &pool, demux.num_stts * sizeof(*video_stts), 32);
    decoder_size = vdec->buf_size(
        (demux.width + 15) & ~15, (demux.height + 15) & ~15);
    decoder_buffer = video_pool_take(&pool, decoder_size, 4096);
    read_buffer = video_pool_take(&pool, VIDEO_READ_BUFFER, 32);
    scale_buffer = video_pool_take(&pool, VIDEO_OUTPUT_BUFFER, 32);
    audio_codec_workspace_size = demux.audio_num_samples > 0 ?
        video_audio_workspace_size(&demux) : 0;
    audio_codec_workspace = audio_codec_workspace_size > 0 ?
        video_pool_take(&pool, audio_codec_workspace_size,
                        CACHEALIGN_SIZE) : NULL;
    pcm_buffer = audio_codec_workspace_size > 0 ?
        video_pool_take(&pool, VIDEO_PCM_BUFFER, CACHEALIGN_SIZE) : NULL;
    if (demux.audio_prefix_size > 0)
    {
        audio_prefix = video_pool_take(&pool, demux.audio_prefix_size, 32);
        if (audio_prefix == NULL)
        {
            rb->splashf(HZ * 2, ID2P(LANG_ERROR_FORMATSTR),
                        "Not enough audio index memory");
            goto cleanup;
        }
    }
    if (video_samples == NULL || video_chunks == NULL ||
        video_stsc == NULL ||
        video_stts == NULL ||
        (demux.num_stss > 0 && video_sync == NULL) ||
        decoder_buffer == NULL || read_buffer == NULL ||
        scale_buffer == NULL ||
        (demux.audio_num_samples > 0 &&
         (audio_codec_workspace == NULL || pcm_buffer == NULL)))
    {
        rb->splashf(HZ * 2, ID2P(LANG_ERROR_FORMATSTR),
                    "Not enough video memory");
        goto cleanup;
    }
    rb->splash(0, "Loading movie index...");
    if (demux.matroska)
        parsed = mkv_demux_open(filepath, &demux,
                                video_samples, demux.num_samples,
                                video_chunks, demux.num_stco,
                                video_stsc, demux.num_stsc,
                                video_sync, demux.num_stss,
                                video_stts, demux.num_stts,
                                audio_prefix, demux.audio_prefix_size);
    else
        parsed = mp4v_demux_open(filepath, &demux,
                                 video_samples, demux.num_samples,
                                 video_chunks, demux.num_stco,
                                 video_stsc, demux.num_stsc,
                                 video_sync, demux.num_stss,
                                 video_stts, demux.num_stts,
                                 audio_prefix, demux.audio_prefix_size);
    if (parsed < 0 ||
        !video_tables_sane(&demux) || !video_stsc_sane(&demux))
    {
        rb->splashf(HZ * 2, ID2P(LANG_ERROR_FORMATSTR),
                    "MP4 table parse failed");
        goto cleanup;
    }
    /* The track's display size gives the shape of anamorphic video */
    video_aspect_w = video_aspect_h = 0;
    if (demux.display_width && demux.display_height &&
        (uint64_t)demux.display_width * demux.height * 100 / demux.width /
        demux.display_height - 99 > 2)
    {
        video_aspect_w = demux.display_width;
        video_aspect_h = demux.display_height;
    }
    duration_ms = video_duration_ms(&demux);
    sample = video_resume_load(filepath, demux.num_samples);
    while (sample > 0 && !mp4v_is_keyframe(&demux, sample))
        sample--;
    video_timing_for_sample(&demux, sample, &timing);

    /* Preparation, decode, and LCD presentation need the 108 MHz bus clock.
     * Keep one boost reference from table parsing through active playback. */
    rb->splash(0, "Starting video...");
    decoder = vdec->open(
        decoder_buffer, decoder_size,
        (demux.width + 15) & ~15, (demux.height + 15) & ~15);
    if (decoder == NULL ||
        vdec->configure(decoder, demux.codecdata,
                        demux.codecdata_len) < 0)
    {
        rb->splashf(HZ * 2, ID2P(LANG_ERROR_FORMATSTR),
                    vcodec == VIDEO_H264 ?
                    "H.264 decoder init failed" :
                    "MPEG-4 Simple Profile only");
        result = 0;
        goto cleanup;
    }
    video_fd = rb->open(filepath, O_RDONLY);
    if (video_fd < 0)
        goto cleanup;
    input_cache.buffer = read_buffer;
    input_cache.capacity = VIDEO_READ_BUFFER;
    input_cache.file_size = demux.file_size;

    rb->pcmbuf_fade(false, true);
    rb->sound_set(SOUND_VOLUME, rb->global_status->volume);
    start_tick = (*rb->current_tick) -
        (long)((uint64_t)video_pts_ms(&demux, &timing) * HZ / 1000u);
    overlay_until = (*rb->current_tick) + VIDEO_OSD_SHOW_TICKS;
    if (demux.audio_unsupported)
        rb->splashf(HZ * 2, ID2P(LANG_ERROR_FORMATSTR),
                    "Audio unsupported; playing video");
    if (!demux.audio_unsupported &&
        (demux.audio_frame_samples > 0 || demux.audio_table ||
         (demux.audio_format == MAKEFOURCC('m', 'p', '4', 'a') &&
          demux.audio_codecdata_len > 0)) &&
        video_audio_init(filepath, &demux, audio_codec_workspace,
                         audio_codec_workspace_size, pcm_buffer,
                         VIDEO_PCM_BUFFER) == 0)
    {
        uint32_t initial_ms = video_pts_ms(&demux, &timing);

        have_audio = true;
        audio_master = true;
        video_audio_play();
        /* Audio waits for the first picture (video_pcm_set_limit_ms). */
        if (sample > 0 && initial_ms > 0)
            video_audio_seek(initial_ms);
        if (video_audio_failed())
        {
            video_audio_stop();
            have_audio = false;
            audio_master = false;
        }
    }
    /* An audio track that did not start plays the video alone */
    if (!have_audio && !demux.audio_unsupported && demux.audio_format)
        rb->splashf(HZ * 2, ID2P(LANG_ERROR_FORMATSTR),
                    "Audio unsupported; playing video");

    /* Discard the launch button and wheel events queued while loading */
    rb->button_clear_queue();
    rb->lcd_set_foreground(LCD_BLACK);
    rb->lcd_clear_display();
    rb->lcd_update();
    rb->backlight_on();
    while ((sample < demux.num_samples ||
            ((have_audio || lead) && sample == demux.num_samples)) &&
           action == VIDEO_INPUT_NONE)
    {
        uint32_t offset;
        uint32_t size;
        uint32_t pts_ms = video_pts_ms(&demux, &timing);
        bool seek_requested = false;
        int decoded;
        /* The decoder holds 'lead' pictures for reordering: the picture
         * the next decode outputs is that of an earlier sample. At the end
         * the held pictures are drained, then the last one is shown until
         * the audio reaches its end. */
        bool sample_decoded = false;
        bool draining = sample == demux.num_samples && lead;
        bool end_of_video = sample == demux.num_samples && !draining;
        struct video_timing next_timing = timing;
        uint32_t show_ms;
        uint32_t end_ms;

        pts_ring[sample % VIDEO_PTS_RING] = pts_ms;
        show_ms = end_of_video ? displayed_end_ms :
            pts_ring[(sample - lead) % VIDEO_PTS_RING];
        video_timing_advance(&demux, &next_timing);
        end_ms = lead ? pts_ring[(sample - lead + 1) % VIDEO_PTS_RING] :
            video_pts_ms(&demux, &next_timing);
        decoded = 0;

        while (action == VIDEO_INPUT_NONE)
        {
            uint32_t clock_ms;
            bool redraw_requested;

            action = video_input(&paused, &start_tick,
                                 &pause_started, have_audio, &cpu_boosted,
                                 &overlay_until, &redraw_requested);
            if (action == VIDEO_INPUT_MENU)
                action = video_show_menu(
                    &paused, &start_tick, &pause_started, have_audio,
                    &cpu_boosted, &overlay_until, &redraw_requested);
            /* After a decode ahead the decoder's picture is not shown yet */
            if (redraw_requested && have_frame && !sample_decoded)
            {
                video_redraw_frame(decoder, scale_buffer, paused,
                                   displayed_ms, duration_ms, true);
                overlay_drawn = true;
            }
            if (action == VIDEO_INPUT_SEEK_BACK ||
                action == VIDEO_INPUT_SEEK_FORWARD)
            {
                int64_t target =
                    (int64_t)(audio_master ? video_pcm_get_clock_ms() :
                              pts_ms) +
                    (action == VIDEO_INPUT_SEEK_BACK ? -10000 : 10000);

                if (target < 0)
                    target = 0;
                if ((uint64_t)target >= duration_ms && duration_ms > 0)
                    target = duration_ms - 1;
                sample = video_sample_for_ms(&demux, (uint32_t)target,
                                             &timing);
                pts_ms = video_pts_ms(&demux, &timing);
#ifdef HAVE_HW_VIDEO_DISPLAY
                video_display_finish();
#endif
                vdec->close(decoder);
                decoder = vdec->open(
                    decoder_buffer, decoder_size,
                    (demux.width + 15) & ~15,
                    (demux.height + 15) & ~15);
                if (decoder == NULL ||
                    vdec->configure(decoder, demux.codecdata,
                                    demux.codecdata_len) < 0)
                {
                    rb->splashf(HZ * 2, ID2P(LANG_ERROR_FORMATSTR),
                                vcodec == VIDEO_H264 ?
                                "H.264 decoder init failed" :
                                "MPEG-4 Simple Profile only");
                    result = 0;
                    goto cleanup;
                }
                if (have_audio)
                {
                    video_audio_seek(pts_ms);
                    /* also after the audio had ended */
                    audio_master = true;
                }
                have_frame = false;
                lead = 0;
                start_tick = (*rb->current_tick) -
                    (long)((uint64_t)pts_ms * HZ / 1000u);
                overlay_until = (*rb->current_tick) + VIDEO_OSD_SHOW_TICKS;
                action = VIDEO_INPUT_NONE;
                seek_requested = true;
                break;
            }
            if (action != VIDEO_INPUT_NONE)
                break;
            if (paused)
            {
                if (overlay_drawn && !sample_decoded &&
                    !TIME_BEFORE((*rb->current_tick), overlay_until))
                {
                    video_redraw_frame(decoder, scale_buffer, true,
                                       displayed_ms, duration_ms, false);
                    overlay_drawn = false;
                }
                rb->sleep(1);
                continue;
            }
            /* Decode ahead while audio for the displayed picture plays.
             * Only the presentation waits for the audio clock. */
            if (end_of_video && !sample_decoded)
            {
                decoded = 1;
                sample_decoded = true;
            }
            if (!sample_decoded && draining)
            {
                decoded = vdec->drain(decoder);
                sample_decoded = true;
                if (decoded <= 0)
                {
                    lead = 0;
                    end_of_video = true;
                    break;
                }
            }
            if (!sample_decoded)
            {
                const uint8_t *packet;

                if (mp4v_get_sample_cached(&demux, &sample_cursor, sample,
                                           &offset, &size) < 0 ||
                    !(packet = video_read_packet(&input_cache, video_fd,
                                                 offset, size)))
                {
                    rb->splashf(HZ * 2, ID2P(LANG_ERROR_FORMATSTR),
                                "Video sample read failed");
                    goto cleanup;
                }
                decoded = vdec->decode_sample(
                    decoder, packet, size, demux.nalu_len_size);
                sample_decoded = true;
            }
            if (decoded <= 0)
                break;
            /* Audio may start before the first picture: let it play up to
             * that picture, then, giving audio priority, run freely. */
            if (have_audio && !have_frame && show_ms && video_audio_ready())
                video_pcm_set_limit_ms(show_ms);
            if (have_audio && have_frame && video_audio_ready())
                video_pcm_release();
            clock_ms = audio_master ? video_pcm_get_clock_ms() :
                (uint32_t)(((*rb->current_tick) - start_tick) * 1000 / HZ);
            if (audio_master &&
                (video_audio_failed() ||
                 (!video_audio_is_active() && video_pcm_empty())))
            {
                /* The audio service stays available for a seek back. */
                audio_master = false;
                /* A decoding error ends the audio: say so, once */
                if (video_audio_failed() && !audio_failure_shown)
                {
                    audio_failure_shown = true;
                    rb->splashf(HZ * 2, ID2P(LANG_ERROR_FORMATSTR),
                                "Audio unsupported; playing video");
                }
                start_tick = (*rb->current_tick) -
                    (long)((uint64_t)clock_ms * HZ / 1000u);
            }
            /* No early tolerance for the last picture's end, which would
             * cut the final audio samples. Sleep whole ticks, but yield
             * within the last one so that the picture is not late. */
            if (clock_ms + (end_of_video ? 0u : 2u) >= show_ms)
                break;
            /* read ahead while the picture is early, else sleep */
            if (show_ms - clock_ms > 1000u / HZ &&
                video_read_ahead(&input_cache, video_fd,
                                 VIDEO_READ_AHEAD_STEP))
                continue;
            if (show_ms - clock_ms > 1000u / HZ)
                rb->sleep(1);
            else
                rb->yield();
        }
        if (action != VIDEO_INPUT_NONE)
            break;
        if (seek_requested)
            continue;
        if (end_of_video)
            break;
        /* A held picture; H.264 errors resume at the next IDR picture on
         * the Nano 4G. */
        if (decoded == 0 && vcodec == VIDEO_H264 && vdec->drain &&
            lead < VIDEO_PTS_RING - 1)
            lead++;
#ifdef IPOD_NANO4G
        if (decoded < 0 && vcodec != VIDEO_H264)
#else
        if (decoded < 0)
#endif
        {
            error_splashf(HZ * 2, "VPU sample %lu failed (%d)",
                          (unsigned long)sample, decoded);
            goto cleanup;
        }
        if (decoded > 0)
        {
            uint32_t clock_ms = audio_master ? video_pcm_get_clock_ms() :
                (uint32_t)(((*rb->current_tick) - start_tick) * 1000 / HZ);
            /* Late pictures are decoded for reference but not shown */
            bool drop = video_schedule_drop(end_ms, clock_ms,
                                            last_present_clock_ms, have_frame,
                                            end_ms >= duration_ms);

            if (!drop)
            {
                bool overlay_visible =
                    TIME_BEFORE((*rb->current_tick), overlay_until);

                video_redraw_frame(decoder, scale_buffer, paused, show_ms,
                                   duration_ms, overlay_visible);
                last_present_clock_ms = clock_ms;
                displayed_ms = show_ms;
                displayed_end_ms = end_ms;
                have_frame = true;
                overlay_drawn = overlay_visible;
            }
        }
        /* Advance the audio unless the decoder holds the picture */
        if (have_audio && (decoded != 0 || vcodec != VIDEO_H264 ||
                           !vdec->drain))
        {
            video_pcm_set_limit_ms(end_ms);
            if (have_frame && video_audio_ready())
                video_pcm_release();
        }
        if (draining)
            lead--;
        else
        {
            last_sample = sample;
            timing = next_timing;
            sample++;
        }
    }
    result = action == VIDEO_INPUT_USB ? 2 :
        (action == VIDEO_INPUT_EXIT ? 1 : 0);
    if (result == 0)
        video_resume_clear(filepath);
    else
        video_resume_save(filepath, last_sample, demux.num_samples);

cleanup:
    if (have_audio)
        video_audio_stop();
    if (video_fd >= 0)
        rb->close(video_fd);
#ifdef HAVE_HW_VIDEO_DISPLAY
    /* the last picture's transfer reads a decoder frame store */
    video_display_finish();
    if (rb->hw_video_display->set_overlay)
        rb->hw_video_display->set_overlay(NULL, 0, 0);
#endif
    if (decoder != NULL)
        vdec->close(decoder);
    rb->pcmbuf_fade(false, false);
    backlight_use_settings();
    rb->lcd_set_foreground(LCD_BLACK);
    rb->lcd_clear_display();
    rb->lcd_update();
    rb->lcd_set_foreground(foreground);
    if (cpu_boosted)
        rb->cpu_boost(false);
    return result;
}
