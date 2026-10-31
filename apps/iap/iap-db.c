/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2026 by Ciro Iriarte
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

/* Database browsing for the Extended Interface lingo, backed by the
 * Rockbox database.
 *
 * The accessory narrows the database by selecting records: a genre, then
 * an artist or a composer, then an album. Each list is narrowed by the
 * selections above it, and selecting a record clears the selections
 * below it, the way the iPod does: a genre clears the artist, composer
 * and album, an artist or a composer clears the album. Selecting record
 * -1 selects all records of the category. The accessory reads the lists
 * by index, so a list keeps its order until the selection changes.
 *
 * Without any selection the track list is the playing playlist, so that
 * accessories which skip tracks with PlayCurrentSelection keep working.
 * Selecting playlist 0 lists every track instead. Once the accessory
 * plays a selection, its track list is the playing playlist too, until
 * the selection changes.
 */

#include "config.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "system.h"
#include "kernel.h"
#include "tagcache.h"
#include "playlist.h"
#include "audio.h"
#include "settings.h"
#include "strnatcmp.h"
#include "iap-core.h"
#include "iap-db.h"

/* A list that fits here is read from memory and can be sorted. A longer
 * one is read from the database for every request, in database order. */
#define DB_ENTRIES 1024
#define DB_NAMES   (24*1024)
#define DB_UNIQ    2048

struct db_entry {
    int32_t id;         /* tag file seek, or master index entry of a track */
    uint32_t key;       /* disc and track number of a track */
    uint16_t name;      /* offsets in db_names */
    uint16_t album;
};

static struct db_entry db_entries[DB_ENTRIES];
static char db_names[DB_NAMES];
static uint32_t db_uniq[DB_UNIQ];

static struct {
    int category;
    unsigned int gen;
    uint32_t total;
    bool sorted;        /* the records are in db_entries */
    bool valid;
} list;

/* Selected record of each narrowing category, as a tag file seek, or -1
 * when all records are selected. Indexed by category. */
static int32_t sel_seek[IAP_DB_COMPOSER + 1] = { -1, -1, -1, -1, -1, -1, -1 };
static bool sel_library;
static unsigned int sel_gen;
static unsigned int played_gen;
static bool played_valid;

/* The narrowing categories, from the top of the hierarchy down */
static const unsigned char narrowing[] =
    { IAP_DB_GENRE, IAP_DB_ARTIST, IAP_DB_COMPOSER, IAP_DB_ALBUM };

static int category_tag(int category)
{
    switch (category)
    {
        case IAP_DB_ARTIST:   return tag_artist;
        case IAP_DB_ALBUM:    return tag_album;
        case IAP_DB_GENRE:    return tag_genre;
        case IAP_DB_TRACK:    return tag_title;
        case IAP_DB_COMPOSER: return tag_composer;
        default:              return -1;
    }
}

/* Whether a selection narrows the list of a category */
static bool narrows(int selected, int category)
{
    switch (category)
    {
        case IAP_DB_ARTIST:
            return selected == IAP_DB_GENRE || selected == IAP_DB_COMPOSER;
        case IAP_DB_COMPOSER:
            return selected == IAP_DB_GENRE || selected == IAP_DB_ARTIST;
        case IAP_DB_ALBUM:
            return selected != IAP_DB_ALBUM;
        case IAP_DB_TRACK:
            return true;
        default:
            return false;
    }
}

static bool any_selection(void)
{
    for (size_t i = 0; i < ARRAYLEN(narrowing); i++)
    {
        if (sel_seek[narrowing[i]] >= 0)
            return true;
    }
    return false;
}

static void clear_selection(void)
{
    for (size_t i = 0; i < ARRAYLEN(narrowing); i++)
        sel_seek[narrowing[i]] = -1;
    sel_gen++;
}

/* Start a search through the list of a category. Returns the number of
 * selections narrowing it, or -1 if the database can't be searched. */
