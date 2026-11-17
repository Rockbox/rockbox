/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Tuner header for the Sanyo LV24230LP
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

#ifndef _LV24230_H_
#define _LV24230_H_

#include <stdint.h>

#define HAVE_RADIO_REGION
#define HAVE_RADIO_RSSI

#define LV24230_NUM_REGS 14

struct lv24230_dbg_info
{
    uint8_t addr[LV24230_NUM_REGS];
    int16_t regs[LV24230_NUM_REGS];  /* -1: no answer */
};

void lv24230_init(void);
int lv24230_set(int setting, int value);
int lv24230_get(int setting);
void lv24230_dbg_info(struct lv24230_dbg_info *nfo);

#ifndef CONFIG_TUNER_MULTI
#define tuner_set lv24230_set
#define tuner_get lv24230_get
#endif

#endif /* _LV24230_H_ */
