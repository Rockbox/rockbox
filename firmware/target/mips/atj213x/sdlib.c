/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2011 by Amaury Pouly
 *               2015 by Marcin Bukat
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
#include "system.h"
#include "panic.h"
#include "disk.h"
#include "usb.h"
#include "storage.h"
#include "ata_idle_notify.h"
#include "led.h"
#include "sdlib.h"
#include "gpio-atj213x.h"

#include "dma-atj213x.h"
#include "regs/regs-dmac.h"

#ifdef HAVE_MULTIDRIVE
#define SDMMC_INFO(drive) sdmmc_card_info[drive].info
#define SDMMC_FLAGS(drive) sdmmc_card_info[drive].flags
#else
#define SDMMC_INFO(drive) sdmmc_card_info[0].info
#define SDMMC_FLAGS(drive) sdmmc_card_info[0].flags
#endif

#define SDMMC_RCA(drive) SDMMC_INFO(drive).rca
#define SDMMC_CSD(drive) SDMMC_INFO(drive).csd
#define SDMMC_CID(drive) SDMMC_INFO(drive).cid
#define SDMMC_OCR(drive) SDMMC_INFO(drive).ocr

#define SDMMC_SPEED(drive) SDMMC_INFO(drive).speed

static struct sdlib_card_info_t sdmmc_card_info[SDMMC_NUM_DRIVES];
static long last_disk_activity = -1;
static struct mutex sdmmc_mtx[SDMMC_NUM_DRIVES];


static int sdlib_send_cmd(IF_MD(int drive,) const uint32_t cmd, const uint32_t arg,
                        struct sd_rspdat_t *rspdat, int datlen)
{
    if (SDLIB_ACMD(cmd))
    {
        if (sdc_send_cmd(IF_MD(drive,) SDLIB_APP_CMD, SDMMC_RCA(drive), rspdat, 0) != 0)
        {
            return -1;
        }
    }

    return sdc_send_cmd(IF_MD(drive,) cmd, arg, rspdat, datlen);
}

int sd_wait_for_state(IF_MD(int drive,) unsigned state)
{
    /* by time: a transfer holds the pin mux (and the LCD) meanwhile. A card
     * leaves the busy states within 500ms (the longest write busy the SD
     * spec allows, SDXC) */
    unsigned long tmo = current_tick + HZ;
    struct sd_rspdat_t rspdat;

    while (1)
    {
        sdlib_send_cmd(IF_MD(drive,) SDLIB_SEND_STATUS, SDMMC_RCA(drive), &rspdat, 0);

        if (((rspdat.response[0] >> 9) & 0xf) == state)
        {
             return 0;
        }
        if (TIME_AFTER(current_tick, tmo))
        {
            return -1;
        }

        sleep(HZ/50);
    }
}

