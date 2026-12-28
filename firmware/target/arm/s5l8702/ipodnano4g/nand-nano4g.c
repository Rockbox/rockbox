/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2009 by Michael Sparmann
 * Copyright (C) 2026 by Andrew Rice
 * Copyright (C) 2026 by Robin Tschirschnitz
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
 * NAND driver for the iPod Nano 4G (S5L8720 FMI).
 *
 * The register block is the same FMI aperture as the Nano 3G (0x38a00000).
 * Identify and the raw read follow that driver's NANDReadPage
 * sequence: command, five address cycles, then 512-byte chunks. A 4 KiB
 * page is eight chunks. The pair index that the 2 KiB driver stored in one
 * bit (FMADDR6 0x00/0x10, ECC kick bit 16) is the chunk number shifted
 * right by one, so chunks 0..3 issue the same writes as on the Nano 3G and
 * chunks 4..7 continue the same step (0x20/0x30, bits 17..18).
 *
 * wInd3x's Nano 4G NAND hooks are unimplemented, so this is that sequence
 * on the S5L8720 clock gates (NAND = 5, NANDECC = 9) rather than a second
 * disassembly. Pinmux is left to gpio_preinit(); the Nano 3G PCON values
 * are a different board.
 *
 * Page and boot-page reads, programs and erases run the sequencer
 * programs in fmss/. nand_write_pages() and nand_erase_block() refuse
 * everything until nand_set_writable(true), and block 0 of every bank
 * always: it holds the BootROM image and the Apple backup, which only the
 * bootloader's armed boot path writes.
 */

#include "config.h"
#include "cpu.h"
#include "system.h"
#include "kernel.h"
#include "mv.h"
#include "storage.h"
#include "clocking-s5l8702.h"
#include "logf.h"
#include "nand-target.h"
#include "ftl-target.h"
#ifndef BOOTLOADER
#include "powermgmt.h"
#endif
#include <cpucache-arm.h>
#include <string.h>

#define NAND_CMD_READ           0x00
#define NAND_CMD_READ2          0x30
#define NAND_CMD_READSTATUS     0x70
#define NAND_CMD_READID         0x90
#define NAND_CMD_RESET          0xFF

#define NAND_STATUS_READY       (1 << 6)

#define NAND_CHUNK_SIZE         512
#define NAND_CHUNKS_PER_PAGE    (nand_pagesize / NAND_CHUNK_SIZE)
#define NAND_MAX_CHUNKS         (NAND_MAX_PAGE_SIZE / NAND_CHUNK_SIZE)
#define NAND_MAX_BANKS          4

/* Same timings the Nano 3G BootROM writes into FMCTRL0. */
#define NAND_TUNK1              4
#define NAND_TWP                3
#define NAND_POLL_SPINS         1000000

struct nand_chip_info
{
    uint32_t id;
    unsigned int blocks;        /* per chip enable, all dies */
    unsigned int pagesperblock;
    unsigned int pagesize;
    unsigned int spare;         /* spare bytes per page, 0 = not known */
    unsigned int dies;          /* per chip enable */
    unsigned int planes;
    unsigned int userblocks;
    unsigned int vflspares;
    bool twoplane;
};

static struct nand_chip_info nand_chip_decoded;
static const struct nand_chip_info *nand_chip;
static unsigned int nand_pagesize = 4096;
static unsigned int nand_banks;
static uint32_t nand_id;
static bool nand_ready = false;
static long nand_last_activity_value = -1;
static struct nand_geometry nand_geo;

const struct nand_geometry *nand_get_geometry(void)
{
    return nand_ready ? &nand_geo : NULL;
}

static void nand_fill_geo(void)
{
    nand_geo.banks = nand_banks;
    nand_geo.blocks = nand_chip->blocks;
    nand_geo.pagesperblock = nand_chip->pagesperblock;
    nand_geo.pagesize = nand_chip->pagesize;
    nand_geo.planes = nand_chip->planes;
    nand_geo.userblocks = nand_chip->userblocks;
    nand_geo.vflspares = nand_chip->vflspares;
    nand_geo.twoplane = nand_chip->twoplane;
}

/* The chip row of page (block * pagesperblock + page in the block). On a
 * chip enable with two dies the second die's blocks start at the next
 * power-of-two block number, which a part with, say, 4148 blocks per die
 * leaves a hole below. */
static uint32_t nand_row(uint32_t page)
{
    unsigned int ppb = nand_chip->pagesperblock;
    unsigned int perdie = nand_chip->blocks / nand_chip->dies, stride = 1;
    uint32_t block = page / ppb;

    if (nand_chip->dies < 2)
        return page;
    while (stride < perdie)
        stride <<= 1;
    return (block / perdie * stride + block % perdie) * ppb + page % ppb;
}

static void nand_touch(void)
{
    nand_last_activity_value = current_tick;
}

static void nand_set_fmctrl0(uint32_t bank)
{
    FMCTRL0 = (NAND_TUNK1 << 16) | (NAND_TWP << 12) | FMCTRL0_UNK1
            | 1 | (1 << (bank + 1));
}

static int nand_wait_reg(volatile uint32_t *reg, uint32_t bit)
{
    unsigned long spins = NAND_POLL_SPINS;
    while (spins--)
    {
        if (*reg & bit)
        {
            *reg = bit;
            return 0;
        }
    }
    return -1;
}

static int nand_wait_stat(uint32_t bit)
{
    return nand_wait_reg(&FMCSTAT, bit);
}

static int nand_wait_stat_noclear(uint32_t bit)
{
    unsigned long spins = NAND_POLL_SPINS;
    while (spins--)
        if (FMCSTAT & bit)
            return 0;
    return -1;
}

static void nand_clear_status(void)
{
    FMCSTAT = 0xffffffff;
}

static int nand_send_cmd(uint32_t cmd)
{
    FMCMD = cmd;
    return nand_wait_stat(FMCSTAT_CMDDONE);
}

static int nand_send_addr_byte(uint32_t addr)
{
    FMANUM = 0;
    FMADDR0 = addr;
    FMCTRL1 = FMCTRL1_DOTRANSADDR;
    return nand_wait_stat(FMCSTAT_ADDRDONE);
}

static int nand_read_status(void)
{
    unsigned long timeout = USEC_TIMER + 200000;
    unsigned long spins;
    uint32_t status = 0;

    FMADDR2 = 1;
    if (nand_send_cmd(NAND_CMD_READSTATUS))
        return -1;
    do
    {
        FMCTRL1 = 0xca;
        for (spins = 10000; spins; spins--)
        {
            status = FMSYND0;
            if (status & NAND_STATUS_READY)
                break;
        }
    } while (!(status & NAND_STATUS_READY)
             && TIME_BEFORE(USEC_TIMER, timeout));
    if (!(status & NAND_STATUS_READY))
        return -1;
    FMCSTAT = FMCSTAT_STATUSREADY;
    FMCTRL1 = 0x20;
    return status & 0xff;
}

static int nand_wait_ready(void)
{
    int status = nand_read_status();

    FMADDR2 = 0;
    FMCTRL1 = 0xe0;
    return status < 0 ? NAND_ERR_READY_CMD : 0;
}

static int nand_reset(uint32_t bank)
{
    clockgate_enable(CLOCKGATE_NAND, true);
    clockgate_enable(CLOCKGATE_NANDECC, true);

    nand_set_fmctrl0(bank);
    if (nand_send_cmd(NAND_CMD_RESET))
        return NAND_ERR_RESET_CMD;

    udelay(5000);
    return nand_wait_ready();
}

