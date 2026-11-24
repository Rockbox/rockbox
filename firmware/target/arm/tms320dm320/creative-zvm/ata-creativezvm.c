/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2008 by Maurus Cuelenaere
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

#include "config.h"
#include "cpu.h"
#include "kernel.h"
#include "thread.h"
#include "system.h"
#include "power.h"
#include "panic.h"
#include "ata-driver.h"
#include "dm320.h"
#include "ata.h"
#include "storage.h"
#include <stdio.h>
#include "string.h"
#include "core_alloc.h"
#include "logf.h"
#include "ata-defines.h"

#undef ata_read_sectors
#undef ata_write_sectors
#undef ata_get_info

/*
 * Waits use sleep(), not udelay(): udelay() on this SoC is unsuitable for long
 * delays (see system-dm320.c) and the callers below ask for 150ms and 10ms.
 * In the bootloader, where these run with interrupts off, system-target.h
 * provides a SLEEP_KERNEL_HOOK for CREATIVE_ZVx that spins on switch_thread()
 * instead of blocking.
 */
static void sleep_ms(int ms)
{
    sleep(ms*HZ/1000);
}

/*
 * The configs define HAVE_ATA_POWER_OFF, but switching the disk's power is
 * not implemented: ide_power_enable() does nothing and ide_powered() is
 * always true, so the disk is never powered down and the wake-up path only
 * re-initialises a drive that never stopped. That costs some battery and
 * redundant re-initialisation.
 */
void ide_power_enable(bool on)
{
    (void)on;
}

inline bool ide_powered()
{
    return true;
}

void ata_reset(void)
{
    int old_level = disable_irq_save();
    if(!ide_powered())
    {
        ide_power_enable(true);
        sleep_ms(150);
    }
    else
    {
        IO_GIO_BITSET0 = (1 << 5);
        IO_GIO_BITCLR0 = (1 << 3);
        sleep_ms(1);
    }
    IO_GIO_BITCLR0 = (1 << 5);
    sleep_ms(10);
    IO_GIO_BITSET0 = (1 << 3);

    /* Bounded wait for the device to report ready: spinning forever with
     * interrupts disabled would hang silently, and SD or mSATA adapters vary
     * in how they drive STATUS during reset. 3 s is far longer than solid
     * state storage needs and within the ATA worst case for spinning media.
     * Falling out is not fatal: ata_hard_reset() in ata.c checks the device
     * again with its own timeout, so a failure is reported there. */
    {
        /* Tick-based: sleep_ms() rounds to whole ticks, so an iteration count
         * would not correspond to wall time. */
        long timeout = current_tick + 3*HZ;

        while(!(ATA_COMMAND & STATUS_RDY)
              && TIME_BEFORE(current_tick, timeout))
            sleep_ms(10);

        if(!(ATA_COMMAND & STATUS_RDY))
            logf("ata_reset: timed out waiting for STATUS_RDY");
    }

    restore_irq(old_level);
}

void ata_enable(bool on)
{
    (void)on;
    return;
}

bool ata_is_coldstart(void)
{
    return true;
}

void ata_device_init(void)
{
    IO_INTC_EINT1 |= INTR_EINT1_EXT2;   /* enable GIO2 interrupt */
    return;
}

void GIO2(void)
{
#ifdef DEBUG
    logf("GIO2 interrupt...");
#endif
    IO_INTC_IRQ1 = INTR_IRQ1_EXT2; /* Mask GIO2 interrupt */
    return;
}

/*
 ---------------------------------------------------------------------------
 CreativeFileSystem parsing/handling code
 ---------------------------------------------------------------------------
 */

/* Number of CFS clusters (0x8000 bytes each) spanned by a file of x bytes.
 * This is an element count, not a byte count: multiply by sizeof(uint32_t)
 * when allocating. */
#define VFAT_CLUSTER_COUNT(x) ( (x)/0x8000 + 1 )

/* Largest VFAT volume the bootloader can map. It has no buflib, so its map is
 * a fixed array of 4 bytes per 32 KB cluster. */
/* The bootloader's memory is tight (code and data live in the 1 MB below the
 * load buffer); 1 GB of mapped volume costs 128 KB of .bss. */
