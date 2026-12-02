/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2006 Daniel Ankers
 * Copyright © 2008-2009 Rafaël Carré
 * Copyright (C) 2011 Marcin Bukat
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

/* The RK27xx SD controller as an sdmmc_host controller.
 *
 * It is an SD 1.01 host: 1-bit bus, at most 25MHz, no high speed. Data
 * goes through two 512-byte buffers (the "MMU"): the controller fills
 * or empties one while A2A DMA channel 1 moves the other to or from
 * memory. It transfers 512-byte blocks only. */

#include "config.h"
#include "system.h"
#include "kernel.h"
#include "cpu.h"
#include "panic.h"
#include "sd.h"
#include "sdmmc_host.h"
#include <stdbool.h>
#include <string.h>

/* APB clock the card clock divides */
#define SD_PCLK         50000000

#define SD_BLOCK        512

static struct semaphore transfer_completion_signal;
static struct semaphore command_completion_signal;
static volatile bool retry;
static volatile int cmd_error;

/* the card clock asked for, Hz */
static uint32_t sd_freq = SDMMC_BUS_CLOCK_IDENT;
static bool sd_powered;

/* interrupt handler for SD */
void INT_SD(void)
{
    const int status = SD_INT;

    SD_INT = 0; /* disable sd interrupts, clear pending interrupts */

    /* cmd and response status pending */
    if(status & CMD_RES_STAT)
    {
        /* get the status */
        cmd_error = SD_CMDRES;
        semaphore_release(&command_completion_signal);
    }

    /* data transfer status pending */
    if(status & DATA_XFER_STAT)
    {
        cmd_error = SD_DATAT;
        if (cmd_error & DATA_XFER_ERR)
            retry = true;

        semaphore_release(&transfer_completion_signal);
    }

    SD_INT = CMD_RES_INT_EN | DATA_XFER_INT_EN;
}

/* Exchange buffers - the one where SD module puts into/reads from
 * data and the one controlled by MCU. This allows some overlap
 * in transfer operations and should increase throuput.
 */
static void mmu_switch_buff(void)
{
    static unsigned int i = 0;

    if (i++ & 0x01)
    {
        MMU_CTRL = MMU_MMU0_BUFII | MMU_CPU_BUFI | MMU_BUFII_RESET |
                   MMU_BUFII_BYTE | MMU_BUFI_RESET | MMU_BUFI_WORD;
    }
    else
    {
        MMU_CTRL = MMU_MMU0_BUFI | MMU_CPU_BUFII | MMU_BUFII_RESET |
                   MMU_BUFII_WORD | MMU_BUFI_RESET | MMU_BUFI_BYTE;
    }
}

/* Reset internal pointers of the MMU submodule */
static void mmu_buff_reset(void)
{
    MMU_CTRL |= MMU_BUFII_RESET | MMU_BUFI_RESET;
}

static inline bool card_detect_target(void)
{
#if defined(RK27_GENERIC) || defined(IHIFI770) || defined(IHIFI770C) || defined(IHIFI800) || \
    defined(SAMSUNG_YPCP3)
    /* PC7, active low */
    return !(GPIO_PCDR & 0x80);
#elif defined(HM60X) || defined(HM801)
    /* PF2, active low */
    return !(GPIO_PFDR & (1<<2));
#elif defined(MA9) || defined(MA9C) || defined(MA8) || defined(MA8C)
    /* PC7, active high */
    return (GPIO_PCDR & (1<<7));
#elif defined(IHIFI760) || defined(IHIFI960)
    /* TODO: find out pin */
    return true;
#else
#error "Unknown target"
#endif
}

/* the card is not busy (programming) any more */
static bool sd_wait_card_busy(void)
{
    unsigned int timeout = current_tick + 5*HZ;

    while (!(SD_CARD & SD_CARD_BSY))
    {
        if(TIME_AFTER(current_tick, timeout))
            return false;
    }

    return true;
}

static void init_controller(void)
{
    /* reset SD module */
    SCU_RSTCFG |= RSTCFG_SD;
    sleep(1);
    SCU_RSTCFG &= ~RSTCFG_SD;

    /* set pins functions as SD signals */
    SCU_IOMUXA_CON |= IOMUX_SD;

    /* enable and unmask SD interrupts in interrupt controller */
    SCU_CLKCFG &= ~CLKCFG_SD;
    INTC_IMR |= IRQ_ARM_SD;
    INTC_IECR |= IRQ_ARM_SD;

    SD_CTRL = SD_PWR_CPU | SD_DETECT_MECH | SD_CLOCK_EN | 0x7D;
    SD_INT = CMD_RES_INT_EN | DATA_XFER_INT_EN;
    SD_CARD = SD_CARD_SELECT | SD_CARD_PWR_EN;

    /* setup mmu buffers */
    MMU_PNRI = 0x1ff;
    MMU_PNRII = 0x1ff;
    MMU_CTRL = MMU_MMU0_BUFII | MMU_CPU_BUFI | MMU_BUFII_RESET |
               MMU_BUFII_BYTE | MMU_BUFI_RESET | MMU_BUFI_WORD;

    /* setup A2A DMA CH1 for SD reads and writes (source and destination
     * are set for each transfer); CH0 is core_sleep()'s */
    A2A_ICNT1 = 512;
    A2A_LCNT1 = 1;

    /* src and dst for CH0 and CH1 is AHB0 */
    A2A_DOMAIN = 0;
}

