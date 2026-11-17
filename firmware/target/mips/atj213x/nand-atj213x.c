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

/* Physical NAND access for the FTL (ftl-atj213x.h).
 *
 * The controller is driven by command words written to +0x24, see
 * utils/hwstub/tools/lua/atj/nand.lua for their format; the register names
 * here are the ones of nand.lua, regs-nand.h follows the ATJ2135 guide
 * which does not match this controller. Sector reads follow the OF driver
 * (NAND96R1.DRV FUN_8001ac54, BREC96R1 the same): per 512 byte sector the
 * spare bytes are read first (column 0x1000 + 16 * sector), then the data
 * with DMA. The controller checks the BCH code (t=8 over data and the 3 user
 * bytes, ECC mode 1, which the OF uses on the ATJ2135N) and reports the
 * errors in ECCMODE[31:28], each one in a register at +0x30: byte position
 * in bits 17:8 (0x200-0x202 are the user bytes), XOR mask in bits 7:0.
 * 0xf means no codeword was found: an erased sector or an uncorrectable
 * one. The user bytes come from +0x20. */

#include "config.h"
#include "system.h"
#include "kernel.h"
#include <string.h>
#include "gpio-atj213x.h"
#include "ftl-atj213x.h"
#include "nand-atj213x.h"
#include "regs/regs-cmu.h"
#include "regs/regs-dmac.h"

#define NAND_REG(off)       (*(volatile uint32_t *)(0xb00a0000 + (off)))
#define NAND_CTL            NAND_REG(0x00)
#define NAND_STATUS         NAND_REG(0x04)
#define NAND_FIFOTIM        NAND_REG(0x08)
#define NAND_COLSPARE       NAND_REG(0x0c)
#define NAND_COLMAIN        NAND_REG(0x10)
#define NAND_ROW            NAND_REG(0x14)
#define NAND_ROWHI          NAND_REG(0x18)
#define NAND_DATALEN        NAND_REG(0x1c)
#define NAND_USERDATA       NAND_REG(0x20)
#define NAND_FSM            NAND_REG(0x24)
#define NAND_FIFO           NAND_REG(0x28)
#define NAND_ECCMODE        NAND_REG(0x2c)
#define NAND_ECCERR(i)      NAND_REG(0x30 + 4 * (i))
#define NAND_FIFO_PHYS      0x100a0028

#define STATUS_FSM_BUSY     (1u << 31)
#define STATUS_XFER_BUSY    (1u << 7)
#define STATUS_READY        (1u << 5)   /* chip R/B */
#define STATUS_ECC_READY    (1u << 3)

#define NAND_PPB            128         /* pages per physical block */
#define NAND_SECS           8           /* sectors per page (4KiB) */
#define NAND_SPARE_COL      0x1000      /* spare bytes after the data */
#define NAND_SPARE_SEC      16

/* Interface timing. The OF (NAND96R1 FUN_80019f3c) takes entry
 * ceil(120 / 30) = 4 of its table at 0x8001c64c for this chip (30 from the
 * probe, geometry +0xc): NAND clock / 2, FIFO timing 2, read back from the
 * running OF, which clocks CCLK 120 MHz, SCLK 60 MHz. Whichever of the two
 * the divider takes, / 3 never runs the interface faster than the OF does:
 * 30 MHz from SCLK 90 MHz or 60 MHz from CCLK 180 MHz when boosted, less
 * unboosted. A frequency change can come in the middle of a transfer, so
 * the divider is fixed for the highest clock. The table (index, divider,
 * FIFO flag: 0 = timing 2, 1 = timing 4) gives entry ceil(180 / 30) = 6
 * for the boosted 180 MHz: / 2 with FIFO timing 4. A low level test read
 * and programmed clean at / 9, / 4, / 3, / 2 and / 2 with FIFO timing 2. The raw dump was made with
 * / 9 (entry 22). */
#define NAND_CLKDIV         1
#define NAND_TIMING         4

/* read every programmed page back and compare (debug builds: define it to
 * 1). Off like in the OF: a failed program shows in the status byte, bit
 * errors are left to the ECC, and the low level test found at most 2 raw
 * bit errors per sector against 8 correctable. It cost about 1 ms per
 * superpage. The 1 in 125 "failures" seen on 2026-10-31 were mark_dead
 * programs over written page 0 (now atjnand_mark_pair, no read back). */
