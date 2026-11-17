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

/* The OF's user disk (FTL disk 7, FAT32) as a Rockbox drive. The FTL is
 * mounted read-write; if that fails (a rebuild that can not write) it is
 * mounted read-only, writes are refused and USB reports the drive write
 * protected. A NAND that does not mount leaves an empty drive; storage init
 * must not fail, the SD card has to work anyway.
 *
 * Writes are durable once the FTL is flushed (the buffered superpage, log
 * page maps, zone tables, MLC paired page seals). That happens after
 * FLUSH_IDLE without writes, at the latest FLUSH_MAX after the first unflushed
 * write, on storage_flush() (shutdown, USB eject) and around USB mode. A
 * power cut before that loses the unflushed writes only: BREC (and our
 * mount) rebuild the dirty zones from the spare bytes. */

#include "config.h"
#include "system.h"
#include "kernel.h"
#include "storage.h"
#include "ftl-atj213x.h"
#include "nand-atj213x.h"
#if CONFIG_RTC == RTC_ATJ213X
#include "rtc-atj213x.h"
#endif
#include <string.h>

#define USER_DISK   7

#define FLUSH_IDLE  HZ
#define FLUSH_MAX   (10*HZ)

static struct mutex ftl_mtx;
static long last_activity;
int atj_ftl_mount_rc = 1;      /* for the debug screen, 1 = not tried */
int atj_ftl_mounted_ro = 1;      /* for the debug screen too */
static bool dirty;              /* written since the last flush */
static long dirty_since;

/* (re)mount, called with the mutex; pending writes go out first */
static int remount(int ro)
{
    if (atj_ftl_mount_rc == FTL_OK && !atj_ftl_mounted_ro && dirty)
    {
        ftl_flush();
        dirty = false;
    }
    int rc = ftl_mount(ro);
    atj_ftl_mounted_ro = ro;
    return rc;
}

/* the drive's normal mode; a read-write mount that fails (a rebuild that
 * can not write) still leaves the data readable */
static int normal_mount(void)
{
    int rc = remount(0);
    if (rc != FTL_OK)
    {
        rc = remount(1);
    }
    return rc;
}

int nand_read_sectors(IF_MD(int drive,) sector_t start, int count, void* buf)
{
    IF_MD((void)drive);
    if (atj_ftl_mount_rc != FTL_OK)
    {
        return -1;
    }
    mutex_lock(&ftl_mtx);
    int rc = ftl_disk_read(USER_DISK, start, count, buf);
    last_activity = current_tick;
    mutex_unlock(&ftl_mtx);
    return rc < 0 ? rc : 0;
}

int nand_write_sectors(IF_MD(int drive,) sector_t start, int count,
                       const void* buf)
{
    IF_MD((void)drive);
    if (atj_ftl_mount_rc != FTL_OK || atj_ftl_mounted_ro)
    {
        return -1;
    }
    mutex_lock(&ftl_mtx);
    if (!dirty)
    {
        dirty = true;
        dirty_since = current_tick;
    }
    int rc = ftl_disk_write(USER_DISK, start, count, buf);
    last_activity = current_tick;
    mutex_unlock(&ftl_mtx);
    return rc < 0 ? rc : 0;
}

bool nand_readonly(IF_MD_NONVOID(int drive))
{
    IF_MD((void)drive);
    return atj_ftl_mount_rc != FTL_OK || atj_ftl_mounted_ro;
}

static int flush(void)
{
    int rc = 0;
    mutex_lock(&ftl_mtx);
    if (dirty && atj_ftl_mount_rc == FTL_OK && !atj_ftl_mounted_ro)
    {
        rc = ftl_flush();
        if (rc == FTL_OK)
        {
            dirty = false;
        }
    }
    mutex_unlock(&ftl_mtx);
    return rc < 0 ? rc : 0;
}

#ifdef HAVE_STORAGE_FLUSH
int nand_flush(void)
{
    return flush();
}
#endif

void nand_get_info(IF_MD(int drive,) struct storage_info *info)
{
    IF_MD((void)drive);
    info->sector_size = FTL_SEC_SIZE;
    info->num_sectors = atj_ftl_mount_rc == FTL_OK ? ftl_disk[USER_DISK].size : 0;
    info->vendor = "iriver";
    info->product = "E150 internal";
    info->revision = "0.1";
}