static int nand_identify(uint32_t *id)
{
    if (nand_send_cmd(NAND_CMD_READID))
        return -1;
    if (nand_send_addr_byte(0))
        return -1;

    FMDNUM = 7;
    FMADDR2 = 1;
    FMCSTAT = FMCSTAT_TRANSDONE;
    FMCTRL1 = FMCTRL1_DOREADDATA | FMCTRL1_CLEARWFIFO | FMCTRL1_CLEARRFIFO
            | (1 << 8);
    if (nand_wait_stat_noclear(FMCSTAT_TRANSDONE))
        return -1;
    FMADDR2 = 0x100;
    FMCTRL1 = FMCTRL1_CLEARWFIFO | (1 << 8) | (1 << 9);

    *id = FMFIFO;
    nand_clear_status();
    return 0;
}

/* The parts of Apple's chip table for the model, by their first four READ ID
 * bytes (little endian): blocks per chip enable (of both dies on a part
 * with two), page size, spare size and dies per chip enable. The spare
 * size is not in the ID. */
static const struct nand_part
{
    uint32_t id;
    uint16_t blocks, pagesize, spare;
    uint8_t dies;
} nand_parts[] =
{
    /* The nano 4G's table has no die count: every block count is a power
     * of two, which one die addresses. */
    { 0xb614d5ec, 4096, 4096, 128, 1 },     /* ec d5 14 b6 */
    { 0xb655d7ec, 8192, 4096, 128, 1 },     /* ec d7 55 b6 */
    { 0xb614d5ad, 4096, 4096, 128, 1 },     /* ad d5 14 b6 */
    { 0xb655d7ad, 8192, 4096, 128, 1 },     /* ad d7 55 b6 */
    { 0xba94d598, 4096, 4096, 218, 1 },     /* 98 d5 94 ba */
    { 0xba95d798, 8192, 4096, 218, 1 },     /* 98 d7 95 ba */
    { 0x3e94d589, 4096, 4096, 218, 1 },     /* 89 d5 94 3e */
    { 0x3ed5d789, 8192, 4096, 218, 1 },     /* 89 d7 d5 3e */
    { 0x3e94d52c, 4096, 4096, 218, 1 },     /* 2c d5 94 3e */
    { 0x3ed5d72c, 8192, 4096, 218, 1 },     /* 2c d7 d5 3e */
    { 0x3e94d72c, 8192, 4096, 218, 1 },     /* 2c d7 94 3e */
};

static int nand_find_part(uint32_t id, struct nand_chip_info *out)
{
    unsigned int i;

    for (i = 0; i < ARRAYLEN(nand_parts); i++)
        if (nand_parts[i].id == id)
            break;
    if (i == ARRAYLEN(nand_parts)
        || nand_parts[i].pagesize > NAND_MAX_PAGE_SIZE)
        return -1;
    out->id = id;
    out->blocks = nand_parts[i].blocks;
    out->pagesperblock = 128;
    out->pagesize = nand_parts[i].pagesize;
    out->spare = nand_parts[i].spare;
    out->dies = nand_parts[i].dies;
    out->planes = 2;
    out->vflspares = 16;
    out->userblocks = out->blocks - out->planes * (out->vflspares + 23);
    out->twoplane = true;
    return 0;
}

/* JEDEC extended ID: page = 1024 << (id[3] & 3), erase = 64 KiB << ((id[3] >> 4) & 3).
 * id is the first four ID bytes, little endian, as READ ID returns them. */
static int nand_decode(uint32_t id, struct nand_chip_info *out)
{
    uint8_t dev = (id >> 8) & 0xff;
    uint8_t ext = (id >> 24) & 0xff;
    unsigned int pagesize = 1024u << (ext & 3);
    unsigned int erasesize = 65536u << ((ext >> 4) & 3);
    unsigned int mbytes;
    unsigned int blocks;
    unsigned int ppb;

    if (pagesize > NAND_MAX_PAGE_SIZE || pagesize % NAND_SECTOR_SIZE
        || erasesize < pagesize)
        return -1;
    switch (dev)
    {
        case 0xD3: mbytes = 1024; break;    /* 8 Gbit */
        case 0xD5: mbytes = 2048; break;    /* 16 Gbit */
        case 0xD7: mbytes = 4096; break;    /* 32 Gbit */
        case 0xDE: mbytes = 8192; break;    /* 64 Gbit, TH58NVG6 class */
        case 0x3A: mbytes = 16384; break;   /* 128 Gbit */
        case 0xDC: mbytes = 512; break;     /* 4 Gbit */
        default: return -1;
    }
    ppb = erasesize / pagesize;
    blocks = (mbytes * (1024u * 1024u / pagesize)) / ppb;
    if (!blocks || !ppb)
        return -1;

    out->id = id;
    out->blocks = blocks;
    out->pagesperblock = ppb;
    out->pagesize = pagesize;
    out->spare = 0;
    out->dies = 1;
    out->planes = 2;
    /* 23 spare superblocks, same allowance the Nano 3G VFL uses, plus a
     * small remap pool the context can replace once it is loaded. */
    out->vflspares = 16;
    if (blocks <= out->planes * (out->vflspares + 23))
        return -1;
    out->userblocks = blocks - out->planes * (out->vflspares + 23);
    out->twoplane = true;
    return 0;
}

/* S5L8720 ECC engine, from the BootROM page read at 0x200092b0. The
 * Nano 3G offsets (0x80c kick, 0x840 status) do not apply here. */
#define FMECC_KICK      (*(REG32_PTR_T)(FMC_BASE + 0x0804))
#define FMECC_RESULT    (*(REG32_PTR_T)(FMC_BASE + 0x080C))
#define FMECC_STATUS    (*(REG32_PTR_T)(FMC_BASE + 0x0810))

/* The BootROM's own ready wait: READ STATUS, then FMCTRL1 0x2a has the
 * controller poll until the part is ready and set FMCSTAT bit 23. */
static int nand_wait_ready_rom(void)
{
    int rc = 0;

    FMCTRL1 = 0x1000e0;
    FMCMD = NAND_CMD_READSTATUS;
    if (nand_wait_stat(FMCSTAT_CMDDONE))
        rc = -1;
    else
    {
        FMCTRL1 = 0x2a;
        if (nand_wait_stat(FMCSTAT_STATUSREADY))
            rc = -1;
    }
    FMADDR2 = 0;
    FMCTRL1 = 0xe0;
    return rc;
}

/* READ, row address, READ2, wait, READ: the page is then streamed out
 * from column 0 */
static int nand_start_read(uint32_t bank, uint32_t page)
{
    FMCTRL1 = 0x1f0e0;
    nand_set_fmctrl0(bank);
    FMCMD = NAND_CMD_READ;
    if (nand_wait_stat(FMCSTAT_CMDDONE))
        return -1;
    FMANUM = 4;
    FMADDR0 = page << 16;
    FMADDR1 = (page >> 16) & 0xff;
    FMCTRL1 = 0xe1;
    if (nand_wait_stat(FMCSTAT_ADDRDONE))
        return -2;
    FMCMD = NAND_CMD_READ2;
    if (nand_wait_stat(FMCSTAT_CMDDONE))
        return -3;
    if (nand_wait_ready_rom())
        return -4;
    FMCMD = NAND_CMD_READ;
    if (nand_wait_stat(FMCSTAT_CMDDONE))
        return -5;
    return 0;
}

static void nand_end_read(void)
{
    FMCTRL0 = 0x43802;
    FMCTRL0 &= ~0x1ff;
    FMCSTAT = 0xffffffff;
    FMECC_STATUS = 0x1ff;
}

/* No ECC: the next len bytes of the page stream through the FIFO, 32 at a
 * time, the way READ ID is read. The last word may be partly filled. */
static int nand_fifo_read(void *buf, unsigned int len)
{
    uint32_t *w = buf;
    unsigned int done, n, i;

    for (done = 0; done < len; done += n)
    {
        n = MIN(len - done, 32u);
        FMDNUM = n - 1;
        FMADDR2 = 1;
        FMCSTAT = FMCSTAT_TRANSDONE;
        FMCTRL1 = FMCTRL1_DOREADDATA | FMCTRL1_CLEARWFIFO
                | FMCTRL1_CLEARRFIFO | (1 << 8);
        if (nand_wait_stat_noclear(FMCSTAT_TRANSDONE))
            return -6;
        FMADDR2 = 0x100;
        FMCTRL1 = FMCTRL1_CLEARWFIFO | (1 << 8) | (1 << 9);
        for (i = 0; i < (n + 3) / 4; i++)
            *w++ = FMFIFO;
    }
    return 0;
}

