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

/* ATJ213x RTC, kept running by the battery while the player is off, shared
 * with the OF.
 *
 * The OF does not keep the time in the RTC: its time is the RTC plus an
 * offset in seconds (sysTimeOff, in its settings on the NAND), setting the
 * time changes only the offset. The RTC date stays within a year after a
 * reference date the OF keeps; outside, the OF sets the RTC date back to it
 * at boot. Rockbox does the same: the NAND driver gives the offset and a
 * way to store a new one (rtc_atj213x_set_offset()), a new time is a new
 * offset and the RTC keeps counting. Only when the offset can not be
 * stored (no OF settings, NAND read-only) or the RTC lost power, the RTC
 * is written as the time minus the offset.
 *
 * Bits 8:7 of RTC_CTL (reserved, 0 after a power-on reset) are the OF's
 * mark of a set RTC: without them the clock lost power and the time is
 * not valid. */

#include "config.h"
#include "rtc.h"
#include "timefuncs.h"
#include "rtc-atj213x.h"
#include "regs/regs-rtcwdt.h"

#define CTL_ALIP        (1 << 0)
#define CTL_2HIP        (1 << 1)
#define CTL_RTCE        (1 << 4)
#define CTL_TIME_SET    (3 << 7)
#define CTL_RST         (1 << 11)

static int32_t of_offset;
static int (*of_offset_store)(int32_t offset);

void rtc_atj213x_set_offset(int32_t offset, int (*store)(int32_t offset))
{
    of_offset = offset;
    of_offset_store = store;
}

/* a counter may change while it is read: the value read twice of three
 * reads (OF syscfg and the programming guide) */
static uint32_t rtc_reg_read(volatile uint32_t *reg)
{
    uint32_t a = *reg;
    uint32_t b = *reg;
    uint32_t c = *reg;
    if (a != b && a != c)
    {
        a = b;
    }
    return a;
}

/* the RTC in seconds since 1970 */
static time_t rtc_seconds(void)
{
    uint32_t ymd = rtc_reg_read(&RTCWDT_YMD);
    uint32_t dhms = rtc_reg_read(&RTCWDT_DHMS);
    struct tm rtc = {
        .tm_sec = dhms & 0x3f,
        .tm_min = (dhms >> 8) & 0x3f,
        .tm_hour = (dhms >> 16) & 0x1f,
        .tm_mday = ymd & 0x1f,
        .tm_mon = ((ymd >> 8) & 0xf) - 1,
        .tm_year = ((ymd >> 24) & 0x7f) * 100 + ((ymd >> 16) & 0x7f) - 1900,
    };
    return mktime(&rtc);
}

void rtc_init(void)
{
}

int rtc_read_datetime(struct tm *tm)
{
    if ((RTCWDT_CTL & CTL_TIME_SET) == 0)
    {
        /* power was lost, the time was never set */
        tm->tm_sec = 0;
        tm->tm_min = 0;
        tm->tm_hour = 0;
        tm->tm_mday = 1;
        tm->tm_mon = 0;
        tm->tm_year = 100;
        tm->tm_isdst = 0;
        set_day_of_week(tm);
        set_day_of_year(tm);
        return 1;
    }

    time_t t = rtc_seconds() + of_offset;
    gmtime_r(&t, tm);

    return 1;
}

int rtc_write_datetime(const struct tm *tm)
{
    struct tm want = *tm;
    time_t wanted = mktime(&want);

    if ((RTCWDT_CTL & CTL_TIME_SET) != 0 && of_offset_store != NULL)
    {
        int32_t offset = wanted - rtc_seconds();
        if (of_offset_store(offset) == 0)
        {
            of_offset = offset;
            return 1;
        }
    }

    time_t t = wanted - of_offset;
    struct tm rtc;
    gmtime_r(&t, &rtc);

    int year = rtc.tm_year + 1900;
    /* RTCE off while the counters are written, the pending flags left
     * alone (write 1 to clear) */
    uint32_t ctl = (RTCWDT_CTL & ~(CTL_ALIP | CTL_2HIP)) | CTL_RST;

    RTCWDT_CTL = ctl & ~CTL_RTCE;
    RTCWDT_YMD = ((year / 100) << 24) | ((year % 100) << 16) |
                 ((rtc.tm_mon + 1) << 8) | rtc.tm_mday;
    /* the day of the week as the OF counts it, 0 Sunday */
    RTCWDT_DHMS = (rtc.tm_wday << 24) | (rtc.tm_hour << 16) |
                  (rtc.tm_min << 8) | rtc.tm_sec;
    RTCWDT_CTL = ctl | CTL_RTCE | CTL_TIME_SET;

    return 1;
}
