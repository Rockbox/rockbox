/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2016 Marcin Bukat
 * Copyright (C) 2009 by Michael Sevakis
 * Copyright (C) 2008 by Bertrik Sikken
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
#include "config.h"
#include "kernel.h"
#include "powermgmt.h"

#include "lradc-atj213x.h"
#include "pmu-atj213x.h"

/* The PMU runs the charge cycle on its own (precharge, constant current,
 * constant voltage at 4.2V, end of charge) and restarts it when the
 * battery drops: the charger is simply enabled while on USB power and
 * disabled without it. It takes 10-15s from enable to charging (hwstub).
 * The state shown is the PMU's. */

bool charging_state(void)
{
    return (PMU_CHG & BM_PMU_CHG_STAT) != 0;
}

void powermgmt_init_target(void)
{
    atj213x_charger_disable();
}

/* also used by the bootloader, which has no power thread */
void atj213x_charge_on_usb_power(bool on)
{
    if (on)
    {
        atj213x_charger_set_current(BATT_CHG_I);
        atj213x_charger_enable();
        /* no low battery reset while on USB power, as the OF (CHARGE.DRV
         * charge_init / usb_check_again) and MBRC do */
        PMU_CTL &= ~BM_PMU_CTL_LBRM;
    }
    else
    {
        atj213x_charger_disable();
        PMU_CTL |= BM_PMU_CTL_LBRM;
    }
}

void charging_algorithm_step(void)
{
    switch (charger_input_state)
    {
        case CHARGER_PLUGGED:
            atj213x_charge_on_usb_power(true);
            break;

        case CHARGER_UNPLUGGED:
            atj213x_charge_on_usb_power(false);
            break;

        default:
            break;
    }

    charge_state = charging_state() ? CHARGING : DISCHARGING;
}

void charging_algorithm_close(void)
{
    atj213x_charger_disable();
}

int _battery_voltage(void)
{
    return ((lradc_read(LRADC_CH_BAT)*38 + 2100));
}