#define VFAT_MAX_VOLUME_SIZE  (1ULL*1024*1024*1024)
#define VFAT_MAX_CLUSTERS \
        ((unsigned long)(VFAT_MAX_VOLUME_SIZE/0x8000) + 1)

/* Returned by map_sector() when a sector cannot be mapped. Deliberately not 0:
 * sector 0 is the MBLK partition header, so a bad mapping that fell back to 0
 * would send a write straight through the partition table. Out of range makes
 * the ATA layer reject the request instead. */
#define CFS_BAD_SECTOR        ((sector_t)-1)

extern int ata_read_sectors(IF_MD(int drive,) sector_t start, int count, void* buf);
extern int ata_write_sectors(IF_MD(int drive,) sector_t start, int count, const void* buf);

/* 32-bit fields: this target cannot handle 64-bit sector numbers */

struct main_header
{
    char mblk[4];
    unsigned int sector_size;
    long long disk_size;
    struct partition_header
    {
        unsigned long end;
        unsigned long start;
        char name[8];
    } partitions[31];
};

struct cfs_header
{
    unsigned int unk;
    unsigned int unk2;
    unsigned int sector_size;
    unsigned int unk4;
    unsigned int unk5;
    char identifier[4];
    unsigned int first_inode;
    unsigned int unk8;
    unsigned int unk9;
    unsigned int unk10;
    unsigned int unk11;
};

struct cfs_inode
{
    unsigned char magic[4];
    unsigned int number;
    unsigned int parent;
    unsigned int unk;
    unsigned int type;
    unsigned int created_time;
    unsigned int lastmodified_time;
    unsigned int unk2;
    unsigned int first_class_chain[12];
    unsigned int unk3;
    unsigned int unk4;
    unsigned int second_class_chain_first_cluster;
    unsigned int unk9;
    unsigned int unk10;
    unsigned int second_class_chain_second_cluster;
    unsigned int unk11;
    unsigned int unk12;
    unsigned int unk13;
    unsigned int filesize;
    unsigned int serial_number;
    unsigned int number_of_metadata_records;
};

struct cfs_direntry
{
    unsigned char identifier[4];
    unsigned int unk;
    unsigned int items;
    unsigned int unk2;
    unsigned char maxlen[2];
    unsigned char padding[202];
    /* struct cfs_direntry_item _items[items]; */
};
struct cfs_direntry_item
{
    unsigned int inode_number;
    unsigned short strlen;
    unsigned short bytesperchar;
    char string[32];
};

static bool cfs_inited = false;
/* First sector of the CFS partition (== CFS_START/512). map_sector() runs long
 * after cfs_init() returns, where the MBLK header that the CFS_START macro
 * depends on is out of scope, so it has to be cached here. This was previously
 * declared and read but never assigned anywhere, leaving every mapped read
 * short by the entire CFS partition base. */
static unsigned long cfs_start;
/* Number of valid entries in the cluster map. */
static unsigned long cfs_map_count;
/* Clusters belonging to vf_00 (the FAT system area), and the volume sector at
 * which the FAT data area -- stored from the start of vf_01 -- begins. 0 =
 * plain linear map (see the note at the end of cfs_init()). */
static unsigned long cfs_vf0_count;
static unsigned long cfs_vol_sectors;   /* FAT volume size from the BPB */
static unsigned long cfs_data_start;
#ifdef BOOTLOADER
static uint32_t *sectors;
#else
static int sectors_handle;
#endif

/* CFS cluster numbers are 32-bit. map_sector() used to read this map through a
 * sector_t*, and once HAVE_LBA48 made sector_t 64-bit (see mv.h) that folded
 * two entries into every index and returned nonsense. Always go through this
 * accessor so the element type cannot drift again. Re-fetched on every use
 * because buflib may move the allocation across a yield. */
static inline uint32_t* cfs_map(void)
{
#ifdef BOOTLOADER
    return sectors;
#else
    return (uint32_t*)core_get_data(sectors_handle);
#endif
}

#define CFS_START              ( ((hdr->partitions[1].start*hdr->sector_size) \
                                  & ~0xFFFF) + 0x10000 )