#ifndef ATJ213X_NAND_VERIFY
#define ATJ213X_NAND_VERIFY 0
#endif
bool atjnand_verify = ATJ213X_NAND_VERIFY;

/* two-plane program commands of the chip table the OF gets from the probe
 * (IRAM 0xb4040100, read from the running OF: 11 80 on the Micron
 * 2c d7 94 3e; geometry flag bit 2 enables them) */
#define PLANE_CMD_DUMMY     0x11
#define PLANE_CMD_SECOND    0x80

#define DMA_CH_NAND         3
/* FIFO -> SDRAM and SDRAM -> FIFO, 32 bit, the OF's mode words
 * (NAND96R1 FUN_8001a26c / FUN_8001a3a8) */
#define DMA_MODE_TO_SDRAM   0x8401a4
#define DMA_MODE_FROM_SDRAM 0x1a40084

/* status byte (70h) */
#define NSTAT_FAIL          (1 << 0)
#define NSTAT_READY         (1 << 6)

#define NAND_TMO            (HZ / 10)
/* a controller that keeps timing out is given up: the FTL mounts at boot and
 * a rebuild reads thousands of pages, 100ms each would stall it for long */
#define NAND_MAX_TIMEOUTS   32
/* the waits also stop after this many polls: with interrupts off (the
 * data load of a program) the tick does not advance */
#define NAND_SPIN_MAX       5000000

static struct mutex nand_mtx;
static bool nand_inited;
static uint8_t secbuf[512] CACHEALIGN_ATTR;

struct atjnand_stats atjnand_stats;

/* DMAC_CTL is shared with the channels started from interrupts (USB) */
static void dma_reset(void)
{
    int oldlevel = disable_irq_save();
    DMAC_CTL |= 1 << (16 + DMA_CH_NAND);
    restore_irq(oldlevel);
}

static int wait_clear(uint32_t mask)
{
    long tmo = current_tick + NAND_TMO;
    int spins = 0;
    while (NAND_STATUS & mask)
    {
        if (TIME_AFTER(current_tick, tmo) || ++spins > NAND_SPIN_MAX)
        {
            atjnand_stats.timeouts++;
            atjnand_stats.last_status = NAND_STATUS;
            return -1;
        }
    }
    return 0;
}

static int wait_set(uint32_t mask)
{
    long tmo = current_tick + NAND_TMO;
    int spins = 0;
    while (!(NAND_STATUS & mask))
    {
        if (TIME_AFTER(current_tick, tmo) || ++spins > NAND_SPIN_MAX)
        {
            atjnand_stats.timeouts++;
            atjnand_stats.last_status = NAND_STATUS;
            return -1;
        }
    }
    return 0;
}

static void chip_select(void)
{
    /* CE0 */
    NAND_CTL = (NAND_CTL & 0xffffff86) | (1 << 4) | 1;
}

static void chip_deselect(void)
{
    NAND_CTL &= 0xffffff86;
}

static void ctrl_setup(void)
{
    CMU_DEVCLKEN |= BM_CMU_DEVCLKEN_NAND | BM_CMU_DEVCLKEN_DMAC;
    CMU_DEVRST &= ~BM_CMU_DEVRST_NAND;
    udelay(10);
    CMU_DEVRST |= BM_CMU_DEVRST_NAND;
    udelay(10);
    CMU_NANDCLK = NAND_CLKDIV;
    udelay(10);
    NAND_FIFOTIM = NAND_TIMING;
    udelay(10);
    NAND_CTL = 0x40903;
    NAND_ECCMODE = 1;
    NAND_COLSPARE = 0;
    NAND_COLMAIN = 0;
    NAND_ROW = 0;
    NAND_ROWHI = 0;
    NAND_USERDATA = 0;
    NAND_DATALEN = 0;
}

/* 00h col row 30h: the page to the chip's cache */
static int page_load(uint32_t row)
{
    if (wait_clear(STATUS_FSM_BUSY))
    {
        return -1;
    }
    NAND_COLMAIN = 0;
    NAND_ROW = row;
    NAND_ROWHI = 0;
    NAND_FSM = 0x80b10000;
    NAND_FSM = 0x50030;
    /* busy shows only after 30h is out and R/B some time later */
    udelay(2);
    (void)NAND_FSM;
    if (wait_clear(STATUS_FSM_BUSY))
    {
        return -1;
    }
    /* FSM idle is not the page in cache: MLC upper pages take long */
    return wait_set(STATUS_READY);
}


