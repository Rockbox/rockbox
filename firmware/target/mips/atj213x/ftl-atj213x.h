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
 ****************************************************************************/
#ifndef FTL_ATJ213X_H
#define FTL_ATJ213X_H

#include <stdint.h>

/* Flash translation layer compatible with the ATJ2135/2137 OF NAND driver
 * (NAND96R1.DRV) and the boot time table rebuild in BREC96R1, see
 * atj2137_ftl.md. Geometry of the E150 chip:
 *   superpage    = 2 planes x 8 sectors (physical pair p = blocks 2p, 2p+1)
 *   logical blk  = 128 superpages = 1MiB
 *   zone         = 954 logical blocks, 4 zones
 * All OF disks (firmware copies, hidden, user) share one logical sector
 * space, their sizes are in the firmware image header at +0x80. */

#define FTL_SEC_SIZE        512
#define FTL_PLANE_SECS      8
#define FTL_SP_SECS         16      /* sectors per superpage */
#define FTL_SP_SIZE         (FTL_SP_SECS * FTL_SEC_SIZE)
#define FTL_PPB             128     /* superpages per logical block */
#define FTL_LB_SECS         (FTL_SP_SECS * FTL_PPB)
#define FTL_ZONES           4
#define FTL_LB_PER_ZONE     954
#define FTL_FREE_PER_ZONE   (1023 - FTL_LB_PER_ZONE)
#define FTL_LOGS            8       /* log blocks per zone */
#define FTL_PAIRS           4096
#define FTL_FIRST_PAIR      8       /* below: boot area */
#define FTL_TABLE_AREA      0x30    /* table blocks live in pairs 8..0x2f */
#define FTL_NO_PAIR         0xfff
#define FTL_DISKS           8

/* Physical NAND access, provided by the platform (nand-atj213x.c on target,
 * the simulator on host). blk is a physical block, sectors are 512 bytes,
 * user is 3 bytes per sector (the ECC protected spare bytes).
 *
 * read:    sectors not in secmask are skipped. Returns the largest number of
 *          corrected bits, or -1 if any requested sector is uncorrectable
 *          (its data is returned as read). Erased sectors read back as 0xff
 *          with 0xff user bytes.
 * program: all 8 sectors of the page. Returns 0, or -1 on program failure.
 * erase:   returns 0, or -1 on erase failure. */
int atjnand_read(int blk, int page, unsigned secmask, uint8_t *data,
                 uint8_t (*user)[3]);
int atjnand_program(int blk, int page, const uint8_t *data,
                    const uint8_t (*user)[3]);
int atjnand_erase(int blk);
/* both planes of pair blk/2: blocks blk and blk + 1, the same page, with
 * one two-plane program / erase (one tPROG / tBERS). data: 2 x 4 KiB, user:
 * the user bytes per plane and sector. 0 or -1 if either plane failed. */
int atjnand_program_pair(int blk, int page, const uint8_t *data,
                         const uint8_t (*user)[FTL_PLANE_SECS][3]);
int atjnand_erase_pair(int blk);
/* the same program over a page already written, to set a status byte (bad
 * or dead block mark): no read back, the old data stays and its parity no
 * longer fits. The result is only the chip's status, which may well say
 * failed. */
int atjnand_mark_pair(int blk, int page, const uint8_t *data,
                      const uint8_t (*user)[FTL_PLANE_SECS][3]);

/* MLC paired pages: programming an upper page can destroy the lower page it
 * shares cells with when power is lost during it, and the lower page was
 * written earlier. The real table of the E150 chip (Micron 2c d7 94 3e) is
 * not known yet; MICRON is the usual 2-bit layout (lower pages 0-3, 6, 7,
 * 10, 11, ..., upper page p pairs p-4 for p < 8 and p-6 above). With NONE
 * the FTL takes no precautions. */
enum ftl_pairing {
    FTL_PAIRING_NONE,
    FTL_PAIRING_MICRON,
    FTL_PAIRING_OFFSET,     /* odd page p pairs p-1, for the simulator */
};
extern int ftl_pairing;

/* table entries (map, freelist, log pair): wear class in bits 13-15, bit 12
 * set by BREC on rebuild, physical pair in bits 0-11 */