/* This
 * used to expand to CFS_START, which reads `hdr` -- and `hdr` points into
 * the same 512-byte `sector` buffer that cfs_init() later reuses for inode
 * reads. After the first such read the "partition start" was whatever the
 * inode held at that offset, so every later cluster address was garbage
 * (the second file's size came back 0 and the chains were read from a
 * random place). Use the value cached in cfs_start right after the MBLK
 * read instead. Only valid once cfs_start is set. */
#define CFS_CLUSTER2CLUSTER(x) ( cfs_start + ((unsigned long)(x)-1)*64 )

/* Limited version of UCS-2LE -> ASCII.
 *
 * Bounded to the 32-byte (16 character) string field of struct
 * cfs_direntry_item, which is what both call sites pass. */
static char* ucs2letostring(unsigned char* s)
{
    static char res[17];
    int i;

    for(i = 0; i < 16; i++)
    {
        /* The terminator is a zero *pair*, not a single zero byte */
        if(s[i*2] == 0 && s[i*2 + 1] == 0)
            break;

        res[i] = s[i*2]; /* low byte only: the ASCII subset of UCS-2LE */
    }
    res[i] = '\0';

    return res;
}

/* A usable chain pointer -- the same rule the entry loops below already apply
 * to every chain ENTRY (not 0, low word not 0xFFFF). The chain BLOCK pointers
 * were read unconditionally: an unused one (0 or 0xFFFFFFFF) sent the read to
 * an arbitrary place, and whatever came back was then treated as up to 8192
 * more cluster pointers, each read in turn -- a walk of hundreds of MB of
 * mostly failing reads, which looks exactly like a hang. */
#define CFS_VALID(c)  ((c) != 0 && ((c) & 0xFFFF) != 0xFFFF)

#ifndef BOOTLOADER
unsigned int zvm_cfs_root;   /* inode of the CFS root directory */
#endif