/* the DMA channel is programmed before the read command and started after
 * it, as the BROM and the OF do; its interrupt stays off, it is polled */
static void dma_program(void *buf)
{
    dma_reset();
    DMAC_DMA_SRC(DMA_CH_NAND) = NAND_FIFO_PHYS;
    DMAC_DMA_DST(DMA_CH_NAND) = PHYSADDR((uint32_t)buf);
    DMAC_DMA_MODE(DMA_CH_NAND) = DMA_MODE_TO_SDRAM;
    DMAC_DMA_CNT(DMA_CH_NAND) = 512;
}

static void dma_program_out(const void *buf)
{
    dma_reset();
    DMAC_DMA_SRC(DMA_CH_NAND) = PHYSADDR((uint32_t)buf);
    DMAC_DMA_DST(DMA_CH_NAND) = NAND_FIFO_PHYS;
    DMAC_DMA_MODE(DMA_CH_NAND) = DMA_MODE_FROM_SDRAM;
    DMAC_DMA_CNT(DMA_CH_NAND) = 512;
}

static int dma_wait(void)
{
    long tmo = current_tick + NAND_TMO;
    int spins = 0;
    while (DMAC_DMA_CMD(DMA_CH_NAND) & 1)
    {
        if (TIME_AFTER(current_tick, tmo) || ++spins > NAND_SPIN_MAX)
        {
            atjnand_stats.timeouts++;
            atjnand_stats.last_status = DMAC_DMA_CNT(DMA_CH_NAND);
            dma_reset();
            return -1;
        }
    }
    return 0;
}

/* time per kind of operation (atjnand_stats.us_*): CP0 Count runs at half
 * the CPU clock, scaled with the frequency at the end of the operation */
static inline uint32_t t_start(void)
{
    return read_c0_count();
}

/* when the last program's 10h went out: before it the data load, after it
 * the chip's program time (atjnand_stats.us_prog_load) */
static uint32_t prog_issue_t;

static void t_add_span(uint32_t *us, uint32_t t0, uint32_t t1)
{
    uint32_t per_us = cpu_frequency / 2000000;
    if (per_us)
    {
        *us += (t1 - t0) / per_us;
    }
}

static void t_add(uint32_t *us, uint32_t t0)
{
    uint32_t per_us = cpu_frequency / 2000000;
    if (per_us)
    {
        *us += (read_c0_count() - t0) / per_us;
    }
}

static int page_load_timed(uint32_t row)
{
    uint32_t t0 = t_start();
    int rc = page_load(row);
    t_add(&atjnand_stats.us_load, t0);
    return rc;
}

/* zero bits of a word aligned sector buffer, stops counting above limit */
static int zero_bits(const uint8_t *p, int n, int limit)
{
    const uint32_t *w = (const uint32_t *)p;
    int z = 0;
    for (int i = 0; i < n / 4 && z <= limit; i++)
    {
        if (w[i] != 0xffffffff)
        {
            z += __builtin_popcount(~w[i]);
        }
    }
    return z;
}

/* sectors go by DMA straight to the caller's buffer when it is cache line
 * aligned SDRAM, else through secbuf */
static bool dma_direct(const void *p)
{
    uint32_t a = (uint32_t)p;
    return !(a & (CACHEALIGN_SIZE - 1)) && ATJ_IS_DRAM(a, 512);
}

/* one sector of the page in the chip's cache to buf (cache line aligned
 * SDRAM); returns corrected bits, -1 uncorrectable, -2 controller timeout */