#define FTL_E_PAIR(e)       ((e) & 0xfff)
#define FTL_E_WEAR(e)       ((e) >> 13)

struct ftl_log {
    uint16_t lb;            /* logical block, 0xffff = slot unused */
    uint16_t pair;          /* table entry of the log block */
    uint16_t last;          /* last written page, 0xffff = empty */
};

struct ftl_zone {
    uint16_t map[FTL_LB_PER_ZONE];
    uint16_t freelist[FTL_FREE_PER_ZONE];
    struct ftl_log log[FTL_LOGS];
    /* not stored in the table */
    uint16_t table_pair, table_page;    /* current version (BREC locator) */
    uint8_t marked;                     /* 0x55 dirty page written */
    uint8_t changed;                    /* needs a table save */
    uint8_t rebuilt;                    /* rebuilt from spares at mount */
    uint8_t age[FTL_LOGS], agectr;      /* log slot LRU */
    uint16_t free_rr;                   /* freelist round robin position */
};

struct ftl_disk {
    uint32_t start;
    uint32_t size;
};

enum ftl_err {
    FTL_OK = 0,
    FTL_ERR_NOTABLE = -1,   /* no valid zone table */
    FTL_ERR_ECC = -2,       /* uncorrectable read */
    FTL_ERR_RANGE = -3,
    FTL_ERR_NOHDR = -4,     /* no firmware image header with disk table */
    FTL_ERR_IO = -5,        /* program/erase failed and could not recover */
    FTL_ERR_NOSPACE = -6,   /* freelist empty */
    FTL_ERR_RO = -7,        /* mounted read-only */
};

/* statistics, for tests and the debug screen */
struct ftl_stats {
    uint32_t sp_reads, log_hits, corrected, uncorrectable;
    uint32_t logmap_pages, logmap_scans, logmap_badpages;
    uint32_t sp_writes, log_allocs, map_pages, table_saves, dirty_marks;
    uint32_t merge_switch, merge_compact, merge_full;
    uint32_t prog_fail, erase_fail, bad_marked;
    uint32_t rebuilt_zones, rebuild_erased, pre_erase;
    uint32_t seals, seal_pages;     /* paired page protection */
    uint32_t log_fallbacks;         /* unreadable log page, older copy used */
    uint32_t logmap_fixed;          /* map page replaced after a power cut */
    uint32_t retired;               /* pairs taken out by ftl_retire_pair */
    uint32_t bad_dropped;           /* bad marked pairs found in a freelist */
    uint32_t copy_ecc_fail;         /* pages copied with uncorrectable sectors */
    uint32_t prefills, prefill_pages; /* logs started mid-block by a stream */
};

extern struct ftl_zone ftl_zone[FTL_ZONES];
extern struct ftl_disk ftl_disk[FTL_DISKS];
extern struct ftl_stats ftl_stats;

/* mount = BREC flash init: zones with a dirty or broken table are rebuilt
 * from the spare bytes and a clean table version is written. Read-only:
 * the rebuild is done in RAM only and nothing is ever written. */
int ftl_mount(int readonly);
int ftl_read(uint32_t sector, uint32_t count, void *buf);
int ftl_write(uint32_t sector, uint32_t count, const void *buf);
/* write the buffered superpage, log page maps and the zone tables. Data
 * written before a flush survives any later power loss; data written after
 * it can also come back as an earlier version written after that flush
 * (never older than the flush) when a power cut hits paired pages. */
int ftl_flush(void);
int ftl_disk_read(int disk, uint32_t sector, uint32_t count, void *buf);
int ftl_disk_write(int disk, uint32_t sector, uint32_t count, const void *buf);
/* take a physical pair out of use: its logical block (data and log block
 * merged) is copied to a fresh pair, sectors that do not decode as read,
 * and the pair gets the bad block mark; a free pair just leaves the
 * freelist. Tables are flushed. Not for table blocks (FTL_ERR_RANGE). A
 * power cut leaves either the old state or the new one. */
int ftl_retire_pair(int pair);
/* remove bad marked pairs from the freelists (the OF leaves them there and
 * would use them). Returns the number removed or an error. */
int ftl_drop_bad_free(void);
/* a pair was used outside the FTL: erase it again before use */
void ftl_forget_erased(int pair);

#endif
