/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2026 by Marcin Bukat
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This software is distributed on an "AS IS" basis, WITHOUT WARRANTY OF ANY
 * KIND, either express or implied.
 *
 * FTL compatible with the ATJ2135/2137 OF NAND driver. The on-flash format
 * and the algorithms follow NAND96R1.DRV (OS) and BREC96R1 (boot time
 * rebuild), see atj2137_ftl.md. Builds on target and on host.
 *
 * Deliberate differences to the OF driver, none of them visible on flash:
 *  - all 4 zones are kept in RAM, tables are saved by ftl_flush() only
 *  - superpages are always programmed whole (read-modify-write)
 *  - merges copy through the ECC engine instead of NAND copy-back. A full
 *    merge writes all pages of the new block, pages that were never written
 *    as 0xff with their page index: if power is lost between the erases of
 *    the old data and log block, BREC pairs the old log block (as data) with
 *    the new block (as log) and a block with holes would expose pages of the
 *    old log block
 *  - a log page that fails ECC is skipped when its page map is rebuilt
 *    (the OF fails the whole log block)
 *  - a free block is erased before its first use unless we erased it
 *    ourselves; the OF trusts the freelist, but blocks in it can carry
 *    pages of an interrupted operation (seen on the E150: pair 0xb2)
 *  - MLC paired pages (the OF takes no care): a log block is sealed with
 *    extra map pages so that no live page sits in a lower page whose upper
 *    page is still unprogrammed, at every flush, after a compaction and
 *    before the first append after mount. A power cut while a later upper
 *    page is programmed then only hits data written since the last flush.
 *
 ****************************************************************************/
#include <string.h>
#include "ftl-atj213x.h"

struct ftl_zone ftl_zone[FTL_ZONES];
int ftl_pairing = FTL_PAIRING_MICRON;
struct ftl_disk ftl_disk[FTL_DISKS];
struct ftl_stats ftl_stats;

#ifdef FTL_HOST_SIM
int ftl_test_force_logscan;     /* ignore log map pages, always scan */
int ftl_test_force_rebuild;     /* treat every zone table as dirty */
int ftl_test_ignore_dirty;      /* positive control: skip recovery */
int ftl_test_trace;
#include <stdio.h>
#define TRACE(...) do { if (ftl_test_trace) { fprintf(stderr, __VA_ARGS__); } } while (0)
#else
#define TRACE(...) do { } while (0)
#endif
/* whole D-cache lines (16 bytes); buffers the NAND driver programs from
 * by DMA */
#define FTL_DMA_ALIGN __attribute__((aligned(32)))

static int readonly;            /* mounted read-only: nothing is written */

#define PG_NONE     0xffff
#define E_REBUILT   0x1000
#define ENT_NONE    0xffff

/* page maps of the log blocks: logical page -> 0xf000 | physical page */
static struct {
    uint16_t map[FTL_PPB];
    uint8_t loaded, dirty;
    uint8_t checked;        /* pages after last verified erased */
    uint8_t unsealed;       /* appended to since the last seal */
} lmap[FTL_ZONES][FTL_LOGS];
/* the OF driver caches one page map, switching to another log block writes
 * the map page of the previous one. We do the same so the flash evolves
 * the way the OF expects. */
static int cur_z = -1, cur_slot = -1;

/* Partly written superpages held in RAM until they are full, evicted or
 * flushed. More than one: a file copy writes the FAT and the directory
 * between the data, and with one entry those writes pushed out the half
 * written last superpage of a file, which the next file then wrote again
 * (the log goes out of order, a full merge follows). */
#ifndef FTL_WB_ENTRIES
#define FTL_WB_ENTRIES 3
#endif
static struct {
    int32_t sp;                 /* -1 free */
    uint32_t mask;              /* sectors held */
    uint32_t age;
} wb[FTL_WB_ENTRIES];
/* cache line aligned: the NAND driver programs from them by DMA */
static uint8_t wb_buf[FTL_WB_ENTRIES][FTL_SP_SIZE] FTL_DMA_ALIGN;
static uint32_t wb_clock;

static uint8_t spbuf[FTL_SP_SIZE] FTL_DMA_ALIGN; /* superpage I/O, copies */
static uint8_t secbuf[4 * FTL_SEC_SIZE];    /* spare and table reads */
static uint8_t user[2][FTL_PLANE_SECS][3];
static uint8_t erased[FTL_PAIRS / 8];       /* erased by us, not written since */

static int merge(int z, int slot, int close);
static int seal(int z, int slot);

static uint16_t rd16(const uint8_t *p)
{
    return p[0] | p[1] << 8;
}

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = v;
    p[1] = v >> 8;
}

static uint16_t sum16(const uint8_t *p, int n)
{
    uint16_t s = 0;
    for (int i = 0; i < n; i++)
    {
        s += rd16(p + 2 * i);
    }
    return s;
}

/* ---- MLC paired pages ---- */

/* lower page that upper page p shares cells with, -1 if p is a lower page */
static int paired_lower(int p)
{
    switch (ftl_pairing)
    {
    case FTL_PAIRING_MICRON:
        if (p < 4 || (p & 2))
        {
            return -1;
        }
        return p < 8 ? p - 4 : p - 6;
    case FTL_PAIRING_OFFSET:
        return (p & 1) ? p - 1 : -1;
    default:
        return -1;
    }
}

/* upper page of lower page q, -1 if there is none in the block */
static int paired_upper(int q)
{
    for (int p = q + 1; p < FTL_PPB && p <= q + 8; p++)
    {
        if (paired_lower(p) == q)
        {
            return p;
        }
    }
    return -1;
}

/* ---- physical superpage access ---- */

static int sp_read(int pair, int page, unsigned mask, uint8_t *buf)
{
    int worst = 0;
    for (int pl = 0; pl < 2; pl++)
    {
        unsigned m = (mask >> (pl * FTL_PLANE_SECS)) & 0xff;
        if (!m)
        {
            continue;
        }
        int rc = atjnand_read(2 * pair + pl, page, m,
                              buf + pl * FTL_PLANE_SECS * FTL_SEC_SIZE, user[pl]);
        if (rc < 0)
        {
            worst = -1;
        }
        else if (worst >= 0 && rc > worst)
        {
            worst = rc;
        }
    }
    return worst;
}

/* user bytes of sectors 0 and 1, plane 0: [status, id lo, id hi][page lo,
 * page hi, generation / 0x55 / 0xaa]. On ECC failure the raw bytes are
 * returned, the way BREC sees them. */
static int read_spare(int pair, int page, uint8_t s[2][3])
{
    uint8_t u[FTL_PLANE_SECS][3];
    int rc = atjnand_read(2 * pair, page, 0x3, secbuf, u);
    memcpy(s[0], u[0], 3);
    memcpy(s[1], u[1], 3);
    return rc;
}

static int sp_program(int pair, int page, const uint8_t *buf,
                      uint8_t (*u)[FTL_PLANE_SECS][3])
{
    erased[pair >> 3] &= ~(1 << (pair & 7));
    int rc = atjnand_program_pair(2 * pair, page, buf,
                                  (const uint8_t (*)[FTL_PLANE_SECS][3])u);
    if (rc)
    {
        ftl_stats.prog_fail++;
    }
    return rc;
}

/* the low level test used the pair: never trust it to be erased */
void ftl_forget_erased(int pair)
{
    erased[pair >> 3] &= ~(1 << (pair & 7));
}

/* page 0 status marks, programmed over written data (mark_bad, mark_dead):
 * not a failure when it does not read back */
static void sp_mark(int pair, const uint8_t *buf,
                    uint8_t (*u)[FTL_PLANE_SECS][3])
{
    erased[pair >> 3] &= ~(1 << (pair & 7));
    atjnand_mark_pair(2 * pair, 0, buf, (const uint8_t (*)[FTL_PLANE_SECS][3])u);
}

static int pair_erase(int pair)
{
    int rc = atjnand_erase_pair(2 * pair);
    if (rc)
    {
        ftl_stats.erase_fail++;
    }
    else
    {
        erased[pair >> 3] |= 1 << (pair & 7);
    }
    return rc;
}

static int all_ff(const uint8_t *p, int n)
{
    for (int i = 0; i < n; i++)
    {
        if (p[i] != 0xff)
        {
            return 0;
        }
    }
    return 1;
}

/* a page about to be programmed must be erased: after a power cut a torn
 * page can look unwritten to BREC's binary search (generation byte 0xff) */
static int page_erased(int pair, int page)
{
    static uint8_t buf[FTL_SP_SIZE];
    if (sp_read(pair, page, 0xffff, buf) < 0)
    {
        return 0;
    }
    return all_ff(buf, FTL_SP_SIZE) && all_ff(&user[0][0][0], sizeof(user));
}

/* a block about to be written must be erased */
static int ensure_erased(int pair)
{
    if (erased[pair >> 3] & (1 << (pair & 7)))
    {
        return FTL_OK;
    }
    ftl_stats.pre_erase++;
    return pair_erase(pair);
}

static void spare_ff(uint8_t u[2][FTL_PLANE_SECS][3])
{
    memset(u, 0xff, 2 * FTL_PLANE_SECS * 3);
}

static void spare_data(uint8_t u[2][FTL_PLANE_SECS][3], int z, int lb,
                       int page, uint8_t b3)
{
    spare_ff(u);
    for (int pl = 0; pl < 2; pl++)
    {
        u[pl][0][1] = lb;
        u[pl][0][2] = (lb >> 8) | (z << 2);
        u[pl][1][0] = page;
        u[pl][1][1] = page >> 8;
        u[pl][1][2] = b3;
    }
}

/* bad block mark: status 00 in page 0 of both planes (FUN_80019b8c) */
static void mark_bad(int pair)
{
    uint8_t u[2][FTL_PLANE_SECS][3];
    spare_ff(u);
    u[0][0][0] = u[1][0][0] = 0;
    memset(spbuf, 0xff, FTL_SP_SIZE);
    sp_mark(pair, spbuf, u);
    ftl_stats.bad_marked++;
}

