/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2015 by Marcin Bukat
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

#include <string.h>
#include "system.h"
#include "semaphore.h"
#include "panic.h"
#include "sdlib.h"
#include "gpio-atj213x.h"
#include "dma-atj213x.h"
#include "cmu-atj213x.h"
#include "regs/regs-dmac.h"
#include "regs/regs-cmu.h"
#include "regs/regs-sd.h"
#include "regs/regs-gpio.h"

/* Seems like you cannot request more in SD_BYTECNT */
#define SD_MAX_XFER_SIZE 0x200

/* Control variables for DMA transfers.
 * As it is not possible to issue concurent rd/wr
 * transfers single instance is enough
 */
static volatile struct dma_hwinfo_t hwinfo;
static volatile int xfer_size = 0;

void sdc_init(void)
{
    /* ungate SD and DMA blocks clock */
    atj213x_clk_enable(BP_CMU_DEVCLKEN_SD);
    atj213x_clk_enable(BP_CMU_DEVCLKEN_DMAC);

    /* Setup pad drive strength ?
     * Without this sd transfers kill lcd communication
     */
    GPIO_PADDRV |= 0x23;

    SD_CTL = BM_SD_CTL_RESE |
             BM_SD_CTL_EN |
             BF_SD_CTL_BSEL_V(AHB) |
             BF_SD_CTL_DATAWID_V(4BIT); /* 0x481 */

    SD_FIFOCTL = BM_SD_FIFOCTL_EMPTY |
                 BM_SD_FIFOCTL_RST |
                 BF_SD_FIFOCTL_THRH_V(10_16EMPTY) |
                 BM_SD_FIFOCTL_FULL |
                 BM_SD_FIFOCTL_IRQP; /* 0x25c */

    SD_BYTECNT = 0;

    SD_RW = BM_SD_RW_WCEF |
            BM_SD_RW_WCST |
            BM_SD_RW_RCST; /* 0x340 */

    SD_CMDRSP = 1;

    /* B22 sd detect active low */
    atj213x_gpio_setup(GPIO_PORTB, 22, GPIO_IN);
}

void sdc_card_reset(void)
{
    for (int i=0; i<5; i++)
    {
        SD_CLK = 0xff;
        while (SD_CLK & 1) { udelay(10); }
    }
}

void sdc_set_speed(unsigned sdfreq)
{
    if (sdfreq == 0)
    {
        panicf("sdc_set_speed() called with sdfreq == 0");
    }

#ifdef SDC_MAX_FREQ
    /* test builds: cap the card clock (derived from COREPLL, 22.5MHz for a
     * 25MHz card at COREPLL 180MHz) */
    if (sdfreq > SDC_MAX_FREQ)
    {
        sdfreq = SDC_MAX_FREQ;
    }
#endif
    unsigned int corefreq = atj213x_get_coreclk();
    unsigned int sddiv = ((corefreq + sdfreq - 1)/sdfreq) - 1;

    if (sddiv > 15)
    {
        /* when low clock is needed during initialization */
        sddiv = (((corefreq/128) + sdfreq - 1)/sdfreq) - 1;
        sddiv |= BM_CMU_SDCLK_D128;
    }

    CMU_SDCLK = BM_CMU_SDCLK_CKEN | sddiv;
}

void sdc_set_bus_width(unsigned width)
{
    if (width == 1)
    {
        SD_CTL = (SD_CTL & ~BM_SD_CTL_DATAWID) |
                 BF_SD_CTL_DATAWID_V(1BIT);
    }
    else
    {
        SD_CTL = (SD_CTL & ~BM_SD_CTL_DATAWID) |
                 BF_SD_CTL_DATAWID_V(4BIT);
    }
}

/* one SD slot, drive 0 of the SD driver */
bool sdc_card_present(IF_MD_NONVOID(int drive))
{
    IF_MD((void)drive);
    return !atj213x_gpio_get(GPIO_PORTB, 22);
}

static void sdc_rd_xfer_setup(void)
{
    SD_BYTECNT = hwinfo.cnt;

    SD_FIFOCTL = BF_SD_FIFOCTL_EMPTY(1)           |
                 BF_SD_FIFOCTL_RST(1)             |
                 BF_SD_FIFOCTL_THRH_V(10_16EMPTY) |
                 BF_SD_FIFOCTL_FULL(1)            |
                 BF_SD_FIFOCTL_DRQE(1); /* 0x259 */

    SD_RW = BF_SD_RW_WCEF(1) | 
            BF_SD_RW_WCST(1) |
            BF_SD_RW_STRD(1) |
            BF_SD_RW_RCST(1); /* 0x3c0 */
}

