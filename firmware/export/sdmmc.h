/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2004 by Jens Arnold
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
#ifndef __SDMMC_H__
#define __SDMMC_H__

#include <stdbool.h>
#include <stdint.h>
#include <mv.h> /* for sector_t */

typedef struct
{
    int initialized; /* 0, 1, or negative for errors */

    uint32_t ocr;              /* OCR register, 4 bytes */
    uint32_t csd[4];           /* CSD register, 16 bytes */
    uint32_t cid[4];           /* CID register, 16 bytes */
    uint32_t scr[2];           /* SCR register, 8 bytes */
    uint32_t rca;              /* RCA register, 4 bytes */

    uint32_t speed;            /* bit/s */
    sector_t numblocks;        /* size in flash blocks */
    uint32_t taac;             /* in ns */

    uint16_t nsac;             /* in (clock cycles * 100) */
    uint16_t blocksize;        /* block size in bytes */

    uint8_t  sd2plus;          /* SD 2.0 or better */
    uint8_t  r2w_factor;       /* write speed as a fraction of read speed */

#if CONFIG_STORAGE_HAS(SD) // AS3525 and PP50xx only
    uint8_t  current_bank;
#endif
#if CONFIG_STORAGE_HAS(MMC)
    uint8_t  bitrate_register;
#endif
} tCardInfo;

#if CONFIG_STORAGE_HAS(SD)

#include "sd.h"
#define card_get_info          card_get_info_target
tCardInfo *card_get_info_target(int card_no);

#else /* CONFIG_STORAGE_HAS(MMC) */

#include "ata_mmc.h"
#define card_get_info          mmc_card_info
tCardInfo *mmc_card_info(int card_no);
#define card_touched           mmc_touched

#endif

/* the CSD of SD cards; also used for MMC devices */
void sd_parse_csd(tCardInfo *card);

/* helper function to extract n (<=32) bits from an arbitrary position.
   counting from MSB to LSB */
uint32_t card_extract_bits(
        const uint32_t *p, /* the start of the bitfield array */
        unsigned int start,     /* bit no. to start reading  */
        unsigned int size);     /* how many bits to read */
#endif
