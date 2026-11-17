/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Tuner driver for the Sanyo LV24230LP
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
#include "config.h"
#include <stdbool.h>
#include "kernel.h"
#include "power.h"
#include "tuner.h" /* tuner abstraction interface */
#include "fmradio.h"
#include "fmradio_i2c.h" /* physical interface driver */

/* The init sequence and the tune/status handling follow the iriver E150 OF
 * driver (FM.DRV) and the Sanyo programming guide. The chip has no register
 * auto-increment: one register per I2C transfer. */

#define I2C_ADR 0xc0

/** Registers and bits **/
#define CHIP_ID         0x00    /* write: abort a running command */
#define RADIO_STAT      0x02
#define   RADIO_STAT_MO_ST  (1 << 4)
#define   RADIO_STAT_FS     0x0f /* FS[2:0] 10dB steps, bit 0 +5dB */
#define RF_CAP          0x0b
#define RADIO_CTRL1     0x0d
#define   CTRL1_DEEM        (1 << 4) /* 75us */
#define   CTRL1_ST_M        (1 << 3) /* forced mono */
#define   CTRL1_NMUTE       (1 << 2)
#define   CTRL1_VOL(x)      ((x) & 3)
#define RADIO_CTRL2     0x0e
#define RADIO_CTRL3     0x0f
#define   CTRL3_SD_PM       (1 << 4) /* SD oscillator calibration mode */
#define   CTRL3_NIF_PM      (1 << 3)
#define   CTRL3_PW_RAD      (1 << 0)
#define TUNEPOS         0x10
#define TNPH_STAT       0x11
#define   TNPH_ERROR        (7 << 5) /* 0 ok, 7 busy */
#define   TNPH_BUSY         (7 << 5)
#define   TNPH_TUNED        (1 << 3)
#define REF_CLK_PRS     0x19
#define REF_CLK_DIV     0x1a
#define REF_CLK_OFF     0x1b
#define SCN_CTRL        0x1d
#define   SCN_MEAS          (1 << 5) /* the OF sets it after a tune */
#define TARGET_VAL_L    0x1e
#define TARGET_VAL_H    0x1f

/* RADIO_STAT field strength, raw 0..15 in 5dB steps: the E150 reads 2-4 on
 * empty channels and 8-12 on stations */
#define SEEK_THRESHOLD   8      /* 40dBuV, as the OF */
/* the stereo flag is noisy on empty channels only: trust it on stations, a
 * strong one reads 10 */
#define STEREO_THRESHOLD SEEK_THRESHOLD
#define RSSI_MIN 0
#define RSSI_MAX 75             /* dBuV */

/* longest run of equal field strength looked at around a station */
#define SCAN_MAX_RUN 4

static const uint8_t dbg_regs[LV24230_NUM_REGS] =
{
    CHIP_ID, RADIO_STAT, RF_CAP, RADIO_CTRL1, RADIO_CTRL2, RADIO_CTRL3,
    TUNEPOS, TNPH_STAT, REF_CLK_PRS, REF_CLK_DIV, REF_CLK_OFF, SCN_CTRL,
    TARGET_VAL_L, TARGET_VAL_H
};

static bool tuner_present = false;
static bool tuner_awake = false;
static uint8_t ctrl1 = 0x61;         /* IF 130kHz, IFBW 100%, AGC high, VOL 1 */
static uint8_t ctrl3 = 0x13;         /* calibration mode, 32kHz xtal, power */
static uint8_t scn_ctrl = 0x88;      /* 100kHz grid, seek level FS 4 */
static int scan_step = 100000;

static int lv24230_write(int reg, int val)
{
    unsigned char buf[2] = { reg, val };
    return fmradio_i2c_write(I2C_ADR, buf, 2);
}

/* returns the value or -1 */
static int lv24230_read(int reg)
{
    unsigned char buf = reg;

    /* the datasheet allows STOP + START in place of the repeated START */
    if (fmradio_i2c_write(I2C_ADR, &buf, 1) != 0)
    {
        return -1;
    }
    if (fmradio_i2c_read(I2C_ADR, &buf, 1) != 0)
    {
        return -1;
    }
    return buf;
}

/* writing the target starts the command (calibration or tune); wait for it
 * like the OF Set_SD_Freq: done when ERROR is not busy, ok when it is 0 and
 * TUNED is set */