/* DMA transfer complete callback
 * this is run in IRQ context
 */
static void sdc_dma_rd_cb(void)
{
    xfer_size -= hwinfo.cnt;

    if (xfer_size > 0)
    {
        hwinfo.dst += hwinfo.cnt;
        hwinfo.cnt = MIN(xfer_size, SD_MAX_XFER_SIZE);

        sdc_rd_xfer_setup();

        dma_continue(DMA_CH_SD);
    }
    else
    {
        /* transfer is finished */
        dma_stop(DMA_CH_SD);
    }
}

static void sdc_dma_rd(void *buf, int size)
{
    hwinfo.mode = BF_DMAC_DMA_MODE_DBURLEN_V(SINGLE)   |
                  BF_DMAC_DMA_MODE_RELO(0)             |
                  BF_DMAC_DMA_MODE_DDSP(0)             |
                  BF_DMAC_DMA_MODE_DCOL(0)             |
                  BF_DMAC_DMA_MODE_DDIR_V(INCREASE)    |
                  BF_DMAC_DMA_MODE_DFXA_V(NOT_FIXED)   |
                  BF_DMAC_DMA_MODE_DFXS(0)             |
                  BF_DMAC_DMA_MODE_SBURLEN_V(SINGLE)   |
                  BF_DMAC_DMA_MODE_SDSP(0)             |
                  BF_DMAC_DMA_MODE_SCOL(0)             |
                  BF_DMAC_DMA_MODE_SFXA_V(FIXED)       |
                  BF_DMAC_DMA_MODE_STRG_V(SD)          |
                  BF_DMAC_DMA_MODE_STRANWID_V(WIDTH32) |
                  BF_DMAC_DMA_MODE_SFXS(0);

    /* dma destination DTRG depends on address dram/iram */
    if (iram_address(buf))
    {
        hwinfo.mode |= BF_DMAC_DMA_MODE_DTRG_V(IRAM);
    }
    else
    {
        hwinfo.mode |= BF_DMAC_DMA_MODE_DTRG_V(SDRAM);
    }

    /* destination transfer width depends on buffer alignement */
    if (((unsigned int)buf & 3) == 0)
    {
        hwinfo.mode |= BF_DMAC_DMA_MODE_DTRANWID_V(WIDTH32);
    }
    else if (((unsigned int)buf & 3) == 2)
    {
        hwinfo.mode |= BF_DMAC_DMA_MODE_DTRANWID_V(WIDTH16);
    }
    else
    {
        hwinfo.mode |= BF_DMAC_DMA_MODE_DTRANWID_V(WIDTH8);
    }

    xfer_size = size;

    hwinfo.dst = PHYSADDR((uint32_t)buf);
    hwinfo.src = PHYSADDR((uint32_t)&SD_DAT);
    hwinfo.cnt = MIN(xfer_size, SD_MAX_XFER_SIZE);

    sdc_rd_xfer_setup();

    /* the whole buffer once, the chunks follow without cache maintenance;
     * nothing touches the buffer until the transfer is over */
    commit_discard_dcache_range(buf, size);
    dma_setup(DMA_CH_SD, (struct dma_hwinfo_t *)&hwinfo, sdc_dma_rd_cb);
    dma_continue(DMA_CH_SD);
}

static void sdc_wr_xfer_setup(void)
{
    SD_BYTECNT = hwinfo.cnt;

    SD_FIFOCTL = BF_SD_FIFOCTL_EMPTY(1)           |
                 BF_SD_FIFOCTL_RST(1)             |
                 BF_SD_FIFOCTL_THRH_V(10_16EMPTY) |
                 BF_SD_FIFOCTL_FULL(1)            |
                 BF_SD_FIFOCTL_DRQE(1); /* 0x259 */

    SD_RW = BF_SD_RW_STWR(1) |
            BF_SD_RW_WCEF(1) | 
            BF_SD_RW_WCST(1) |
            BF_SD_RW_STRD(0) |
            BF_SD_RW_RCST(1) |
            BF_SD_RW_RWST(1); /* 0x8341 */
}

/* the DMA of one write block is done (IRQ context) */
static void sdc_dma_wr_cb(void)
{
    xfer_size = 0;
}

