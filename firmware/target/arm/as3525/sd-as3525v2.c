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

/* The AS3525v2 SD controller (Synopsys DesignWare MSHC) as sdmmc_host
 * controllers: the internal flash (drive 0) and, where there is one, the
 * microSD slot (drive 1) share it, on card ports of their own or, on
 * variant 1 of the Fuze v2, Clip+ and Clip Zip, on port 1 switched by
 * GPIOB5. Each transfer chunk and card init claim the controller
 * (SDMMC_HOST_SHARED_BUS), select the card's port and set its bus width
 * and clock; the card is deselected between transfers, its command line
 * being its own. Data by PL081 DMA from buffers aligned to a cache line:
 * the FAT layer bounces the others (STORAGE_NEEDS_BOUNCE_BUFFER). The
 * internal flash's first sectors hold the original firmware: the drive
 * starts after them (SDMMC_HOST_WINDOW). */

#include "config.h"
#include "system.h"
#include "kernel.h"
#include "panic.h"
#include "sd.h"
#include "sdmmc_host.h"
#include "sdmmc_poll.h"
#include "as3525v2.h"
#include "pl081.h"  /* DMA controller */
#include "dma-target.h" /* DMA request lines */
#include "clock-target.h"
#include <stdbool.h>
#include <string.h>

#define     INTERNAL_AS3525  0   /* embedded SD card */
#define     SD_SLOT_AS3525   1   /* SD slot if present */

/* Clipv2 Clip+ and Fuzev2 OF all occupy the same size */
#define AMS_OF_SIZE 0xf000

/* command flags */
#define MCI_NO_RESP     (0<<0)
#define MCI_RESP        (1<<0)
#define MCI_LONG_RESP   (1<<1)
#define MCI_ACMD        (1<<2)

/* controller registers */
#define SD_BASE 0xC6070000

#define SD_REG(x)       (*(volatile unsigned long *) (SD_BASE+x))

#define MCI_CTRL        SD_REG(0x00)

/* control bits */
#define CTRL_RESET      (1<<0)
#define FIFO_RESET      (1<<1)
#define DMA_RESET       (1<<2)
#define INT_ENABLE      (1<<4)
#define DMA_ENABLE      (1<<5)
#define READ_WAIT       (1<<6)
#define SEND_IRQ_RESP   (1<<7)
#define ABRT_READ_DATA  (1<<8)
#define SEND_CCSD       (1<<9)
#define SEND_AS_CCSD    (1<<10)
#define EN_OD_PULLUP    (1<<24)


#define MCI_PWREN       SD_REG(0x04)    /* power enable */

#define PWR_CRD_0       (1<<0)
#define PWR_CRD_1       (1<<1)
#define PWR_CRD_2       (1<<2)
#define PWR_CRD_3       (1<<3)

#define MCI_CLKDIV      SD_REG(0x08)    /* clock divider */
/* CLK_DIV_0 :    bits 7:0
 * CLK_DIV_1 :    bits 15:8
 * CLK_DIV_2 :    bits 23:16
 * CLK_DIV_3 :    bits 31:24
 */

#define MCI_CLKSRC      SD_REG(0x0C)    /* clock source */
/* CLK_SRC_CRD0:  bits 1:0
 * CLK_SRC_CRD1:  bits 3:2
 * CLK_SRC_CRD2:  bits 5:4
 * CLK_SRC_CRD3:  bits 7:6
 */

#define MCI_CLKENA      SD_REG(0x10)    /* clock enable */

#define CCLK_ENA_CRD0   (1<<0)
#define CCLK_ENA_CRD1   (1<<1)
#define CCLK_ENA_CRD2   (1<<2)
#define CCLK_ENA_CRD3   (1<<3)
#define CCLK_LP_CRD0    (1<<16)         /* LP --> Low Power Mode? */
#define CCLK_LP_CRD1    (1<<17)
#define CCLK_LP_CRD2    (1<<18)
#define CCLK_LP_CRD3    (1<<19)