/* Status byte of a block that is about to be erased. If the erase is cut
 * by a power loss, page 0 can survive while other pages are gone, and BREC
 * would pair the half erased block with the log again (a full merge ends
 * by erasing the old data block, BREC prefers it over the new one). BREC
 * takes any status but 0xff as bad and skips the block; our rebuild knows
 * this value and erases the block. */
#define STATUS_DEAD 0x0f

static void mark_dead(int pair)
{
    uint8_t u[2][FTL_PLANE_SECS][3];
    spare_ff(u);
    u[0][0][0] = u[1][0][0] = STATUS_DEAD;
    memset(spbuf, 0xff, FTL_SP_SIZE);
    sp_mark(pair, spbuf, u);
}

/* bad block mark the way BREC sees it: a status other than 0xff in page 0
 * or 1 of either plane, raw if the sector does not decode. STATUS_DEAD in
 * page 0 is our interrupted erase, not a bad block. */
static int marked_bad(int pair)
{
    for (int pg = 0; pg < 2; pg++)
    {
        for (int pl = 0; pl < 2; pl++)
        {
            uint8_t u[FTL_PLANE_SECS][3];
            atjnand_read(2 * pair + pl, pg, 0x1, secbuf, u);
            if (u[0][0] != 0xff && !(pg == 0 && u[0][0] == STATUS_DEAD))
            {
                return 1;
            }
        }
    }
    return 0;
}

/* take a block out of use for good. The mark is programmed over page 0
 * (the program reports a failure on target, its read back can not match),
 * so check that it reads back; if not, put it on the erased block. A block
 * that keeps no mark is left out of the tables, BREC would see it free. */
static int retire_bad(int pair)
{
    mark_bad(pair);
    if (marked_bad(pair))
    {
        return FTL_OK;
    }
    pair_erase(pair);
    mark_bad(pair);
    return marked_bad(pair) ? FTL_OK : FTL_ERR_IO;
}


/* copy a page with its spare bytes; erased pages stay erased. Returns -1
 * only when programming the destination failed. */
static int copy_page(int src, int spage, int dst, int dpage)
{
    uint8_t u[2][FTL_PLANE_SECS][3];
    if (sp_read(src, spage, 0xffff, spbuf) < 0)
    {
        ftl_stats.copy_ecc_fail++;
    }
    memcpy(u, user, sizeof(u));
    if (all_ff(spbuf, FTL_SP_SIZE) && all_ff(&u[0][0][0], sizeof(u)))
    {
        return 0;
    }
    return sp_program(dst, dpage, spbuf, u);
}

/* copy logical page lpage of lb to page 0 of a new block, with the
 * generation of the source block + gen_add (FUN_80017b1c). The OF copies
 * id and page index from the source; we write them from z/lb/lpage so a
 * source page without them can not produce a block without id. */
static int copy_page0(int z, int lb, int lpage, int src, int spage, int dst,
                      int gen_add)
{
    uint8_t s[2][3], u[2][FTL_PLANE_SECS][3];
    read_spare(src, 0, s);
    if (sp_read(src, spage, 0xffff, spbuf) < 0)
    {
        ftl_stats.copy_ecc_fail++;
    }
    spare_data(u, z, lb, lpage, s[1][2] + gen_add);
    return sp_program(dst, 0, spbuf, u);
}

/* copy logical page lpage of lb, a page that was never written becomes
 * 0xff data with the page index. Data that does not decode is copied as
 * read (the OF returns it the same way), its spare bytes are not trusted. */
static int copy_fill(int z, int lb, int lpage, int src, int spage, int dst,
                     int dpage)
{
    uint8_t u[2][FTL_PLANE_SECS][3];
    int rc = sp_read(src, spage, 0xffff, spbuf);
    memcpy(u, user, sizeof(u));
    if (rc < 0)
    {
        ftl_stats.copy_ecc_fail++;
        spare_data(u, z, lb, lpage, 0x55);
    }
    else if (all_ff(spbuf, FTL_SP_SIZE) && all_ff(&u[0][0][0], sizeof(u)))
    {
        spare_data(u, z, lb, lpage, 0x55);
    }
    return sp_program(dst, dpage, spbuf, u);
}

/* ---- freelist ---- */

static uint16_t wear_inc(uint16_t e)
{
    return FTL_E_WEAR(e) < 7 ? e + 0x2000 : e;
}

/* lowest wear class, round robin from the last position (FUN_80016904) */
static int free_take(int z, int *idx)
{
    struct ftl_zone *zn = &ftl_zone[z];
    int best = -1, bw = 8;
    unsigned pos = zn->free_rr;
    for (int i = 0; i < FTL_FREE_PER_ZONE; i++)
    {
        pos = (pos + 1) % FTL_FREE_PER_ZONE;
        uint16_t e = zn->freelist[pos];
        if (FTL_E_PAIR(e) != FTL_NO_PAIR && FTL_E_WEAR(e) < bw)
        {
            bw = FTL_E_WEAR(e);
            best = pos;
        }
    }
    if (best < 0)
    {
        return FTL_ERR_NOSPACE;
    }
    zn->free_rr = best;
    int pair = FTL_E_PAIR(zn->freelist[best]);
    if (!(erased[pair >> 3] & (1 << (pair & 7))) && marked_bad(pair))
    {
        /* the OF can leave a bad block in the freelist (E150: pair 152);
         * erasing it would wipe the mark */
        zn->freelist[best] = ENT_NONE;
        zn->changed = 1;
        ftl_stats.bad_dropped++;
        return free_take(z, idx);
    }
    if (ensure_erased(FTL_E_PAIR(zn->freelist[best])))
    {
        mark_bad(FTL_E_PAIR(zn->freelist[best]));
        zn->freelist[best] = ENT_NONE;
        return free_take(z, idx);
    }
    *idx = best;
    return FTL_OK;
}

static int free_pop(int z, uint16_t *e)
{
    int idx;
    if (free_take(z, &idx))
    {
        return FTL_ERR_NOSPACE;
    }
    *e = ftl_zone[z].freelist[idx];
    ftl_zone[z].freelist[idx] = ENT_NONE;
    return FTL_OK;
}

/* first empty slot (FUN_800177ec) */
static void free_put(int z, uint16_t e)
{
    struct ftl_zone *zn = &ftl_zone[z];
    for (int i = 0; i < FTL_FREE_PER_ZONE; i++)
    {
        if (FTL_E_PAIR(zn->freelist[i]) == FTL_NO_PAIR)
        {
            zn->freelist[i] = e;
            return;
        }
    }
}

/* erase a block that is no longer used and return it to slot idx (or the
 * first empty slot if idx < 0); a block that fails to erase is marked bad */
static void retire(int z, uint16_t e, int idx)
{
    mark_dead(FTL_E_PAIR(e));
    if (pair_erase(FTL_E_PAIR(e)))
    {
        mark_bad(FTL_E_PAIR(e));
        if (idx >= 0)
        {
            ftl_zone[z].freelist[idx] = ENT_NONE;
        }
        return;
    }
    if (idx >= 0)
    {
        ftl_zone[z].freelist[idx] = wear_inc(e);
    }
    else
    {
        free_put(z, wear_inc(e));
    }
}

/* program failure: move pages 0..npages-1 to a fresh block and mark the
 * failed one bad (FUN_80019e20) */
static int replace_pair(int z, uint16_t *e, int npages)
{
    for (int tries = 0; tries < 4; tries++)
    {
        uint16_t ne;
        if (free_pop(z, &ne))
        {
            return FTL_ERR_NOSPACE;
        }
        int p;
        for (p = 0; p < npages; p++)
        {
            if (copy_page(FTL_E_PAIR(*e), p, FTL_E_PAIR(ne), p))
            {
                break;
            }
        }
        if (p < npages)
        {
            mark_bad(FTL_E_PAIR(ne));
            continue;
        }
        mark_bad(FTL_E_PAIR(*e));
        *e = ne;
        ftl_zone[z].changed = 1;
        return FTL_OK;
    }
    return FTL_ERR_IO;
}

/* ---- log blocks ---- */

static int find_log(int z, int lb)
{
    for (int i = 0; i < FTL_LOGS; i++)
    {
        if (ftl_zone[z].log[i].lb == lb)
        {
            return i;
        }
    }
    return -1;
}

static void log_touch(int z, int slot)
{
    struct ftl_zone *zn = &ftl_zone[z];
    if (++zn->agectr == 0)
    {
        memset(zn->age, 0, sizeof(zn->age));
        zn->agectr = 1;
    }
    zn->age[slot] = zn->agectr;
}

static void log_clear(int z, int slot)
{
    memset(&ftl_zone[z].log[slot], 0xff, sizeof(struct ftl_log));
    lmap[z][slot].loaded = lmap[z][slot].dirty = lmap[z][slot].unsealed = 0;
    if (cur_z == z && cur_slot == slot)
    {
        cur_z = cur_slot = -1;
    }
}

/* the map page at the last page of a log block, if there is a valid one */
static int lmap_read_page(int z, int slot, uint16_t *map)
{
    const struct ftl_log *log = &ftl_zone[z].log[slot];
    int last = log->last & 0xfff;
    if (log->last == PG_NONE || last >= FTL_PPB ||
        sp_read(FTL_E_PAIR(log->pair), last, 0xf, spbuf) < 0 ||
        user[0][1][0] != 0xff || user[0][1][1] != 0xff || user[0][1][2] != 0xaa ||
        rd16(spbuf + 0x7fe) != sum16(spbuf, FTL_PPB))
    {
        return 0;
    }
    for (int i = 0; i < FTL_PPB; i++)
    {
        map[i] = rd16(spbuf + 2 * i);
    }
    return 1;
}

/* page map of a log block: the map page written when the log was closed,
 * otherwise rebuilt from the page index in every page's spare */
