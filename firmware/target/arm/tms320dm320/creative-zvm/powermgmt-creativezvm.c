/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2007 by Karl Kurbjun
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
#include "adc.h"
#include "powermgmt.h"
#include "kernel.h"
#include "usb.h"

/* Real battery voltage from the PIC: query 0x40 returns PIC RAM
 * 20/1F = battery millivolts, computed by the PIC's battery task from its own
 * ADC
 * (sub_12EC; a gauge chip path exists but this player reports the ADC marker
 * 0x1C in query 0x46). The PIC sends byte 20 (high) first, then 1F (low).
 * Example reading: 0x0FB5 = 4021 mV.
 * The PIC itself powers the player off below 3500 mV when no charger is
 * connected (sub_24E: compare with 0x0DAC), so Rockbox must stop first. */

unsigned short battery_level_disksafe = 3550;

unsigned short battery_level_shutoff = 3520;

/* voltages (millivolt) of 0%, 10%, ... 100% when charging disabled.
 * Li-ion curve of the Sansa Connect (same DM320 platform), with 0% at the
 * PIC's own empty point (its percentage = (mV - 3580) / 5). */
unsigned short percent_to_volt_discharge[11] =
{
    3580, 3630, 3680, 3703, 3727, 3750, 3803, 3870, 3941, 4026, 4142
};

/* voltages (millivolt) of 0%, 10%, ... 100% when charging enabled
 * (Sansa Connect curve) */
unsigned short percent_to_volt_charge[11] =
{
    3580, 3788, 3860, 3890, 3916, 3956, 4016, 4085, 4164, 4180, 4190
};

#ifndef BOOTLOADER
extern unsigned int zvm_pic_query(unsigned char cmd);
extern void pic_send_byte(unsigned char cmd);

/* USB charging, done the way the original firmware's charge-mode call does
 * it. The PIC runs the charger itself, but on USB power it only starts it
 * after command 0x39 followed by 0x13 (its second charge request); it then
 * reports "charger on". When the cable is removed, 0x12 drops the request
 * and 0x38 returns the PIC to its reset state. Other combinations (0x39
 * alone, the first charge request 0x11, 0x39 with 0x3A) did not start the
 * charger in tests. Charging from the DC jack needs no command. */
static void usb_charging_update(void)
{
    static bool on = false;
    /* usb_detect() also sees a cable that was in at power-on, which the
     * button controller never reports */
    bool usb = usb_detect() == USB_INSERTED;

    if (usb != on)
    {
        pic_send_byte(usb ? 0x39 : 0x12);
        sleep(HZ / 10);
        pic_send_byte(usb ? 0x13 : 0x38);
        on = usb;
    }
}
#endif

/* Returns battery voltage [millivolts] */
int _battery_voltage(void)
{
#ifndef BOOTLOADER
    /* last good reading; a safe mid value until the first one, so a failed
     * query can never look like an empty battery and shut the player down */
    static int mv = 3900;
    static long next;
    if (!next || TIME_AFTER(current_tick, next))
    {
        unsigned int r = zvm_pic_query(0x40);
        if (r != 0xffffffff)
        {
            int v = ((r & 0xff) << 8) | ((r >> 8) & 0xff);  /* byte 20, byte
                                                             * 1F */
            if (v >= 3000 && v <= 4500)                       /* plausible
                                                               * Li-ion */
                mv = v;
        }
        next = current_tick + 2 * HZ;
        usb_charging_update();
    }
    return mv;
#else
    return 3900;
#endif
}