static bool lv24230_command(unsigned target, long timeout)
{
    long tmo = current_tick + timeout;
    int st;

    lv24230_write(TARGET_VAL_L, target & 0xff);
    lv24230_write(TARGET_VAL_H, (target >> 8) & 0xff);

    do
    {
        sleep(HZ/50);
        st = lv24230_read(TNPH_STAT);
        if (st < 0)
        {
            return false;
        }
        if ((st & TNPH_ERROR) != TNPH_BUSY)
        {
            return (st & (TNPH_ERROR | TNPH_TUNED)) == TNPH_TUNED;
        }
    }
    while (!TIME_AFTER(current_tick, tmo));

    return false;
}

/* OF FM_INIT_Drv */
static void lv24230_power_up(void)
{
    static const uint8_t init[][2] =
    {
        { RF_CAP,      0xff },  /* faster calibration */
        { RADIO_CTRL1, 0x61 },
        { RADIO_CTRL2, 0x50 },
        { REF_CLK_PRS, 0x80 },  /* SD calibration clock */
        { REF_CLK_DIV, 0x82 },
        { REF_CLK_OFF, 0x00 },
        { SCN_CTRL,    0x02 },  /* calibrate the SD oscillator */
    };

    for (unsigned i = 0; i < ARRAYLEN(init); i++)
    {
        lv24230_write(init[i][0], init[i][1]);
        sleep(HZ/100);
    }

    ctrl1 = (ctrl1 & (CTRL1_DEEM | CTRL1_ST_M)) | 0x61;
    lv24230_write(RADIO_CTRL1, ctrl1);

    ctrl3 = 0x13;
    lv24230_write(RADIO_CTRL3, ctrl3);
    sleep(HZ*3/4);

    /* IF/SD oscillator calibration, 500-600ms. The OF ignores the result:
     * a working unit ends it with TUNED clear. */
    lv24230_command(0x1306, HZ*16);

    ctrl3 = (ctrl3 & ~CTRL3_SD_PM) | CTRL3_NIF_PM;
    lv24230_write(RADIO_CTRL3, ctrl3);
    sleep(HZ*3/4);

    /* FM mode reference clock, 100kHz grid, seek level FS 4 */
    lv24230_write(REF_CLK_PRS, 0x43);
    lv24230_write(REF_CLK_DIV, 0x14);
    lv24230_write(REF_CLK_OFF, 0xcd);
    scn_ctrl = 0x88;
    lv24230_write(SCN_CTRL, scn_ctrl);
}

static void lv24230_sleep(bool snooze)
{
    if (snooze)
    {
        /* OF FM_STANDBY_Drv */
        ctrl1 &= ~CTRL1_NMUTE;
        lv24230_write(RADIO_CTRL1, ctrl1);
        ctrl3 &= ~CTRL3_PW_RAD;
        lv24230_write(RADIO_CTRL3, ctrl3);
        tuner_awake = false;
        tuner_power(false);
        return;
    }

    if (tuner_awake)
    {
        return;
    }

    /* The OF FM_ExitStandby only sets PW_RAD again, but after that the
     * first tune does not lock: calibrate as after power up */
    tuner_power(true);
    lv24230_power_up();
    tuner_awake = true;
}

static bool lv24230_set_frequency(int freq)
{
    int khz = freq / 1000;

    if (khz < 64000)
    {
        return false;
    }

    /* as the OF is_freq_valid_station: tune with SCN_MEAS clear, set it
     * when tuned and give the chip 10ms before the field strength and the
     * stereo flag are read */
    scn_ctrl &= ~SCN_MEAS;
    lv24230_write(SCN_CTRL, scn_ctrl);

    /* 50kHz units from 64MHz, TARGET[15:14] = 0 (tune, no seek) */
    if (!lv24230_command(((khz - 64000) / 50) & 0x3fff, HZ*2))
    {
        return false;
    }

    scn_ctrl |= SCN_MEAS;
    lv24230_write(SCN_CTRL, scn_ctrl);
    sleep(HZ/100);
    return true;
}

static int lv24230_fs(void)
{
    int st = lv24230_read(RADIO_STAT);
    return st < 0 ? 0 : (st & RADIO_STAT_FS);
}

static bool lv24230_tuned(void)
{
    return lv24230_fs() >= SEEK_THRESHOLD;
}