static void set_clock(uint32_t freq)
{
    /* divider 0 is full speed, 25MHz; n divides the APB clock by n */
    unsigned int div = 0;

    if (freq < SDMMC_BUS_CLOCK_DEFAULT)
        div = MIN((SD_PCLK + freq - 1) / freq, 0x7ffu);

    SD_CTRL = (SD_CTRL & ~0x7FF) | div;
}

static void read_sd_data(unsigned char **dst)
{
    void *buf = *dst;

    commit_discard_dcache_range((const void *)buf, SD_BLOCK);

    A2A_ISRC1 = (unsigned long)(&MMU_DATA);
    A2A_IDST1 = (unsigned long)buf;
    A2A_CON1  = (3<<9) |    /* burst 16 */
                (1<<6) |    /* fixed src */
                (1<<3) |    /* DMA start */
                (2<<1) |    /* word transfer size */
                (1<<0);     /* software mode */

    /* wait for DMA engine to finish transfer */
    while (A2A_DMA_STS & 2);

    *dst += SD_BLOCK;
}

static void write_sd_data(unsigned char **src)
{
    void *buf = *src;

    commit_discard_dcache_range((const void *)buf, SD_BLOCK);

    A2A_ISRC1 = (unsigned long)buf;
    A2A_IDST1 = (unsigned long)(&MMU_DATA);
    A2A_CON1  = (3<<9) |    /* burst 16 */
                (1<<5) |    /* fixed dst */
                (1<<3) |    /* DMA start */
                (2<<1) |    /* word transfer size */
                (1<<0);     /* software mode */

    /* wait for DMA engine to finish transfer */
    while (A2A_DMA_STS & 2);

    *src += SD_BLOCK;
}

/* arm the controller for the next block */
static void start_block(bool write, int left)
{
    SD_DATAT = DATA_XFER_START |
               (write ? DATA_XFER_WRITE : DATA_XFER_READ) |
               DATA_BUS_1LINE | DATA_XFER_DMA_DIS |
               (left > 1 ? DATA_XFER_MULTI : DATA_XFER_SINGLE);
}

/* wait for a block to be done on the bus */
static int wait_block(void)
{
    if (semaphore_wait(&transfer_completion_signal, HZ) == OBJ_WAIT_TIMEDOUT)
        return SDMMC_STATUS_TIMEOUT;

    return retry ? SDMMC_STATUS_ERROR : SDMMC_STATUS_OK;
}

/* Reads: the first block is armed before the command; each time one is
 * in, the buffers are exchanged, the next one armed, and the full one
 * moved to memory while the next one comes. */
static int read_blocks(unsigned char *dst, int count)
{
    while (count > 0)
    {
        int rc = wait_block();
        if (rc)
            return rc;

        mmu_switch_buff();

        if (--count > 0)
            start_block(false, count);

        read_sd_data(&dst);
    }

    return SDMMC_STATUS_OK;
}

/* Writes: the first block is in its buffer before the command; each
 * block goes out while the next one is moved into the other buffer. */
static int write_blocks(unsigned char *src, int count)
{
    while (count > 0)
    {
        mmu_switch_buff();
        start_block(true, count);

        if (count > 1)
            write_sd_data(&src);

        int rc = wait_block();
        if (rc)
            return rc;

        count--;
    }

    /* the card programs the last block */
    return sd_wait_card_busy() ? SDMMC_STATUS_OK : SDMMC_STATUS_TIMEOUT;
}

static int rk27xx_sd_submit_command(void *controller,
                                    const struct sdmmc_host_command *cmd,
                                    struct sdmmc_host_response *resp)
{
    (void)controller;
    bool data = SDMMC_DATA_PRESENT(cmd->flags);
    bool write = SDMMC_DATA_DIR(cmd->flags) == SDMMC_DATA_WRITE;
    unsigned int res;

    if (resp)
        memset(resp, 0, sizeof(*resp));

    /* without a card every command would wait for its timeout */
    if (!card_detect_target())
        return SDMMC_STATUS_TIMEOUT;

    /* 512-byte blocks only: the SCR (8 bytes) can not be read */
    if (data && cmd->block_len != SD_BLOCK)
        return SDMMC_STATUS_ERROR;

    switch (SDMMC_RESP_LENGTH(cmd->flags))
    {
        case SDMMC_RESP_NONE:
            res = CMD_XFER_START | RES_XFER_END | RES_R1;
            break;

        case SDMMC_RESP_LONG:
            res = CMD_XFER_START | RES_XFER_START | RES_R2;
            break;

        default:
            if (cmd->flags & SDMMC_RESP_NOCRC)
                res = RES_R3;
            else if (cmd->flags & SDMMC_RESP_BUSY)
                res = RES_R1b;
            else if (cmd->command == SD_SEND_RELATIVE_ADDR ||
                     cmd->command == SD_SEND_IF_COND)
                res = RES_R6;
            else
                res = RES_R1;
            res |= CMD_XFER_START | RES_XFER_START;
            break;
    }