static void cfs_init(void)
{
    unsigned int first_inode;
    struct main_header *hdr;
    struct cfs_header *cfs;
    struct cfs_inode *root_inode, *vfat_inode, *inode;
    struct cfs_direntry *root_direntry, *vfat_direntry;
    struct cfs_direntry_item *root_direntry_items, *vfat_direntry_items;
    unsigned int i, j, k, vfat_inode_nr=0, vfat_sector_count;
    /* Zero-initialised: the fill loop below only writes the entries it finds,
     * and the consumer loop scans for a terminating 0. */
    unsigned int vfat_inodes_nr[10] = {0};
    uint32_t *smap;
    unsigned char sector[512];
    static unsigned int vfat_data[2][0x8000];
    static unsigned char sector2[0x8000];

    if(cfs_inited)
        return;

    /* Read MBLK */
    _ata_read_sectors(0, 1, &sector);
    hdr = (struct main_header*)&sector;

    /* Cache the CFS partition base for map_sector(): the CFS_START macro reads
     * `hdr`, which is local to this function. */
    cfs_start = CFS_START/512;

    logf("CFS is at 0x%x [0x%x]", CFS_START, CFS_START/512);

    /* Read CFS header */
    _ata_read_sectors(cfs_start, 64, &sector2);
    cfs = (struct cfs_header*)&sector2;

    /* Layout seen on a card with firmware 1.41.01:
     *   00: 00000000 00000000 311012dd 00800000 c9983b00
     *   14: 80000000 "1SFB"   12000000 40000000 ...
     * The identifier is at 0x18 and the root inode number (0x12) at 0x1c --
     * each 4 bytes later than struct cfs_header has them. With the struct's
     * offsets "first_inode" read the identifier itself (0x42465331), which
     * sent the root read far off the card. Use the layout the identifier
     * shows; fall back to the struct only if it is at the old place. */
    if(memcmp(&sector2[0x18], "1SFB", 4) == 0)
        first_inode = sector2[0x1c] | (sector2[0x1d] << 8)
                    | (sector2[0x1e] << 16)
                    | ((unsigned int)sector2[0x1f] << 24);
    else
        first_inode = cfs->first_inode;
#ifndef BOOTLOADER
    zvm_cfs_root = first_inode;
#endif

    logf("First inode = 0x%x", first_inode);

    /* Read root inode */
    _ata_read_sectors(CFS_CLUSTER2CLUSTER(first_inode), 64, &sector2);
    root_inode = (struct cfs_inode*)&sector2;

    logf("Root inode = 0x%x", root_inode);

    logf("0x%x 0x%x", CFS_CLUSTER2CLUSTER(root_inode->first_class_chain[0]), root_inode->first_class_chain[0]);

    /* Read root inode's first sector */
    _ata_read_sectors(CFS_CLUSTER2CLUSTER(root_inode->first_class_chain[0]), 64, &sector2);
    root_direntry = (struct cfs_direntry*)&sector2;
    root_direntry_items = (struct cfs_direntry_item*)(&sector2[0]+sizeof(struct cfs_direntry));

    logf("0x%x", root_direntry->identifier);

    logf("%d", root_direntry->items);

    /* Search VFAT inode. The item count is off disk: keep the walk inside the
     * one cluster that was read. */
    for(i=0; i < root_direntry->items &&
             i < (sizeof(sector2) - sizeof(struct cfs_direntry))
                 / sizeof(struct cfs_direntry_item); i++)
    {
        if(root_direntry_items[i].inode_number != 0)
        {
            //logf(" * [%s] at 0x%x", ucs2letostring(&root_direntry_items[i].string[0]), root_direntry_items[i].inode_number);
            if(strcmp(ucs2letostring(&root_direntry_items[i].string[0]), "VFAT") == 0)
                vfat_inode_nr = root_direntry_items[i].inode_number;
        }
    }

    logf("VFAT inode = 0x%x", vfat_inode_nr);

    if(vfat_inode_nr != 0)
    {
        /* Read VFAT inode */
        _ata_read_sectors(CFS_CLUSTER2CLUSTER(vfat_inode_nr), 64, &sector2);
        vfat_inode = (struct cfs_inode*)&sector2;

        /* Read VFAT inode's first sector */
        _ata_read_sectors(CFS_CLUSTER2CLUSTER(vfat_inode->first_class_chain[0]), 64, &sector2);
        vfat_direntry = (struct cfs_direntry*)&sector2;
        vfat_direntry_items = (struct cfs_direntry_item*)(&sector2[0]+sizeof(struct cfs_direntry));

        /* Search for VFAT's subinodes. Bounded by the array as well as by the
         * on-disk item count, which is untrusted; capping i at ARRAYLEN-1
         * keeps a terminating 0 in the last slot for the scan loop below. */
        for(i=0; i < vfat_direntry->items && i < ARRAYLEN(vfat_inodes_nr); i++)
        {
            logf(" * [%s] at 0x%x\n", ucs2letostring(&vfat_direntry_items[i].string[0]), vfat_direntry_items[i].inode_number);
            if(i > 0)
                vfat_inodes_nr[i-1] = vfat_direntry_items[i].inode_number;
        }


        /* Determine size of the VFAT volume.
         * On the test card the VFAT directory holds "VFSYS" (item 0,
         * skipped above), then "vf_00" (inode 0x90, 0x010ffe00 bytes = 544
         * clusters: boot sector + FATs) and "vf_01" (inode 0x2b3, 0x3fdfd000
         * bytes = 32704 clusters: the data area). The volume is those files
         * back to back, each a whole number of clusters (vf_01's first
         * cluster is the FAT root directory, at volume sector 544*64 =
         * 32 reserved + 2 x 17392 FAT sectors). This used to size the map
         * from vfat_inodes_nr[1] alone -- one file -- leaving the tail of
         * the volume unmapped. Add up every file. */
        cfs_map_count = 0;
        for(i=0; i < ARRAYLEN(vfat_inodes_nr) && vfat_inodes_nr[i] != 0; i++)
        {
            _ata_read_sectors(CFS_CLUSTER2CLUSTER(vfat_inodes_nr[i]), 1,
                              &sector);
            inode = (struct cfs_inode*)&sector;
            cfs_map_count += VFAT_CLUSTER_COUNT(inode->filesize);
        }

#ifdef BOOTLOADER
        /*
         * Only the bootloader needs a ceiling: it has no buflib, so its map is
         * a fixed array. The main build allocates for the real volume size
         * below; the removable-disk area is user-allocated, so on a large
         * card it can easily exceed the bootloader's cap.
         *
         * Truncating is safe rather than corrupting (every append is bounds
         * checked), but it means the bootloader can only see the first
         * VFAT_MAX_VOLUME_SIZE of the partition. In practice rockbox.zvm is
         * written early on a freshly formatted volume, so it lands well inside
         * that. If a boot ever fails to find the firmware on a very large
         * partition, raise VFAT_MAX_VOLUME_SIZE -- bootloader BSS sits in the
         * upper 32MB of DRAM with room to grow.
 */
        if(cfs_map_count > VFAT_MAX_CLUSTERS)
        {
            logf("CFS: volume exceeds bootloader map, "
                 "truncating to %lu clusters",
                 (unsigned long)VFAT_MAX_CLUSTERS);
            cfs_map_count = VFAT_MAX_CLUSTERS;
        }
#endif

        logf("VFAT file size: 0x%x (%lu clusters)", inode->filesize,
             cfs_map_count);

#ifndef BOOTLOADER
        /* The sizeof() matters: this used to allocate one BYTE per entry while
         * indexing the result as 32-bit words -- a 4x under-allocation. */
        sectors_handle = core_alloc(cfs_map_count * sizeof(uint32_t));
        if(sectors_handle <= 0)
            panicf("CFS: cannot allocate %lu-entry cluster map",
                   cfs_map_count);
#else
        static uint32_t _sector[VFAT_MAX_CLUSTERS];
        sectors = _sector;
#endif
        smap = cfs_map();

        /* Clear the map. This was memset(&sectors, ...) -- the address of the
         * pointer variable rather than the buffer it points at -- so it wrote
         * megabytes over whatever happened to follow it in memory. */
        memset(smap, 0, cfs_map_count * sizeof(uint32_t));

        /* Read all data sectors' addresses in memory */
        vfat_sector_count = 0;

/* Every append is bounds-checked. The chains come off disk and are untrusted;
 * overrunning the map previously corrupted memory silently. */
#define MAP_ADD(cluster)                                            \
        do {                                                        \
            if(vfat_sector_count >= cfs_map_count)                  \
                goto map_full;                                      \
            smap[vfat_sector_count++] = (cluster);                  \
        } while(0)

        for(i=0; i < ARRAYLEN(vfat_inodes_nr) && vfat_inodes_nr[i] != 0; i++)
        {
            _ata_read_sectors(CFS_CLUSTER2CLUSTER(vfat_inodes_nr[i]), 1,
                              &sector);
            inode = (struct cfs_inode*)&sector;


            /* Read second & third class chain -- only where the inode really
             * has one (see CFS_VALID above); otherwise the block is empty. */
            memset(vfat_data, 0, sizeof(vfat_data));
            if(CFS_VALID(inode->second_class_chain_first_cluster))
                _ata_read_sectors(
                    CFS_CLUSTER2CLUSTER(
                        inode->second_class_chain_first_cluster),
                    64, &vfat_data[0]);
            if(CFS_VALID(inode->second_class_chain_second_cluster))
                _ata_read_sectors(
                    CFS_CLUSTER2CLUSTER(
                        inode->second_class_chain_second_cluster),
                    64, &vfat_data[1]);

            /* First class chain */
            smap = cfs_map();
            for(j=0; j<12; j++)
            {
                if( (inode->first_class_chain[j] & 0xFFFF) != 0xFFFF &&
                     inode->first_class_chain[j] != 0
                  )
                    MAP_ADD(inode->first_class_chain[j]);
            }

            /* Second class chain */
            smap = cfs_map();
            for(j=0; j<0x8000/4; j++)
            {
                if( (vfat_data[0][j] & 0xFFFF) != 0xFFFF &&
                    vfat_data[0][j] != 0
                  )
                    MAP_ADD(vfat_data[0][j]);
            }

            /* Third class chain */
            for(j=0; j<0x8000/4; j++)
            {
                if( (vfat_data[1][j] & 0xFFFF) != 0xFFFF &&
                    vfat_data[1][j] != 0
                  )
                {
                    memset(&vfat_data[0], 0, 0x8000*sizeof(unsigned int));

                    /* Read third class subchain(s) */
                    _ata_read_sectors(CFS_CLUSTER2CLUSTER(vfat_data[1][j]), 64, &vfat_data[0]);

                    smap = cfs_map();
                    for(k=0; k<0x8000/4; k++)
                    {
                        if( (vfat_data[0][k] & 0xFFFF) != 0xFFFF &&
                            vfat_data[0][k] != 0
                          )
                            MAP_ADD(vfat_data[0][k]);
                    }
                }
            }
            if(i == 0)
                cfs_vf0_count = vfat_sector_count;  /* clusters of vf_00 */
        }

map_full:
#undef MAP_ADD
        /* The map only describes as many clusters as were actually collected.
         * */
        if(vfat_sector_count < cfs_map_count)
            cfs_map_count = vfat_sector_count;

        logf("Sector count: %d 0x%x", vfat_sector_count, vfat_sector_count);
        /* Self-check: volume sector 0 must be a FAT boot sector. */
        smap = cfs_map();
        if(vfat_sector_count > 0)
        {
            _ata_read_sectors(CFS_CLUSTER2CLUSTER(smap[0]), 1, &sector);

            /* The volume is NOT vf_00
             * and vf_01 glued end to end. vf_00 holds the FAT "system area"
             * (boot sector, reserved sectors, FATs) and vf_01 holds the DATA
             * area: the root directory (FAT cluster 2, volume sector 4120 per
             * the BPB) was found at vf_01's first sector, and every other
             * directory hit at vf_01 offset = volume sector - 4120. vf_00 is
             * sized for a bigger FAT than this format uses (34815 sectors),
             * so a linear map put the data area 30696 sectors too far on.
             * Take the data start from the BPB and map from there. */
            if(sector[510] == 0x55 && sector[511] == 0xaa)
            {
                unsigned long rsvd = sector[14] | (sector[15] << 8);
                unsigned long nfat = sector[16];
                unsigned long fsz = sector[22] | (sector[23] << 8);
                unsigned long rootent = sector[17] | (sector[18] << 8);
                unsigned long data;
                if(fsz == 0)
                    fsz = sector[36] | (sector[37] << 8) | (sector[38] << 16)
                        | ((unsigned long)sector[39] << 24);
                data = rsvd + nfat * fsz + (rootent * 32 + 511) / 512;
                cfs_vol_sectors = sector[19] | (sector[20] << 8);
                if(cfs_vol_sectors == 0)
                    cfs_vol_sectors = sector[32] | (sector[33] << 8)
                        | (sector[34] << 16)
                        | ((unsigned long)sector[35] << 24);
                if(rsvd > 0 && nfat > 0 && data > 0
                   && data <= (unsigned long)cfs_vf0_count * 64
                   && cfs_vf0_count < vfat_sector_count)
                    cfs_data_start = data;
            }
        }
    }
    else
    {
        /*
         * No VFAT entry in the CFS root. The likely cause is that the player
         * has no removable-disk space
         * allocated.
         *
         * That is exactly the state a disk formatted from Creative's Rescue
         * Mode
         * starts in: the format lays down MBLK, minifs and cfs, but the VFAT
         * volume only exists once space is assigned to the removable disk in
         * the
         * Creative firmware's settings. Rockbox has nothing to mount until
         * then.
         *
         * Say so, rather than leaving a bare "cannot find" on the LCD.
 */
        panicf("CFS: no VFAT volume. Allocate removable-disk space "
               "in the Creative firmware settings, then retry.");
    }

    cfs_inited = true;
}

