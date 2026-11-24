/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Backlight driver for the Creative Zen Vision family.
 *
 * The backlight hangs off the PIC18F4320 companion MCU, not off the DM320, so
 * it is driven by sending single-byte commands over I2C exactly like
 * pic-creativezvm.c does for buttons.
 *
 * Command numbers were recovered by decoding the PIC's own firmware. Its I2C
 * handler dispatches on the received byte through a chain of comparisons;
 * 0x17 sets PORTD bit 7 and 0x16 clears it.
 *
 * PORTD.7 is referenced in exactly two places in the whole 5465-line firmware
 * -- those two handlers -- so it drives an output with no other role, which is
 * what makes it safe to poke.
 *
 * Deliberately NOT touched: commands 0x18/0x19 drive PORTD.2, which also
 * appears throughout the PIC's power-on and shutdown sequences. That is a
 * power rail, not a backlight. Do not toggle it.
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
#include "system.h"
#include "backlight-target.h"
#include "i2c-dm320.h"
#include "kernel.h"

/* Same I2C address the button driver uses */
#define PIC_ADR             0x07

#define PIC_BACKLIGHT_OFF   0x16
#define PIC_BACKLIGHT_ON    0x17

void pic_send_byte(unsigned char cmd);   /* pic-creativezvm.c */

static void pic_command(unsigned char cmd)
{
    pic_send_byte(cmd);
}

/* the LCD backlight is the DM320's PWM0 output. As in the original
 * firmware, PWM0H is PWM0C scaled by the level and 0 means off. PWM0C (the
 * period) and the pin mux are left as the boot code set them; the duty found
 * at init is what "on" restores. */
static unsigned short bl_duty;
static bool bl_lit;
/* Rockbox levels 1..10 = Creative's brightness 10..100 %, through
 * Creative's own curve (creativeos.jrm table at 0x949104: % -> per mille of
 * PWM0C: 0->57, 25->94, 50->189, 90->369, 98->464, 100->678). */
static const unsigned short bl_permille[10] =
    { 72, 87, 113, 151, 189, 234, 279, 324, 369, 678 };

bool backlight_hw_init(void)
{
    bl_duty = IO_CLK_PWM0H;
    if (bl_duty == 0)
        bl_duty = IO_CLK_PWM0C;   /* full on if we found it off */
    backlight_hw_on();
    return true;
}

/* PIC bytes 0x17 (on) and 0x16 (off) are what the original firmware sends
 * from its timeout. */

/* the LCD backlight switch is not known yet (pin hunt on the debug I/O
 * page) -- only count the calls. 0x17/0x16 drive the key light instead. */
/* Dim to a quarter first, then switch off after ZVM_BL_DIM_TICKS. The dim
 * level and time are fixed. */
#define ZVM_BL_DIM_TICKS (5 * HZ)
static struct timeout bl_dim_tmo;

static int bl_dark_cb(struct timeout *tmo)
{
    (void)tmo;
    IO_CLK_PWM0H = 0;
    return 0;                       /* one shot */
}

void backlight_hw_on(void)
{
    timeout_cancel(&bl_dim_tmo);
    bl_lit = true;
    IO_CLK_PWM0H = bl_duty;
}

void backlight_hw_off(void)
{
    bl_lit = false;
    IO_CLK_PWM0H = bl_duty / 4;
    timeout_register(&bl_dim_tmo, bl_dark_cb, ZVM_BL_DIM_TICKS, 0);
}

void buttonlight_hw_on(void)
{
    pic_command(PIC_BACKLIGHT_ON);
}

void buttonlight_hw_off(void)
{
    pic_command(PIC_BACKLIGHT_OFF);
}

void backlight_hw_brightness(int brightness)
{
    /* On/off only. The PIC's command table has no parameterised command:
     * every entry is a bare single byte, so there is nothing to send a level
     * to. Anything non-zero means "on", so the core's brightness setting does
     * not black out the screen. HAVE_BACKLIGHT_BRIGHTNESS is therefore left
     * disabled in the config. */
    if (brightness < MIN_BRIGHTNESS_SETTING)
        brightness = MIN_BRIGHTNESS_SETTING;
    if (brightness > MAX_BRIGHTNESS_SETTING)
        brightness = MAX_BRIGHTNESS_SETTING;
    bl_duty = (unsigned long)IO_CLK_PWM0C * bl_permille[brightness - 1] / 1000;
    if (bl_lit)
        IO_CLK_PWM0H = bl_duty;
}

void __backlight_dim(bool dim)
{
    /* No hardware fade available -- fall back to a hard on/off. */
    if (dim)
        backlight_hw_off();
    else
        backlight_hw_on();
}
