/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2026 by Ciro Iriarte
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

#ifndef _IAP_DB_H_
#define _IAP_DB_H_

#include <stdbool.h>
#include <stdint.h>

/* Database categories of the Extended Interface lingo */
#define IAP_DB_PLAYLIST  0x01
#define IAP_DB_ARTIST    0x02
#define IAP_DB_ALBUM     0x03
#define IAP_DB_GENRE     0x04
#define IAP_DB_TRACK     0x05
#define IAP_DB_COMPOSER  0x06
#define IAP_DB_AUDIOBOOK 0x07
#define IAP_DB_PODCAST   0x08
#define IAP_DB_NESTED    0x09   /* last category the iPod accepts */

typedef void (*iap_db_record_fn)(uint32_t index, const char *name);

bool iap_db_available(void);
void iap_db_reset(void);
void iap_db_select_library(void);
int iap_db_select(int category, uint32_t index);
bool iap_db_tracks_playing(void);
bool iap_db_count(int category, uint32_t *count);
bool iap_db_retrieve(int category, uint32_t start, uint32_t count,
                     iap_db_record_fn send);
int iap_db_play(uint32_t index);

#endif