/*
 * Map a linear FAT sector onto its physical location inside the VFAT file.
 * FAT works in 0x200-byte sectors and CFS in 0x8000-byte clusters, so 64 FAT
 * sectors live in one CFS cluster.
 *
 * The cluster to sector arithmetic is the same as CFS_CLUSTER2CLUSTER(),
 * which cfs_init() uses for every other CFS read:
 *     base + (cluster - 1) * 64
 */
/* *avail = how many sectors from `sector` on are physically contiguous (up to
 * the end of this CFS cluster, and not across the vf_00 / vf_01 boundary). */
/* size of the mapped FAT volume, for USB mass storage (the raw IDENTIFY
 * size is the whole 30 GB disk, most of it Creative's CFS). Capped at what
 * the map can actually address; 0 if the volume was not found. */
unsigned long zvm_volume_sectors(void)
{
    unsigned long cap;
    if(!cfs_data_start || cfs_map_count <= cfs_vf0_count)
        return 0;
    cap = cfs_data_start + (cfs_map_count - cfs_vf0_count) * 64;
    return (cfs_vol_sectors && cfs_vol_sectors < cap) ? cfs_vol_sectors : cap;
}

#ifdef STORAGE_GET_INFO
unsigned long zvm_disk_sectors(void);

void ata_get_info(IF_MD(int drive,) struct storage_info *info)
{
    _ata_get_info(IF_MD(drive,) info);
#ifndef BOOTLOADER
    {   /* report only the mapped disk, e.g. over USB */
        unsigned long n = zvm_disk_sectors();
        if (n)
            info->num_sectors = n;
    }
#endif
}
#endif

