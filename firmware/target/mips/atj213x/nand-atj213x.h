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
#ifndef NAND_ATJ213X_H
#define NAND_ATJ213X_H

#include <stdint.h>
#include <stdbool.h>

/* controller and chip init; the atjnand_* functions of ftl-atj213x.h work
 * after it returned 0 */
int atjnand_init(void);

/* for the debug screen */
struct atjnand_stats {
    uint32_t id;                /* READ ID bytes 0-3 */
    uint32_t page_reads, corrected, erased, uncorrectable;
    uint32_t timeouts, last_status;
    uint32_t page_programs, erases, program_fail, verify_fail, erase_fail;
    uint32_t marks;             /* status marks over written page 0 */
    /* time in microseconds: page reads, programs, their read back, erases;
     * us_load: the page load (tR) part of us_read */
    uint32_t us_read, us_prog, us_verify, us_erase, us_load;
    uint32_t us_prog_load;      /* the data load part of us_prog */
};
extern struct atjnand_stats atjnand_stats;

#endif