static void lmap_load(int z, int slot)
{
    if (lmap[z][slot].loaded)
    {
        return;
    }
    const struct ftl_log *log = &ftl_zone[z].log[slot];
    uint16_t *map = lmap[z][slot].map;
    int pair = FTL_E_PAIR(log->pair);

    lmap[z][slot].loaded = 1;
    lmap[z][slot].dirty = 0;
    lmap[z][slot].checked = 0;
    memset(map, 0xff, FTL_PPB * 2);
    if (log->last == PG_NONE)
    {
        return;
    }

    int last = log->last & 0xfff;
#ifdef FTL_HOST_SIM
    if (ftl_test_force_logscan)
    {
        goto scan;
    }
#endif
    /* after a power cut the map page can name a page that the cut, or a
     * paired upper page, destroyed: scan, which skips such pages */
    if (ftl_zone[z].rebuilt)
    {
        goto scan;
    }
    if (lmap_read_page(z, slot, map))
    {
        ftl_stats.logmap_pages++;
        return;
    }

scan:
    ftl_stats.logmap_scans++;
    for (int p = 0; p <= last && p < FTL_PPB; p++)
    {
        /* a page cut by a power loss must not hide the previous copy: both
         * planes carry the page index (the OF writes id and generation in
         * plane 0 only), a plane that is torn or was never programmed fails
         * this. The OF checks plane 0 only. */
        uint8_t s[2][3], u[FTL_PLANE_SECS][3];
        if (read_spare(pair, p, s) < 0 ||
            atjnand_read(2 * pair + 1, p, 0x2, secbuf, u) < 0 ||
            memcmp(u[1], s[1], 2))
        {
            ftl_stats.logmap_badpages++;
            continue;
        }
        uint16_t idx = s[1][0] | s[1][1] << 8;
        if (idx < FTL_PPB)
        {
            map[idx] = 0xf000 | p;
        }
    }
}

/* page map of a log block into its page pg */
static int write_map_page(int z, int slot, int pg)
{
    struct ftl_log *log = &ftl_zone[z].log[slot];
    uint8_t u[2][FTL_PLANE_SECS][3];
    spare_ff(u);
    u[0][1][2] = 0xaa;
    for (;;)
    {
        /* replace_pair uses spbuf: build it every time */
        memset(spbuf, 0xff, FTL_SP_SIZE);
        for (int i = 0; i < FTL_PPB; i++)
        {
            wr16(spbuf + 2 * i, lmap[z][slot].map[i]);
        }
        wr16(spbuf + 0x7fe, sum16(spbuf, FTL_PPB));
        if (!sp_program(FTL_E_PAIR(log->pair), pg, spbuf, u))
        {
            break;
        }
        int rc = replace_pair(z, &log->pair, pg);
        if (rc)
        {
            return rc;
        }
    }
    log->last = pg;
    lmap[z][slot].dirty = 0;
    ftl_zone[z].changed = 1;
    ftl_stats.map_pages++;
    return FTL_OK;
}

/* write the page map into the log block (FUN_80018a64). A full log block
 * is merged instead. */
static int log_close(int z, int slot)
{
    struct ftl_log *log = &ftl_zone[z].log[slot];
    if (!lmap[z][slot].dirty)
    {
        return FTL_OK;
    }
    int next = log->last == PG_NONE ? 0 : log->last + 1;
    if (next >= FTL_PPB)
    {
        int rc = merge(z, slot, 1);
        if (rc || log->lb == 0xffff || !lmap[z][slot].dirty)
        {
            return rc;
        }
        next = log->last + 1;
    }
    return write_map_page(z, slot, next);
}

/* First append since mount: pages after the last one a power cut left
 * behind can not be programmed again, skip them. What the block holds from
 * before the mount counts as flushed, seal it. */
static int log_check(int z, int slot)
{
    struct ftl_log *log = &ftl_zone[z].log[slot];
    if (lmap[z][slot].checked)
    {
        return FTL_OK;
    }
    int phys = log->last == PG_NONE ? 0 : log->last + 1;
    while (phys < FTL_PPB && !page_erased(FTL_E_PAIR(log->pair), phys))
    {
        phys++;
    }
    lmap[z][slot].checked = 1;
    if (phys > 0)
    {
        log->last = phys - 1;
    }
    return phys < FTL_PPB ? seal(z, slot) : FTL_OK;
}

/* Paired page protection. Every live page of the log block that sits in a
 * lower page gets its upper page programmed, with copies of the page map,
 * so no later append to this block can destroy it. Pages up to the last
 * one are looked at; a lower page whose upper page lies beyond the block
 * has nothing to fear. Stale pages are left alone: their data has a newer
 * copy. At most 6 pages for the Micron layout. */
static int seal(int z, int slot)
{
    struct ftl_log *log = &ftl_zone[z].log[slot];
    lmap[z][slot].unsealed = 0;
    if (ftl_pairing == FTL_PAIRING_NONE || log->lb == 0xffff || log->last == PG_NONE)
    {
        return FTL_OK;
    }
    lmap_load(z, slot);

    int last = log->last & 0xfff, target = last;
    const uint16_t *map = lmap[z][slot].map;
    for (int i = 0; i < FTL_PPB; i++)
    {
        int q = FTL_E_PAIR(map[i]);
        if (q == FTL_NO_PAIR || q > last)
        {
            continue;
        }
        int up = paired_upper(q);
        if (up > target)
        {
            target = up;
        }
    }
    if (target == last)
    {
        return FTL_OK;
    }

    TRACE("seal z%d slot %d pair %03x pages %d..%d\n", z, slot,
          FTL_E_PAIR(log->pair), last + 1, target);
    ftl_stats.seals++;
    for (int pg = last + 1; pg <= target; pg++)
    {
        int rc = write_map_page(z, slot, pg);
        if (rc)
        {
            return rc;
        }
        ftl_stats.seal_pages++;
    }
    return FTL_OK;
}

/* logical pages 0..last at physical 0..last, nothing else: a switch merge
 * makes it the data block (the tail is copied), a map page would spoil that */
static int log_inorder(int z, int slot)
{
    const struct ftl_log *log = &ftl_zone[z].log[slot];
    const uint16_t *map = lmap[z][slot].map;
    if (log->last == PG_NONE)
    {
        return 0;
    }
    for (int i = 0; i < FTL_PPB; i++)
    {
        if (FTL_E_PAIR(map[i]) != (i <= log->last ? (unsigned)i : FTL_NO_PAIR))
        {
            return 0;
        }
    }
    return 1;
}

/* make (z, slot) the current page map. The OF caches one and writes the
 * map page of the previous log block on a switch; we keep all of them in
 * RAM and write map pages at table save only (zone_save), so interleaved
 * writes (file data and FAT) do not spoil sequential log blocks. A log
 * block without a map page is legal: the OF and our mount rebuild the map
 * from the spare bytes (FUN_80018790). */
static int lmap_select(int z, int slot)
{
    cur_z = z;
    cur_slot = slot;
    lmap_load(z, slot);
    return FTL_OK;
}

/* ---- merges (FUN_80018614) ---- */

/* log block written completely and in order: it becomes the data block */
static int merge_switch(int z, int slot)
{
    struct ftl_zone *zn = &ftl_zone[z];
    struct ftl_log *log = &zn->log[slot];
    uint16_t d = zn->map[log->lb];

    for (int p = log->last + 1; p < FTL_PPB; p++)
    {
        while (copy_page(FTL_E_PAIR(d), p, FTL_E_PAIR(log->pair), p))
        {
            int rc = replace_pair(z, &log->pair, p);
            if (rc)
            {
                return rc;
            }
        }
    }
    zn->map[log->lb] = log->pair;
    log_clear(z, slot);
    retire(z, d, -1);
    zn->changed = 1;
    ftl_stats.merge_switch++;
    return FTL_OK;
}

/* few valid pages, at close time: copy them into a fresh log block */
static int merge_compact(int z, int slot)
{
    struct ftl_zone *zn = &ftl_zone[z];
    struct ftl_log *log = &zn->log[slot];
    uint16_t *map = lmap[z][slot].map, newmap[FTL_PPB];
    int idx, n, src = FTL_E_PAIR(log->pair);

    for (int tries = 0;; tries++)
    {
        if (tries == 4 || free_take(z, &idx))
        {
            return tries ? FTL_ERR_IO : FTL_ERR_NOSPACE;
        }
        int dst = FTL_E_PAIR(zn->freelist[idx]), rc = 0;
        n = 0;
        memset(newmap, 0xff, sizeof(newmap));
        for (int i = 0; i < FTL_PPB && !rc; i++)
        {
            if (FTL_E_PAIR(map[i]) == FTL_NO_PAIR)
            {
                continue;
            }
            int sp = FTL_E_PAIR(map[i]);
            rc = n ? copy_page(src, sp, dst, n) : copy_page0(z, log->lb, i, src, sp, dst, 0);
            newmap[i] = 0xf000 | n++;
        }
        if (!rc && n == 0)
        {
            rc = copy_page0(z, log->lb, 0xffff, src, 0, dst, 0);
            n = 1;
        }
        if (!rc)
        {
            break;
        }
        mark_bad(dst);
        zn->freelist[idx] = ENT_NONE;
    }
    uint16_t old = log->pair;
    memcpy(map, newmap, sizeof(newmap));
    log->pair = zn->freelist[idx];
    zn->freelist[idx] = ENT_NONE;
    log->last = n - 1;
    lmap[z][slot].dirty = 1;
    lmap[z][slot].checked = 1;
    zn->changed = 1;
    /* the copies are the only ones once the old block is erased: seal them
     * first */
    int rc = seal(z, slot);
    retire(z, old, -1);
    ftl_stats.merge_compact++;
    return rc;
}

/* new data block from the log block in slot (or none, slot < 0) and the old
 * data block of lb. The old blocks are erased into the freelist, except
 * bad_pair, which is marked bad instead (ftl_retire_pair). */