/* SD_RW status bits (CARD.DRV card_write_multi_block) */
#define SD_RW_WR_BUSY   BM_SD_RW_STWR   /* block still being sent */
#define SD_RW_WR_DONE   BM_SD_RW_WCEF   /* card took it, not busy any more */
#define SD_RW_WR_CRCERR BM_SD_RW_WCST   /* card answered a CRC error */

/* Write block by block, the way the OF does: a block is out on the bus only
 * when STWR clears, and the card may stay busy programming it after that.
 * Setting up the next block earlier (it resets the FIFO) cut blocks short
 * and the card failed the write. Thread context: the busy wait can take
 * hundreds of ms. Returns 0, -2 on a timeout, -3 on a CRC error. */
static int sdc_write_blocks(void *buf, int size)
{
    hwinfo.mode = BF_DMAC_DMA_MODE_DBURLEN_V(SINGLE)   |
                  BF_DMAC_DMA_MODE_RELO(0)             |
                  BF_DMAC_DMA_MODE_DDSP(0)             |
                  BF_DMAC_DMA_MODE_DCOL(0)             |
                  BF_DMAC_DMA_MODE_DFXA_V(FIXED)       |
                  BF_DMAC_DMA_MODE_DTRG_V(SD)          |
                  BF_DMAC_DMA_MODE_DTRANWID_V(WIDTH32) |
                  BF_DMAC_DMA_MODE_DFXS(0)             |
                  BF_DMAC_DMA_MODE_SBURLEN_V(SINGLE)   |
                  BF_DMAC_DMA_MODE_SDSP(0)             |
                  BF_DMAC_DMA_MODE_SCOL(0)             |
                  BF_DMAC_DMA_MODE_SDIR_V(INCREASE)    |
                  BF_DMAC_DMA_MODE_SFXA_V(NOT_FIXED)   |
                  BF_DMAC_DMA_MODE_SFXS(0);

    /* dma source STRG depends on address dram/iram */
    if (iram_address(buf))
    {
        hwinfo.mode |= BF_DMAC_DMA_MODE_STRG_V(IRAM);
    }
    else
    {
        hwinfo.mode |= BF_DMAC_DMA_MODE_STRG_V(SDRAM);
    }

    /* source transfer width depends on buffer alignement */
    if (((unsigned int)buf & 3) == 0)
    {
        hwinfo.mode |= BF_DMAC_DMA_MODE_STRANWID_V(WIDTH32);
    }
    else if (((unsigned int)buf & 3) == 2)
    {
        hwinfo.mode |= BF_DMAC_DMA_MODE_STRANWID_V(WIDTH16);
    }
    else
    {
        hwinfo.mode |= BF_DMAC_DMA_MODE_STRANWID_V(WIDTH8);
    }

    hwinfo.dst = PHYSADDR((uint32_t)&SD_DAT);
    commit_dcache_range(buf, size);

    int rc = 0;
    for (int off = 0; off < size && !rc; off += SD_MAX_XFER_SIZE)
    {
        unsigned long tmo = current_tick + HZ/2;

        hwinfo.src = PHYSADDR((uint32_t)buf + off);
        hwinfo.cnt = MIN(size - off, SD_MAX_XFER_SIZE);
        xfer_size = hwinfo.cnt;
        sdc_wr_xfer_setup();
        dma_setup(DMA_CH_SD, (struct dma_hwinfo_t *)&hwinfo, sdc_dma_wr_cb);
        dma_continue(DMA_CH_SD);

        while (xfer_size > 0 && !TIME_AFTER(current_tick, tmo))
        {
            yield();
        }
        while ((SD_RW & SD_RW_WR_BUSY) && !TIME_AFTER(current_tick, tmo))
        {
            yield();
        }
        if (xfer_size > 0 || (SD_RW & SD_RW_WR_BUSY))
        {
            rc = -2;
            break;
        }

        /* card busy programming the block */
        while (!(SD_RW & SD_RW_WR_DONE) && !TIME_AFTER(current_tick, tmo))
        {
            yield();
        }
        if (!(SD_RW & SD_RW_WR_DONE))
        {
            /* the OF gives up waiting the same way */
            SD_CMDRSP |= 0x20;
            while (SD_CMDRSP & 0x20)
            {
            }
        }
        if (SD_RW & SD_RW_WR_CRCERR)
        {
            rc = -3;
        }
    }

    int oldlevel = disable_irq_save();
    dma_stop(DMA_CH_SD);
    xfer_size = 0;
    restore_irq(oldlevel);
    return rc;
}