static int open_list(struct tagcache_search *tcs, int category)
{
    int filters = 0;

    if (!tagcache_search(tcs, category_tag(category)))
        return -1;

    for (size_t i = 0; i < ARRAYLEN(narrowing); i++)
    {
        int selected = narrowing[i];

        if (sel_seek[selected] >= 0 && narrows(selected, category))
        {
            tagcache_search_add_filter(tcs, category_tag(selected),
                                       sel_seek[selected]);
            filters++;
        }
    }

    /* A narrowed list walks the tracks, so a name comes up once per
     * track. Tracks themselves are listed once each anyway. */
    if (filters > 0 && category != IAP_DB_TRACK)
        tagcache_search_set_uniqbuf(tcs, db_uniq, sizeof(db_uniq));

    return filters;
}

/* Name of the record a search is on. A track without a title shows its
 * file name, like the database browser; any other record without a name
 * shows "Unknown", like the iPod. */
static const char *record_name(struct tagcache_search *tcs,
                               char *buf, size_t size)
{
    if (strcmp(tcs->result, UNTAGGED))
        return tcs->result;

    if (tcs->type == tag_title &&
        tagcache_retrieve(tcs, tcs->idx_id, tag_filename, buf, size))
    {
        char *base = strrchr(buf, '/');

        return base ? base + 1 : buf;
    }

    return "Unknown";
}

static int32_t record_id(const struct tagcache_search *tcs)
{
    return (tcs->type == tag_title) ? tcs->idx_id : tcs->result_seek;
}

static int compare_names(const void *p1, const void *p2)
{
    const struct db_entry *e1 = p1, *e2 = p2;

    return strnatcasecmp(&db_names[e1->name], &db_names[e2->name]);
}

/* Tracks of a selection play by album, then in album order */
static int compare_tracks(const void *p1, const void *p2)
{
    const struct db_entry *e1 = p1, *e2 = p2;
    int res = strnatcasecmp(&db_names[e1->album], &db_names[e2->album]);

    if (res != 0)
        return res;
    if (e1->key != e2->key)
        return (e1->key < e2->key) ? -1 : 1;

    return compare_names(p1, p2);
}

/* Copy a string into db_names. Returns its offset, or -1 if it is full. */
static int store_name(const char *name, size_t *used)
{
    size_t len = strlen(name) + 1;
    size_t offset = *used;

    if (offset + len > sizeof(db_names))
        return -1;

    memcpy(&db_names[offset], name, len);
    *used += len;
    return offset;
}

/* Keep the record a search is on in db_entries. Returns false if it
 * doesn't fit. */
static bool store_record(struct tagcache_search *tcs, int filters,
                         size_t *used)
{
    static char buf[MAX_PATH];
    struct db_entry *entry = &db_entries[list.total];
    int name, album = 0;

    if (list.total >= DB_ENTRIES)
        return false;

    name = store_name(record_name(tcs, buf, sizeof(buf)), used);
    if (name < 0)
        return false;

    entry->key = 0;
    if (tcs->type == tag_title && filters > 0)
    {
        long disc = tagcache_get_numeric(tcs, tag_discnumber);
        long track = tagcache_get_numeric(tcs, tag_tracknumber);

        entry->key = ((disc & 0xffff) << 16) | (track & 0xffff);

        /* Tracks of an album usually follow each other, so share the
         * album name with the previous track when it is the same. With
         * an album selected, all tracks are on it. */
        if (sel_seek[IAP_DB_ALBUM] >= 0 ||
            !tagcache_retrieve(tcs, tcs->idx_id, tag_album, buf, sizeof(buf)))
            buf[0] = '\0';
        if (list.total > 0 &&
            !strcmp(buf, &db_names[db_entries[list.total - 1].album]))
            album = db_entries[list.total - 1].album;
        else
            album = store_name(buf, used);
        if (album < 0)
            return false;
    }

    entry->id = record_id(tcs);
    entry->name = name;
    entry->album = album;
    return true;
}