#if CONFIG_RTC == RTC_ATJ213X
/* The OF's settings (VRAM.DRV) are in FTL disk 2: its record at 0x400
 * starts with 0xdead and holds the time offset (sysTimeOff, seconds added
 * to the RTC) at +0x46. The OF reads it at boot and writes its copy back,
 * so an offset stored here is the OF's time too. Nothing else in the record
 * is touched. */
#define VRAM_DISK           2
#define VRAM_COMVAL         0x400
#define VRAM_COMVAL_MAGIC   0xdead
#define VRAM_SYSTIMEOFF     0x46

static uint8_t vram_sec[FTL_SEC_SIZE] STORAGE_ALIGN_ATTR;

/* the sector of the record, the record in it; NULL if it is not there.
 * Called with the mutex. */
static uint8_t *vram_comval_read(void)
{
    if (ftl_disk_read(VRAM_DISK, VRAM_COMVAL / FTL_SEC_SIZE, 1, vram_sec) < 0)
    {
        return NULL;
    }
    uint8_t *rec = vram_sec + VRAM_COMVAL % FTL_SEC_SIZE;
    if ((rec[0] | (rec[1] << 8)) != VRAM_COMVAL_MAGIC)
    {
        return NULL;
    }
    return rec;
}

/* rtc-atj213x.c: a new time is a new offset; 0 if it is stored */
static int store_of_time_offset(int32_t offset)
{
    if (atj_ftl_mount_rc != FTL_OK || atj_ftl_mounted_ro)
    {
        return -1;
    }
    int rc = -1;
    mutex_lock(&ftl_mtx);
    uint8_t *rec = vram_comval_read();
    if (rec != NULL)
    {
        uint8_t *p = rec + VRAM_SYSTIMEOFF;
        p[0] = offset;
        p[1] = offset >> 8;
        p[2] = offset >> 16;
        p[3] = offset >> 24;
        if (!dirty)
        {
            dirty = true;
            dirty_since = current_tick;
        }
        rc = ftl_disk_write(VRAM_DISK, VRAM_COMVAL / FTL_SEC_SIZE, 1, vram_sec);
        last_activity = current_tick;
    }
    mutex_unlock(&ftl_mtx);
    return rc < 0 ? -1 : 0;
}

static void read_of_time_offset(void)
{
    mutex_lock(&ftl_mtx);
    uint8_t *rec = vram_comval_read();
    mutex_unlock(&ftl_mtx);
    if (rec == NULL)
    {
        return;
    }
    const uint8_t *p = rec + VRAM_SYSTIMEOFF;
    rtc_atj213x_set_offset((int32_t)(p[0] | (p[1] << 8) | (p[2] << 16) |
                                     ((uint32_t)p[3] << 24)),
                           store_of_time_offset);
}
#endif

int nand_init(void)
{
    mutex_init(&ftl_mtx);
    if (atjnand_init())
    {
        atj_ftl_mount_rc = FTL_ERR_IO;
        return 0;
    }
    atj_ftl_mount_rc = normal_mount();
#if CONFIG_RTC == RTC_ATJ213X
    if (atj_ftl_mount_rc == FTL_OK)
    {
        read_of_time_offset();
    }
#endif
    return 0;
}

int nand_num_drives(int first_drive)
{
    (void)first_drive;
    return 1;
}


int nand_spinup_time(void)
{
    return 0;
}

long nand_last_disk_activity(void)
{
    return last_activity;
}

int nand_event(long id, intptr_t data)
{
    /* the storage thread, every HZ/2 */
    if (id == Q_STORAGE_TICK && dirty &&
        (TIME_AFTER(current_tick, last_activity + FLUSH_IDLE) ||
         TIME_AFTER(current_tick, dirty_since + FLUSH_MAX)))
    {
        flush();
    }
    else if (id == SYS_USB_CONNECTED)
    {
        flush();
        /* keep getting ticks in USB mode: what the host writes is flushed
         * when it pauses, it may never eject */
        STG_EVENT_ASSERT_ACTIVE(STORAGE_NAND_BIT);
        return 0;
    }
    else if (id == SYS_USB_DISCONNECTED)
    {
        flush();
    }
    return storage_event_default_handler(id, data, last_activity, STORAGE_NAND_BIT);
}

void nand_spindown(int seconds)
{
    (void)seconds;
}

void nand_sleepnow(void)
{
}

void nand_spin(void)
{
}

void nand_enable(bool on)
{
    (void)on;
}