#define MCI_TMOUT       SD_REG(0x14)    /* timeout */
/* response timeout bits 0:7
 * data timeout bits     8:31
 */

#define MCI_CTYPE       SD_REG(0x18)    /* card type */
                                        /* 1 bit per card, set = wide bus */
#define WIDTH4_CRD0     (1<<0)
#define WIDTH4_CRD1     (1<<1)
#define WIDTH4_CRD2     (1<<2)
#define WIDTH4_CRD3     (1<<3)

#define MCI_BLKSIZ      SD_REG(0x1C)    /* block size  bits 0:15*/
#define MCI_BYTCNT      SD_REG(0x20)    /* byte count  bits 0:31*/
#define MCI_MASK        SD_REG(0x24)    /* interrupt mask */



#define MCI_ARGUMENT    SD_REG(0x28)
#define MCI_COMMAND     SD_REG(0x2C)

/* command bits (bits 5:0 are the command index) */
#define CMD_RESP_EXP_BIT        (1<<6)
#define CMD_RESP_LENGTH_BIT     (1<<7)
#define CMD_CHECK_CRC_BIT       (1<<8)
#define CMD_DATA_EXP_BIT        (1<<9)
#define CMD_RW_BIT              (1<<10)
#define CMD_TRANSMODE_BIT       (1<<11)
#define CMD_SENT_AUTO_STOP_BIT  (1<<12)
#define CMD_WAIT_PRV_DAT_BIT    (1<<13)
#define CMD_ABRT_CMD_BIT        (1<<14)
#define CMD_SEND_INIT_BIT       (1<<15)
#define CMD_CARD_NO(x)          ((x)<<16)         /* 5 bits wide  */
#define CMD_SEND_CLK_ONLY       (1<<21)
#define CMD_READ_CEATA          (1<<22)
#define CMD_CCS_EXPECTED        (1<<23)
#define CMD_DONE_BIT            (1<<31)

#define TRANSFER_CMD  (cmd == SD_READ_MULTIPLE_BLOCK ||   \
                       cmd == SD_WRITE_MULTIPLE_BLOCK)

#define MCI_RESP0       SD_REG(0x30)
#define MCI_RESP1       SD_REG(0x34)
#define MCI_RESP2       SD_REG(0x38)
#define MCI_RESP3       SD_REG(0x3C)

#define MCI_MASK_STATUS SD_REG(0x40)    /* masked interrupt status */
#define MCI_RAW_STATUS  SD_REG(0x44)    /* raw interrupt status, also used as
                                         * status clear */

/* interrupt bits */                /* C D E   (Cmd) (Data) (End) */
#define MCI_INT_CRDDET  (1<<0)      /*          card detect */
#define MCI_INT_RE      (1<<1)      /* x         response error */
#define MCI_INT_CD      (1<<2)      /*     x     command done */
#define MCI_INT_DTO     (1<<3)      /*     x     data transfer over */
#define MCI_INT_TXDR    (1<<4)      /*          tx fifo data request */
#define MCI_INT_RXDR    (1<<5)      /*          rx fifo data request */
#define MCI_INT_RCRC    (1<<6)      /* x         response crc error */
#define MCI_INT_DCRC    (1<<7)      /*   x       data crc error */
#define MCI_INT_RTO     (1<<8)      /* x         response timeout */
#define MCI_INT_DRTO    (1<<9)      /*   x       data read timeout */
#define MCI_INT_HTO     (1<<10)     /*   x       data starv timeout */
#define MCI_INT_FRUN    (1<<11)     /*   x       fifo over/underrun */
#define MCI_INT_HLE     (1<<12)     /* x x        hw locked while error */
#define MCI_INT_SBE     (1<<13)     /*   x       start bit error */
#define MCI_INT_ACD     (1<<14)     /*          auto command done */
#define MCI_INT_EBE     (1<<15)     /*   x       end bit error */
#define MCI_INT_SDIO    (0xf<<16)