static int merge_full(int z, int lb, int slot, int bad_pair)
{
    static const uint16_t nomap[FTL_PPB] = { [0 ... FTL_PPB - 1] = 0xffff };
    struct ftl_zone *zn = &ftl_zone[z];
    const uint16_t *map = slot >= 0 ? lmap[z][slot].map : nomap;
    int idx, dpair = FTL_E_PAIR(zn->map[lb]);
    int lpair = slot >= 0 ? FTL_E_PAIR(zn->log[slot].pair) : FTL_NO_PAIR;

    for (int tries = 0;; tries++)
    {
        if (tries == 4 || free_take(z, &idx))
        {
            return tries ? FTL_ERR_IO : FTL_ERR_NOSPACE;
        }
        int dst = FTL_E_PAIR(zn->freelist[idx]), rc = 0;
        for (int i = 0; i < FTL_PPB && !rc; i++)
        {
            int inlog = FTL_E_PAIR(map[i]) != FTL_NO_PAIR;
            int src = inlog ? lpair : dpair, sp = inlog ? FTL_E_PAIR(map[i]) : i;
            if (i == 0)
            {
                rc = copy_page0(z, lb, 0, src, sp, dst, inlog ? 1 : 2);
            }
            else
            {
                rc = copy_fill(z, lb, i, src, sp, dst, i);
            }
        }
        if (!rc)
        {
            break;
        }
        mark_bad(dst);
        zn->freelist[idx] = ENT_NONE;
    }
    int rc = FTL_OK;
    uint16_t d = zn->map[lb];
    zn->map[lb] = zn->freelist[idx];
    if (FTL_E_PAIR(d) == bad_pair)
    {
        zn->freelist[idx] = ENT_NONE;
        rc = retire_bad(bad_pair);
    }
    else
    {
        retire(z, d, idx);
    }
    if (slot >= 0)
    {
        uint16_t l = zn->log[slot].pair;
        log_clear(z, slot);
        if (FTL_E_PAIR(l) == bad_pair)
        {
            rc = retire_bad(bad_pair);
        }
        else
        {
            retire(z, l, -1);
        }
    }
    zn->changed = 1;
    ftl_stats.merge_full++;
    return rc;
}

static int merge(int z, int slot, int close)
{
    struct ftl_log *log = &ftl_zone[z].log[slot];
    lmap_load(z, slot);
    const uint16_t *map = lmap[z][slot].map;
    int valid = 0;
    for (int i = 0; i < FTL_PPB; i++)
    {
        if (FTL_E_PAIR(map[i]) != FTL_NO_PAIR)
        {
            valid++;
        }
    }
    TRACE("merge z%d lb%d slot %d log %03x data %03x valid %d close %d\n", z, log->lb,
          slot, FTL_E_PAIR(log->pair), FTL_E_PAIR(ftl_zone[z].map[log->lb]), valid, close);
    /* in order, full or not (the OF only switches a full one): the tail
     * comes from the data block */
    if (log_inorder(z, slot))
    {
        return merge_switch(z, slot);
    }
    if (close && valid < FTL_PPB / 2)
    {
        return merge_compact(z, slot);
    }
    return merge_full(z, log->lb, slot, -1);
}

/* new log block for lb (FUN_80016a2c). If lb has a full log block, it is
 * merged first; a compacted log block is kept. */
static int alloc_log(int z, int lb)
{
    struct ftl_zone *zn = &ftl_zone[z];
    int rc, slot = find_log(z, lb);

    if (slot >= 0)
    {
        if ((rc = lmap_select(z, slot)) || (rc = merge(z, slot, 1)))
        {
            return rc;
        }
        if (zn->log[slot].lb == lb)
        {
            return slot;
        }
    }
    else
    {
        int lru = 0, minage = 256;
        for (slot = 0; slot < FTL_LOGS; slot++)
        {
            if (zn->log[slot].lb == 0xffff)
            {
                break;
            }
            if (zn->age[slot] < minage)
            {
                minage = zn->age[slot];
                lru = slot;
            }
            if (zn->log[slot].last == FTL_PPB - 1)
            {
                break;
            }
        }
        if (slot == FTL_LOGS)
        {
            slot = lru;
        }
        if (zn->log[slot].lb != 0xffff &&
            ((rc = lmap_select(z, slot)) || (rc = merge(z, slot, 0))))
        {
            return rc;
        }
    }

    if (FTL_E_PAIR(zn->map[lb]) == FTL_NO_PAIR &&
        (rc = free_pop(z, &zn->map[lb])))
    {
        return rc;
    }
    uint16_t e;
    if ((rc = free_pop(z, &e)))
    {
        return rc;
    }
    zn->log[slot].lb = lb;
    zn->log[slot].pair = e;
    zn->log[slot].last = PG_NONE;
    lmap[z][slot].loaded = 1;
    lmap[z][slot].dirty = 0;
    lmap[z][slot].checked = 1;      /* erased by free_take() */
    lmap[z][slot].unsealed = 0;
    memset(lmap[z][slot].map, 0xff, sizeof(lmap[z][slot].map));

    /* a data block that was never written gets its id, so BREC can pair it
     * with the log block. Only into an erased page 0: a data block is never
     * erased here, whatever its page 0 says. */
    for (;;)
    {
        int d = FTL_E_PAIR(zn->map[lb]);
        uint8_t s[2][3];
        read_spare(d, 0, s);
        if (s[0][1] != 0xff || s[0][2] != 0xff)
        {
            break;
        }
        sp_read(d, 0, 0xffff, spbuf);
        if (!all_ff(spbuf, FTL_SP_SIZE) || !all_ff(&user[0][0][0], sizeof(user)))
        {
            break;
        }
        uint8_t u[2][FTL_PLANE_SECS][3];
        spare_ff(u);
        u[0][0][1] = lb;
        u[0][0][2] = (lb >> 8) | (z << 2);
        if (!sp_program(d, 0, spbuf, u))
        {
            break;
        }
        mark_bad(d);
        if ((rc = free_pop(z, &zn->map[lb])))
        {
            return rc;
        }
    }
    zn->changed = 1;
    ftl_stats.log_allocs++;
    return slot;
}

/* ---- zone tables ---- */

static int zone_save(int z);

/* 0x55 page after the current table version, on the first write after a
 * save (FUN_800196f0). If that page is not erased (torn by a power cut),
 * a fresh table version comes first. */
static int zone_mark(int z)
{
    struct ftl_zone *zn = &ftl_zone[z];
    uint8_t u[2][FTL_PLANE_SECS][3];
    if (!page_erased(zn->table_pair, zn->table_page + 2))
    {
        zn->changed = 1;
        int rc = zone_save(z);
        if (rc)
        {
            return rc;
        }
    }
    spare_ff(u);
    u[0][1][2] = 0x55;
    memset(spbuf, 0xff, FTL_SP_SIZE);
    memset(spbuf, 0x55, FTL_SEC_SIZE);
    sp_program(zn->table_pair, zn->table_page + 2, spbuf, u);
    zn->marked = 1;
    ftl_stats.dirty_marks++;
    return FTL_OK;
}

/* version slot pg if its map, log and dirty pages are erased, else -1 and
 * the block has to be erased. Skipping past a torn slot is not possible:
 * BREC finds the newest version by binary search, which a hole breaks. */
static int table_slot(int pair, int pg)
{
    if (pg <= FTL_PPB - 4 && page_erased(pair, pg) && page_erased(pair, pg + 1) &&
        page_erased(pair, pg + 2))
    {
        return pg;
    }
    return -1;
}

/* map + freelist page and log table page at table page pg */
static int write_table(int z, int pair, int pg)
{
    struct ftl_zone *zn = &ftl_zone[z];
    uint8_t u[2][FTL_PLANE_SECS][3];

    spare_ff(u);
    if (pg == 0)
    {
        u[0][0][1] = 0xaa;
        u[0][0][2] = 0x80 | z << 2;
    }
    u[0][1][2] = 0x55;
    memset(spbuf, 0xff, FTL_SP_SIZE);
    for (int i = 0; i < FTL_LB_PER_ZONE; i++)
    {
        wr16(spbuf + 2 * i, zn->map[i]);
    }
    for (int i = 0; i < FTL_FREE_PER_ZONE; i++)
    {
        wr16(spbuf + 2 * (FTL_LB_PER_ZONE + i), zn->freelist[i]);
    }
    wr16(spbuf + 0x7fe, sum16(spbuf, 0x3ff));
    if (sp_program(pair, pg, spbuf, u))
    {
        return FTL_ERR_IO;
    }

    spare_ff(u);
    u[0][1][2] = 0x55;
    memset(spbuf, 0xff, FTL_SP_SIZE);
    for (int i = 0; i < FTL_LOGS; i++)
    {
        wr16(spbuf + 6 * i, zn->log[i].lb);
        wr16(spbuf + 6 * i + 2, zn->log[i].pair);
        wr16(spbuf + 6 * i + 4, zn->log[i].last);
    }
    wr16(spbuf + 0x7fe, sum16(spbuf, 0x18));
    if (sp_program(pair, pg + 1, spbuf, u))
    {
        return FTL_ERR_IO;
    }
    return FTL_OK;
}

/* replacement table block: BREC looks for table blocks in the table area
 * only, so take an unused good pair from there */