/* The Whimory page format, as Apple's EFI NAND driver reads it: chunk 0 is
 * 10 bytes of spare metadata, the parity and 512 data bytes, with one BCH
 * codeword over metadata and data; chunks 1 to 7 are parity + 512 data
 * bytes. meta[2] reads 0xffff above the byte-8 flag and the spare type.
 *
 * Most parts take 8-bit BCH, 13 parity bytes (decode modes 0xa01 and 1).
 * The Toshiba 98 D5 94 BA in an 8 GB player takes 16-bit, 26 parity bytes
 * (0xa05 and 5), the strength of the boot block: the 8-bit decode fails
 * every programmed page there and passes erased ones (measured). */
#define NAND_PAGE_ECCLEN    13
#define NAND_KICK_META      0xa01
#define NAND_KICK_DATA      0x001
#define NAND_PAGE_ECCLEN16  26
#define NAND_KICK_META16    0xa05
#define NAND_KICK_DATA16    0x005

static unsigned int nand_ecclen = 13;
static bool nand_ecclen_fixed;
#define NAND_KICK_BCH16 (nand_ecclen == 26 ? 4 : 0)

/* Apple's FIL takes the strength from the spare budget per chunk,
 * p = (spare - 10) / chunks: 16-bit BCH when p >= 26, 8-bit when p >= 13,
 * none otherwise (the part is refused). With eight chunks to a 4 KiB page
 * that is 16-bit for the parts with 218 spare bytes (10 metadata + 8 x 26
 * parity) and 8-bit for those with 128. A part that is not in the table
 * has no known spare size: it tries 8-bit first and keeps 16-bit once it
 * decodes a page (nand_read_page()). */
static int nand_select_ecc(void)
{
    unsigned int per;

    nand_ecclen = 13;
    nand_ecclen_fixed = nand_chip->spare != 0;
    if (!nand_ecclen_fixed)
        return 0;
    per = (nand_chip->spare - 10) / NAND_CHUNKS_PER_PAGE;
    if (per >= 26)
        nand_ecclen = 26;
    else if (per < 13)
        return -1;
    return 0;
}

/* The first len bytes (a multiple of 4) of a page, no ECC. Diagnostic. */
int nand_read_raw(uint32_t bank, uint32_t page, void *buf, unsigned int len)
{
    int rc;

    rc = nand_start_read(bank, nand_chip ? nand_row(page) : page);

    if (!rc)
        rc = nand_fifo_read(buf, len);
    nand_end_read();
    return rc;
}

#include "fmss-nano4g.h"

#define FMISS_REG(off) (*(volatile uint32_t *)(FMC_BASE + (off)))
#define FMISS_RAM_ALIAS(p) ((uint32_t)(intptr_t)(p) | 0x80000000)

#define FMISS_POLL_SPINS    100000000
#define FMISS_WRITE_BYTES   0x600

/* FMISS register r6 after erase.s / program.s: bit 0 the chip reported a
 * failed operation, bit 27 a sequencer fault (aborted) */
#define FMISS_R6_FAILED     0x00000001
#define FMISS_R6_ABORTED    0x08000000

/* Parameter words of the fmss/ programs */
#define FMISS_P_ROWS        0x0d0c
#define FMISS_P_CEMASKS     0x0d10
#define FMISS_P_ECCBUF      0x0d14
#define FMISS_P_COUNT       0x0d18
#define FMISS_P_META        0x0d1c
#define FMISS_P_DMALIST     0x0d20
#define FMISS_P_STATS       0x0d24
#define FMISS_P_CHUNKS      0x0d28  /* 2 KiB DMA units per page (4 chunks) */
#define FMISS_P_TIMING      0x0d4c

static uint8_t nand_fmiss_page[NAND_MAX_PAGE_SIZE] CACHEALIGN_ATTR;
static bool nand_writable;

static int nand_fmiss_idle(void)
{
    unsigned long spins;

    FMISS_REG(0x0c0c) = 0x0d;
    for (spins = FMISS_POLL_SPINS; FMISS_REG(0x0c0c) & 0x0d; )
        if (!--spins)
            return -1;
    return 0;
}

#if defined(IPOD_NANO4G) && !defined(BOOTLOADER)
/* Called while the next nand_fmiss_run() waits for its run to end, and
 * once after it */
static void (*nand_fmiss_poll_hook)(void);
#endif

static void nand_fmiss_cleanup(void)
{
    FMCTRL1 = 0x20;
    FMCTRL0 = 0;
    FMCSTAT = 0xffffffff;
}

/* Wait until the sequencer status (0x0c08) is idle (0) or aborted (3) */
static int nand_fmiss_wait_stopped(void)
{
    unsigned long spins;
    uint32_t status;

    for (spins = 100000; (status = FMISS_REG(0x0c08)) != 0 && status != 3; )
        if (!--spins)
            return -1;
    return 0;
}

/* Bring back a sequencer that a run left stuck, as the original firmware's
 * _resetFMSS does after a timeout: stop it, aborting a running program,
 * acknowledge a buffer reset, then reset the FMC and the ECC unit. A
 * buffer-reset request (0x0c60) left at 1 holds the engine so that no
 * reset completes, so it is cleared first; a sequencer that a stop does
 * not idle is aborted and then reset (0x80000). */
static int nand_fmiss_reset(void)
{
    unsigned long spins;
    uint32_t status;

    FMISS_REG(0x0c60) = 0;
    FMISS_REG(0x0c00) = 8;
    for (spins = 100000; (status = FMISS_REG(0x0c08)) != 0; )
    {
        if (status != 4 && --spins)
            continue;
        FMISS_REG(0x0c00) = 2;
        if (nand_fmiss_wait_stopped())
        {
            FMISS_REG(0x0c00) = 0x80000;
            if (nand_fmiss_wait_stopped())
                return -1;
        }
        break;
    }
    if (FMISS_REG(0x0c6c) != 0x10)
    {
        FMISS_REG(0x0c60) = 1;
        for (spins = 100000; FMISS_REG(0x0c64) != 1; )
            if (!--spins)
            {
                FMISS_REG(0x0c60) = 0;
                return -1;
            }
        FMISS_REG(0x0c60) = 0;
    }
    FMISS_REG(0x0c00) = 0x80000;
    FMCTRL1 = 0x800;
    for (spins = 100000; !(FMCTRL1 & (1u << 30)); )
        if (!--spins)
            return -1;
    FMCTRL1 = 0x80000000;
    FMISS_REG(0x081c) = 1;
    nand_fmiss_cleanup();
    logf("nand: sequencer reset");
    return 0;
}

/* Run a program. A sequencer that does not go idle, acknowledge its buffer
 * reset or finish is reset before the error is returned, so that the next
 * run finds it working. */
static int nand_fmiss_run(const void *program, size_t len)
{
    unsigned long spins;
#if defined(IPOD_NANO4G) && !defined(BOOTLOADER)
    void (*hook)(void) = nand_fmiss_poll_hook;

    nand_fmiss_poll_hook = NULL;
#endif

    if (nand_fmiss_idle() && (nand_fmiss_reset() || nand_fmiss_idle()))
        return -2;
    commit_dcache_range(program, len);
    FMISS_REG(0x0c04) = (uint32_t)(intptr_t)program;
    FMISS_REG(0x0c0c) = 0xff;
    FMISS_REG(0x0c6c) = 0;
    FMISS_REG(0x0c60) = 1;
    for (spins = 100000; FMISS_REG(0x0c64) != 1; )
        if (!--spins)
        {
            nand_fmiss_reset();
            return -2;
        }
    FMISS_REG(0x0c60) = 0;
    FMISS_REG(0x0c00) = 0xffb5;
    for (spins = FMISS_POLL_SPINS; !(FMISS_REG(0x0c0c) & 1); )
    {
#if defined(IPOD_NANO4G) && !defined(BOOTLOADER)
        if (hook)
            hook();
#endif
        if (!--spins)
        {
            nand_fmiss_reset();
            return -3;
        }
    }
#if defined(IPOD_NANO4G) && !defined(BOOTLOADER)
    if (hook)
        hook();
#endif
    FMISS_REG(0x0c0c) = 1;
    return 0;
}