/*
 *  STATUS register
 *  & 0xBA80    = MCI_INT_DCRC | MCI_INT_DRTO | MCI_INT_FRUN | \
 *                  MCI_INT_HLE | MCI_INT_SBE | MCI_INT_EBE
 *  & 8         = MCI_INT_DTO
 *  & 0x428     = MCI_INT_DTO | MCI_INT_RXDR | MCI_INT_HTO
 *  & 0x418     = MCI_INT_DTO | MCI_INT_TXDR | MCI_INT_HTO
 */

#define MCI_CMD_ERROR    \
         (MCI_INT_RE   | \
          MCI_INT_RCRC | \
          MCI_INT_RTO  | \
          MCI_INT_HLE)

#define MCI_DATA_ERROR    \
        ( MCI_INT_DCRC  | \
          MCI_INT_DRTO  | \
          MCI_INT_HTO   | \
          MCI_INT_FRUN  | \
          MCI_INT_HLE   | \
          MCI_INT_SBE   | \
          MCI_INT_EBE)

#define MCI_STATUS      SD_REG(0x48)

#define FIFO_RX_WM              (1<<0)
#define FIFO_TX_WM              (1<<1)
#define FIFO_EMPTY              (1<<2)
#define FIFO_FULL               (1<<3)
#define CMD_FSM_STATE_B0        (1<<4)
#define CMD_FSM_STATE_B1        (1<<5)
#define CMD_FSM_STATE_B2        (1<<6)
#define CMD_FSM_STATE_B3        (1<<7)
#define DATA_3_STAT             (1<<8)
#define DATA_BUSY               (1<<9)
#define DATA_STAT_MC_BUSY       (1<<10)
#define RESP_IDX_B0             (1<<11)
#define RESP_IDX_B1             (1<<12)
#define RESP_IDX_B2             (1<<13)
#define RESP_IDX_B3             (1<<14)
#define RESP_IDX_B4             (1<<15)
#define RESP_IDX_B5             (1<<16)
#define FIFO_CNT_B00            (1<<17)
#define FIFO_CNT_B01            (1<<18)
#define FIFO_CNT_B02            (1<<19)
#define FIFO_CNT_B03            (1<<20)
#define FIFO_CNT_B04            (1<<21)
#define FIFO_CNT_B05            (1<<22)
#define FIFO_CNT_B06            (1<<23)
#define FIFO_CNT_B07            (1<<24)
#define FIFO_CNT_B08            (1<<25)
#define FIFO_CNT_B09            (1<<26)
#define FIFO_CNT_B10            (1<<27)
#define FIFO_CNT_B11            (1<<28)
#define FIFO_CNT_B12            (1<<29)
#define DMA_ACK                 (1<<30)
#define START_CMD               (1<<31)

#define MCI_FIFOTH      SD_REG(0x4C)    /* FIFO threshold */
/* TX watermark :    bits 11:0
 * RX watermark :    bits 27:16
 * DMA MTRANS SIZE : bits 30:28
 * bits 31, 15:12 : unused
 */
#define MCI_FIFOTH_MASK 0x8000f000

#define MCI_CDETECT     SD_REG(0x50)    /* card detect */

#define CDETECT_CRD_0   (1<<0)
#define CDETECT_CRD_1   (1<<1)
#define CDETECT_CRD_2   (1<<2)
#define CDETECT_CRD_3   (1<<3)

#define MCI_WRTPRT      SD_REG(0x54)    /* write protect */
#define MCI_GPIO        SD_REG(0x58)
#define MCI_TCBCNT      SD_REG(0x5C)    /* transferred CIU byte count (card)*/
#define MCI_TBBCNT      SD_REG(0x60)    /* transferred host/DMA to/from bytes (FIFO)*/
#define MCI_DEBNCE      SD_REG(0x64)    /* card detect debounce  bits 23:0*/
#define MCI_USRID       SD_REG(0x68)    /* user id */
#define MCI_VERID       SD_REG(0x6C)    /* version id */