static int table_area_pair(int z)
{
    static uint8_t used[FTL_TABLE_AREA];
    memset(used, 0, sizeof(used));
    for (int zz = 0; zz < FTL_ZONES; zz++)
    {
        const struct ftl_zone *zn = &ftl_zone[zz];
        uint16_t e;
        for (int i = 0; i < FTL_LB_PER_ZONE + FTL_FREE_PER_ZONE + FTL_LOGS + 1; i++)
        {
            if (i < FTL_LB_PER_ZONE)
            {
                e = zn->map[i];
            }
            else if (i < FTL_LB_PER_ZONE + FTL_FREE_PER_ZONE)
            {
                e = zn->freelist[i - FTL_LB_PER_ZONE];
            }
            else if (i < FTL_LB_PER_ZONE + FTL_FREE_PER_ZONE + FTL_LOGS)
            {
                e = zn->log[i - FTL_LB_PER_ZONE - FTL_FREE_PER_ZONE].pair;
            }
            else
            {
                e = zn->table_pair;
            }
            if (FTL_E_PAIR(e) < FTL_TABLE_AREA)
            {
                used[FTL_E_PAIR(e)] = 1;
            }
        }
    }
    for (int p = FTL_FIRST_PAIR; p < FTL_TABLE_AREA; p++)
    {
        uint8_t s[2][3];
        if (used[p] || read_spare(p, 0, s) < 0 || s[0][0] != 0xff)
        {
            continue;
        }
        if (!ensure_erased(p))
        {
            return p;
        }
        mark_bad(p);
    }
    /* BREC hands the table area out as data blocks: take one whose logical
     * block was never written, that lb gets a block from its freelist */
    for (int zz = 0; zz < FTL_ZONES; zz++)
    {
        for (int lb = 0; lb < FTL_LB_PER_ZONE; lb++)
        {
            struct ftl_zone *zn = &ftl_zone[zz];
            int p = FTL_E_PAIR(zn->map[lb]);
            uint16_t e;
            if (p < FTL_FIRST_PAIR || p >= FTL_TABLE_AREA || find_log(zz, lb) >= 0 ||
                !page_erased(p, 0))
            {
                continue;
            }
            if ((!zn->marked && zone_mark(zz)) || free_pop(zz, &e))
            {
                continue;
            }
            zn->map[lb] = e;
            zn->changed = 1;
            if (!ensure_erased(p))
            {
                return p;
            }
            mark_bad(p);
        }
    }
    /* none left: any free block, BREC will rebuild this zone at every boot */
    uint16_t e;
    if (free_pop(z, &e))
    {
        return -1;
    }
    return FTL_E_PAIR(e);
}

/* next table version (FUN_8001922c); the block is erased when full */
static int zone_save(int z)
{
    struct ftl_zone *zn = &ftl_zone[z];
    int rc, tries = 0;

    /* map pages for the OF, except where they would spoil a switch merge */
    for (int slot = 0; slot < FTL_LOGS; slot++)
    {
        if (zn->log[slot].lb == 0xffff || !lmap[z][slot].dirty)
        {
            continue;
        }
        if (log_inorder(z, slot))
        {
            lmap[z][slot].dirty = 0;
        }
        else if ((rc = log_close(z, slot)))
        {
            return rc;
        }
    }
    int pg = -1;
    if (zn->table_page != FTL_NO_PAIR)
    {
        pg = table_slot(zn->table_pair, zn->table_page + 4);
    }
    if (pg < 0)
    {
        if (pair_erase(zn->table_pair))
        {
            goto replace;
        }
        pg = 0;
    }
    for (; tries < 4; tries++)
    {
        if (!write_table(z, zn->table_pair, pg))
        {
            zn->table_page = pg;
            zn->marked = zn->changed = 0;
            ftl_stats.table_saves++;
            return FTL_OK;
        }
replace:
        mark_bad(zn->table_pair);
        int p = table_area_pair(z);
        if (p < 0)
        {
            return FTL_ERR_NOSPACE;
        }
        zn->table_pair = p;
        pg = 0;
    }
    return FTL_ERR_IO;
}

static int load_tables(struct ftl_zone *zn, int pair, int pg)
{
    if (sp_read(pair, pg, 0xf, secbuf) < 0 ||
        rd16(secbuf + 0x7fe) != sum16(secbuf, 0x3ff))
    {
        return FTL_ERR_NOTABLE;
    }
    for (int i = 0; i < FTL_LB_PER_ZONE; i++)
    {
        zn->map[i] = rd16(secbuf + 2 * i);
    }
    for (int i = 0; i < FTL_FREE_PER_ZONE; i++)
    {
        zn->freelist[i] = rd16(secbuf + 2 * (FTL_LB_PER_ZONE + i));
    }
    if (sp_read(pair, pg + 1, 0xf, secbuf) < 0 ||
        rd16(secbuf + 0x7fe) != sum16(secbuf, 0x18))
    {
        return FTL_ERR_NOTABLE;
    }
    for (int i = 0; i < FTL_LOGS; i++)
    {
        zn->log[i].lb = rd16(secbuf + 6 * i);
        zn->log[i].pair = rd16(secbuf + 6 * i + 2);
        zn->log[i].last = rd16(secbuf + 6 * i + 4);
    }
    return FTL_OK;
}

/* ---- mount time rebuild, BREC96R1 FUN_b404ce94 ---- */

#define PT_BAD      0xfffe
#define PT_FREE     0xffff
#define PT_TAKEN    0xfffd

static uint16_t pt[FTL_PAIRS];      /* page 0 id of every pair */
static int pt_free, pt_cursor;
static int nmapped[FTL_ZONES], nlogs[FTL_ZONES], nfree[FTL_ZONES];

static uint8_t page0_gen(int pair)
{
    uint8_t s[2][3];
    read_spare(pair, 0, s);
    return s[1][2];
}

/* binary search for the last written page (FUN_b404c8f0) */
static int last_written(int pair)
{
    int lo = 0, hi = FTL_PPB - 1, last = 0;
    while (lo <= hi)
    {
        int mid = (lo + hi) / 2;
        uint8_t s[2][3];
        read_spare(pair, mid, s);
        if (s[1][2] != 0xff || (mid == 0 && (s[0][1] != 0xff || s[0][2] != 0xff)))
        {
            last = mid;
        }
        if (s[1][2] == 0xff)
        {
            hi = mid - 1;
        }
        else
        {
            lo = mid + 1;
        }
    }
    return last;
}

static void rb_erase(int pair)
{
    if (!readonly)
    {
        mark_dead(pair);
    }
    pt[pair] = !readonly && pair_erase(pair) ? PT_BAD : PT_FREE;
    ftl_stats.rebuild_erased++;
}

/* page 0 decodes: a power cut while the dead mark went over it leaves it
 * unreadable */
static int page0_ok(int pair)
{
    return sp_read(pair, 0, 0xffff, spbuf) >= 0;
}

/* cand (generation g) is a log block of lb; returns the block to erase.
 * Two log blocks of the same generation: merge_compact() copied one into
 * the other and a power cut came before the old one was erased. Until the
 * dead mark goes over its page 0 the old one is complete and has more
 * pages, it is kept; a mark cut short leaves its page 0 unreadable, then
 * the copy is the one (the OF never compacts, BREC only goes by size). */
static int rb_as_log(int z, int lb, int slot, int cand, uint8_t g)
{
    struct ftl_zone *zn = &ftl_zone[z];
    if (slot < 0)
    {
        if (nlogs[z] < 9)
        {
            for (int i = 0; i < FTL_LOGS; i++)
            {
                if (zn->log[i].lb == 0xffff &&
                    FTL_E_PAIR(zn->log[i].pair) == FTL_NO_PAIR)
                {
                    zn->log[i].lb = lb;
                    zn->log[i].pair = (zn->log[i].pair & E_REBUILT) | cand;
                    nlogs[z]++;
                    return -1;
                }
            }
        }
        return cand;
    }
    int c = FTL_E_PAIR(zn->log[slot].pair);
    if (g == page0_gen(c))
    {
        int ok_c = page0_ok(c), ok_cand = page0_ok(cand);
        if (ok_c != ok_cand ? ok_c : last_written(cand) < last_written(c))
        {
            return cand;
        }
    }
    zn->log[slot].pair = (zn->log[slot].pair & E_REBUILT) | cand;
    return c;
}

static int rb_take(void)
{
    for (; pt_cursor < FTL_PAIRS; pt_cursor++)
    {
        if (pt[pt_cursor] == PT_FREE)
        {
            pt[pt_cursor] = PT_TAKEN;
            pt_free--;
            return pt_cursor;
        }
    }
    return -1;
}