static bool lv24230_stereo(void)
{
    int st = lv24230_read(RADIO_STAT);

    /* the stereo flag is noisy on weak and empty channels */
    return st >= 0 && (st & RADIO_STAT_MO_ST) &&
           (st & RADIO_STAT_FS) >= STEREO_THRESHOLD;
}

static int lv24230_fs_at(int freq)
{
    lv24230_set_frequency(freq);
    return lv24230_fs();
}

/* steps from freq while the field strength stays at fs; -1 if a step is
 * stronger (freq is not the peak) */
static int lv24230_run(int freq, int step, int fs)
{
    int n;

    for (n = 0; n < SCAN_MAX_RUN; n++)
    {
        int f = lv24230_fs_at(freq + (n + 1) * step);
        if (f > fs)
        {
            return -1;
        }
        if (f < fs)
        {
            break;
        }
    }

    return n;
}

/* The field strength has 10dB steps, so a station reads the same on 2-3
 * neighbouring grid points. Report it only on the centre one (the lower of
 * the two middle points of an even run). */
static bool lv24230_scan(int freq)
{
    int fs = lv24230_fs_at(freq);

    if (fs < SEEK_THRESHOLD)
    {
        return false;
    }

    int below = lv24230_run(freq, -scan_step, fs);
    int above = below < 0 ? -1 : lv24230_run(freq, scan_step, fs);

    lv24230_set_frequency(freq);

    if (below < 0 || above < 0)
    {
        return false;
    }

    return above == below || above == below + 1;
}

static void lv24230_set_region(int region)
{
    const struct fm_region_data *rd = &fm_region_data[region];

    scan_step = rd->freq_step;

    if (rd->deemphasis == 75)
    {
        ctrl1 |= CTRL1_DEEM;
    }
    else
    {
        ctrl1 &= ~CTRL1_DEEM;
    }

    if (tuner_awake)
    {
        lv24230_write(RADIO_CTRL1, ctrl1);
    }
}

static void lv24230_set_ctrl1(uint8_t bits, bool on)
{
    if (on)
    {
        ctrl1 |= bits;
    }
    else
    {
        ctrl1 &= ~bits;
    }

    if (tuner_awake)
    {
        lv24230_write(RADIO_CTRL1, ctrl1);
    }
}

void lv24230_init(void)
{
    tuner_power(true);
    tuner_present = lv24230_read(CHIP_ID) >= 0;
    tuner_power(false);
}

/* tuner abstraction layer: set something to the tuner */
int lv24230_set(int setting, int value)
{
    if (!tuner_present)
    {
        return -1;
    }

    switch (setting)
    {
        case RADIO_SLEEP:
            lv24230_sleep(value);
            break;

        case RADIO_FREQUENCY:
            lv24230_set_frequency(value);
            break;

        case RADIO_SCAN_FREQUENCY:
            return lv24230_scan(value);

        case RADIO_MUTE:
            lv24230_set_ctrl1(CTRL1_NMUTE, !value);
            break;

        case RADIO_REGION:
            lv24230_set_region(value);
            break;

        case RADIO_FORCE_MONO:
            lv24230_set_ctrl1(CTRL1_ST_M, value);
            break;

        default:
            return -1;
    }

    return 1;
}

/* tuner abstraction layer: read something from the tuner */
int lv24230_get(int setting)
{
    int val = -1; /* default for unsupported query */

    switch (setting)
    {
        case RADIO_PRESENT:
            val = tuner_present ? 1 : 0;
            break;

        case RADIO_TUNED:
            val = tuner_awake && lv24230_tuned();
            break;

        case RADIO_STEREO:
            val = tuner_awake && lv24230_stereo();
            break;

        case RADIO_RSSI:
            val = tuner_awake ? lv24230_fs() * 5 : RSSI_MIN;
            break;

        case RADIO_RSSI_MIN:
            val = RSSI_MIN;
            break;

        case RADIO_RSSI_MAX:
            val = RSSI_MAX;
            break;
    }

    return val;
}

void lv24230_dbg_info(struct lv24230_dbg_info *nfo)
{
    for (int i = 0; i < LV24230_NUM_REGS; i++)
    {
        nfo->addr[i] = dbg_regs[i];
        nfo->regs[i] = tuner_present ? lv24230_read(dbg_regs[i]) : -1;
    }
}
