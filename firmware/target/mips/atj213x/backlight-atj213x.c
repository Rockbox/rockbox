/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2014 by Marcin Bukat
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

#include <stdbool.h> 
#include <stdint.h>
#include "config.h"
#include "backlight.h"
#include "backlight-target.h"
#ifdef HAVE_LCD_ENABLE
#include "lcd.h"
#endif
#include "regs/regs-cmu.h"
#include "regs/regs-pmu.h"
#include "pmu-atj213x.h"

static const uint8_t lin_brightness[] = {
    0, 1, 3, 5, 9, 15, 22, 31
};

static int brightness = DEFAULT_BRIGHTNESS_SETTING;

bool backlight_hw_init(void)
{
    /* backlight clock enable, select backlight clock as 32kHz */
    CMU_FMCLK = (CMU_FMCLK & ~(BM_CMU_FMCLK_BCKS|BM_CMU_FMCLK_BCKCON)) | 
                (BF_CMU_FMCLK_BCKE(1)|BF_CMU_FMCLK_BCKS(0));

    /* baclight enable */
    PMU_CTL |= BF_PMU_CTL_BLEN(1);

    /* pwm output, phase high, some initial duty cycle */
    atj213x_pmu_chg_modify(BM_PMU_CHG_PDUT,
                           BF_PMU_CHG_PBLS(1) | BF_PMU_CHG_PPHS(1) |
                           BF_PMU_CHG_PDUT(lin_brightness[brightness]));

    return true;
}

void backlight_hw_on(void)
{
#ifdef HAVE_LCD_ENABLE
    lcd_enable(true);
#endif
    /* baclight enable */
    atj213x_pmu_chg_modify(0, BF_PMU_CHG_PBLS(1));
    backlight_hw_brightness(brightness);
}

void backlight_hw_off(void)
{
    atj213x_pmu_chg_modify(BM_PMU_CHG_PBLS, 0);
#ifdef HAVE_LCD_ENABLE
    lcd_enable(false);
#endif
}

void backlight_hw_brightness(int val)
{
    /* 8 linerized brightness levels 0-7 */
    brightness = val & MAX_BRIGHTNESS_SETTING;

    /* set duty cycle in 1/32 units */
    atj213x_pmu_chg_modify(BM_PMU_CHG_PDUT,
                           BF_PMU_CHG_PDUT(lin_brightness[brightness]));
}