static int rebuild(const uint8_t *ok)
{
    /* every pair's id and bad block status */
    for (int pair = FTL_FIRST_PAIR; pair < FTL_PAIRS; pair++)
    {
        uint16_t id = PT_FREE;
        int page0_good[2] = { 0, 0 };
        for (int cp = 0; cp < 2 && id != PT_BAD; cp++)
        {
            for (int pl = 0; pl < 2; pl++)
            {
                uint8_t u[FTL_PLANE_SECS][3];
                int rc = atjnand_read(2 * pair + pl, cp, 0x1, secbuf, u);
                if (cp == 0)
                {
                    page0_good[pl] = rc >= 0 && u[0][0] == 0xff;
                }
                /* page 1 is a lower page: a power cut while its upper page
                 * is programmed garbles it, status byte included. Factory
                 * bad blocks carry the mark in page 0 too, and do not
                 * decode there; ours go to page 0 only. Below a page 0
                 * that decodes clean, page 1 does not make a block bad. */
                else if (page0_good[pl])
                {
                    continue;
                }
                if (cp == 0 && pl == 0 && u[0][0] == STATUS_DEAD)
                {
                    /* an erase of ours that did not finish */
                    if (!readonly)
                    {
                        pair_erase(pair);
                    }
                    id = PT_FREE;
                    cp = 2;
                    break;
                }
                if (u[0][0] != 0xff)
                {
                    id = PT_BAD;
                    break;
                }
                if (cp == 0 && pl == 0)
                {
                    id = u[0][1] | u[0][2] << 8;
                }
            }
        }
        pt[pair] = id;
    }

    for (int z = 0; z < FTL_ZONES; z++)
    {
        if (ok[z])
        {
            continue;
        }
        struct ftl_zone *zn = &ftl_zone[z];
        memset(zn->map, 0xff, sizeof(zn->map));
        memset(zn->freelist, 0xff, sizeof(zn->freelist));
        memset(zn->log, 0xff, sizeof(zn->log));
        nmapped[z] = nlogs[z] = nfree[z] = 0;
    }

    /* data blocks: pairs claiming the same logical block are resolved by
     * the generation byte in page 0 */
    for (int pair = FTL_FIRST_PAIR; pair < FTL_PAIRS; pair++)
    {
        uint16_t id = pt[pair];
        int victim = -1;
        if (id == PT_BAD || id == PT_FREE)
        {
            continue;
        }
        if (id & 0x8000)
        {
            if ((id & 0x3ff) == 0xaa)
            {
                if (pair >= FTL_TABLE_AREA)
                {
                    victim = pair;
                }
            }
            else if ((id & 0x3ff) != 0xbb)
            {
                victim = pair;
            }
        }
        else
        {
            int z = (id >> 10) & 0xf, lb = id & 0x3ff;
            if (z >= FTL_ZONES || lb >= FTL_LB_PER_ZONE)
            {
                victim = pair;
            }
            else if (!ok[z])
            {
                struct ftl_zone *zn = &ftl_zone[z];
                int a = FTL_E_PAIR(zn->map[lb]), b = pair;
                if (a == FTL_NO_PAIR)
                {
                    zn->map[lb] = (zn->map[lb] & E_REBUILT) | b;
                    nmapped[z]++;
                }
                else
                {
                    uint8_t ga = page0_gen(a), gb = page0_gen(b);
                    int slot = find_log(z, lb);
                    victim = b;
                    if (ga == gb)
                    {
                        if (last_written(a) < last_written(b))
                        {
                            zn->map[lb] = (zn->map[lb] & 0xf000) | b;
                            victim = a;
                        }
                    }
                    else if ((int8_t)(gb - ga) < 0)
                    {
                        /* b is older: it is the data block */
                        zn->map[lb] = (zn->map[lb] & 0xf000) | b;
                        victim = a;
                        if ((uint8_t)(gb + 1) == ga)
                        {
                            victim = rb_as_log(z, lb, slot, a, ga);
                        }
                        else if (slot >= 0)
                        {
                            /* BREC erases the log block but keeps the slot */
                            rb_erase(FTL_E_PAIR(zn->log[slot].pair));
                            nlogs[z]--;
                        }
                    }
                    else if ((uint8_t)(ga + 1) == gb)
                    {
                        victim = rb_as_log(z, lb, slot, b, gb);
                    }
                }
            }
        }
        if (victim >= 0)
        {
            rb_erase(victim);
        }
    }

    pt_free = 0;
    for (int pair = FTL_FIRST_PAIR; pair < FTL_PAIRS; pair++)
    {
        pt_free += pt[pair] == PT_FREE;
    }

    /* blocks of the zones with a good table are in use */
    for (int z = 0; z < FTL_ZONES; z++)
    {
        if (!ok[z])
        {
            continue;
        }
        const struct ftl_zone *zn = &ftl_zone[z];
        for (int i = 0; i < FTL_LB_PER_ZONE + FTL_FREE_PER_ZONE; i++)
        {
            uint16_t e = i < FTL_LB_PER_ZONE ? zn->map[i]
                                             : zn->freelist[i - FTL_LB_PER_ZONE];
            if (FTL_E_PAIR(e) != FTL_NO_PAIR && pt[FTL_E_PAIR(e)] == PT_FREE)
            {
                pt[FTL_E_PAIR(e)] = PT_TAKEN;
                pt_free--;
            }
        }
    }

    /* a zone without a table block gets one in the table area */
    pt_cursor = FTL_FIRST_PAIR;
    for (int z = 0; z < FTL_ZONES; z++)
    {
        struct ftl_zone *zn = &ftl_zone[z];
        if (ok[z] || zn->table_pair < FTL_TABLE_AREA)
        {
            continue;
        }
        int p;
        for (p = FTL_FIRST_PAIR; p < FTL_TABLE_AREA; p++)
        {
            if (pt[p] == PT_FREE)
            {
                break;
            }
        }
        if (p == FTL_TABLE_AREA)
        {
            pt_cursor = FTL_TABLE_AREA;
            p = rb_take();
            pt_cursor = FTL_FIRST_PAIR;
            if (p < 0)
            {
                return FTL_ERR_NOSPACE;
            }
        }
        else
        {
            pt_free--;
        }
        pt[p] = 0x80aa | z << 10;
        zn->table_pair = p;
        zn->table_page = FTL_NO_PAIR;
    }

    for (int z = 0; z < FTL_ZONES; z++)
    {
        if (ok[z])
        {
            continue;
        }
        struct ftl_zone *zn = &ftl_zone[z];
        for (int i = 0; i < FTL_LOGS; i++)
        {
            if (zn->log[i].lb != 0xffff && FTL_E_PAIR(zn->log[i].pair) != FTL_NO_PAIR)
            {
                zn->log[i].last = last_written(FTL_E_PAIR(zn->log[i].pair));
            }
        }
    }

    /* unmapped logical blocks get a free pair, the rest goes to the
     * freelists, the emptiest zone first */
    for (int z = 0; z < FTL_ZONES; z++)
    {
        if (ok[z])
        {
            continue;
        }
        if (pt_free < FTL_LB_PER_ZONE - nmapped[z])
        {
            break;
        }
        struct ftl_zone *zn = &ftl_zone[z];
        for (int lb = 0; lb < FTL_LB_PER_ZONE; lb++)
        {
            if (FTL_E_PAIR(zn->map[lb]) == FTL_NO_PAIR)
            {
                int p = rb_take();
                if (p < 0)
                {
                    break;
                }
                zn->map[lb] = (zn->map[lb] & E_REBUILT) | p;
                nmapped[z]++;
            }
        }
    }
    while (pt_free)
    {
        int best = -1, bestn = 0x7fffffff;
        for (int z = 0; z < FTL_ZONES; z++)
        {
            if (!ok[z] && nmapped[z] + nfree[z] < bestn)
            {
                bestn = nmapped[z] + nfree[z];
                best = z;
            }
        }
        if (best < 0 || nfree[best] >= FTL_FREE_PER_ZONE)
        {
            break;
        }
        int p = rb_take();
        if (p < 0)
        {
            break;
        }
        struct ftl_zone *zn = &ftl_zone[best];
        zn->freelist[nfree[best]] = (zn->freelist[nfree[best]] & E_REBUILT) | p;
        nfree[best]++;
    }

    for (int z = 0; z < FTL_ZONES; z++)
    {
        if (!ok[z])
        {
            ftl_zone[z].rebuilt = 1;
            ftl_stats.rebuilt_zones++;
        }
    }

    /* the page maps of the log blocks come from a scan now. Where the map
     * page at the last page says otherwise (it names a destroyed page), write
     * the scanned map, or the next mount, with a clean table, goes back to
     * it. Blocks without a valid map page are scanned at every mount. */
    for (int z = 0; z < FTL_ZONES && !readonly; z++)
    {
        for (int slot = 0; slot < FTL_LOGS && !ok[z]; slot++)
        {
            static uint16_t stored[FTL_PPB];
            struct ftl_log *log = &ftl_zone[z].log[slot];
            if (log->lb == 0xffff || FTL_E_PAIR(log->pair) == FTL_NO_PAIR ||
                log->last == PG_NONE)
            {
                continue;
            }
            lmap_load(z, slot);
            if (!lmap_read_page(z, slot, stored) ||
                !memcmp(stored, lmap[z][slot].map, sizeof(stored)))
            {
                continue;
            }
            ftl_stats.logmap_fixed++;
            lmap[z][slot].dirty = 1;
            int rc = log_check(z, slot);    /* a seal writes the map too */
            if (!rc && log->lb != 0xffff && lmap[z][slot].dirty)
            {
                rc = log_close(z, slot);
            }
            if (rc)
            {
                return rc;
            }
        }
    }

    /* clean table versions */
    for (int z = 0; z < FTL_ZONES; z++)
    {
        if (ok[z])
        {
            continue;
        }
        struct ftl_zone *zn = &ftl_zone[z];
        if (readonly)
        {
            continue;
        }
        /* a new table block may be half erased or carry junk */
        int pg = -1;
        if (zn->table_page != FTL_NO_PAIR)
        {
            pg = table_slot(zn->table_pair, zn->table_page + 4);
        }
        if (pg < 0)
        {
            if (pair_erase(zn->table_pair))
            {
                return FTL_ERR_IO;
            }
            pg = 0;
        }
        if (write_table(z, zn->table_pair, pg))
        {
            return FTL_ERR_IO;
        }
        zn->table_page = pg;
    }
    return FTL_OK;
}

static int read_disk_table(void)
{
    /* the driver reads the header of firmware copy 0 at sector 0, copy 1 is
     * tried as well (copy 0 header is damaged on some units) */
    static const uint32_t hdr[] = { 0, 90112 };
    for (unsigned h = 0; h < sizeof(hdr) / sizeof(hdr[0]); h++)
    {
        static uint8_t sec[FTL_SEC_SIZE];
        if (ftl_read(hdr[h], 1, sec) < 0)
        {
            continue;
        }
        if (sec[0] != 0x55 || sec[1] != 0xaa || sec[2] != 0xf2 || sec[3] != 0x0f)
        {
            continue;
        }
        uint32_t start = 0;
        for (int d = 0; d < FTL_DISKS; d++)
        {
            uint32_t size = sec[0x80 + 4 * d] | sec[0x81 + 4 * d] << 8 |
                            sec[0x82 + 4 * d] << 16 | (uint32_t)sec[0x83 + 4 * d] << 24;
            ftl_disk[d].start = start;
            ftl_disk[d].size = size;
            start += size;
        }
        return FTL_OK;
    }
    return FTL_ERR_NOHDR;
}