static int sector_read(int sec, uint8_t *buf, uint8_t user[3])
{
    if (wait_clear(STATUS_FSM_BUSY))
    {
        return -2;
    }

    discard_dcache_range(buf, 512);
    dma_program(buf);

    NAND_DATALEN = 512;
    NAND_COLSPARE = NAND_SPARE_COL + NAND_SPARE_SEC * sec;
    NAND_COLMAIN = 512 * sec;
    /* spare (parity, user bytes) into the ECC engine */
    NAND_FSM = 0x81810005;
    NAND_FSM = 0x10900e0;
    (void)NAND_FSM;
    if (wait_clear(STATUS_FSM_BUSY))
    {
        return -2;
    }
    /* data through the ECC engine to memory */
    NAND_FSM = 0x80810005;
    NAND_FSM = 0x900e0;
    DMAC_DMA_CMD(DMA_CH_NAND) = 1;
    if (dma_wait())
    {
        return -2;
    }
    (void)NAND_FSM;
    if (wait_clear(STATUS_FSM_BUSY) || wait_set(STATUS_ECC_READY))
    {
        return -2;
    }
    discard_dcache_range(buf, 512);

    uint32_t u = NAND_USERDATA;
    user[0] = u;
    user[1] = u >> 8;
    user[2] = u >> 16;

    unsigned nerr = NAND_ECCMODE >> 28;
    if (nerr == 0)
    {
        return 0;
    }
    if (nerr == 0xf)
    {
        /* erased (with a few stray zero bits), or beyond repair */
        if (zero_bits(buf, 512, 8) + __builtin_popcount(~(u | 0xff000000)) <= 8)
        {
            memset(buf, 0xff, 512);
            memset(user, 0xff, 3);
            atjnand_stats.erased++;
            return 0;
        }
        atjnand_stats.uncorrectable++;
        return -1;
    }
    for (unsigned i = 0; i < nerr; i++)
    {
        uint32_t e = NAND_ECCERR(i);
        unsigned pos = (e >> 8) & 0x3ff;
        if (pos < 512)
        {
            buf[pos] ^= e & 0xff;
        }
        else if (pos < 515)
        {
            user[pos - 512] ^= e & 0xff;
        }
    }
    atjnand_stats.corrected += nerr;
    return nerr;
}

/* called with the mutex, the pin mux and the chip selected */
static int page_read(int blk, int page, unsigned secmask, uint8_t *data,
                     uint8_t (*user)[3])
{
    int worst = 0;

    atjnand_stats.page_reads++;
    if (page_load_timed(blk * NAND_PPB + page))
    {
        return -1;
    }
    for (int s = 0; s < NAND_SECS; s++)
    {
        if (!(secmask & (1u << s)))
        {
            continue;
        }
        uint8_t u[3];
        uint8_t *dst = data && dma_direct(data + 512 * s) ? data + 512 * s : secbuf;
        int rc = sector_read(s, dst, u);
        if (rc == -2)
        {
            /* controller stuck: start it over, the page is lost */
            ctrl_setup();
            chip_select();
            return -1;
        }
        if (rc < 0)
        {
            worst = -1;
        }
        else if (worst >= 0 && rc > worst)
        {
            worst = rc;
        }
        if (data && dst == secbuf)
        {
            memcpy(data + 512 * s, secbuf, 512);
        }
        if (user)
        {
            memcpy(user[s], u, 3);
        }
    }
    return worst;
}

int atjnand_read(int blk, int page, unsigned secmask, uint8_t *data,
                 uint8_t (*user)[3])
{
    if (!nand_inited || atjnand_stats.timeouts >= NAND_MAX_TIMEOUTS)
    {
        return -1;
    }

    mutex_lock(&nand_mtx);
    atj213x_gpio_muxsel(GPIO_MUXSEL_NAND);
    chip_select();
    uint32_t t0 = t_start();
    int rc = page_read(blk, page, secmask, data, user);
    t_add(&atjnand_stats.us_read, t0);
    chip_deselect();
    atj213x_gpio_mux_unlock(GPIO_MUXSEL_NAND);
    mutex_unlock(&nand_mtx);
    return rc;
}

/* 70h until the chip is ready (NAND96R1 FUN_8001b290): 0 or -1 if the
 * program/erase failed */
static int wait_status(void)
{
    long tmo = current_tick + NAND_TMO;
    while (1)
    {
        if (wait_clear(STATUS_FSM_BUSY))
        {
            return -1;
        }
        NAND_DATALEN = 1;
        NAND_FSM = 0x90070;
        if (wait_clear(STATUS_XFER_BUSY))
        {
            return -1;
        }
        uint32_t st = NAND_FIFO & 0xff;
        /* the command byte read back means ready and passed (the OF maps
         * it to 0xff) */
        if (st == 0x70)
        {
            st = 0xff;
        }
        (void)NAND_FSM;
        if (wait_clear(STATUS_FSM_BUSY))
        {
            return -1;
        }
        if (st & NSTAT_READY)
        {
            return (st & NSTAT_FAIL) ? -1 : 0;
        }
        if (TIME_AFTER(current_tick, tmo))
        {
            atjnand_stats.timeouts++;
            atjnand_stats.last_status = st;
            return -1;
        }
    }
}