#define MCI_HCON        SD_REG(0x70)    /* hardware config */
/* bit  0       : card type
 * bits 5:1     : maximum card index
 * bit  6       : BUS TYPE
 * bits 9:7     : DATA WIDTH
 * bits 15:10   : ADDR WIDTH
 * bits 17:16   : DMA IF
 * bits 20:18   : DMA WIDTH
 * bit  21      : FIFO RAM INSIDE
 * bit  22      : IMPL HOLD REG
 * bit  23      : SET CLK FALSE
 * bits 25:24   : MAX CLK DIV IDX
 * bit  26      : AREA OPTIM
 */

#define MCI_BMOD        SD_REG(0x80)    /* bus mode */
/* bit  0       : SWR
 * bit  1       : FB
 * bits 6:2     : DSL
 * bit  7       : DE
 * bit  10:8    : PBL
 */

#define MCI_PLDMND      SD_REG(0x84)    /* poll demand */
#define MCI_DBADDR      SD_REG(0x88)    /* descriptor base address */
#define MCI_IDSTS       SD_REG(0x8C)    /* internal DMAC status */
/* bit  0       : TI
 * bit  1       : RI
 * bit  2       : FBE
 * bit  3       : unused
 * bit  4       : DU
 * bit  5       : CES
 * bits 7:6     : unused
 * bits 8       : NIS
 * bit  9       : AIS
 * bits 12:10   : EB
 * bits 16:13   : FSM
 */

#define MCI_IDINTEN     SD_REG(0x90)    /* internal DMAC interrupt enable */
/* bit  0       : TI
 * bit  1       : RI
 * bit  2       : FBE
 * bit  3       : unused
 * bit  4       : DU
 * bit  5       : CES
 * bits 7:6     : unused
 * bits 8       : NI
 * bit  9       : AI
 */
#define MCI_DSCADDR     SD_REG(0x94)    /* current host descriptor address */
#define MCI_BUFADDR     SD_REG(0x98)    /* current host buffer address */

#define MCI_FIFO        ((unsigned long *) (SD_BASE+0x100))


struct v2_card
{
    int drive;
    bool wide;
    uint32_t freq;
    struct sdmmc_host host;
};

/* filled in by sdmmc_host_target_init(): in .bss, not in the image */
static struct v2_card cards[NUM_DRIVES];

static struct mutex controller_mtx SHAREDBSS_ATTR;
static struct semaphore transfer_completion_signal;
static struct semaphore command_completion_signal;
static volatile bool retry;
static volatile int cmd_error;
static struct v2_card *claimed;

#if defined(HAVE_MULTIDRIVE)
#define EXT_SD_BITS (1<<2)
#endif

#ifdef HAVE_HOTSWAP
static struct sdmmc_poll slot_poll;
#endif

#if defined(SANSA_FUZEV2) || defined(SANSA_CLIPPLUS) || defined(SANSA_CLIPZIP)
#define VARIANT_1 (amsv2_variant == 1)
#else
#define VARIANT_1 false
#endif

void INT_NAND(void)
{
    MCI_CTRL &= ~INT_ENABLE;
    /* use raw status here as we need to check some Ints that are masked */
    const int status = MCI_RAW_STATUS;

    MCI_RAW_STATUS = status;    /* clear status */

    if(status & MCI_DATA_ERROR)
        retry = true;

    if( status & (MCI_INT_DTO|MCI_DATA_ERROR))
        semaphore_release(&transfer_completion_signal);

    cmd_error = status & MCI_CMD_ERROR;

    if(status & MCI_INT_CD)
        semaphore_release(&command_completion_signal);

    MCI_CTRL |= INT_ENABLE;
}

