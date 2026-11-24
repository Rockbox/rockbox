/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2026 by Gilad Schnurmacher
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

/* Clock chip at I2C 0x51 with the PCF8563 / E8564 register layout: seven BCD
 * registers from 0x02 (seconds, minutes, hours, day, weekday, month, year
 * since 2000). rtc_e8564.c is not reused: it calls the PortalPlayer I2C
 * driver.
 *
 * The original firmware does not show the chip's time as it is. It adds a
 * number of seconds that it keeps with its settings in the NOR flash, and
 * setting the time there may change only that number. Rockbox does the same
 * so that both systems show one time: shown = chip + offset, and setting
 * writes chip = entered - offset. Rockbox only reads the flash.
 *
 * A saved settings group is { u16 group, u16 count, count records of
 * { u16 id, u16 type, u16 len, data padded to even } }. The offset is group
 * 4, id 29, type 3, 4 bytes, signed. The group is not at a fixed address, so
 * the whole flash is searched once at start-up. If no copy is found, or
 * copies differ, the chip's time is shown and setting it is refused. */

#include "config.h"
#include "cpu.h"
#include "system.h"
#include "rtc.h"
#include "timefuncs.h"
#include "i2c-dm320.h"

#define NOR_BASE     ((const volatile unsigned short *)0x00100000)
#define NOR_WORDS    0x200000       /* 4 MB */

#define RTC_ADDR     0x51
#define RTC_REG_TIME 0x02

static long clock_offset;
static int offset_copies;           /* <= 0: no usable offset */

/* Is there a whole group-4 block at word position at? Returns the word
 * position of record 29's data, or 0. words = size of the area in u16. */
static unsigned long offset_at(const volatile unsigned short *p,
                               unsigned long words, unsigned long at)
{
    unsigned long o = at + 2, found = 0;
    unsigned int i, count;

    if (o > words || p[at] != 4)
        return 0;
    count = p[at + 1];
    if (count == 0 || count > 400)
        return 0;
    for (i = 0; i < count; i++)
    {
        unsigned int id, type, len;
        if (o + 3 > words)
            return 0;
        id = p[o];
        type = p[o + 1];
        len = p[o + 2];
        if (id > 0x400 || type > 3 || len == 0 || len > 0x400
            || o + 3 + (len + 1) / 2 > words)
            return 0;
        if (id == 29 && type == 3 && len == 4)
            found = o + 3;
        o += 3 + (len + 1) / 2;
    }
    return found;
}

/* Returns the number of blocks that hold the offset, or -1 if their values
 * differ. *offset is set if the result is above 0. */
static int offset_scan(const volatile unsigned short *p, unsigned long words,
                       long *offset)
{
    unsigned long at;
    int copies = 0;

    for (at = 0; at < words; at++)
    {
        unsigned long v = offset_at(p, words, at);
        long value;
        if (!v)
            continue;
        value = (int)(p[v] | ((unsigned int)p[v + 1] << 16));
        if (copies && value != *offset)
            return -1;
        *offset = value;
        copies++;
    }
    return copies;
}

void rtc_init(void)
{
    offset_copies = offset_scan(NOR_BASE, NOR_WORDS, &clock_offset);
}

/* Read the seven time registers. 0 = ok, -1 = the chip did not acknowledge.
 * The PIC's interrupt reads the same bus without taking the I2C lock, so it
 * is masked (and put back as it was) around the two transfers. */
static int rtc_read_regs(unsigned char buf[7])
{
    static const unsigned char reg = RTC_REG_TIME;
    unsigned short was = IO_INTC_EINT1 & INTR_EINT1_EXT0;
    int ret;

    IO_INTC_EINT1 &= ~INTR_EINT1_EXT0;
    ret = i2c_write(RTC_ADDR, &reg, 1);
    if (ret >= 0)
        i2c_read(RTC_ADDR, buf, 7);
    IO_INTC_EINT1 |= was;
    return ret < 0 ? -1 : 0;
}

/* tm += seconds. -1 (tm unchanged) if the result leaves the range of the
 * signed 32-bit time (up to 2038) or the chip's years (2000-2099). */
static int rtc_shift(struct tm *tm, long long seconds)
{
    struct tm in = *tm, out;
    long long sum = (long long)mktime(&in) + seconds;
    time_t t = sum;

    if (sum < 0 || sum > 0x7fffffffLL)
        return -1;
    gmtime_r(&t, &out);
    if (out.tm_year < 100 || out.tm_year > 199)
        return -1;
    *tm = out;
    return 0;
}

int rtc_read_datetime(struct tm *tm)
{
    unsigned char buf[7];

    if (rtc_read_regs(buf) < 0)
        return -1;

    tm->tm_sec  = BCD2DEC(buf[0] & 0x7f);
    tm->tm_min  = BCD2DEC(buf[1] & 0x7f);
    tm->tm_hour = BCD2DEC(buf[2] & 0x3f);
    tm->tm_mday = BCD2DEC(buf[3] & 0x3f);
    tm->tm_mon  = BCD2DEC(buf[5] & 0x1f) - 1;
    tm->tm_year = BCD2DEC(buf[6]) + 100;

    if (offset_copies > 0)
        rtc_shift(tm, clock_offset);    /* out of range: chip time stays */

    set_day_of_week(tm);
    set_day_of_year(tm);

    return 7;
}

/* One register per transfer: seconds, minutes, hours, day, month, year, then
 * the weekday, all but the weekday in BCD. */
int rtc_write_datetime(const struct tm *shown)
{
    struct tm chip = *shown;
    unsigned short was;
    int i, ret = 0;

    if (offset_copies <= 0 || rtc_shift(&chip, -(long long)clock_offset) < 0)
        return -1;

    const unsigned char regs[7][2] = {
        { 0x02, DEC2BCD(chip.tm_sec) },
        { 0x03, DEC2BCD(chip.tm_min) },
        { 0x04, DEC2BCD(chip.tm_hour) },
        { 0x05, DEC2BCD(chip.tm_mday) },
        { 0x07, DEC2BCD(chip.tm_mon + 1) },
        { 0x08, DEC2BCD(chip.tm_year - 100) },
        { 0x06, chip.tm_wday },
    };

    was = IO_INTC_EINT1 & INTR_EINT1_EXT0;
    IO_INTC_EINT1 &= ~INTR_EINT1_EXT0;
    for (i = 0; i < 7 && ret >= 0; i++)
        ret = i2c_write(RTC_ADDR, regs[i], 2);
    IO_INTC_EINT1 |= was;
    return ret < 0 ? -1 : 0;
}