/* one page: 80h, per sector the data then the spare (the controller adds
 * the BCH parity, the user bytes come from +0x20), 10h (NAND96R1
 * FUN_8001a958 and its caller). Read back after: a sector that does not
 * come back is a program failure, the FTL retires the block (worn blocks
 * program "fine" and do not read back, seen on the E150). */
/* 80h (cmd: the command word with its address phase) and the row, then
 * per sector the data and the spare */
static int load_page(uint32_t row, uint32_t cmd, const uint8_t *data,
                     const uint8_t (*user)[3])
{
    if (wait_clear(STATUS_FSM_BUSY))
    {
        return -1;
    }
    NAND_COLMAIN = 0;
    NAND_ROW = row;
    NAND_ROWHI = 0;
    NAND_FSM = cmd;
    (void)NAND_FSM;
    if (wait_clear(STATUS_FSM_BUSY))
    {
        return -1;
    }

    /* the whole page is written back once and its sectors go out by DMA
     * from the caller's buffer, the copy through secbuf took as long as
     * the bus transfer */
    bool direct = dma_direct(data) && dma_direct(data + 512 * (NAND_SECS - 1));
    if (direct)
    {
        commit_discard_dcache_range(data, 512 * NAND_SECS);
    }
    for (int s = 0; s < NAND_SECS; s++)
    {
        NAND_USERDATA = user[s][0] | user[s][1] << 8 | user[s][2] << 16 |
                        0xff000000;
        if (direct)
        {
            dma_program_out(data + 512 * s);
        }
        else
        {
            memcpy(secbuf, data + 512 * s, 512);
            commit_discard_dcache_range(secbuf, sizeof(secbuf));
            dma_program_out(secbuf);
        }

        NAND_DATALEN = 512;
        NAND_COLMAIN = 512 * s;
        NAND_FSM = 0x8b0085;
        DMAC_DMA_CMD(DMA_CH_NAND) = 1;
        if (dma_wait())
        {
            return -1;
        }
        (void)NAND_FSM;
        if (wait_clear(STATUS_FSM_BUSY))
        {
            return -1;
        }
        NAND_COLSPARE = NAND_SPARE_COL + NAND_SPARE_SEC * s;
        NAND_FSM = 0x18b0085;
        (void)NAND_FSM;
        if (wait_clear(STATUS_FSM_BUSY))
        {
            return -1;
        }
    }
    return 0;
}

static int commit_wait(void)
{
    if (wait_clear(STATUS_FSM_BUSY))
    {
        return -1;
    }
    return wait_status();
}

static int page_program(int blk, int page, const uint8_t *data,
                        const uint8_t (*user)[3])
{
    int rc = load_page(blk * NAND_PPB + page, 0xb30080, data, user);
    if (rc == 0)
    {
        NAND_FSM = 0x10010;
        (void)NAND_FSM;
        prog_issue_t = t_start();
    }
    return rc ? -1 : commit_wait();
}

/* The same page of blocks blk and blk + 1 (the two planes) with one
 * program, one tPROG, as NAND96R1 FUN_8001b680 does: 80h plane 0, 11h
 * (dummy confirm, tDBSY), 80h plane 1, 10h. */
static int pair_program(int blk, int page, const uint8_t *data,
                        const uint8_t (*user)[NAND_SECS][3])
{
    int rc = load_page(blk * NAND_PPB + page, 0xb30080, data, user[0]);
    if (rc == 0)
    {
        NAND_FSM = 0x10000 | PLANE_CMD_DUMMY;
        (void)NAND_FSM;
        /* R/B drops some time after the command */
        udelay(2);
        rc = wait_clear(STATUS_FSM_BUSY) || wait_set(STATUS_READY);
    }
    if (rc == 0)
    {
        rc = load_page((blk + 1) * NAND_PPB + page, 0xb30000 | PLANE_CMD_SECOND,
                       data + NAND_SECS * 512, user[1]);
    }
    if (rc == 0)
    {
        NAND_FSM = 0x10010;
        (void)NAND_FSM;
        prog_issue_t = t_start();
    }
    return rc ? -1 : commit_wait();
}