int sd_card_init(IF_MD(int drive))
{
    uint32_t arg;
    uint8_t buf[64] __attribute__((aligned(4)));
    struct sd_rspdat_t rspdat = {
        .response = {0,0,0,0},
        .data = buf,
        .rd = true
    };

    /* An uninitialised card did not answer CMD0/CMD8 with the pins taken
     * straight from the NAND controller's setting (E150, after BREC and in
     * Rockbox), although MFCTL0/1 read back the same; through the LCD's
     * setting it did. */
    atj213x_gpio_muxsel(GPIO_MUXSEL_LCM);
    atj213x_gpio_mux_unlock(GPIO_MUXSEL_LCM);

    long init_tmo;

    /* bomb out if the card is not present */
    if (!sdc_card_present(IF_MD(drive)))
    {
        return -1;
    }

    /* start from scratch, also when the card is set up again after an
     * error: CMD55 goes to the card's RCA, which is 0 again after CMD0 (an
     * old RCA left ACMD41 unanswered until the init timeout) */
    SDMMC_INFO(drive).initialized = 0;
    SDMMC_RCA(drive) = 0;
    SDMMC_FLAGS(drive) = 0;

    /* init at max 400kHz */
    sdc_set_speed(400000);

    sdc_card_reset();

    /* CMD0 Software reset card */
    if (sdlib_send_cmd(IF_MD(drive,) SDLIB_GO_IDLE_STATE,
                       0, &rspdat, 0) != SDLIB_OK)
    {
        return -2;
    }

    /* CMD8 Check for v2 sd card. Must be sent before using ACMD41
     * Non v2 cards will not respond to this command
     * bit [7:1] are crc, bit0 is 1
     */
    sdlib_send_cmd(IF_MD(drive,) SDLIB_SEND_IF_COND, 0x1aa, &rspdat, 0);
    if ((rspdat.response[0] & 0xfff) == 0x1aa)
    {
        /* v2 card */
        arg = 0x40FF8000;
        SDMMC_FLAGS(drive) |= SDLIB_SD_V2;
    }
    else
    {
        arg = 0x00FF8000;
    }

    /* 1s init timeout according to SD spec 2.0 */
    init_tmo = current_tick + HZ;
    do {
        if(TIME_AFTER(current_tick, init_tmo))
        {
            return -3;
        }

        /* ACMD41 For v2 cards set HCS bit[30] & send host voltage range to all */
	sdlib_send_cmd(IF_MD(drive,) SDLIB_APP_OP_COND, arg, &rspdat, 0);
	SDMMC_OCR(drive) = rspdat.response[0];

        /* Note: do not issue subseqent queries too quickly
         *  as some cards hangs and start to return CRC errors
         */
        sleep(1);
    } while ((SDMMC_OCR(drive) & 0x80000000) == 0);

    /* CMD2 */
    if (sdlib_send_cmd(IF_MD(drive,) SDLIB_ALL_SEND_CID,
                       0, &rspdat, 0) != SDLIB_OK)
    {
        return -4;
    }

    SDMMC_CID(drive)[0] = rspdat.response[0];
    SDMMC_CID(drive)[1] = rspdat.response[1];
    SDMMC_CID(drive)[2] = rspdat.response[2];
    SDMMC_CID(drive)[3] = rspdat.response[3];

    /* CMD3 */
    if (sdlib_send_cmd(IF_MD(drive,) SDLIB_SEND_RELATIVE_ADDR,
                       0, &rspdat, 0) != SDLIB_OK)
    {
        return -5;
    }

    SDMMC_RCA(drive) = rspdat.response[0];

    /* End of Card Identification Mode */

    /* CMD9 */
    if (sdlib_send_cmd(IF_MD(drive,) SDLIB_SEND_CSD,
                       SDMMC_RCA(drive), &rspdat, 0) != SDLIB_OK)
    {
        return -6;
    }

    SDMMC_CSD(drive)[0] = rspdat.response[0];
    SDMMC_CSD(drive)[1] = rspdat.response[1];
    SDMMC_CSD(drive)[2] = rspdat.response[2];
    SDMMC_CSD(drive)[3] = rspdat.response[3];

    sd_parse_csd(&(SDMMC_INFO(drive)));

    /* CMD7, up to 5 tries */
    int select_retry = 5;
    while (sdlib_send_cmd(IF_MD(drive,) SDLIB_SELECT_CARD,
                          SDMMC_RCA(drive), &rspdat, 0) != SDLIB_OK)
    {
        if (--select_retry == 0)
        {
            return -7;
        }
    }

    /* wait for tran state */
    if (sd_wait_for_state(IF_MD(drive,) SDLIB_STS_TRAN))
    {
        return -8;
    }

    /* ACMD6 switch card to 4bit interface
     * TODO: add some configuration here
     */
    if (sdlib_send_cmd(IF_MD(drive,) SDLIB_SET_BUS_WIDTH,
                       2, &rspdat, 0) != SDLIB_OK)
    {
        return -9;
    }

    sdc_set_bus_width(4);

    /* ACMD42 disconnect the pull-up resistor on CD/DAT3 */
    if (sdlib_send_cmd(IF_MD(drive,) SDLIB_SET_CLR_CARD_DETECT,
                       0, &rspdat, 0) != SDLIB_OK)
    {
        return -10;
    }

    if (SDMMC_FLAGS(drive) & SDLIB_SD_V2)
    {
        /* CMD6 try switching to HS timing, non-HS cards seems to ignore this.
         * The command returns 64bytes of data
         */
        if (sdlib_send_cmd(IF_MD(drive,) SDLIB_SWITCH_FUNC,
                           0x80fffff1, &rspdat, 64) == SDLIB_OK)
        {
            if ((rspdat.data[16] & 0xf) == 1)
            {
                SDMMC_FLAGS(drive) |= SDLIB_SD_HS;
            }
        }
    }

    /* ACMD51 get SCR register */
    if (sdlib_send_cmd(IF_MD(drive,) SDLIB_SEND_SCR,
                       0, &rspdat, 8) != SDLIB_OK)
    {
        return -11;
    }

    if (rspdat.data[3] & 2)
    {
        SDMMC_FLAGS(drive) |= SDLIB_SD_CMD23;
    }

    /* rise SD clock */
    sdc_set_speed(SDMMC_SPEED(IF_MD(drive)));

    /* Finally deselect the card to enter STBY */
    if (sdlib_send_cmd(IF_MD(drive,) SDLIB_DESELECT_CARD,
                       0, &rspdat, 0) != SDLIB_OK)
    {
        return -12;
    }

    /* Mark card as initialized */
    SDMMC_INFO(drive).initialized = 1;

    return 0;
}