/* As the original firmware's m2fmssResetAndVerifyIds, which each of its
 * reads, programs and erases runs after a run that failed: reset the
 * sequencer and the controller, then every chip, and check that each still
 * answers with its ID */
int nand_reset_and_verify(void)
{
    uint32_t bank, id;
    int rc = nand_fmiss_reset();

    for (bank = 0; bank < nand_banks; bank++)
        if (nand_reset(bank) || nand_identify(&id) || id != nand_id)
            rc = -1;
    nand_fmiss_cleanup();
    logf("nand: chips reset after a failed run (%d)", rc);
    return rc;
}

/* A failed run after which a chip did not answer the reset with its ID */
#define NAND_FMISS_CHIPS_LOST   (-11)

/* The end of every run: one that timed out, faulted or found the sequencer
 * stuck resets everything; otherwise the controller is left idle. Returns
 * rc, or NAND_FMISS_CHIPS_LOST when the chips fail the check after the
 * reset: the original firmware stops there, so the failure must not be
 * taken for a bad block. */
static int nand_fmiss_end(int rc)
{
    if (!rc || rc == -10)
    {
        nand_fmiss_cleanup();
        return rc;
    }
    return nand_reset_and_verify() ? NAND_FMISS_CHIPS_LOST : rc;
}

static bool nand_fmiss_target_ok(uint32_t bank, uint32_t block)
{
    return nand_ready && nand_chip && bank < nand_banks
        && block < nand_chip->blocks;
}

/* The FMISS calls below return 0, the nand_fmiss_run() error, or -10 when
 * the program ran and the chip or the result check refused the operation */

#define NAND_WRITE_TIMING   0x00077000

/* fmss/erase.s: P_ROWS the first page of the block, P_CEMASKS 1 << bank */
static int nand_fmiss_erase(uint32_t bank, uint32_t block)
{
    uint32_t r6;
    int rc;

    FMISS_REG(FMISS_P_ROWS) = nand_row(block * nand_chip->pagesperblock);
    FMISS_REG(FMISS_P_CEMASKS) = 1u << bank;
    FMISS_REG(FMISS_P_TIMING) = NAND_WRITE_TIMING;
    rc = nand_fmiss_run(fmss_prog_erase, sizeof(fmss_prog_erase));
    r6 = FMISS_REG(0x0c30);
    if (!rc && (r6 & FMISS_R6_ABORTED))
        rc = -4;
    else if (!rc && (r6 & FMISS_R6_FAILED))
        rc = -10;
    rc = nand_fmiss_end(rc);
    return rc;
}

/* fmss/program.s: pages of NAND_CHUNKS_PER_PAGE codewords from the
 * P_DMALIST addresses, with 10 metadata bytes each from the addresses
 * listed at P_META. 0x0d2c/0x0d30 are the encode modes of chunks 1..n-1
 * and of chunk 0 (with the metadata), 0x0d34/0x0d38 the bytes before
 * chunk 0's and the other chunks' data, less one.
 *
 * Pages on any chips in one FMSS run: program.s starts each page's program
 * and sends the next page to the next chip meanwhile; a chip is polled only
 * before its next page and at the end. After a chip reports FAIL no
 * further page is started; r6 bits 7..0 are the chips that failed.
 * Cache-aligned data is sent from its own buffer; a page that is not
 * aligned goes alone through the bounce page. */
#define NAND_WRITE_BATCH 16
#define FMISS_P_BUSY        0x0d24  /* chips still programming: none */
#define FMISS_R6_FAILMASK   0x000000ff

static struct
{
    uint32_t row[NAND_WRITE_BATCH], cemask[NAND_WRITE_BATCH];
    uint32_t dma[NAND_WRITE_BATCH], meta[NAND_WRITE_BATCH];
    uint32_t metabuf[NAND_WRITE_BATCH][NAND_META_WORDS];
} nand_wb CACHEALIGN_ATTR;

static int nand_fmiss_program_run(const struct nand_write *w, unsigned int n,
                                  uint32_t *failbank)
{
    uint32_t r6;
    unsigned int i;
    int rc;

    for (i = 0; i < n; i++)
    {
        const void *data = w[i].buf;

        if ((uintptr_t)data & (CACHEALIGN_SIZE - 1))
        {
            memcpy(nand_fmiss_page, data, nand_pagesize);
            data = nand_fmiss_page;
        }
        commit_dcache_range(data, nand_pagesize);
        nand_wb.row[i] = nand_row(w[i].page);
        nand_wb.cemask[i] = 1u << w[i].bank;
        nand_wb.dma[i] = FMISS_RAM_ALIAS(data);
        nand_wb.meta[i] = FMISS_RAM_ALIAS(nand_wb.metabuf[i]);
        if (w[i].meta)
            memcpy(nand_wb.metabuf[i], w[i].meta, NAND_META_WORDS * 4);
        else
            memset(nand_wb.metabuf[i], 0xff, NAND_META_WORDS * 4);
    }
    commit_discard_dcache_range(&nand_wb, sizeof(nand_wb));

    FMISS_REG(FMISS_P_ROWS) = (uint32_t)(intptr_t)nand_wb.row;
    FMISS_REG(FMISS_P_CEMASKS) = (uint32_t)(intptr_t)nand_wb.cemask;
    FMISS_REG(FMISS_P_COUNT) = n;
    FMISS_REG(FMISS_P_META) = (uint32_t)(intptr_t)nand_wb.meta;
    FMISS_REG(FMISS_P_DMALIST) = (uint32_t)(intptr_t)nand_wb.dma;
    FMISS_REG(FMISS_P_BUSY) = 0;
    FMISS_REG(FMISS_P_CHUNKS) = NAND_CHUNKS_PER_PAGE / 4;
    FMISS_REG(0x0d2c) = 0x002 | NAND_KICK_BCH16;
    FMISS_REG(0x0d30) = 0xa02 | NAND_KICK_BCH16;
    FMISS_REG(0x0d34) = 10 + nand_ecclen - 1;
    FMISS_REG(0x0d38) = nand_ecclen - 1;
    FMISS_REG(FMISS_P_TIMING) = NAND_WRITE_TIMING;
    rc = nand_fmiss_run(fmss_prog_program, sizeof(fmss_prog_program));
    r6 = FMISS_REG(0x0c30);
    if (!rc && (r6 & FMISS_R6_ABORTED))
        rc = -4;
    else if (!rc && (r6 & FMISS_R6_FAILMASK))
        rc = -10;
    rc = nand_fmiss_end(rc);
    if (rc && failbank)
    {
        *failbank = w[0].bank;
        for (i = 0; i < n; i++)
            if (r6 & FMISS_R6_FAILMASK & (1u << w[i].bank))
            {
                *failbank = w[i].bank;
                break;
            }
    }
    return rc;
}

#if defined(IPOD_NANO4G) && !defined(BOOTLOADER)
/* Pages whose buffer the sequencer cannot use directly (not cache-aligned,
 * or outside SDRAM for programs) go through these pages, so that they still
 * join a run instead of taking a run each */
#define NAND_STAGE_PAGES    16
static uint8_t nand_stage[NAND_STAGE_PAGES][NAND_SECTOR_SIZE] CACHEALIGN_ATTR;

/* The program fetches the data through the SDRAM alias */
static bool nand_program_buf_ok(const void *buf)
{
    uintptr_t a = (uintptr_t)buf;

    return !(a & (CACHEALIGN_SIZE - 1)) && a >= 0x08000000
        && a + nand_pagesize <= 0x08000000 + MEMORYSIZE * 0x100000;
}
#endif