static inline sector_t map_sector(sector_t sector, int *avail)
{
    uint32_t *smap = cfs_map();
    unsigned long idx;
    uint32_t cluster;

    if(cfs_data_start && sector >= cfs_data_start)
    {
        sector -= cfs_data_start;           /* offset inside vf_01 */
        idx = cfs_vf0_count + (unsigned long)(sector / 64);
        *avail = 64 - (int)(sector % 64);
    }
    else
    {
        idx = (unsigned long)(sector / 64);
        *avail = 64 - (int)(sector % 64);
        if(cfs_data_start && (sector_t)*avail > cfs_data_start - sector)
            *avail = (int)(cfs_data_start - sector);
    }

    if(idx >= cfs_map_count)
    {
        logf("CFS: sector %lu past end of mapped volume",
             (unsigned long)sector);
        return CFS_BAD_SECTOR;
    }

    cluster = smap[idx];
    if(cluster == 0)
    {
        logf("CFS: sector %lu falls in an unmapped cluster",
             (unsigned long)sector);
        return CFS_BAD_SECTOR;
    }

    return (sector_t)cfs_start + ((sector_t)(cluster - 1))*64 + (sector % 64);
}


static int vfat_read_sectors(IF_MD(int drive,) sector_t start, int count,
                             void* buf)
{
    unsigned char* dest = (unsigned char*)buf;

    if(!cfs_inited)
        cfs_init();

    /*
     * Walk the request one CFS cluster at a time.
     *
     * Consecutive FAT sectors are only physically contiguous within one
     * cluster, because the CFS extent chains place each cluster on its own,
     * so each chunk is clamped to the remainder of its cluster.
 */
    while(count > 0)
    {
        int chunk;
        sector_t phys = map_sector(start, &chunk);   /* chunk = contiguous run
                                                      * */
        int ret;

        if(phys == CFS_BAD_SECTOR)
            return -1;

        if(chunk > count)
            chunk = count;

        ret = _ata_read_sectors(IF_MD(drive,) phys, chunk, (void*)dest);
        if(ret != 0)
            return ret;

        dest  += chunk * 512;
        start += chunk;
        count -= chunk;
    }

    return 0;
}

