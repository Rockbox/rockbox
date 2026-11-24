/***************************************************************************
 * Zen Vision:M hardware key click.
 *
 * The click audible without earphones comes from a buzzer driven by the PIC.
 * PIC byte 0x1F queues one click, which the PIC plays as four short pulses.
 * The original firmware sends it for touch-strip events when its click
 * setting is on. Rockbox calls piezo_button_beep() from the UI thread for
 * key and scroll events when "hardware keyclick" is enabled, so the I2C
 * write here never runs in interrupt context.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 ****************************************************************************/
#include "config.h"
#include "system.h"
#include "piezo.h"

void pic_send_byte(unsigned char cmd);   /* pic-creativezvm.c */

void piezo_init(void)
{
}

void piezo_button_beep(bool beep, bool force)
{
    (void)beep; (void)force;
    pic_send_byte(0x1F);
}
