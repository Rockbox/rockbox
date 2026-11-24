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
#include "cpu.h"
#include <stdbool.h>
#include "kernel.h"
#include "system.h"
#include "power.h"
#include "backlight.h"
#include "backlight-target.h"

void power_init(void)
{
    /* Initialize IDE power pin */
    /* set ATA power on and output */
    /* Charger detect */
}

#if CONFIG_CHARGING
/* charger MONITORING only. Charging itself is done by the
 * player's own hardware (charger IC / PIC); Rockbox does not control it and
 * nothing here can start or stop it. What Rockbox can know is whether the PIC
 * has reported external power (pic-creativezvm.c, 2008 status codes, not yet
 * seen on hardware), so the UI can show the charging icon. There is no real
 * battery measurement on this port yet (powermgmt-creativezvm.c returns a
 * fixed voltage), so the battery level shown is NOT real. */
extern bool pic_external_power(void);

unsigned int power_input_status(void)
{
    return pic_external_power() ? POWER_INPUT_MAIN_CHARGER : POWER_INPUT_NONE;
}

/* Returns true if the unit is charging the batteries -- as far as we can
 * tell: external power present. The real charge state is not readable yet. */
bool charging_state(void)
{
    return pic_external_power();
}
#endif

bool zvm_reboot_requested;

void power_off(void)
{
#ifndef BOOTLOADER
    /* ask the PIC to run its own shutdown sequence (command 0x1a,
     * pic-creativezvm.c). Only in images where I2C writes really reach the
     * PIC; otherwise this stays the empty function it always was. */
    extern void pic_power_off(void);
    extern void pic_send_byte(unsigned char cmd);
    /* "Reboot" (root menu) runs the normal clean shutdown and ends here with
     * a hardware reset instead of the power-off command: a plain restart into
     * the boot process, where the system is selected as at power-on. */
    if (zvm_reboot_requested)
    {
        /* PIC byte 0x35 pulls the PIC's RA4 low for a short time and releases
         * it. RA4 is the DM320 RESET line (the PIC's power-up sequence
         * releases it before the rails, power-down pulls it low), and
         * Creative's own driver sends 0x35 the same way. The result is a
         * hardware reset -> boot ROM -> our bootloader. The watchdog below is
         * only a fallback. */
        volatile unsigned long n;   /* interrupts may be off here: no ticks */
        pic_send_byte(0x35);
        for (n = 0; n < 0x04000000; n++);
        /* Fallback: turn the watchdog's clock on (Rockbox may have gated it),
         * keep Creative's prescaler, use a short divisor, keep the external
         * reset, and start it. */
        IO_CLK_MOD2 |= CLK_MOD2_WDT;
        IO_WATCHDOG_MODE = 0;
        IO_WATCHDOG_PRESCALAR = 0x0100;
        IO_WATCHDOG_DIVISOR = 0x0010;
        IO_WATCHDOG_EXT_RESET = 1;
        IO_WATCHDOG_RESET = 1;
        IO_WATCHDOG_MODE = 1;
        for (n = 0; n < 0x10000000; n++);
        IO_WATCHDOG_MODE = 0xffff;      /* last resort: every mode bit */
        IO_WATCHDOG_RESET = 1;
        while(1);
    }
    pic_power_off();
    while(1);
#endif
}

#if CONFIG_TUNER
/*
 * The TEA5761UK's power control has not been traced. Judging by the rest of
 * this board it hangs off the PIC, whose command set is only known for
 * commands 1 and 2 (see send_command_to_pic() in pic-creativezvm.c) -- so
 * there is nothing to call yet.
 *
 * Reporting the tuner as permanently powered is the safe placeholder. If it is
 * in fact powered by default, the radio works and merely draws current it need
 * not; if it is not, tea5760_init() fails its chip-id check, leaves
 * tuner_present false, and Rockbox omits the radio entirely rather than
 * misbehaving. Either way nothing here can hang or corrupt anything.
 *
 * Fill these in once the PIC protocol is understood -- the same discovery that
 * unlocks software power-off, backlight and charger detection.
 */
/* The tuner is powered through the PIC: byte 0x50 switches it on and 0x51
 * off. Without it the tuner does not answer on the I2C bus. */
void pic_send_byte(unsigned char cmd);   /* pic-creativezvm.c */
static bool tuner_on;

bool tuner_power(bool status)
{
    bool old = tuner_on;
    if (status != tuner_on)
    {
        pic_send_byte(status ? 0x50 : 0x51);
        tuner_on = status;
        if (status)
            sleep(HZ / 10);   /* let the tuner come up before the first read */
    }
    return old;
}

bool tuner_powered(void)
{
    return tuner_on;
}
#endif /* CONFIG_TUNER */