    /* drop completions a failed transfer may have left behind */
    semaphore_wait(&command_completion_signal, 0);
    semaphore_wait(&transfer_completion_signal, 0);

    /* the card misses the ACMD41 sent right after its APP_CMD */
    if (cmd->command == SD_APP_OP_COND)
        sleep(1);

    if (data)
    {
        retry = false;
        mmu_buff_reset();

        if (write)
        {
            unsigned char *src = cmd->buffer;
            write_sd_data(&src);
        }
        else
        {
            start_block(false, cmd->nr_blocks);
        }
    }

    SD_CMD = cmd->argument;
    SD_CMDREST = res | cmd->command;

    if (semaphore_wait(&command_completion_signal, HZ) == OBJ_WAIT_TIMEDOUT)
        return SDMMC_STATUS_TIMEOUT;

    if (SDMMC_RESP_LENGTH(cmd->flags) != SDMMC_RESP_NONE)
    {
        if (cmd_error & STAT_RES_TIMEOUT_ERR)
            return SDMMC_STATUS_TIMEOUT;
        if (cmd_error & STAT_RES_CRC_ERR)
            return SDMMC_STATUS_INVALID_CRC;
        if (cmd_error & STAT_CMD_RES_ERR)
            return SDMMC_STATUS_ERROR;

        if (resp)
        {
            resp->data[0] = SD_RES3;
            if (SDMMC_RESP_LENGTH(cmd->flags) == SDMMC_RESP_LONG)
            {
                resp->data[1] = SD_RES2;
                resp->data[2] = SD_RES1;
                resp->data[3] = SD_RES0;
            }
        }
    }

    if (data)
    {
        if (write)
            return write_blocks((unsigned char *)cmd->buffer + SD_BLOCK,
                                cmd->nr_blocks);
        else
            return read_blocks(cmd->buffer, cmd->nr_blocks);
    }

    if ((cmd->flags & SDMMC_RESP_BUSY) && !sd_wait_card_busy())
        return SDMMC_STATUS_TIMEOUT;

    return SDMMC_STATUS_OK;
}

/* There is no switch for the card's supply: powering on resets the
 * controller, and the clock is gated while powered off. */
static void rk27xx_sd_set_power_enabled(void *controller, bool enable)
{
    (void)controller;

    sd_powered = enable;
    if (enable)
    {
        init_controller();
        set_clock(sd_freq);
    }
    else
    {
        SCU_CLKCFG |= CLKCFG_SD;
    }
}

static void rk27xx_sd_set_bus_clock(void *controller, uint32_t freq)
{
    (void)controller;

    sd_freq = freq;
    if (sd_powered)
        set_clock(freq);
}

static const struct sdmmc_controller_ops rk27xx_sd_ops =
{
    .set_power_enabled  = rk27xx_sd_set_power_enabled,
    .set_bus_clock      = rk27xx_sd_set_bus_clock,
    .submit_command     = rk27xx_sd_submit_command,
};

static const struct sdmmc_host_config rk27xx_sd_config =
{
    .type = STORAGE_SD_BIT,
    /* 2.7-3.6V, as the card was asked for before */
    .bus_voltages = SDMMC_BUS_VOLTAGE_2V7_2V8 | SDMMC_BUS_VOLTAGE_2V8_2V9 |
                    SDMMC_BUS_VOLTAGE_2V9_3V0 | SDMMC_BUS_VOLTAGE_3V0_3V1 |
                    SDMMC_BUS_VOLTAGE_3V1_3V2 | SDMMC_BUS_VOLTAGE_3V2_3V3 |
                    SDMMC_BUS_VOLTAGE_3V3_3V4 | SDMMC_BUS_VOLTAGE_3V4_3V5 |
                    SDMMC_BUS_VOLTAGE_3V5_3V6,
    /* 1-bit only, no high speed: a card switched to high speed took none
     * of the data this host drove */
    .bus_widths = SDMMC_BUS_WIDTH_1BIT,
    .bus_clock_max = SDMMC_BUS_CLOCK_DEFAULT,
    .bus_clock_hs = 0,
    .max_nr_blocks = 65535,
    .is_removable = false,
    /* the SD specification's second is not enough for some cards */
    .acmd41_timeout = 2*HZ,
    .cmd0_delay = 1,
};

static struct sdmmc_host rk27xx_sd_host;

void sdmmc_host_target_init(void)
{
    semaphore_init(&transfer_completion_signal, 1, 0);
    semaphore_init(&command_completion_signal, 1, 0);

    sdmmc_host_init(&rk27xx_sd_host, &rk27xx_sd_config, &rk27xx_sd_ops, NULL);
}