/* Read the list of a category for the current selection */
static bool load_list(int category)
{
    struct tagcache_search tcs;
    /* A tag may be up to TAG_MAXLEN long. Static, as the iAP thread's
     * stack is small; only the iAP thread browses the database. */
    static char buf[TAGCACHE_BUFSZ];
    size_t used = 1;    /* offset 0 is the empty string */
    int filters;

    if (list.valid && list.category == category && list.gen == sel_gen)
        return true;

    list.valid = false;
    filters = open_list(&tcs, category);
    if (filters < 0)
        return false;

    db_names[0] = '\0';
    list.category = category;
    list.gen = sel_gen;
    list.total = 0;
    list.sorted = true;

    while (tagcache_get_next(&tcs, buf, sizeof(buf)))
    {
        if (list.sorted && !store_record(&tcs, filters, &used))
            list.sorted = false;
        list.total++;
        if ((list.total % 64) == 0)
            yield();
    }
    tagcache_search_finish(&tcs);

    /* A list that isn't narrowed comes sorted from the database. A
     * narrowed one comes in track order and is sorted here; one that is
     * too long for that stays in track order. */
    if (list.sorted && filters > 0)
        qsort(db_entries, list.total, sizeof(*db_entries),
              (category == IAP_DB_TRACK) ? compare_tracks : compare_names);

    list.valid = true;
    return true;
}

/* Walk the records start to start + count - 1 of the loaded list,
 * reading them from the database if they aren't in db_entries. With a
 * NULL send, return the id of the record at start instead. */
static int32_t walk_list(uint32_t start, uint32_t count,
                         iap_db_record_fn send)
{
    struct tagcache_search tcs;
    /* static: see load_list() */
    static char buf[TAGCACHE_BUFSZ], name[TAGCACHE_BUFSZ];
    uint32_t index = 0;
    int32_t id = -1;

    if (count > list.total - start)
        count = list.total - start;

    if (list.sorted)
    {
        if (!send)
            return db_entries[start].id;
        for (index = start; index < start + count; index++)
            send(index, &db_names[db_entries[index].name]);
        return 0;
    }

    if (open_list(&tcs, list.category) < 0)
        return -1;

    while (index < start + count && tagcache_get_next(&tcs, buf, sizeof(buf)))
    {
        if (index >= start)
        {
            if (!send)
            {
                id = record_id(&tcs);
                break;
            }
            send(index, record_name(&tcs, name, sizeof(name)));
            id = 0;
        }
        index++;
        if ((index % 64) == 0)
            yield();
    }
    tagcache_search_finish(&tcs);
    return id;
}

bool iap_db_available(void)
{
    return tagcache_is_usable();
}

/* Select the playing playlist: no narrowing, and the track list is what
 * is playing. ResetDBSelection, and selecting a playlist file, which
 * loads and plays it. */
void iap_db_reset(void)
{
    sel_library = false;
    clear_selection();
}

/* Select playlist 0, the whole library */
void iap_db_select_library(void)
{
    sel_library = true;
    clear_selection();
}

/* Select a record of a narrowing category, -1 for all its records.
 * Returns the ACK status. */
int iap_db_select(int category, uint32_t index)
{
    int32_t seek = -1;
    bool changed = false;

    if (category == IAP_DB_TRACK)
        return IAP_ACK_CMD_FAILED;
    /* There are no audiobooks or podcasts, so no record to select */
    if (category_tag(category) < 0)
        return (index == 0xFFFFFFFF) ? IAP_ACK_OK : IAP_ACK_CMD_FAILED;

    if (index != 0xFFFFFFFF)
    {
        if (!load_list(category) || index >= list.total)
            return IAP_ACK_CMD_FAILED;
        seek = walk_list(index, 1, NULL);
        if (seek < 0)
            return IAP_ACK_CMD_FAILED;
    }

    /* Selecting a record clears the selections below it, even when it is
     * selected already */
    switch (category)
    {
        case IAP_DB_GENRE:
            changed |= sel_seek[IAP_DB_ARTIST] >= 0 ||
                       sel_seek[IAP_DB_COMPOSER] >= 0;
            sel_seek[IAP_DB_ARTIST] = -1;
            sel_seek[IAP_DB_COMPOSER] = -1;
            /* fall through */
        case IAP_DB_ARTIST:
        case IAP_DB_COMPOSER:
            changed |= sel_seek[IAP_DB_ALBUM] >= 0;
            sel_seek[IAP_DB_ALBUM] = -1;
            break;
    }

    /* Keep the lists when nothing changes: accessories select -1 again
     * and again while the user moves up the menus */
    changed |= seek != sel_seek[category];
    sel_seek[category] = seek;
    if (changed)
        sel_gen++;
    return IAP_ACK_OK;
}