#ifdef CONFIG_STORAGE_MULTI
int sd_num_drives(int first_drive)
{
    /* one slot */
    (void)first_drive;
    return 1;
}
#endif

int sd_event(long id, intptr_t data)
{
    return storage_event_default_handler(id, data, last_disk_activity,
                                         STORAGE_SD_BIT);
}

#if CONFIG_STORAGE_HAS(SD)
/* why the card did not initialise, 0 if it did (for the bootloader) */
int sd_init_rc;

int sd_init(void)
{
    int i, rc;

    /* initialize controller */
    sdc_init();

    /* init mutex */
    for (i=0; i<SDMMC_NUM_DRIVES; i++)
    {
        mutex_init(&sdmmc_mtx[i]);
    }

    /* no card, or one that does not answer, leaves an empty drive whose
     * transfers fail: storage init must not fail, the NAND is a drive too */
    rc = sd_card_init(IF_MD(0));
    if (rc < 0)
    {
        sd_init_rc = rc;
    }

    return SDLIB_OK;
}


static int sd_xfer(IF_MD(int drive,) unsigned long start, int count,
                   void* buf, bool rd)
{
    bool stop = true;
    int rc = SDLIB_OK;
    struct sd_rspdat_t rspdat = {
        .response = {0,0,0,0},
        .data = buf,
        .rd = rd
    };

    if (count == 0)
    {
        return rc;
    }

    if (!SDMMC_INFO(drive).initialized)
    {
        return -1;
    }

#ifdef HAVE_MULTIDRIVE
    mutex_lock(&sdmmc_mtx[drive]);
#else
    mutex_lock(&sdmmc_mtx[0]);
#endif

    if (count < 0 || (start + count > SDMMC_INFO(drive).numblocks))
    {
        panicf("SD out of bound read/write request"
               " start: %ld count: %d while numblocks: %ld",
               start, count, SDMMC_INFO(drive).numblocks);
    }

    led(true);
    last_disk_activity = current_tick;

    /* From the select to the deselect the pin mux stays with SD (each
     * command takes it as well): another module driving the shared pins
     * while the card is selected, above all in the data state between the
     * commands of one transfer, clocks it out of step and the next data
     * block never comes. */
    atj213x_gpio_muxsel(GPIO_MUXSEL_SD);

    /* I have one particular card which fails to SELECT on the first try
     * usually seccond attempt is successful, sometimes third
     */
    int select_retry = 5;
    while (--select_retry &&
           sdlib_send_cmd(IF_MD(drive,) SDLIB_SELECT_CARD,
                          SDMMC_RCA(drive), &rspdat, 0) != SDLIB_OK)
    {
    }

    if (select_retry == 0)
    {
        SDLIB_ERR(rc, SDLIB_SELECT_CARD);
        atj213x_gpio_mux_unlock(GPIO_MUXSEL_SD);
        goto L_end;
    }

    if (sd_wait_for_state(IF_MD(drive,) SDLIB_STS_TRAN))
    {
        goto L_deselect;
    }

    /* It is advertised that CMD23 allows cards to perform
     * internal optimization of transfer scheduling
     */
    if(SDMMC_FLAGS(drive) & SDLIB_SD_CMD23)
    {
        if (sdlib_send_cmd(IF_MD(drive,) SDLIB_SET_BLOCK_COUNT,
                           count, &rspdat, 0) == SDLIB_OK)
        {
            stop = false;
        }
    }

    if(!(SDMMC_OCR(drive) & (1<<30)))
    {
        start = start * 512;    /* not SDHC */
    }

    if(sdlib_send_cmd(IF_MD(drive,)
                      rd ? SDLIB_READ_MULTIPLE_BLOCK :
                           SDLIB_WRITE_MULTIPLE_BLOCK,
                      start, &rspdat, count * 512) != SDLIB_OK)
    {
        SDLIB_ERR(rc, SDLIB_READ_MULTIPLE_BLOCK);
    }
    bool failed = rc != SDLIB_OK;

    /* a transfer that did not finish leaves the card in the data state,
     * also with CMD23: stop it */
    if (stop || failed)
    {
        if(sdlib_send_cmd(IF_MD(drive,) SDLIB_STOP_TRANSMISSION,
                          0, &rspdat, 0) != SDLIB_OK)
        {
            SDLIB_ERR(rc, SDLIB_STOP_TRANSMISSION);
        }
    }

    if (failed)
    {
        /* the controller can still wait for a data block and the card be
         * anywhere: start both over, the card ends deselected. Card init
         * runs at 400kHz for a while, the LCD may use the pins meanwhile. */
        atj213x_gpio_mux_unlock(GPIO_MUXSEL_SD);
        sdc_init();
        sd_card_init(IF_MD(drive));
        led(false);
        goto L_end;
    }

    if (sdlib_send_cmd(IF_MD(drive,) SDLIB_DESELECT_CARD,
                       0, &rspdat, 0) != SDLIB_OK)
    {
        SDLIB_ERR(rc, SDLIB_DESELECT_CARD);
    }
    atj213x_gpio_mux_unlock(GPIO_MUXSEL_SD);
    goto L_done;

L_deselect:
    if (sdlib_send_cmd(IF_MD(drive,) SDLIB_DESELECT_CARD,
                       0, &rspdat, 0) != SDLIB_OK)
    {
        SDLIB_ERR(rc, SDLIB_DESELECT_CARD);
    }
    atj213x_gpio_mux_unlock(GPIO_MUXSEL_SD);

L_done:

    led(false);

L_end:
#ifdef HAVE_MULTIDRIVE
    mutex_unlock(&sdmmc_mtx[drive]);
#else
    mutex_unlock(&sdmmc_mtx[0]);
#endif
    return rc;
}