int sdc_send_cmd(IF_MD(int drive,) const uint32_t cmd, const uint32_t arg,
                 struct sd_rspdat_t *rspdat, int datlen)
{
    IF_MD((void)drive);
    /* a response comes within 64 clocks; a dead card must not hold the
     * pin mux (and the LCD) for long */
    unsigned long tmo = current_tick + HZ/10 + 1;
    unsigned int cmdrsp, crc7, rescrc;
    unsigned rsp = SDLIB_RSP(cmd);

    memset(rspdat->response, 0, 4*sizeof(uint32_t));

    atj213x_gpio_muxsel(GPIO_MUXSEL_SD);

    SD_ARG = arg;
    SD_CMD = SDLIB_CMD(cmd);

    /* this sets bit0 to clear STAT and mark response type */
    switch (rsp)
    {
        case SDLIB_RSP_NRSP:
            cmdrsp = 0x05;
            break;

        case SDLIB_RSP_R1:
        case SDLIB_RSP_R6:
            cmdrsp = 0x03;
            break;

        case SDLIB_RSP_R2:
            cmdrsp = 0x11;
            break;

        case SDLIB_RSP_R3:
            cmdrsp = 0x09;
            break;

        default:
            atj213x_gpio_mux_unlock(GPIO_MUXSEL_SD);
            panicf("Invalid SD response requested: 0x%0x", rsp);
    }

    /* Kick SD transaction in */
    SD_CMDRSP = cmdrsp;
    udelay(1);

    /* prepare DMA transfer: reads are armed now, writes go block by block
     * after the response (sdc_write_blocks) */
    if (rspdat->data && datlen > 0 && rspdat->rd)
    {
        sdc_dma_rd(rspdat->data, datlen);
    }

    /* command finish wait; a slow card must not keep other threads off the
     * CPU */
    int spin = 0;
    do
    {
        if (++spin > 200)
        {
            yield();
        }
        if (TIME_AFTER(current_tick, tmo))
        {
            atj213x_gpio_mux_unlock(GPIO_MUXSEL_SD);
            return -1;
        }
    } while (SD_CMDRSP & cmdrsp);


    if (rsp != SDLIB_RSP_NRSP)
    {
        /* check CRC */
        if (rsp == SDLIB_RSP_R1)
        {
            crc7 = SD_CRC7;
            rescrc = SD_RSPBUF(0) & 0xff;

            if (crc7 ^ rescrc)
            {
                atj213x_gpio_mux_unlock(GPIO_MUXSEL_SD);
                panicf("Invalid SD CRC: 0x%02x != 0x%02x", rescrc, crc7);
            }
        }

        if (rsp == SDLIB_RSP_R2)
        {
            rspdat->response[0] = SD_RSPBUF(3);
            rspdat->response[1] = SD_RSPBUF(2);
            rspdat->response[2] = SD_RSPBUF(1);
            rspdat->response[3] = SD_RSPBUF(0);
        }
        else
        {
            rspdat->response[0] = (SD_RSPBUF(1)<<24) | (SD_RSPBUF(0)>>8);
        }
    }

    /* data stage: never wait forever, a stalled transfer would hold the
     * pin mux and with it the LCD. 500ms covers the longest write busy
     * the SD spec allows (SDXC); 64kB take about 6ms on the bus. The pin
     * mux lock timeout must stay above this. */
    if (rspdat->data && datlen > 0 && !rspdat->rd)
    {
        int rc = sdc_write_blocks(rspdat->data, datlen);
        if (rc)
        {
            SD_FIFOCTL |= BM_SD_FIFOCTL_RST;
        }
        atj213x_gpio_mux_unlock(GPIO_MUXSEL_SD);
        return rc;
    }

    if (rspdat->data && datlen > 0)
    {
        unsigned long dtmo = current_tick + HZ/2 + datlen / (64*1024) * HZ/10;
        while (xfer_size > 0 && !TIME_AFTER(current_tick, dtmo))
        {
            yield();
        }

        if (xfer_size > 0)
        {
            int oldlevel = disable_irq_save();
            dma_stop(DMA_CH_SD);
            xfer_size = 0;
            restore_irq(oldlevel);
            SD_FIFOCTL |= BM_SD_FIFOCTL_RST;

            atj213x_gpio_mux_unlock(GPIO_MUXSEL_SD);
            return -2;
        }

        /* drop lines the CPU may have pulled in meanwhile */
        if (rspdat->rd)
        {
            commit_discard_dcache_range(rspdat->data, datlen);
        }
    }

    atj213x_gpio_mux_unlock(GPIO_MUXSEL_SD);

    return 0;
}