static int vfat_write_sectors(IF_MD(int drive,) sector_t start, int count,
                              const void* buf)
{
    if(!cfs_inited)
        cfs_init();

/*
 * Write to the removable-disk volume. A write can only reach sectors inside
 * clusters that the CFS map lists for the files vf_00 / vf_01 (the
 * removable-disk volume); anything else is refused by map_sector(), so a bad
 * mapping can never land inside the Creative firmware store (minifs) or the
 * Creative music area, which are not in the map.
 */
#ifndef BOOTLOADER
    {
        const unsigned char* src = (const unsigned char*)buf;

        while(count > 0)
        {
            int chunk;
            sector_t phys = map_sector(start, &chunk);   /* chunk = contiguous
                                                          * run */
            int ret;

            if(phys == CFS_BAD_SECTOR)
                return -1;

            if(chunk > count)
                chunk = count;

            ret = _ata_write_sectors(IF_MD(drive,) phys, chunk,
                                     (const void*)src);
            if(ret != 0)
                return ret;

            src   += chunk * 512;
            start += chunk;
            count -= chunk;
        }

        return 0;
    }
#else
    /* Report success while discarding the data. This is intentional: it leaves
     * the on-disk filesystem byte-for-byte untouched, so a boot attempt cannot
     * damage the existing install. Returning an error instead would be more
     * honest but can stop the FAT layer from mounting at all, which would
     * defeat the point of the exercise. Settings written in this state are
     * silently lost on reboot. */
    logf("CFS: discarding write of %d sectors at %lu (writes disabled)",
         count, (unsigned long)start);
    (void)start;
    (void)count;
    (void)buf;
    return 0;
#endif
}