/* One transfer keeps the pin mux from the select to the deselect, the LCD
 * waits meanwhile (at most a second, gpio-atj213x.c). Large requests (the
 * playback buffer fills them) go as transfers of 64kB: a few ms each on the
 * bus, slow cards take a few times that. */
#define SD_XFER_MAX_SECTORS 128

static int sd_xfer_split(IF_MD(int drive,) unsigned long start, int count,
                         void *buf, bool rd)
{
    int rc = SDLIB_OK;
    while (count > 0 && rc == SDLIB_OK)
    {
        int n = MIN(count, SD_XFER_MAX_SECTORS);
        rc = sd_xfer(IF_MD(drive,) start, n, buf, rd);
        start += n;
        count -= n;
        buf = (char *)buf + n * 512;
    }
    return rc;
}

int sd_read_sectors(IF_MD(int drive,) unsigned long start, int count,
                    void* buf)
{
    return sd_xfer_split(IF_MD(drive,) start, count, buf, true);
}

int sd_write_sectors(IF_MD(int drive,) unsigned long start, int count,
                     const void* buf)
{
    return sd_xfer_split(IF_MD(drive,) start, count, (void *)buf, false);
}

long sd_last_disk_activity(void)
{
    return last_disk_activity;
}

tCardInfo *card_get_info_target(int card_no)
{
    (void)card_no;
    return &SDMMC_INFO(card_no);
}

#ifdef HAVE_HOTSWAP
/* Not complete and disabled in config */
bool sd_removable(IF_MD_NONVOID(int drive))
{
    (void)drive;
    return true;
}

bool sd_present(IF_MD_NONVOID(int drive))
{
    (void)drive;
    return card_detect_target();
}

static int sd_oneshot_callback(struct timeout *tmo)
{
    (void)tmo;

    /* This is called only if the state was stable for 300ms - check state
     * and post appropriate event. */
    if (card_detect_target())
    {
        queue_broadcast(SYS_HOTSWAP_INSERTED, 0);
    }
    else
    {
        queue_broadcast(SYS_HOTSWAP_EXTRACTED, 0);
    }

    return 0;
}
#endif /* HAVE_HOTSWAP */
#endif /* CONFIG_STORAGE_HAS(SD) */
