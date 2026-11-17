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
#ifndef PMU_ATJ213X_H
#define PMU_ATJ213X_H
 
#include <stdint.h>
#include "regs/regs-pmu.h"

enum pmu_charge_current_t {
    CHARGE_CURRENT_50MA,
    CHARGE_CURRENT_100MA,
    CHARGE_CURRENT_150MA,
    CHARGE_CURRENT_200MA,
    CHARGE_CURRENT_250MA,
    CHARGE_CURRENT_300MA,
    CHARGE_CURRENT_400MA,
    CHARGE_CURRENT_500MA,
};

enum pmu_vdd_t {
    VDD_1300MV,
    VDD_1350MV,
    VDD_1400MV,
    VDD_1450MV,
    VDD_1500MV,
    VDD_1550MV,
    VDD_1600MV,
    VDD_1650MV,
    VDD_1700MV,
    VDD_1750MV,
    VDD_1800MV,
    VDD_1850MV,
    VDD_1900MV,
    VDD_1950MV,
    VDD_2000MV,
    VDD_2050MV
};

void atj213x_pmu_chg_modify(uint32_t clear, uint32_t set);
void atj213x_charger_enable(void);
void atj213x_charger_disable(void);
void atj213x_charger_set_current(enum pmu_charge_current_t current);
unsigned int atj213x_charger_state(void);
/* charger on and no low battery reset while on USB power, or both back
 * (powermgmt-atj213x.c) */
void atj213x_charge_on_usb_power(bool on);
void atj213x_vdd_set(enum pmu_vdd_t vdd);

#endif /* PMU_ATJ213X_H */