/* One run for the whole group (n <= NAND_WRITE_BATCH == NAND_STAGE_PAGES),
 * with a staging page for each buffer the program cannot fetch; without
 * staging pages, page by page through the bounce page unless every page is
 * aligned. Report the bank of the first failed page. */
static int nand_fmiss_program(const struct nand_write *w, unsigned int n,
                              uint32_t *failbank)
{
    unsigned int i;
#if defined(IPOD_NANO4G) && !defined(BOOTLOADER)
    static struct nand_write run[NAND_WRITE_BATCH];

    for (i = 0; i < n; i++)
    {
        run[i] = w[i];
        if (!nand_program_buf_ok(w[i].buf))
        {
            memcpy(nand_stage[i], w[i].buf, nand_pagesize);
            run[i].buf = nand_stage[i];
        }
    }
    return nand_fmiss_program_run(run, n, failbank);
#endif

    for (i = 0; i < n; i++)
        if ((uintptr_t)w[i].buf & (CACHEALIGN_SIZE - 1))
            break;
    if (i == n)
        return nand_fmiss_program_run(w, n, failbank);
    for (i = 0; i < n; i++)
    {
        int rc = nand_fmiss_program_run(&w[i], 1, failbank);

        if (rc)
            return rc;
    }
    return 0;
}

/* fmss/read.s reads pages from the lists at P_ROWS and P_CEMASKS (P_COUNT
 * pages) to the 2 KiB DMA destinations listed at P_DMALIST, P_CHUNKS of
 * them per page, 12 metadata bytes per page to P_META and one status byte
 * per chunk to P_ECCBUF: 0xff uncorrectable, 0xfe erased, else the
 * corrected bits. r6 is the summary: bit 30 a chunk was uncorrectable,
 * bit n (0..16) a chunk had n bits corrected, bit 27 a sequencer fault. The lists are read and
 * advanced in place by the program. Plain bus addresses, as the reads were
 * proven with. */
#define FMISS_R6_UECC       0x40000000
#define FMISS_R6_CORRECTED  0x0001fffe
#define NAND_READ_TIMING    ((NAND_TUNK1 << 16) | (NAND_TWP << 12))

static struct
{
    uint32_t row, cemask, dma[NAND_MAX_CHUNKS / 4];
    uint32_t meta[NAND_META_WORDS];
    uint8_t stat[NAND_MAX_CHUNKS];
} nand_rd CACHEALIGN_ATTR;

static int nand_read_page_fmt(uint32_t bank, uint32_t page, void *databuf,
                   uint32_t *meta)
{
    uint8_t *buf = databuf;
    unsigned int i, blank = 0, bad = 0;
    uint32_t r6;
    int rc;

    if ((uintptr_t)buf & (CACHEALIGN_SIZE - 1))
        buf = nand_fmiss_page;
    nand_rd.row = nand_row(page);
    nand_rd.cemask = 1u << bank;
    for (i = 0; i < NAND_CHUNKS_PER_PAGE / 4; i++)
        nand_rd.dma[i] = (uint32_t)(intptr_t)buf + i * 4 * NAND_CHUNK_SIZE;
    commit_discard_dcache_range(&nand_rd, sizeof(nand_rd));
    discard_dcache_range(buf, nand_pagesize);

    FMISS_REG(FMISS_P_ROWS) = (uint32_t)(intptr_t)&nand_rd.row;
    FMISS_REG(FMISS_P_CEMASKS) = (uint32_t)(intptr_t)&nand_rd.cemask;
    FMISS_REG(FMISS_P_COUNT) = 1;
    FMISS_REG(FMISS_P_META) = (uint32_t)(intptr_t)nand_rd.meta;
    FMISS_REG(FMISS_P_DMALIST) = (uint32_t)(intptr_t)nand_rd.dma;
    FMISS_REG(FMISS_P_ECCBUF) = (uint32_t)(intptr_t)nand_rd.stat;
    FMISS_REG(FMISS_P_STATS) = 0;
    FMISS_REG(FMISS_P_CHUNKS) = NAND_CHUNKS_PER_PAGE / 4;
    FMISS_REG(0x0d2c) = NAND_KICK_DATA | NAND_KICK_BCH16;
    FMISS_REG(0x0d30) = NAND_KICK_META | NAND_KICK_BCH16;
    FMISS_REG(0x0d34) = 10 + nand_ecclen - 1;
    FMISS_REG(0x0d38) = nand_ecclen - 1;
    FMISS_REG(FMISS_P_TIMING) = NAND_READ_TIMING;
    rc = nand_fmiss_run(fmss_prog_read, sizeof(fmss_prog_read));
    r6 = FMISS_REG(0x0c30);
    if (!rc && (r6 & FMISS_R6_ABORTED))
        rc = -4;
    rc = nand_fmiss_end(rc);
    nand_touch();
    if (rc)
        return rc;
    discard_dcache_range(&nand_rd, sizeof(nand_rd));
    discard_dcache_range(buf, nand_pagesize);

    /* An erased page reads as erased chunks, a few of which may decode as
     * uncorrectable from bits flipped in the blank area */
    for (i = 0; i < NAND_CHUNKS_PER_PAGE; i++)
    {
        if (nand_rd.stat[i] == 0xfe)
            blank++;
        else if (nand_rd.stat[i] == 0xff)
            bad++;
    }
    if (blank == NAND_CHUNKS_PER_PAGE
        || (bad < 3 && blank + bad == NAND_CHUNKS_PER_PAGE))
    {
        memset(buf, 0xff, nand_pagesize);
        memset(nand_rd.meta, 0xff, sizeof(nand_rd.meta));
        r6 = 0;
    }
    if (buf != databuf)
        memcpy(databuf, buf, nand_pagesize);
    if (meta)
        memcpy(meta, nand_rd.meta, sizeof(nand_rd.meta));
    if (r6 & FMISS_R6_UECC)
        return NAND_ECC_FAILED;
    /* Apple's VSVFL asks for a refresh when a sector needed at least its
     * FIL threshold minus one corrected bits: 5 for BCH8, 11 for BCH16.
     * Bit n of r6 says a sector had n bits corrected. */
    if (r6 & FMISS_R6_CORRECTED & ~((1u << (nand_ecclen == 26 ? 11 : 5)) - 1))
        return NAND_ECC_REFRESH;
    return (r6 & FMISS_R6_CORRECTED) ? NAND_ECC_CORRECTED : NAND_ECC_CLEAN;
}

/* For a part outside Apple's table the strength is unknown, and erased
 * pages cannot select it. Retry an uncorrectable programmed page with
 * BCH16 and retain that format only after success. */
int nand_read_page(uint32_t bank, uint32_t page, void *databuf,
                   uint32_t *meta)
{
    int rc = nand_read_page_fmt(bank, page, databuf, meta);

    if (nand_ecclen_fixed || nand_ecclen == 26 || rc != NAND_ECC_FAILED)
        return rc;
    nand_ecclen = 26;
    rc = nand_read_page_fmt(bank, page, databuf, meta);
    if (rc != NAND_ECC_CLEAN && rc != NAND_ECC_CORRECTED
        && rc != NAND_ECC_REFRESH)
        nand_ecclen = 13;
    return rc;
}

/* fmss/boot_read.s: the BootROM boot-block format, 0x600 bytes per page in
 * three BCH16 chunks with 26 parity bytes each. 0x0d00..0x0d08 return each
 * chunk's uncorrectable (bit 0) and erased (bit 6) flags. Bank 0 page 0
 * holds the IMG1 header. */