unsigned long zvm_disk_sectors(void) { return zvm_volume_sectors(); }
int ata_read_sectors(IF_MD(int drive,) sector_t start, int count, void* buf)
{
    return vfat_read_sectors(IF_MD(drive,) start, count, buf);
}
int ata_write_sectors(IF_MD(int drive,) sector_t start, int count,
                       const void* buf)
{
    return vfat_write_sectors(IF_MD(drive,) start, count, buf);
}

#ifdef BOOTLOADER

/*
 ---------------------------------------------------------------------------
 MiniFileSystem parsing code
 ---------------------------------------------------------------------------
 */

struct minifs_file
{
    char name[0x10];
    unsigned int unk;
    unsigned long size;
    unsigned int chain1;
    unsigned int chain2;
};

struct minifs_chain
{
    unsigned int unknown;
    unsigned short chain[0x27FE];
    unsigned int unknown2;
    unsigned long length;
};


#define DIR_BITMAP_START       0x0143
#define DIR_START              0x0144
#define DATASPACE_BITMAP_START 0x0145
#define DATASPACE_START        0x0146

#define CLUSTER_CHAIN_SIZE     0x5008
#define CLUSTER_CHAIN_HEAD     0x0000
#define CLUSTER_CHAIN_BITMAP   0x0001
#define CLUSTER_CHAIN_CHAIN    0x0002


int load_minifs_file(char* filename, unsigned char* location)
{
    struct main_header *hdr;
    static struct minifs_file files[128];
    struct minifs_chain *chain;
    unsigned int i;
    int found = -1;
    unsigned char sector[512];
    static unsigned char chain_data[42*512]; /* stack overflow if not static */

    /* Read MBLK */
    _ata_read_sectors(0, 1, &sector);
    hdr = (struct main_header*)&sector;

    /* Read directory listing */
#define CLUSTER2SECTOR(x) ( (hdr->partitions[0].start + (x)*8) )
    _ata_read_sectors(CLUSTER2SECTOR(DIR_START), 8, &files);

    for(i=0; i<127; i++)
    {
        if(strcmp(files[i].name, filename) == 0)
            found = i;
    }

    if(found == -1)
        return -1;

#define GET_CHAIN(x)   ( CLUSTER2SECTOR(CLUSTER_CHAIN_CHAIN)*512 + (x)*CLUSTER_CHAIN_SIZE )
#define FILE2SECTOR(x) ( CLUSTER2SECTOR(DATASPACE_START + (x)) )

    /* Read chain list */
    _ata_read_sectors(GET_CHAIN(files[found].chain1)/512, 41, &chain_data[0]);

    chain = (struct minifs_chain*)&chain_data[GET_CHAIN(files[found].chain1)%512];

    /* A chain longer than the file needs means we misread the chain table;
     * copying it would run past the caller's buffer. (-1 = not found.) */
    if(chain->length > (files[found].size + 0xFFF) / 0x1000)
        return -2;

    /* Copy data */
    for(i=0; i<chain->length; i++)
    {
        _ata_read_sectors(FILE2SECTOR(chain->chain[i]), 8, location);
        location += 0x1000;
    }

    return files[found].size;
}

#endif