static void enable_controller(bool on)
{
#ifndef BOOTLOADER
    if (on)
    {
        bitset32(&CGU_PERI, CGU_MCI_CLOCK_ENABLE);
        CGU_SDSLOT |= (1<<7);               /* interface enable */
    }
    else
    {
        CGU_SDSLOT &= ~(1<<7);              /* interface enable */
        bitclr32(&CGU_PERI, CGU_MCI_CLOCK_ENABLE);
    }
#else
    (void)on;
#endif
}

#ifdef HAVE_MULTIDRIVE
static bool card_detect_slot(void)
{
#if defined(SANSA_FUZEV2)
    return GPIOA_PIN(2);
#elif defined(SANSA_CLIPPLUS) || defined(SANSA_CLIPZIP)
    return !(GPIOA_PIN(2));
#else
#error "microSD pin not defined for your target"
#endif
}
#endif

/* the card's port: variant 1 has both on port 1, behind GPIOB5 */
static int card_port(struct v2_card *c)
{
    return VARIANT_1 ? 1 : c->drive;
}

static void apply_card_settings(struct v2_card *c)
{
    int port = card_port(c);

    if (c->wide)
        MCI_CTYPE |= (1 << port);
    else
        MCI_CTYPE &= ~(1 << port);

    /* 24 MHz source: divider 0x3C (identification) or bypass */
    if (c->freq < 1000000)
        MCI_CLKDIV = (MCI_CLKDIV & ~(0xFF)) | 0x3C;
    else
        MCI_CLKDIV &= ~(0xFF);
}

static void v2_claim_bus(void *controller)
{
    struct v2_card *c = controller;

    mutex_lock(&controller_mtx);
    claimed = c;
    enable_controller(true);

#if defined(SANSA_FUZEV2) || defined(SANSA_CLIPPLUS) || defined(SANSA_CLIPZIP)
    if (VARIANT_1)
        GPIOB_PIN(5) = (c->drive == INTERNAL_AS3525) ? 1 << 5 : 0;
#endif

    apply_card_settings(c);
}

static void v2_release_bus(void *controller)
{
    (void)controller;

    enable_controller(false);
    claimed = NULL;
    mutex_unlock(&controller_mtx);
}

static int wait_not_busy(void)
{
    long end = current_tick + HZ;

    while (MCI_STATUS & DATA_BUSY)
    {
        if (TIME_AFTER(current_tick, end))
            return SDMMC_STATUS_TIMEOUT;
        yield();
    }

    return SDMMC_STATUS_OK;
}

static int v2_submit_command(void *controller,
                             const struct sdmmc_host_command *cmd,
                             struct sdmmc_host_response *resp)
{
    struct v2_card *c = controller;
    bool data = SDMMC_DATA_PRESENT(cmd->flags);
    bool write = SDMMC_DATA_DIR(cmd->flags) == SDMMC_DATA_WRITE;
    int rc = SDMMC_STATUS_OK;

    if (resp)
        memset(resp, 0, sizeof(*resp));

    if (claimed != c)
        panicf("%s: card %d not claimed", __func__, c->drive);

#ifdef HAVE_MULTIDRIVE
    /* without a card every command would wait for its timeout */
    if (c->drive == SD_SLOT_AS3525 && !card_detect_slot())
        return SDMMC_STATUS_TIMEOUT;
#endif

    /* whole sectors by DMA only: the SCR (8 bytes) is not read */
    if (data && cmd->block_len != SD_BLOCK_SIZE)
        return SDMMC_STATUS_ERROR;

    /* drop completions a failed command may have left behind */
    semaphore_wait(&command_completion_signal, 0);
    semaphore_wait(&transfer_completion_signal, 0);