int nand_read_boot_page(uint32_t bank, uint32_t page, void *databuf)
{
    uint8_t *buf = databuf;
    int rc, i, c;

    if ((uintptr_t)buf & (CACHEALIGN_SIZE - 1))
        buf = nand_fmiss_page;
    discard_dcache_range(buf, FMISS_WRITE_BYTES);
    FMISS_REG(FMISS_P_ROWS) = page;
    FMISS_REG(FMISS_P_CEMASKS) = 1u << bank;
    FMISS_REG(FMISS_P_DMALIST) = (uint32_t)(intptr_t)buf;
    rc = nand_fmiss_run(fmss_prog_boot_read, sizeof(fmss_prog_boot_read));
    if (!rc && (FMISS_REG(0x0c30) & FMISS_R6_ABORTED))
        rc = -4;
    rc = nand_fmiss_end(rc);
    if (rc)
        return rc;
    discard_dcache_range(buf, FMISS_WRITE_BYTES);
    if (buf != databuf)
        memcpy(databuf, buf, FMISS_WRITE_BYTES);
    for (c = 0; c < 3; c++)
    {
        uint32_t st = FMISS_REG(0x0d00 + 4 * c);

        if (!(st & 0x40))
        {
            if (st & 1)
                return NAND_ECC_FAILED;
            continue;
        }
        /* an erased chunk must read all 0xff */
        for (i = 0; i < 512; i++)
            if (buf[c * 512 + i] != 0xff)
                return NAND_ECC_FAILED;
    }
    return NAND_ECC_CLEAN;
}

void nand_set_writable(bool on)
{
    nand_writable = on;
}

/* Block 0 of every bank holds the BootROM image or its Apple backup, and
 * only the bootloader's armed boot path may touch it */
static bool nand_write_allowed(uint32_t bank, uint32_t block)
{
    return nand_writable && block != 0 && nand_fmiss_target_ok(bank, block);
}

#ifdef BOOTLOADER
static bool nand_boot_armed;

void nand_boot_arm_writes(void)
{
    nand_boot_armed = true;
}

/* Block 0 only, and only after the bootloader has matched the Apple image
 * and the install or restore buttons. */
static bool nand_boot_write_allowed(uint32_t bank, uint32_t block)
{
    return nand_boot_armed && block == 0 && nand_fmiss_target_ok(bank, block);
}

int nand_boot_erase_block(uint32_t bank, uint32_t block)
{
    if (!nand_boot_write_allowed(bank, block))
        return -2;
    return nand_fmiss_erase(bank, block);
}

int nand_boot_program_page(uint32_t bank, uint32_t page, const void *data)
{
    uint32_t r6;
    int rc;

    if (!data || !nand_chip || !nand_chip->pagesperblock
        || !nand_boot_write_allowed(bank, page / nand_chip->pagesperblock))
        return -2;
    memset(nand_fmiss_page, 0xff, sizeof(nand_fmiss_page));
    memcpy(nand_fmiss_page, data, FMISS_WRITE_BYTES);
    commit_dcache_range(nand_fmiss_page, sizeof(nand_fmiss_page));
    FMISS_REG(FMISS_P_ROWS) = page;
    FMISS_REG(FMISS_P_CEMASKS) = 1u << bank;
    FMISS_REG(FMISS_P_DMALIST) = FMISS_RAM_ALIAS(nand_fmiss_page);
    rc = nand_fmiss_run(fmss_prog_boot_program,
                        sizeof(fmss_prog_boot_program));
    r6 = FMISS_REG(0x0c30);
    if (!rc && (r6 & FMISS_R6_ABORTED))
        rc = -4;
    else if (!rc && (r6 & FMISS_R6_FAILED))
        rc = -10;
    rc = nand_fmiss_end(rc);
    return rc;
}

/* A user-format page into block 0, through the same program as
 * nand_write_pages(): the write test checks that path on a spare bank's
 * block 0, which is not FTL data */
int nand_boot_program_user_page(uint32_t bank, uint32_t page,
                                const void *data, const uint32_t *meta)
{
    struct nand_write w = { bank, page, data, meta };

    if (!data || !nand_chip || !nand_chip->pagesperblock
        || !nand_boot_write_allowed(bank, page / nand_chip->pagesperblock))
        return -2;
    return nand_fmiss_program(&w, 1, NULL);
}
#endif

/* Several pages in one FMSS run: read.s starts the next page before it
 * reads one out when that page is on another chip, so the chips load in
 * parallel. Needs cache-aligned buffers. Each page's result comes from its
 * sector statuses with the rules of nand_read_page_fmt(); a page with erased
 * and programmed sectors mixed, or a failed run, is read again on its own.
 * Uncorrectable pages are returned as such, and the FTL reads them again
 * through nand_read_page(), which also tries the other ECC strength while
 * the part's is not known yet. */
#define NAND_READ_BATCH 16

static struct
{
    uint32_t row[NAND_READ_BATCH], cemask[NAND_READ_BATCH];
    uint32_t dma[NAND_READ_BATCH * NAND_MAX_CHUNKS / 4];
    uint32_t meta[NAND_READ_BATCH * NAND_META_WORDS];
    uint8_t stat[NAND_READ_BATCH * NAND_MAX_CHUNKS];
} nand_rb CACHEALIGN_ATTR;

static bool nand_batch_ok(const struct nand_read *r)
{
#if defined(IPOD_NANO4G) && !defined(BOOTLOADER)
    (void)r;
    return true;                /* nand_read_staged() */
#else
    return !((uintptr_t)r->buf & (CACHEALIGN_SIZE - 1));
#endif
}

static int nand_read_batch(struct nand_read *r, unsigned int n)
{
    unsigned int i, k, chunks = NAND_CHUNKS_PER_PAGE;
    uint32_t r6;
    int rc;

    for (i = 0; i < n; i++)
    {
        nand_rb.row[i] = nand_row(r[i].page);
        nand_rb.cemask[i] = 1u << r[i].bank;
        for (k = 0; k < chunks / 4; k++)
            nand_rb.dma[i * (chunks / 4) + k] =
                (uint32_t)(intptr_t)r[i].buf + k * 4 * NAND_CHUNK_SIZE;
        discard_dcache_range(r[i].buf, nand_pagesize);
    }
    commit_discard_dcache_range(&nand_rb, sizeof(nand_rb));

    FMISS_REG(FMISS_P_ROWS) = (uint32_t)(intptr_t)nand_rb.row;
    FMISS_REG(FMISS_P_CEMASKS) = (uint32_t)(intptr_t)nand_rb.cemask;
    FMISS_REG(FMISS_P_COUNT) = n;
    FMISS_REG(FMISS_P_META) = (uint32_t)(intptr_t)nand_rb.meta;
    FMISS_REG(FMISS_P_DMALIST) = (uint32_t)(intptr_t)nand_rb.dma;
    FMISS_REG(FMISS_P_ECCBUF) = (uint32_t)(intptr_t)nand_rb.stat;
    FMISS_REG(FMISS_P_STATS) = 0;
    FMISS_REG(FMISS_P_CHUNKS) = chunks / 4;
    FMISS_REG(0x0d2c) = NAND_KICK_DATA | NAND_KICK_BCH16;
    FMISS_REG(0x0d30) = NAND_KICK_META | NAND_KICK_BCH16;
    FMISS_REG(0x0d34) = 10 + nand_ecclen - 1;
    FMISS_REG(0x0d38) = nand_ecclen - 1;
    FMISS_REG(FMISS_P_TIMING) = NAND_READ_TIMING;
    rc = nand_fmiss_run(fmss_prog_read, sizeof(fmss_prog_read));
    r6 = FMISS_REG(0x0c30);
    if (!rc && (r6 & FMISS_R6_ABORTED))
        rc = -4;
    rc = nand_fmiss_end(rc);
    nand_touch();
    if (rc)
        return rc;
    discard_dcache_range(&nand_rb, sizeof(nand_rb));

    for (i = 0; i < n; i++)
    {
        const uint8_t *st = nand_rb.stat + i * chunks;
        unsigned int blank = 0, bad = 0, corrected = 0, maxcorr = 0;

        discard_dcache_range(r[i].buf, nand_pagesize);
        for (k = 0; k < chunks; k++)
        {
            if (st[k] == 0xfe)
                blank++;
            else if (st[k] == 0xff)
                bad++;
            else if (st[k])
            {
                corrected++;
                maxcorr = MAX(maxcorr, st[k]);
            }
        }
        if (blank == chunks || (bad < 3 && blank && blank + bad == chunks))
        {
            memset(r[i].buf, 0xff, nand_pagesize);
            if (r[i].meta)
                memset(r[i].meta, 0xff, NAND_META_WORDS * 4);
            r[i].ecc = NAND_ECC_CLEAN;
            continue;
        }
        if (blank)
        {
            /* erased and programmed sectors in one page: the run summary
             * that nand_read_page_fmt() also uses is not per page */
            r[i].ecc = nand_read_page(r[i].bank, r[i].page, r[i].buf,
                                      r[i].meta);
            if (r[i].ecc < 0)
                return r[i].ecc;
            continue;
        }
        if (r[i].meta)
            memcpy(r[i].meta, nand_rb.meta + i * NAND_META_WORDS,
                   NAND_META_WORDS * 4);
        /* the refresh threshold of nand_read_page_fmt() */
        r[i].ecc = bad ? NAND_ECC_FAILED
                 : maxcorr >= (nand_ecclen == 26 ? 11u : 5u) ? NAND_ECC_REFRESH
                 : corrected ? NAND_ECC_CORRECTED : NAND_ECC_CLEAN;
    }
    return 0;
}