static uint8_t verify_buf[NAND_SECS * 512] CACHEALIGN_ATTR;
static uint8_t verify_user[NAND_SECS][3];

int atjnand_program(int blk, int page, const uint8_t *data,
                    const uint8_t (*user)[3])
{
    if (!nand_inited || atjnand_stats.timeouts >= NAND_MAX_TIMEOUTS)
    {
        return -1;
    }

    mutex_lock(&nand_mtx);
    atj213x_gpio_muxsel(GPIO_MUXSEL_NAND);
    chip_select();
    atjnand_stats.page_programs++;
    uint32_t t0 = t_start();
    int rc = page_program(blk, page, data, user);
    t_add(&atjnand_stats.us_prog, t0);
    t_add_span(&atjnand_stats.us_prog_load, t0, prog_issue_t);
    if (atjnand_verify && rc == 0)
    {
        t0 = t_start();
        int r = page_read(blk, page, 0xff, verify_buf, verify_user);
        t_add(&atjnand_stats.us_verify, t0);
        if (r < 0 || memcmp(verify_buf, data, sizeof(verify_buf)) ||
            memcmp(verify_user, user, sizeof(verify_user)))
        {
            atjnand_stats.verify_fail++;
            rc = -1;
        }
    }
    if (rc)
    {
        atjnand_stats.program_fail++;
    }
    chip_deselect();
    atj213x_gpio_mux_unlock(GPIO_MUXSEL_NAND);
    mutex_unlock(&nand_mtx);
    return rc;
}

/* 60h row D0h (NAND96R1 FUN_8001bf9c) */
int atjnand_erase(int blk)
{
    if (!nand_inited || atjnand_stats.timeouts >= NAND_MAX_TIMEOUTS)
    {
        return -1;
    }

    mutex_lock(&nand_mtx);
    atj213x_gpio_muxsel(GPIO_MUXSEL_NAND);
    chip_select();
    atjnand_stats.erases++;
    uint32_t t0 = t_start();
    int rc = wait_clear(STATUS_FSM_BUSY);
    if (rc == 0)
    {
        NAND_ROW = blk * NAND_PPB;
        NAND_ROWHI = 0;
        NAND_FSM = 0x310060;
        (void)NAND_FSM;
        rc = wait_clear(STATUS_FSM_BUSY);
    }
    if (rc == 0)
    {
        NAND_FSM = 0x100d0;
        (void)NAND_FSM;
        rc = wait_clear(STATUS_FSM_BUSY);
    }
    if (rc == 0)
    {
        rc = wait_status();
    }
    t_add(&atjnand_stats.us_erase, t0);
    if (rc)
    {
        atjnand_stats.erase_fail++;
    }
    chip_deselect();
    atj213x_gpio_mux_unlock(GPIO_MUXSEL_NAND);
    mutex_unlock(&nand_mtx);
    return rc;
}

/* both planes of a pair: blocks blk and blk + 1, page `page`, data
 * 2 * 4 KiB, with one two-plane program; both pages are read back */
int atjnand_program_pair(int blk, int page, const uint8_t *data,
                         const uint8_t (*user)[NAND_SECS][3])
{
    if (!nand_inited || atjnand_stats.timeouts >= NAND_MAX_TIMEOUTS)
    {
        return -1;
    }

    mutex_lock(&nand_mtx);
    atj213x_gpio_muxsel(GPIO_MUXSEL_NAND);
    chip_select();
    atjnand_stats.page_programs += 2;
    uint32_t t0 = t_start();
    int rc = pair_program(blk, page, data, user);
    t_add(&atjnand_stats.us_prog, t0);
    t_add_span(&atjnand_stats.us_prog_load, t0, prog_issue_t);
    for (int pl = 0; atjnand_verify && pl < 2 && rc == 0; pl++)
    {
        t0 = t_start();
        int r = page_read(blk + pl, page, 0xff, verify_buf, verify_user);
        t_add(&atjnand_stats.us_verify, t0);
        if (r < 0 || memcmp(verify_buf, data + pl * NAND_SECS * 512, sizeof(verify_buf)) ||
            memcmp(verify_user, user[pl], sizeof(verify_user)))
        {
            atjnand_stats.verify_fail++;
            rc = -1;
        }
    }
    if (rc)
    {
        atjnand_stats.program_fail++;
    }
    chip_deselect();
    atj213x_gpio_mux_unlock(GPIO_MUXSEL_NAND);
    mutex_unlock(&nand_mtx);
    return rc;
}