    if (data)
    {
        unsigned int size = cmd->nr_blocks * SD_BLOCK_SIZE;
        void *dma_buf = AS3525_PHYSICAL_ADDR(cmd->buffer);

        if ((uintptr_t)cmd->buffer & (CACHEALIGN_SIZE - 1))
            panicf("%s: unaligned buffer", __func__);

        if (write)
            commit_dcache_range(cmd->buffer, size);
        else
            discard_dcache_range(cmd->buffer, size);

        dma_retain();

        /* Interrupt handler might set this to true during transfer */
        retry = false;

        MCI_BLKSIZ = SD_BLOCK_SIZE;
        MCI_BYTCNT = size;

        if(write)
            dma_enable_channel(1, dma_buf, MCI_FIFO, DMA_PERI_SD,
                DMAC_FLOWCTRL_PERI_MEM_TO_PERI, true, false, 0, DMA_S8, NULL);
        else
            dma_enable_channel(1, MCI_FIFO, dma_buf, DMA_PERI_SD,
                DMAC_FLOWCTRL_PERI_PERI_TO_MEM, false, true, 0, DMA_S8, NULL);
    }

    MCI_ARGUMENT = cmd->argument;

    /* Construct MCI_COMMAND  */
    MCI_COMMAND =
      /*b5:0*/    cmd->command
      /*b6  */  | ((SDMMC_RESP_LENGTH(cmd->flags) != SDMMC_RESP_NONE) ?
                                                       CMD_RESP_EXP_BIT:      0)
      /*b7  */  | ((SDMMC_RESP_LENGTH(cmd->flags) == SDMMC_RESP_LONG) ?
                                                       CMD_RESP_LENGTH_BIT:   0)
      /*b9  */  | (data                              ? CMD_DATA_EXP_BIT:      0)
      /*b10 */  | ((data && write)                   ? CMD_RW_BIT:            0)
      /*b13 */  | ((cmd->command != SD_STOP_TRANSMISSION) ?
                                                       CMD_WAIT_PRV_DAT_BIT:  0)
      /*b15 */  | ((cmd->command == SD_GO_IDLE_STATE) ? CMD_SEND_INIT_BIT:   0)
   /*b20:16 */  | CMD_CARD_NO(card_port(c))
      /*b31 */  | CMD_DONE_BIT;

    if (semaphore_wait(&command_completion_signal, HZ) == OBJ_WAIT_TIMEDOUT)
    {
        rc = SDMMC_STATUS_TIMEOUT;
        goto out;
    }

    /*  Handle command responses & errors */
    if (SDMMC_RESP_LENGTH(cmd->flags) != SDMMC_RESP_NONE)
    {
        if (cmd_error & MCI_INT_RTO)
            rc = SDMMC_STATUS_TIMEOUT;
        else if (cmd_error & MCI_INT_RCRC)
            rc = SDMMC_STATUS_INVALID_CRC;
        if (rc)
            goto out;

        if (resp)
        {
            if (SDMMC_RESP_LENGTH(cmd->flags) == SDMMC_RESP_LONG)
            {
                resp->data[0] = MCI_RESP3;
                resp->data[1] = MCI_RESP2;
                resp->data[2] = MCI_RESP1;
                resp->data[3] = MCI_RESP0;
            }
            else
                resp->data[0] = MCI_RESP0;
        }
    }

    if (data)
    {
        if (semaphore_wait(&transfer_completion_signal, 2*HZ) == OBJ_WAIT_TIMEDOUT)
            rc = SDMMC_STATUS_TIMEOUT;
        else if (retry)
            rc = SDMMC_STATUS_ERROR;

        /* wait for the card to exit programming state */
        if (!rc && write)
            rc = wait_not_busy();
    }
    else if (cmd->flags & SDMMC_RESP_BUSY)
    {
        rc = wait_not_busy();
    }

out:
    if (data)
    {
        /* According to datasheet DMA channel should be automatically
         * disabled when transfer completes. But it not true for
         * DMA_PERI_SD. Disable DMA channel manually to prevent problems
         * with DMA. */
        dma_disable_channel(1);
        dma_release();

        if (!write)
            discard_dcache_range(cmd->buffer, cmd->nr_blocks * SD_BLOCK_SIZE);

        if (rc)
        {
            /* reset controller after an error */
            MCI_CTRL |= (FIFO_RESET|DMA_RESET);
            while (MCI_CTRL & (FIFO_RESET|DMA_RESET));
        }
    }