int ftl_mount(int ro)
{
    uint8_t ok[FTL_ZONES] = { 0 };

    readonly = ro;
    memset(ftl_zone, 0, sizeof(ftl_zone));
    memset(lmap, 0, sizeof(lmap));
    memset(erased, 0, sizeof(erased));
    memset(&ftl_stats, 0, sizeof(ftl_stats));
    cur_z = cur_slot = -1;
    for (int i = 0; i < FTL_WB_ENTRIES; i++)
    {
        wb[i].sp = -1;
    }
    for (int z = 0; z < FTL_ZONES; z++)
    {
        ftl_zone[z].table_pair = ftl_zone[z].table_page = FTL_NO_PAIR;
    }

    /* table blocks: newest version by binary search over the version
     * starts, good if it has no dirty page and both checksums match */
    for (int pair = FTL_FIRST_PAIR; pair < FTL_TABLE_AREA; pair++)
    {
        uint8_t s[2][3];
        read_spare(pair, 0, s);
        uint16_t id = s[0][1] | s[0][2] << 8;
        if (s[0][0] != 0xff || !(id & 0x8000) || (id & 0x3ff) != 0xaa)
        {
            continue;
        }
        int z = (id >> 10) & 0xf;
        struct ftl_zone *zn = &ftl_zone[z];
        if (z >= FTL_ZONES || zn->table_pair != FTL_NO_PAIR)
        {
            if (!readonly)
            {
                pair_erase(pair);
            }
            continue;
        }
        int lo = 0, hi = (FTL_PPB - 1) >> 2;
        while (lo <= hi)
        {
            int mid = (lo + hi) / 2;
            read_spare(pair, mid * 4, s);
            if (s[1][2] == 0xff)
            {
                hi = mid - 1;
            }
            else
            {
                lo = mid + 1;
            }
        }
        int pg = ((lo + hi) / 2) * 4;
        zn->table_pair = pair;
        zn->table_page = pg;
        uint8_t u[FTL_PLANE_SECS][3];
        atjnand_read(2 * pair, pg + 2, 0x1, secbuf, u);
        int clean = secbuf[0] == 0xff;
#ifdef FTL_HOST_SIM
        clean |= ftl_test_ignore_dirty;
#endif
        if (clean && load_tables(zn, pair, pg) == FTL_OK)
        {
            ok[z] = 1;
        }
    }
#ifdef FTL_HOST_SIM
    if (ftl_test_force_rebuild)
    {
        memset(ok, 0, sizeof(ok));
    }
#endif
    if (!ok[0] || !ok[1] || !ok[2] || !ok[3])
    {
        int rc = rebuild(ok);
        if (rc)
        {
            return rc;
        }
    }
    return read_disk_table();
}

/* ---- read ---- */

/* current location of a logical page */
static void locate(int z, int lb, int page, int *pair, int *ppage)
{
    int slot = find_log(z, lb);
    *pair = FTL_E_PAIR(ftl_zone[z].map[lb]);
    *ppage = page;
    if (slot < 0)
    {
        return;
    }
    lmap_load(z, slot);
    uint16_t m = lmap[z][slot].map[page];
    if (FTL_E_PAIR(m) != FTL_NO_PAIR)
    {
        *pair = FTL_E_PAIR(ftl_zone[z].log[slot].pair);
        *ppage = FTL_E_PAIR(m);
        ftl_stats.log_hits++;
    }
}

/* The log page holding logical page `page` is unreadable: a power cut hit it
 * or, through paired pages, the upper page programmed after it. Take the
 * previous copy, an earlier page of the log block or the data block, the
 * way the page map scan at mount would, and point the page map at it. Only
 * data written after the last flush can be in such a page. */
static void log_fallback(int z, int lb, int page, int *pair, int *ppage)
{
    int slot = find_log(z, lb);
    int lpair = FTL_E_PAIR(ftl_zone[z].log[slot].pair);
    uint16_t m = 0xffff;

    ftl_stats.log_fallbacks++;
    for (int p = *ppage - 1; p >= 0; p--)
    {
        uint8_t s[2][3], u[FTL_PLANE_SECS][3];
        if (read_spare(lpair, p, s) < 0 || (s[1][0] | s[1][1] << 8) != page ||
            atjnand_read(2 * lpair + 1, p, 0x2, secbuf, u) < 0 || memcmp(u[1], s[1], 2) ||
            sp_read(lpair, p, 0xffff, spbuf) < 0)
        {
            continue;
        }
        m = 0xf000 | p;
        break;
    }
    lmap[z][slot].map[page] = m;
    if (!readonly)
    {
        lmap[z][slot].dirty = 1;
    }
    locate(z, lb, page, pair, ppage);
}

/* sectors [first, first+n) of superpage sp */
static int read_superpage(uint32_t sp, int first, int n, uint8_t *buf)
{
    int lbg = sp / FTL_PPB, page = sp % FTL_PPB;
    int z = lbg / FTL_LB_PER_ZONE, lb = lbg % FTL_LB_PER_ZONE;
    if (z >= FTL_ZONES)
    {
        return FTL_ERR_RANGE;
    }

    int pair, ppage;
    locate(z, lb, page, &pair, &ppage);
    ftl_stats.sp_reads++;
    if (pair == FTL_NO_PAIR)
    {
        memset(buf, 0xff, n * FTL_SEC_SIZE);
        return FTL_OK;
    }
    unsigned mask = ((1u << n) - 1) << first;
    /* a whole superpage goes straight to the caller */
    uint8_t *dst = n == FTL_SP_SECS ? buf : spbuf;
    int rc = sp_read(pair, ppage, mask, dst);
    if (rc < 0 && pair != FTL_E_PAIR(ftl_zone[z].map[lb]))
    {
        log_fallback(z, lb, page, &pair, &ppage);
        if (pair == FTL_NO_PAIR)
        {
            memset(buf, 0xff, n * FTL_SEC_SIZE);
            return FTL_OK;
        }
        rc = sp_read(pair, ppage, mask, dst);
    }
    if (rc < 0)
    {
        ftl_stats.uncorrectable++;
    }
    else if (rc > 0)
    {
        ftl_stats.corrected++;
    }
    if (dst != buf)
    {
        memcpy(buf, spbuf + first * FTL_SEC_SIZE, n * FTL_SEC_SIZE);
    }
    return rc < 0 ? FTL_ERR_ECC : FTL_OK;
}

int ftl_read(uint32_t sector, uint32_t count, void *buf)
{
    uint8_t *p = buf;
    int ret = FTL_OK;
    while (count)
    {
        uint32_t sp = sector / FTL_SP_SECS;
        int first = sector % FTL_SP_SECS;
        int n = FTL_SP_SECS - first;
        if ((uint32_t)n > count)
        {
            n = count;
        }
        int rc = read_superpage(sp, first, n, p);
        if (rc == FTL_ERR_RANGE)
        {
            return rc;
        }
        if (rc < 0)
        {
            ret = rc;           /* keep going, report the error */
        }
        for (int i = 0; i < FTL_WB_ENTRIES; i++)
        {
            if (wb[i].sp == (int32_t)sp)
            {
                for (int s = 0; s < n; s++)
                {
                    if (wb[i].mask & (1u << (first + s)))
                    {
                        memcpy(p + s * FTL_SEC_SIZE,
                               wb_buf[i] + (first + s) * FTL_SEC_SIZE, FTL_SEC_SIZE);
                    }
                }
            }
        }
        p += n * FTL_SEC_SIZE;
        sector += n;
        count -= n;
    }
    return ret;
}

/* ---- write ---- */

/* program a whole superpage into the log block of its logical block
 * (FUN_800170b4) */
/* full superpages the current ftl_write() writes into the logical block
 * from the one write_sp() gets on: a data stream, or a FAT/directory
 * update */
static int write_run;
#define PREFILL_MIN_RUN 4

/* A stream that starts a log block at page `page` > 0 (the next file of a
 * copy continues in the middle of a logical block): pages 0..page-1 are
 * copied from the data block first, so the log is in order from page 0
 * and becomes the data block by a switch merge once the stream fills it
 * (page copies instead of the 128 of a full merge). */
static int log_prefill(int z, int slot, int lb, int page)
{
    struct ftl_zone *zn = &ftl_zone[z];
    struct ftl_log *log = &zn->log[slot];
    int d = FTL_E_PAIR(zn->map[lb]), rc;
    for (int p = 0; p < page; p++)
    {
        while (p == 0 ? copy_page0(z, lb, 0, d, 0, FTL_E_PAIR(log->pair), 1)
                      : copy_fill(z, lb, p, d, p, FTL_E_PAIR(log->pair), p))
        {
            if ((rc = replace_pair(z, &log->pair, p)))
            {
                return rc;
            }
        }
        lmap[z][slot].map[p] = 0xf000 | p;
        log->last = p;
    }
    lmap[z][slot].dirty = 1;
    lmap[z][slot].unsealed = 1;
    zn->changed = 1;
    ftl_stats.prefills++;
    ftl_stats.prefill_pages += page;
    return FTL_OK;
}

static int write_sp(uint32_t sp, const uint8_t *data)
{
    int lbg = sp / FTL_PPB, page = sp % FTL_PPB;
    int z = lbg / FTL_LB_PER_ZONE, lb = lbg % FTL_LB_PER_ZONE;
    if (z >= FTL_ZONES)
    {
        return FTL_ERR_RANGE;
    }
    struct ftl_zone *zn = &ftl_zone[z];
    int rc;

    if (!zn->marked && (rc = zone_mark(z)))
    {
        return rc;
    }
    int slot = find_log(z, lb);
    if (slot < 0 || zn->log[slot].last == FTL_PPB - 1)
    {
        slot = alloc_log(z, lb);
        if (slot < 0)
        {
            return slot;
        }
    }
    if ((rc = lmap_select(z, slot)))
    {
        return rc;
    }

    struct ftl_log *log = &zn->log[slot];
    if ((rc = log_check(z, slot)))
    {
        return rc;
    }
    int phys = log->last == PG_NONE ? 0 : log->last + 1;
    if (phys == FTL_PPB)
    {
        return write_sp(sp, data);          /* full: merge first */
    }
    if (phys == 0 && page > 0 && write_run >= PREFILL_MIN_RUN)
    {
        if ((rc = log_prefill(z, slot, lb, page)))
        {
            return rc;
        }
        phys = page;
    }
    uint8_t b3 = 0x55, u[2][FTL_PLANE_SECS][3];
    if (phys == 0)
    {
        b3 = page0_gen(FTL_E_PAIR(zn->map[lb])) + 1;
    }
    spare_data(u, z, lb, page, b3);
    TRACE("write z%d lb%d page %d -> slot %d pair %03x phys %d\n", z, lb, page,
          slot, FTL_E_PAIR(log->pair), phys);
    while (sp_program(FTL_E_PAIR(log->pair), phys, data, u))
    {
        if ((rc = replace_pair(z, &log->pair, phys)))
        {
            return rc;
        }
    }
    lmap[z][slot].map[page] = 0xf000 | phys;
    lmap[z][slot].dirty = 1;
    lmap[z][slot].unsealed = 1;
    log->last = phys;
    log_touch(z, slot);
    zn->changed = 1;
    ftl_stats.sp_writes++;
    return FTL_OK;
}