/* Whether the track list is the playing playlist */
bool iap_db_tracks_playing(void)
{
    if (played_valid && played_gen == sel_gen)
        return true;

    return !sel_library && !any_selection();
}

/* Number of records of a category. The caller counts playlists, and
 * tracks while iap_db_tracks_playing(). */
bool iap_db_count(int category, uint32_t *count)
{
    if (category_tag(category) < 0)
    {
        *count = 0;
        return true;
    }

    if (!load_list(category))
        return false;

    *count = list.total;
    return true;
}

/* Send the names of count records of a category, from index start */
bool iap_db_retrieve(int category, uint32_t start, uint32_t count,
                     iap_db_record_fn send)
{
    if (category_tag(category) < 0)
        return false;

    if (!load_list(category))
        return false;

    if (start >= list.total)
        return false;

    return walk_list(start, count, send) >= 0;
}

/* Play the tracks of the selection, from the track at index. Returns the
 * ACK status. */
int iap_db_play(uint32_t index)
{
    struct playlist_insert_context context = {0};
    struct tagcache_search tcs;
    /* static: see load_list() */
    static char buf[TAGCACHE_BUFSZ], filename[MAX_PATH];
    uint32_t count = 0;
    int start = -1;

    /* Party mode only allows adding to the playlist */
    if (global_settings.party_mode && audio_status())
        return IAP_ACK_CMD_FAILED;

    if (!load_list(IAP_DB_TRACK))
        return IAP_ACK_CMD_FAILED;
    if (index >= list.total)
        return IAP_ACK_BAD_PARAM;
    /* Only the start of a selection longer than a playlist plays */
    if (index >= (uint32_t)playlist_get_current()->max_playlist_size)
        return IAP_ACK_CMD_FAILED;

    /* Check the database before touching playback */
    if (list.sorted ? !tagcache_search(&tcs, tag_filename)
                    : open_list(&tcs, IAP_DB_TRACK) < 0)
        return IAP_ACK_CMD_FAILED;

    /* Stop playback before replacing the playlist, like play_playlist()
     * in iap-lingo4.c: the audio thread must not wait for the playlist
     * while it is being filled */
    audio_stop();

    if (playlist_create(NULL, NULL) < 0)
    {
        tagcache_search_finish(&tcs);
        return IAP_ACK_CMD_FAILED;
    }

    /* A failed create leaves the playlist locked; release unlocks it */
    if (playlist_insert_context_create(NULL, &context, PLAYLIST_INSERT_LAST,
                                       false, false) < 0)
        count = list.total;

    while (count < list.total)
    {
        int32_t id;

        if (list.sorted)
            id = db_entries[count].id;
        else if (tagcache_get_next(&tcs, buf, sizeof(buf)))
            id = tcs.idx_id;
        else
            break;

        /* If the selected track can't be added, the next one plays */
        if (count == index)
            start = playlist_amount();
        count++;

        if (!tagcache_retrieve(&tcs, id, tag_filename,
                               filename, sizeof(filename)))
            continue;
        /* The playlist is full */
        if (playlist_insert_context_add(&context, filename) < 0)
            break;
        if ((count % 64) == 0)
            yield();
    }
    tagcache_search_finish(&tcs);

    playlist_insert_context_release(&context);

    if (start < 0 || start >= playlist_amount())
        return IAP_ACK_CMD_FAILED;

    if (global_settings.playlist_shuffle)
    {
        start = playlist_shuffle(current_tick, start);
        if (!global_settings.play_selected)
            start = 0;
    }
    playlist_start(start, 0, 0);

    played_gen = sel_gen;
    played_valid = true;
    return IAP_ACK_OK;
}