    return rc;
}

static void init_controller(void)
{
    int hcon_numcards = ((MCI_HCON>>1) & 0x1F) + 1;
    int card_mask = (1 << hcon_numcards) - 1;
    int pwr_mask;

    if (VARIANT_1)
        pwr_mask = 1 << 1;
    else
        pwr_mask = card_mask;

    MCI_PWREN &= ~pwr_mask;             /*  power off all cards  */
    MCI_PWREN = pwr_mask;               /*  power up cards  */

    MCI_CTRL |= CTRL_RESET;
    while(MCI_CTRL & CTRL_RESET)
        ;

    MCI_RAW_STATUS = 0xffffffff;        /* Clear all MCI Interrupts  */

    MCI_TMOUT = 0xffffffff;             /*  data b31:8, response b7:0 */

    MCI_CTYPE = 0x0;                    /*  all cards 1 bit bus for now */

    MCI_CLKENA = card_mask;             /*  Enables card clocks  */

    MCI_ARGUMENT = 0;
    MCI_COMMAND = CMD_DONE_BIT|CMD_SEND_CLK_ONLY|CMD_WAIT_PRV_DAT_BIT;
    while(MCI_COMMAND & CMD_DONE_BIT)
        ;

    MCI_DEBNCE = 0xfffff;               /* default value */

    /* Rx watermark = 63(sd reads)  Tx watermark = 128 (sd writes) */
    MCI_FIFOTH = (MCI_FIFOTH & MCI_FIFOTH_MASK) | 0x503f0080;

/*  RCRC & RTO interrupts should be set together with the CD interrupt but
 *  in practice sometimes incorrectly precede the CD interrupt.  If we leave
 *  them masked for now we can check them in the isr by reading raw status when
 *  the CD int is triggered.
 */
    MCI_MASK |= (MCI_DATA_ERROR | MCI_INT_DTO | MCI_INT_CD);

    MCI_CTRL |= INT_ENABLE | DMA_ENABLE;

    MCI_BLKSIZ = SD_BLOCK_SIZE;
}

/* The cards stay powered from init; settings apply to the card claiming
 * the controller, and are set again with each claim. */
static void v2_set_power_enabled(void *controller, bool enable)
{
    (void)controller;
    (void)enable;
}

static void v2_set_bus_width(void *controller, uint32_t width)
{
    struct v2_card *c = controller;

    c->wide = (width == SDMMC_BUS_WIDTH_4BIT);
    if (claimed == c)
        apply_card_settings(c);
}

static void v2_set_bus_clock(void *controller, uint32_t freq)
{
    struct v2_card *c = controller;

    c->freq = freq;
    if (claimed == c)
        apply_card_settings(c);
}

static const struct sdmmc_controller_ops v2_ops =
{
    .set_power_enabled  = v2_set_power_enabled,
    .set_bus_width      = v2_set_bus_width,
    .set_bus_clock      = v2_set_bus_clock,
    .submit_command     = v2_submit_command,
    .claim_bus          = v2_claim_bus,
    .release_bus        = v2_release_bus,
};

/* the bootloader keeps the cards 1-bit, as before */
#ifdef BOOTLOADER
#define V2_BUS_WIDTHS SDMMC_BUS_WIDTH_1BIT
#else
#define V2_BUS_WIDTHS (SDMMC_BUS_WIDTH_1BIT | SDMMC_BUS_WIDTH_4BIT)
#endif

