/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2016 by Marcin Bukat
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

#include <stdint.h> 
#include "system-target.h"
#include "pmu-atj213x.h"
#include "regs/regs-pmu.h"

static enum pmu_vdd_t current_vdd = VDD_1600MV;

/* PMU_CHG holds the charger and the backlight PWM: the power thread and
 * the backlight (fading from the tick) change it, a read-modify-write
 * interrupted by the other one wrote stale bits back (the charger came
 * back on after it was disabled) */
void atj213x_pmu_chg_modify(uint32_t clear, uint32_t set)
{
    int oldlevel = disable_irq_save();
    PMU_CHG = (PMU_CHG & ~clear) | set;
    restore_irq(oldlevel);
}

void atj213x_charger_enable()
{
    /* Enable charger circuit */
    atj213x_pmu_chg_modify(0, BM_PMU_CHG_EN);
}

void atj213x_charger_disable()
{
    /* Disable charger hardware */
    atj213x_pmu_chg_modify(BM_PMU_CHG_EN, 0);
}

void atj213x_charger_set_current(enum pmu_charge_current_t current)
{
    /* Set max charging current used */
    atj213x_pmu_chg_modify(BM_PMU_CHG_CURRENT, BF_PMU_CHG_CURRENT(current));
}

unsigned int atj213x_charger_state()
{
    uint32_t stat = (PMU_CHG & BF_PMU_CHG_STAT_V(CHARGING)) >> BP_PMU_CHG_STAT;
    uint32_t chgphase = (PMU_CHG & BM_PMU_CHG_CHGPHASE) >> BP_PMU_CHG_CHGPHASE;
    return ((chgphase << 1) | stat);
}

void atj213x_vdd_set(enum pmu_vdd_t vdd)
{
    if (vdd == current_vdd)
    {
        return;
    }

    int step = vdd > current_vdd ? 1 : -1;

    /* Gradually change until requested VDD is reached */
    while (current_vdd != vdd)
    {
        current_vdd += step;
        PMU_CTL = (PMU_CTL & ~(BM_PMU_CTL_VDVS | BM_PMU_CTL_VDV0)) |
                      BF_PMU_CTL_VDVS(current_vdd >> 1) |
                      BF_PMU_CTL_VDV0(current_vdd);

        mdelay(2);
    }
}