static int wb_flush_entry(int i)
{
    if (wb[i].sp < 0)
    {
        return FTL_OK;
    }
    uint32_t sp = wb[i].sp;
    wb[i].sp = -1;
    if (wb[i].mask != (1u << FTL_SP_SECS) - 1)
    {
        /* fill in the sectors not written from the current location */
        static uint8_t old[FTL_SP_SIZE];
        read_superpage(sp, 0, FTL_SP_SECS, old);
        for (int s = 0; s < FTL_SP_SECS; s++)
        {
            if (!(wb[i].mask & (1u << s)))
            {
                memcpy(wb_buf[i] + s * FTL_SEC_SIZE, old + s * FTL_SEC_SIZE,
                       FTL_SEC_SIZE);
            }
        }
    }
    return write_sp(sp, wb_buf[i]);
}

/* all of them, in superpage order (keeps a log block in order) */
static int wb_flush(void)
{
    for (;;)
    {
        int i = -1;
        for (int j = 0; j < FTL_WB_ENTRIES; j++)
        {
            if (wb[j].sp >= 0 && (i < 0 || wb[j].sp < wb[i].sp))
            {
                i = j;
            }
        }
        if (i < 0)
        {
            return FTL_OK;
        }
        int rc = wb_flush_entry(i);
        if (rc)
        {
            return rc;
        }
    }
}

/* the entry holding sp; a new one if none (a free one, else the least
 * recently used, written first) */
static int wb_get(uint32_t sp, int *idx)
{
    int i, lru = 0;
    for (i = 0; i < FTL_WB_ENTRIES; i++)
    {
        if (wb[i].sp == (int32_t)sp)
        {
            *idx = i;
            return FTL_OK;
        }
    }
    for (i = 0; i < FTL_WB_ENTRIES; i++)
    {
        if (wb[i].sp < 0)
        {
            break;
        }
        if (wb[i].age < wb[lru].age)
        {
            lru = i;
        }
    }
    if (i == FTL_WB_ENTRIES)
    {
        int rc = wb_flush_entry(lru);
        if (rc)
        {
            return rc;
        }
        i = lru;
    }
    wb[i].sp = sp;
    wb[i].mask = 0;
    *idx = i;
    return FTL_OK;
}

int ftl_write(uint32_t sector, uint32_t count, const void *buf)
{
    const uint8_t *p = buf;
    int rc;
    if (readonly)
    {
        return FTL_ERR_RO;
    }
    while (count)
    {
        uint32_t sp = sector / FTL_SP_SECS;
        int first = sector % FTL_SP_SECS;
        int n = FTL_SP_SECS - first;
        if ((uint32_t)n > count)
        {
            n = count;
        }
        if (n == FTL_SP_SECS)
        {
            for (int i = 0; i < FTL_WB_ENTRIES; i++)
            {
                if (wb[i].sp == (int32_t)sp)
                {
                    wb[i].sp = -1;      /* all of it is written now */
                }
            }
            write_run = count / FTL_SP_SECS;
            if (write_run > FTL_PPB - (int)(sp % FTL_PPB))
            {
                write_run = FTL_PPB - sp % FTL_PPB;
            }
            rc = write_sp(sp, p);
            write_run = 0;
            if (rc)
            {
                return rc;
            }
        }
        else
        {
            int i;
            if ((rc = wb_get(sp, &i)))
            {
                return rc;
            }
            memcpy(wb_buf[i] + first * FTL_SEC_SIZE, p, n * FTL_SEC_SIZE);
            wb[i].mask |= ((1u << n) - 1) << first;
            wb[i].age = ++wb_clock;
            if (wb[i].mask == (1u << FTL_SP_SECS) - 1)
            {
                /* completed by this call: a stream if whole superpages
                 * follow in the same logical block */
                write_run = 1 + (count - n) / FTL_SP_SECS;
                if (write_run > FTL_PPB - (int)(sp % FTL_PPB))
                {
                    write_run = FTL_PPB - sp % FTL_PPB;
                }
                rc = wb_flush_entry(i);
                write_run = 0;
                if (rc)
                {
                    return rc;
                }
            }
        }
        p += n * FTL_SEC_SIZE;
        sector += n;
        count -= n;
    }
    return FTL_OK;
}

int ftl_flush(void)
{
    if (readonly)
    {
        return FTL_OK;
    }
    int rc = wb_flush();
    if (rc)
    {
        return rc;
    }
    for (int z = 0; z < FTL_ZONES; z++)
    {
        for (int slot = 0; slot < FTL_LOGS; slot++)
        {
            if (lmap[z][slot].unsealed &&
                ((rc = lmap_select(z, slot)) || (rc = seal(z, slot))))
            {
                return rc;
            }
        }
    }
    for (int z = 0; z < FTL_ZONES; z++)
    {
        int dirty = ftl_zone[z].changed;
        for (int slot = 0; slot < FTL_LOGS && !dirty; slot++)
        {
            dirty = ftl_zone[z].log[slot].lb != 0xffff && lmap[z][slot].dirty;
        }
        if (dirty && (rc = zone_save(z)))
        {
            return rc;
        }
    }
    return FTL_OK;
}

/* ---- bad spots ---- */

int ftl_retire_pair(int pair)
{
    if (readonly)
    {
        return FTL_ERR_RO;
    }
    if (pair < FTL_FIRST_PAIR || pair >= FTL_PAIRS)
    {
        return FTL_ERR_RANGE;
    }
    int rc = wb_flush();
    if (rc)
    {
        return rc;
    }

    int z, lb = -1, slot = -1, fidx = -1;
    for (z = 0; z < FTL_ZONES; z++)
    {
        struct ftl_zone *zn = &ftl_zone[z];
        if (zn->table_pair == pair)
        {
            return FTL_ERR_RANGE;       /* table blocks are not moved */
        }
        for (int i = 0; i < FTL_LB_PER_ZONE && lb < 0; i++)
        {
            if (FTL_E_PAIR(zn->map[i]) == pair)
            {
                lb = i;
            }
        }
        for (int i = 0; i < FTL_LOGS && lb < 0; i++)
        {
            if (zn->log[i].lb != 0xffff && FTL_E_PAIR(zn->log[i].pair) == pair)
            {
                lb = zn->log[i].lb;
            }
        }
        for (int i = 0; i < FTL_FREE_PER_ZONE && lb < 0 && fidx < 0; i++)
        {
            if (FTL_E_PAIR(zn->freelist[i]) == pair)
            {
                fidx = i;
            }
        }
        if (lb >= 0 || fidx >= 0)
        {
            break;
        }
    }
    if (z == FTL_ZONES)
    {
        return marked_bad(pair) ? FTL_OK : retire_bad(pair);
    }

    /* a power cut from here on leaves a dirty zone: BREC (and our mount)
     * rebuild it, and the old block is either still the only copy or
     * marked bad */
    struct ftl_zone *zn = &ftl_zone[z];
    if (!zn->marked && (rc = zone_mark(z)))
    {
        return rc;
    }
    if (fidx >= 0)
    {
        zn->freelist[fidx] = ENT_NONE;
        zn->changed = 1;
        rc = retire_bad(pair);
    }
    else
    {
        slot = find_log(z, lb);
        if (slot >= 0 && (rc = lmap_select(z, slot)))
        {
            return rc;
        }
        rc = merge_full(z, lb, slot, pair);
    }
    int frc = ftl_flush();
    if (!rc)
    {
        ftl_stats.retired++;
    }
    return rc ? rc : frc;
}

int ftl_drop_bad_free(void)
{
    if (readonly)
    {
        return FTL_ERR_RO;
    }
    int n = 0;
    for (int z = 0; z < FTL_ZONES; z++)
    {
        struct ftl_zone *zn = &ftl_zone[z];
        for (int i = 0; i < FTL_FREE_PER_ZONE; i++)
        {
            int pair = FTL_E_PAIR(zn->freelist[i]);
            if (pair == FTL_NO_PAIR || (erased[pair >> 3] & (1 << (pair & 7))) ||
                !marked_bad(pair))
            {
                continue;
            }
            zn->freelist[i] = ENT_NONE;
            zn->changed = 1;
            ftl_stats.bad_dropped++;
            n++;
        }
    }
    int rc = ftl_flush();
    return rc ? rc : n;
}

int ftl_disk_read(int disk, uint32_t sector, uint32_t count, void *buf)
{
    if (disk < 0 || disk >= FTL_DISKS || sector + count > ftl_disk[disk].size)
    {
        return FTL_ERR_RANGE;
    }
    return ftl_read(ftl_disk[disk].start + sector, count, buf);
}

int ftl_disk_write(int disk, uint32_t sector, uint32_t count, const void *buf)
{
    /* the OF refuses writes to the firmware copies */
    if (disk < 2 || disk >= FTL_DISKS || sector + count > ftl_disk[disk].size)
    {
        return FTL_ERR_RANGE;
    }
    return ftl_write(ftl_disk[disk].start + sector, count, buf);
}

#ifdef FTL_HOST_SIM
/* superpage sp held in the write buffer (not on flash yet) */
int ftl_test_wb_held(uint32_t sp)
{
    for (int i = 0; i < FTL_WB_ENTRIES; i++)
    {
        if (wb[i].sp == (int32_t)sp)
        {
            return 1;
        }
    }
    return 0;
}
#endif