#if defined(IPOD_NANO4G) && !defined(BOOTLOADER)
/* The staged pages of a read run are copied to their buffers while the run
 * reads the following pages: page k is in memory once the run has stored
 * the first chunk status word of page k + 1 (read.s stores a page's
 * status words before its last chunk's DMA and the next page's first word
 * after it), which the CPU sees as P_ECCBUF advancing. Only a page whose
 * chunks all read clean is copied then; the batch's checks leave such a
 * page as it is. The rest is copied after the run. */
static struct
{
    const struct nand_read *run, *dst;
    unsigned int k, next;
    uint32_t base, ptr;
    bool copied[NAND_READ_BATCH];
} nand_cp;

static void nand_copy_poll(void)
{
    unsigned int words;

    nand_cp.ptr = FMISS_REG(FMISS_P_ECCBUF);
    words = (nand_cp.ptr - nand_cp.base) / 4;
    while (nand_cp.next < nand_cp.k && words >= 2 * nand_cp.next + 3)
    {
        unsigned int i = nand_cp.next++, c;
        const uint8_t *st = nand_rb.stat + i * NAND_CHUNKS_PER_PAGE;

        if (nand_cp.run[i].buf == nand_cp.dst[i].buf)
            continue;
        discard_dcache_range(st, NAND_CHUNKS_PER_PAGE);
        for (c = 0; c < NAND_CHUNKS_PER_PAGE && !st[c]; c++)
            ;
        if (c < NAND_CHUNKS_PER_PAGE)
            continue;
        discard_dcache_range(nand_cp.run[i].buf, nand_pagesize);
        memcpy(nand_cp.dst[i].buf, nand_cp.run[i].buf, nand_pagesize);
        nand_cp.copied[i] = true;
    }
}

/* A run with a staging page for each unaligned buffer (n <=
 * NAND_READ_BATCH == NAND_STAGE_PAGES), copied to it during or after the
 * run. A run that did not store all its status words is not trusted: its
 * pages are read again on their own. */
static int nand_read_staged(struct nand_read *r, unsigned int n)
{
    static struct nand_read run[NAND_READ_BATCH];
    unsigned int i, staged = 0;
    int rc;

    for (i = 0; i < n; i++)
    {
        run[i] = r[i];
        nand_cp.copied[i] = false;
        if ((uintptr_t)r[i].buf & (CACHEALIGN_SIZE - 1))
            run[i].buf = nand_stage[staged++];
    }
    if (staged)
    {
        nand_cp.run = run;
        nand_cp.dst = r;
        nand_cp.k = n;
        nand_cp.next = 0;
        nand_cp.base = (uint32_t)(intptr_t)nand_rb.stat;
        nand_fmiss_poll_hook = nand_copy_poll;
    }
    rc = nand_read_batch(run, n);
    nand_fmiss_poll_hook = NULL;
    if (!rc && staged
        && nand_cp.ptr != nand_cp.base + n * NAND_CHUNKS_PER_PAGE)
        rc = -5;
    if (rc)
        return rc;
    for (i = 0; i < n; i++)
    {
        if (run[i].buf != r[i].buf && !nand_cp.copied[i])
            memcpy(r[i].buf, run[i].buf, nand_pagesize);
        r[i].ecc = run[i].ecc;
    }
    return 0;
}
#else
#define nand_read_staged nand_read_batch
#endif

int nand_read_pages(struct nand_read *r, unsigned int n)
{
    unsigned int i, j;

    if (!nand_ready || !n)
        return -1;
    for (i = 0; i < n; i++)
        if (r[i].bank >= nand_banks
            || r[i].page >= (uint32_t)nand_chip->blocks
                            * nand_chip->pagesperblock)
            return -1;
    for (i = 0; i < n; )
    {
        int ecc;

        if (nand_batch_ok(&r[i]))
        {
            for (j = i + 1; j < n && j - i < NAND_READ_BATCH
                 && nand_batch_ok(&r[j]); j++)
                ;
            if (j - i > 1 && !nand_read_staged(r + i, j - i))
            {
                i = j;
                continue;
            }
        }
        ecc = nand_read_page(r[i].bank, r[i].page, r[i].buf, r[i].meta);
        if (ecc < 0)
            return -1;
        r[i].ecc = ecc;
        i++;
    }
    return 0;
}

int nand_erase_block(uint32_t bank, uint32_t block)
{
    int rc;

    if (!nand_write_allowed(bank, block))
        return -1;
    rc = nand_fmiss_erase(bank, block);
    nand_touch();
    if (rc)
        logf("nand: erase bank %lu block %lu: %d", (unsigned long)bank,
             (unsigned long)block, rc);
    return rc == -10 ? NAND_OP_FAILED : rc == NAND_FMISS_CHIPS_LOST ? -1
         : rc ? NAND_OP_FAULT : 0;
}

/* two_plane is accepted and ignored. Pages go to the chips in list order,
 * which keeps the order of the pages sent to each bank. */
int nand_write_pages(const struct nand_write *w, unsigned int n,
                     bool two_plane, uint32_t *failbank)
{
    unsigned int i, done = 0;
    int rc;

    (void)two_plane;
    if (!n)
        return -1;
    for (i = 0; i < n; i++)
    {
        if (!w[i].buf || !nand_chip
            || !nand_write_allowed(w[i].bank,
                                   w[i].page / nand_chip->pagesperblock))
        {
            if (failbank)
                *failbank = w[i].bank;
            return -1;
        }
    }
    while (done < n)
    {
        unsigned int count = MIN(n - done, NAND_WRITE_BATCH);

        rc = nand_fmiss_program(w + done, count, failbank);
        if (rc)
        {
            uint32_t failed_bank = failbank ? *failbank : w[done].bank;

            for (i = done; i < done + count; i++)
                if (w[i].bank == failed_bank)
                    break;
            if (i == done + count)
                i = done;
            logf("nand: program bank %lu page %lu: %d",
                 (unsigned long)failed_bank, (unsigned long)w[i].page, rc);
            return rc == -10 ? NAND_OP_FAILED
                 : rc == NAND_FMISS_CHIPS_LOST ? -1 : NAND_OP_FAULT;
        }
        done += count;
    }
    nand_touch();
    return 0;
}

int nand_write_page(uint32_t bank, uint32_t page, const void *databuf,
                    const uint32_t *meta)
{
    struct nand_write w = { bank, page, databuf, meta };

    return nand_write_pages(&w, 1, false, NULL);
}

unsigned int nand_get_bank_count(void)
{
    return nand_banks;
}