/* a status mark over page `page` of both planes, already written: one
 * two-plane program, no read back (it could not match), not counted as a
 * failure */
int atjnand_mark_pair(int blk, int page, const uint8_t *data,
                      const uint8_t (*user)[NAND_SECS][3])
{
    if (!nand_inited || atjnand_stats.timeouts >= NAND_MAX_TIMEOUTS)
    {
        return -1;
    }

    mutex_lock(&nand_mtx);
    atj213x_gpio_muxsel(GPIO_MUXSEL_NAND);
    chip_select();
    atjnand_stats.page_programs += 2;
    uint32_t t0 = t_start();
    int rc = pair_program(blk, page, data, user);
    t_add(&atjnand_stats.us_prog, t0);
    atjnand_stats.marks++;
    chip_deselect();
    atj213x_gpio_mux_unlock(GPIO_MUXSEL_NAND);
    mutex_unlock(&nand_mtx);
    return rc;
}

/* blocks blk and blk + 1 with one two-plane erase: 60h row, 60h row, D0h
 * (NAND96R1 FUN_8001bf9c) */
int atjnand_erase_pair(int blk)
{
    if (!nand_inited || atjnand_stats.timeouts >= NAND_MAX_TIMEOUTS)
    {
        return -1;
    }

    mutex_lock(&nand_mtx);
    atj213x_gpio_muxsel(GPIO_MUXSEL_NAND);
    chip_select();
    atjnand_stats.erases += 2;
    uint32_t t0 = t_start();
    int rc = 0;
    for (int pl = 0; pl < 2 && rc == 0; pl++)
    {
        rc = wait_clear(STATUS_FSM_BUSY);
        if (rc == 0)
        {
            NAND_ROW = (blk + pl) * NAND_PPB;
            NAND_ROWHI = 0;
            NAND_FSM = 0x310060;
            (void)NAND_FSM;
            rc = wait_clear(STATUS_FSM_BUSY);
        }
    }
    if (rc == 0)
    {
        NAND_FSM = 0x100d0;
        (void)NAND_FSM;
        rc = wait_clear(STATUS_FSM_BUSY);
    }
    if (rc == 0)
    {
        rc = wait_status();
    }
    t_add(&atjnand_stats.us_erase, t0);
    if (rc)
    {
        atjnand_stats.erase_fail++;
    }
    chip_deselect();
    atj213x_gpio_mux_unlock(GPIO_MUXSEL_NAND);
    mutex_unlock(&nand_mtx);
    return rc;
}


int atjnand_init(void)
{
    if (nand_inited)
    {
        return 0;
    }
    mutex_init(&nand_mtx);
    /* the timing stats need CP0 Count, Cause.DC may have it stopped */
    write_c0_cause(read_c0_cause() & ~(1u << 27));

    atj213x_gpio_muxsel(GPIO_MUXSEL_NAND);
    ctrl_setup();
    /* RESET (FFh), as the OF and the BROM do */
    chip_select();
    int rc = wait_clear(STATUS_FSM_BUSY);
    if (rc == 0)
    {
        NAND_FSM = 0x100ff;
        (void)NAND_FSM;
        rc = wait_clear(STATUS_FSM_BUSY);
        mdelay(5);
    }
    /* READ ID (90h) for the debug screen */
    if (rc == 0)
    {
        NAND_ROW = 0;
        NAND_DATALEN = 4;
        NAND_FSM = 0x190090;
        (void)NAND_FSM;
        rc = wait_clear(STATUS_XFER_BUSY);
        if (rc == 0)
        {
            atjnand_stats.id = NAND_FIFO;
            (void)NAND_FSM;
            rc = wait_clear(STATUS_FSM_BUSY);
        }
    }
    chip_deselect();
    atj213x_gpio_mux_unlock(GPIO_MUXSEL_NAND);

    nand_inited = rc == 0;
    return rc;
}
