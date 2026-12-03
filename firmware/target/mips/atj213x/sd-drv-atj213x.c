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
#include "kernel.h"
#include "panic.h"
#include "sd.h"
#include "sdmmc_host.h"
#ifdef HAVE_HOTSWAP
#include "sdmmc_poll.h"
#endif
#include "sd-atj213x.h"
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

static void sdc_init(void)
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
}

static void sdc_card_reset(void)
{
    for (int i=0; i<5; i++)
    {
        SD_CLK = 0xff;
        while (SD_CLK & 1) { udelay(10); }
    }
}

static void sdc_set_speed(unsigned sdfreq)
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

static void sdc_set_bus_width(unsigned width)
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

/* the card detect switch, B22, active low */
bool atj213x_sd_card_present(void)
{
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

/* stop a read whose command or data did not come */
static void sdc_dma_rd_abort(void)
{
    int oldlevel = disable_irq_save();
    dma_stop(DMA_CH_SD);
    xfer_size = 0;
    restore_irq(oldlevel);
    SD_FIFOCTL |= BM_SD_FIFOCTL_RST;
}

/*
 * The sdmmc_host controller.
 *
 * The SD pins are shared with the LCD and the NAND through the pin mux
 * (gpio-atj213x.c). sdmmc_host claims the mux for each transfer chunk and
 * for card init (claim_bus), and keeps the card deselected in between
 * (deselect_idle): a selected card clocked by the LCD's signals got out
 * of step with the transfer. Each command takes the mux as well, which
 * nests in the claim.
 */
static struct
{
    bool powered;
    unsigned width;             /* 1 or 4 */
    uint32_t freq;              /* card clock asked for, Hz */
} sdc;

static void sdc_claim_bus(void *controller)
{
    (void)controller;
    atj213x_gpio_muxsel(GPIO_MUXSEL_SD);
}

static void sdc_release_bus(void *controller)
{
    (void)controller;
    atj213x_gpio_mux_unlock(GPIO_MUXSEL_SD);
}

/* There is no switch for the card's supply: powering on starts the
 * controller over and gives the card its initial clocks. Called with the
 * bus claimed, from card init. */
static void sdc_set_power_enabled(void *controller, bool enable)
{
    (void)controller;

    sdc.powered = enable;
    if (!enable)
        return;

    /* sdc_init() leaves the controller in 4-bit mode, and so it stays up
     * to the first data command: a card fresh from power up (inserted)
     * did not answer anything after its CMD0 with the controller in
     * 1-bit mode, as if DAT3 (its SPI chip select) was low then. sdlib
     * did the identification in 4-bit mode too. */
    sdc_init();
    sdc_set_speed(sdc.freq);

    /* An uninitialised card did not answer CMD0/CMD8 with the pins taken
     * straight from the NAND controller's setting (E150, after BREC and in
     * Rockbox), although MFCTL0/1 read back the same; through the LCD's
     * setting it did. The next command puts them back to SD. */
    atj213x_gpio_mux_apply(GPIO_MUXSEL_LCM);
    sdc_card_reset();
}

static void sdc_host_set_bus_width(void *controller, uint32_t width)
{
    (void)controller;

    sdc.width = (width == SDMMC_BUS_WIDTH_4BIT) ? 4 : 1;
    if (sdc.powered)
        sdc_set_bus_width(sdc.width);
}

static void sdc_host_set_bus_clock(void *controller, uint32_t freq)
{
    (void)controller;

    sdc.freq = freq;
    if (sdc.powered)
        sdc_set_speed(freq);
}

static int sdc_submit_command(void *controller,
                              const struct sdmmc_host_command *cmd,
                              struct sdmmc_host_response *resp)
{
    (void)controller;
    /* a response comes within 64 clocks; a dead card must not hold the
     * pin mux (and the LCD) for long */
    unsigned long tmo = current_tick + HZ/10 + 1;
    unsigned int cmdrsp;
    void *data = cmd->buffer;
    int datlen = 0;
    bool rd = SDMMC_DATA_DIR(cmd->flags) == SDMMC_DATA_READ;
    int rc = SDMMC_STATUS_OK;

    if (SDMMC_DATA_PRESENT(cmd->flags))
    {
        datlen = cmd->nr_blocks * cmd->block_len;
        /* the width sdmmc_host asked for, see sdc_set_power_enabled() */
        sdc_set_bus_width(sdc.width);
    }

    if (resp)
        memset(resp, 0, sizeof(*resp));

    /* without a card every command would wait for its timeout */
    if (!atj213x_sd_card_present())
        return SDMMC_STATUS_TIMEOUT;

    /* this sets bit0 to clear STAT and marks the response type. A busy
     * response (R1b) is taken as R1: the card's busy is waited for by
     * the write path (sdc_write_blocks) and by sdmmc_host's wait for the
     * transfer state after a select */
    switch (SDMMC_RESP_LENGTH(cmd->flags))
    {
        case SDMMC_RESP_NONE:
            cmdrsp = 0x05;
            break;

        case SDMMC_RESP_LONG:
            cmdrsp = 0x11;
            break;

        default:
            cmdrsp = (cmd->flags & SDMMC_RESP_NOCRC) ? 0x09 : 0x03;
            break;
    }

    atj213x_gpio_muxsel(GPIO_MUXSEL_SD);

    SD_ARG = cmd->argument;
    SD_CMD = cmd->command;

    /* Kick SD transaction in */
    SD_CMDRSP = cmdrsp;
    udelay(1);

    /* prepare DMA transfer: reads are armed now, writes go block by block
     * after the response (sdc_write_blocks) */
    if (datlen > 0 && rd)
        sdc_dma_rd(data, datlen);

    /* command finish wait; a slow card must not keep other threads off the
     * CPU */
    int spin = 0;
    while (SD_CMDRSP & cmdrsp)
    {
        if (++spin > 200)
            yield();
        if (TIME_AFTER(current_tick, tmo))
        {
            rc = SDMMC_STATUS_TIMEOUT;
            goto stop;
        }
    }

    if (SDMMC_RESP_LENGTH(cmd->flags) == SDMMC_RESP_LONG)
    {
        if (resp)
        {
            resp->data[0] = SD_RSPBUF(3);
            resp->data[1] = SD_RSPBUF(2);
            resp->data[2] = SD_RSPBUF(1);
            resp->data[3] = SD_RSPBUF(0);
        }
    }
    else if (SDMMC_RESP_LENGTH(cmd->flags) == SDMMC_RESP_SHORT)
    {
        /* the CRC of R1 responses; R3 has none, and R6 (CMD3) and R7
         * (CMD8) were never checked here */
        if (!(cmd->flags & SDMMC_RESP_NOCRC) &&
            cmd->command != SD_SEND_RELATIVE_ADDR &&
            cmd->command != SD_SEND_IF_COND &&
            (SD_CRC7 ^ (SD_RSPBUF(0) & 0xff)))
        {
            rc = SDMMC_STATUS_INVALID_CRC;
            goto stop;
        }

        if (resp)
            resp->data[0] = (SD_RSPBUF(1)<<24) | (SD_RSPBUF(0)>>8);
    }

    /* data stage: never wait forever, a stalled transfer would hold the
     * pin mux and with it the LCD. 500ms covers the longest write busy
     * the SD spec allows (SDXC); 64kB take about 6ms on the bus. The pin
     * mux lock timeout must stay above this. */
    if (datlen > 0 && !rd)
    {
        int wrc = sdc_write_blocks(data, datlen);
        if (wrc)
        {
            SD_FIFOCTL |= BM_SD_FIFOCTL_RST;
            rc = (wrc == -3) ? SDMMC_STATUS_INVALID_CRC : SDMMC_STATUS_TIMEOUT;
        }
    }
    else if (datlen > 0)
    {
        unsigned long dtmo = current_tick + HZ/2 + datlen / (64*1024) * HZ/10;
        while (xfer_size > 0 && !TIME_AFTER(current_tick, dtmo))
        {
            yield();
        }

        if (xfer_size > 0)
        {
            rc = SDMMC_STATUS_TIMEOUT;
            goto stop;
        }

        /* drop lines the CPU may have pulled in meanwhile */
        commit_discard_dcache_range(data, datlen);
    }

    atj213x_gpio_mux_unlock(GPIO_MUXSEL_SD);
    return rc;

stop:
    if (datlen > 0 && rd)
        sdc_dma_rd_abort();
    atj213x_gpio_mux_unlock(GPIO_MUXSEL_SD);
    return rc;
}

static const struct sdmmc_controller_ops sdc_ops =
{
    .set_power_enabled  = sdc_set_power_enabled,
    .set_bus_width      = sdc_host_set_bus_width,
    .set_bus_clock      = sdc_host_set_bus_clock,
    .submit_command     = sdc_submit_command,
    .claim_bus          = sdc_claim_bus,
    .release_bus        = sdc_release_bus,
};

static const struct sdmmc_host_config sdc_config =
{
    .type = STORAGE_SD_BIT,
    /* 2.7-3.6V, as the card was asked for before */
    .bus_voltages = SDMMC_BUS_VOLTAGE_2V7_2V8 | SDMMC_BUS_VOLTAGE_2V8_2V9 |
                    SDMMC_BUS_VOLTAGE_2V9_3V0 | SDMMC_BUS_VOLTAGE_3V0_3V1 |
                    SDMMC_BUS_VOLTAGE_3V1_3V2 | SDMMC_BUS_VOLTAGE_3V2_3V3 |
                    SDMMC_BUS_VOLTAGE_3V3_3V4 | SDMMC_BUS_VOLTAGE_3V4_3V5 |
                    SDMMC_BUS_VOLTAGE_3V5_3V6,
    .bus_widths = SDMMC_BUS_WIDTH_1BIT | SDMMC_BUS_WIDTH_4BIT,
    /* the card clock comes from COREPLL 180MHz through a divider:
     * 22.5MHz at default speed, 45MHz at high speed */
    .bus_clock_max = SDMMC_BUS_CLOCK_DEFAULT,
    .bus_clock_hs = SDMMC_BUS_CLOCK_HS,
    /* 64kB: the LCD waits for the pins at most one chunk */
    .max_nr_blocks = 128,
#ifdef HAVE_HOTSWAP
    .is_removable = true,
#else
    .is_removable = false,
#endif
    .deselect_idle = true,
};

static struct sdmmc_host sdc_host;
#ifdef HAVE_HOTSWAP
/* B22 raises no interrupt: polled every 300ms */
static struct sdmmc_poll sdc_poll;
#endif

void sdmmc_host_target_init(void)
{
    /* the card detect switch */
    atj213x_gpio_setup(GPIO_PORTB, 22, GPIO_IN);

    sdc.width = 1;
    sdc.freq = SDMMC_BUS_CLOCK_IDENT;
    sdmmc_host_init(&sdc_host, &sdc_config, &sdc_ops, NULL);
#ifdef HAVE_HOTSWAP
    sdmmc_host_init_medium_present(&sdc_host, atj213x_sd_card_present());
    sdmmc_poll_init(&sdc_poll, &sdc_host, atj213x_sd_card_present);
    sdmmc_poll_start(&sdc_poll);
#endif
}