#define V2_SD_CONFIG(removable)                                          \
{                                                                        \
    .type = STORAGE_SD_BIT,                                              \
    /* 2.7-3.6V, as the cards were asked for before */                  \
    .bus_voltages = SDMMC_BUS_VOLTAGE_2V7_2V8 | SDMMC_BUS_VOLTAGE_2V8_2V9 | \
                    SDMMC_BUS_VOLTAGE_2V9_3V0 | SDMMC_BUS_VOLTAGE_3V0_3V1 | \
                    SDMMC_BUS_VOLTAGE_3V1_3V2 | SDMMC_BUS_VOLTAGE_3V2_3V3 | \
                    SDMMC_BUS_VOLTAGE_3V3_3V4 | SDMMC_BUS_VOLTAGE_3V4_3V5 | \
                    SDMMC_BUS_VOLTAGE_3V5_3V6,                            \
    .bus_widths = V2_BUS_WIDTHS,                                         \
    /* the 24MHz SD slot clock, no high speed */                         \
    .bus_clock_max = AS3525_SDSLOT_FREQ,                                 \
    .bus_clock_hs = 0,                                                   \
    .max_nr_blocks = 65535,                                              \
    .is_removable = removable,                                           \
    .deselect_idle = true,                                               \
}

static const struct sdmmc_host_config internal_config = V2_SD_CONFIG(false);
#ifdef HAVE_MULTIDRIVE
static const struct sdmmc_host_config slot_config = V2_SD_CONFIG(true);
#endif

#ifdef HAVE_HOTSWAP
void sd_gpioa_isr(void)
{
    if (GPIOA_MIS & EXT_SD_BITS)
    {
        sdmmc_poll_event(&slot_poll);
        GPIOA_IC = EXT_SD_BITS; /* acknowledge interrupt */
    }
}
#endif

void sdmmc_host_target_init(void)
{
    for (int i = 0; i < NUM_DRIVES; i++)
    {
        cards[i].drive = i;
        cards[i].freq = SDMMC_BUS_CLOCK_IDENT;
    }

    bitset32(&CGU_PERI, CGU_MCI_CLOCK_ENABLE);

    CGU_SDSLOT = (1<<7)         /* interface enable */
               | (AS3525_SDSLOT_DIV << 2)
               | 1;             /* clock source = PLLA */

    mutex_init(&controller_mtx);
    semaphore_init(&transfer_completion_signal, 1, 0);
    semaphore_init(&command_completion_signal, 1, 0);

#if defined(SANSA_FUZEV2) || defined(SANSA_CLIPPLUS) || defined(SANSA_CLIPZIP)
    if (VARIANT_1)
        GPIOB_DIR |= 1 << 5;
#endif

#ifdef HAVE_MULTIDRIVE
    /* clear previous irq */
    GPIOA_IC = EXT_SD_BITS;
    /* enable edge detecting */
    GPIOA_IS &= ~EXT_SD_BITS;
    /* detect both raising and falling edges */
    GPIOA_IBE |= EXT_SD_BITS;
#endif /* HAVE_MULTIDRIVE */

#ifndef SANSA_CLIPV2
    /* Configure XPD for SD-MCI interface */
    bitmod32(&CCU_IO, 1<<2, 3<<2);
#endif

    VIC_INT_ENABLE = INTERRUPT_NAND;

    init_controller();
    enable_controller(false);

    sdmmc_host_init(&cards[INTERNAL_AS3525].host, &internal_config, &v2_ops,
                    &cards[INTERNAL_AS3525]);
    /* the original firmware is kept out of the drive */
    sdmmc_host_set_window(&cards[INTERNAL_AS3525].host, AMS_OF_SIZE,
                          SDMMC_HOST_WINDOW_END);
#ifdef HAVE_MULTIDRIVE
    sdmmc_host_init(&cards[SD_SLOT_AS3525].host, &slot_config, &v2_ops,
                    &cards[SD_SLOT_AS3525]);
#endif

#ifdef HAVE_HOTSWAP
    sdmmc_host_init_medium_present(&cards[SD_SLOT_AS3525].host, card_detect_slot());
    sdmmc_poll_init(&slot_poll, &cards[SD_SLOT_AS3525].host, card_detect_slot);
    /* enable the card detect interrupt */
    GPIOA_IE |= EXT_SD_BITS;
#endif
}