uint32_t nand_chip_id(void)
{
    return nand_id;
}

/* The FTL disk starts with Apple's own map: the firmware area (type 0x3f)
 * and a small 0x3e area, then the FAT partition. That partition is itself
 * a disk, with its own MBR ("Apple iPod") and the FAT32 volume at 63
 * (measured). Offer only it, as Apple's disk mode does, and only when a
 * FAT32 boot sector is where the inner MBR says. A sector that cannot be
 * read fails the lookup rather than offering the whole disk. */
static uint32_t nand_user_start;
static uint32_t nand_user_sectors;
static uint8_t nand_user_buf[SECTOR_SIZE] STORAGE_ALIGN_ATTR;

static bool nand_is_fat32_bs(const uint8_t *s)
{
    return s[510] == 0x55 && s[511] == 0xaa
        && (s[11] | s[12] << 8) == SECTOR_SIZE
        && (s[0x24] | s[0x25] << 8 | s[0x26] << 16 | (uint32_t)s[0x27] << 24)
        && !memcmp(&s[0x52], "FAT32", 5);
}

static int nand_find_user_disk(void)
{
    uint32_t total = ftl_num_sectors();
    const uint8_t *e;
    uint32_t outer = 0, inner, i;

    nand_user_start = 0;
    nand_user_sectors = total;
    if (ftl_read(0, 1, nand_user_buf))
        return -1;
    if (nand_user_buf[510] != 0x55 || nand_user_buf[511] != 0xaa)
        return 0;
    for (i = 0; i < 4; i++)
    {
        e = &nand_user_buf[0x1be + 16 * i];
        if (e[4] == 0x0b || e[4] == 0x0c)
        {
            outer = e[8] | e[9] << 8 | e[10] << 16 | (uint32_t)e[11] << 24;
            break;
        }
    }
    if (!outer || outer >= total)
        return 0;
    if (ftl_read(outer, 1, nand_user_buf))
        return -1;
    if (nand_is_fat32_bs(nand_user_buf)
        || nand_user_buf[510] != 0x55 || nand_user_buf[511] != 0xaa)
        return 0;
    e = &nand_user_buf[0x1be];
    if (e[4] != 0x0b && e[4] != 0x0c)
        return 0;
    inner = e[8] | e[9] << 8 | e[10] << 16 | (uint32_t)e[11] << 24;
    if (!inner || inner >= total - outer)
        return 0;
    if (ftl_read(outer + inner, 1, nand_user_buf))
        return -1;
    if (!nand_is_fat32_bs(nand_user_buf))
        return 0;
    nand_user_start = outer;
    nand_user_sectors = total - outer;
    logf("nand: user disk at %lu", (unsigned long)outer);
    return 0;
}

uint32_t nand_user_disk_start(void)
{
    return nand_user_start;
}

int nand_init(void)
{
    uint32_t bank, id;
    int rc;

    nand_ready = false;
    nand_banks = 0;
    nand_chip = NULL;
    nand_id = 0;
    nand_ecclen = 13;

    /* NAND pinmux, as the BootROM's NAND boot path (0x20001b70) sets it */
    PCON6 = (PCON6 & 0x0000000f) | 0x22222220;
    PCON7 = 0x22222222;
    PCON(8) = (PCON(8) & 0xff0000f0) | 0x00333302;

    rc = nand_reset(0);
    if (rc)
    {
        logf("nand: reset failed (%d)", rc);
        return rc;
    }
    if (nand_identify(&id))
    {
        logf("nand: identify failed");
        return NAND_ERR_IDENTIFY;
    }
    /* Keep the ID even for an unknown chip, so the storage error on screen
     * can show which chip it is. */
    nand_id = id;
    /* Apple's table first; the ID's own encoding for any other part */
    if (!nand_find_part(id, &nand_chip_decoded)
        || !nand_decode(id, &nand_chip_decoded))
        nand_chip = &nand_chip_decoded;
    if (nand_chip)
    {
        nand_pagesize = nand_chip->pagesize;
        if (nand_select_ecc())
            nand_chip = NULL;
    }

    for (bank = 1; bank < NAND_MAX_BANKS; bank++)
        if (nand_reset(bank) || nand_identify(&id) || id != nand_id)
            break;
    nand_banks = bank;
    if (!nand_chip)
    {
        logf("nand: unknown chip %08lx x %u", (unsigned long)nand_id,
             nand_banks);
        return NAND_ERR_UNKNOWN;
    }
    /* Apple's populations for this model: two or four chips of one part on
     * the first chip enables, the others empty */
    for (; bank < NAND_MAX_BANKS; bank++)
        if (!nand_reset(bank) && !nand_identify(&id)
            && id != 0 && id != 0xffffffff)
            return NAND_ERR_UNKNOWN;
    if (nand_banks != 2 && nand_banks != NAND_MAX_BANKS)
        return NAND_ERR_UNKNOWN;

    nand_ready = true;
    nand_fill_geo();
    nand_touch();

    rc = ftl_init();
    if (rc)
    {
        logf("nand: FTL mount failed (%d)", rc);
        return NAND_ERR_FTL + rc;
    }
    if (nand_find_user_disk())
    {
        logf("nand: partition table unreadable");
        return NAND_ERR_MBR;
    }
    return 0;
}

void nand_enable(bool on)
{
    (void)on;
}

void nand_spindown(int seconds)
{
    (void)seconds;
}

void nand_sleepnow(void)
{
}

void nand_close(void)
{
}

void nand_spin(void)
{
    nand_touch();
}

int nand_spinup_time(void)
{
    return 0;
}

#ifdef HAVE_STORAGE_FLUSH
int nand_flush(void)
{
    if (!nand_ready)
        return -1;
    return ftl_sync();
}
#endif

int nand_read_sectors(IF_MD(int drive,) sector_t start, int incount,
                     void* inbuf)
{
#ifdef HAVE_MULTIDRIVE
    (void)drive;
#endif
    int rc;

    if (!nand_ready)
        return -1;
    if (start + incount > nand_user_sectors)
        return -2;
    rc = ftl_read((uint32_t)(start + nand_user_start), incount, inbuf);
    if (!rc)
        nand_touch();
    return rc;
}

int nand_write_sectors(IF_MD(int drive,) sector_t start, int count,
                      const void* outbuf)
{
#ifdef HAVE_MULTIDRIVE
    (void)drive;
#endif
    int rc;

    if (!nand_ready)
        return -1;
    if (start + count > nand_user_sectors)
        return -2;
    rc = ftl_write((uint32_t)(start + nand_user_start), count, outbuf);
    if (!rc)
        nand_touch();
    return rc;
}

/* Commit the FTL once the NAND has been quiet this long after a write, so
 * that a reset or a battery pull does not leave a volume to rebuild. On a
 * battery too low for disk writes it is committed at the next tick: the
 * shutdown on a critical battery skips storage_flush(). */
#define NAND_IDLE_COMMIT    (5 * HZ)

int nand_event(long id, intptr_t data)
{
    (void)data;
#ifndef BOOTLOADER
    if (id == Q_STORAGE_TICK && nand_ready
        && TIME_AFTER(current_tick, nand_last_activity_value
                      + (battery_level_safe() ? NAND_IDLE_COMMIT : 0)))
        ftl_commit_idle();
#else
    (void)id;
#endif
    return 0;
}

#ifdef STORAGE_GET_INFO
void nand_get_info(IF_MD(int drive,) struct storage_info *info)
{
    IF_MD((void)drive);
    info->sector_size = SECTOR_SIZE;
    info->num_sectors = nand_user_sectors;
    info->vendor = "Apple";
    info->product = "iPod Nano 4G";
    info->revision = "1.0";
}
#endif

long nand_last_disk_activity(void)
{
    return nand_last_activity_value;
}

#ifdef CONFIG_STORAGE_MULTI
int nand_num_drives(int first_drive)
{
    (void)first_drive;
    return 1;
}
#endif
