/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Physical interface driver for the FM tuner on the Creative Zen Vision:M.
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

/*
 * The Zen Vision:M carries a TEA5761UK on the DM320's I2C bus, alongside the
 * PIC (0x07), the TLV320 codec (0x1A) and the RTC (0x51).
 *
 * No adaptation of the tuner driver was needed: firmware/drivers/tuner/
 * tea5760uk.c already detects and supports the TEA5761UK by chip id
 * (manid 0x402B / chipid 0x5761) in addition to the TEA5760UK. Creative used
 * this tuner family across their range -- Zen, Zen Mozaic and Zen X-Fi all
 * already set CONFIG_TUNER TEA5760.
 *
 * All this file provides is the physical transport the driver expects.
 *
 * Addressing: the tuner driver passes I2C_ADR as an 8-bit address (0x20),
 * while i2c-dm320.c takes 7-bit addresses -- compare tlv320.c, which uses
 * 0x1A for CREATIVE_ZVx and matches the port wiki's 7-bit I2C map. Hence the
 * >> 1, which yields 0x10, the TEA5761UK's documented 7-bit address.
 *
 * NOTE: the port wiki lists the tuner at "0x24?", flagged unverified. That
 * does not correspond to this part's documented address under either
 * convention, and 0x20 is what the other Creative players use, so the wiki
 * value is treated as the guess it is labelled as. If the tuner is not
 * detected on hardware, this is the first thing to re-check -- tea5760_init()
 * fails safe, leaving tuner_present false and the radio simply absent rather
 * than misbehaving.
 */

#include "config.h"
#include "system.h"
#include "fmradio_i2c.h"
#include "i2c-dm320.h"

int fmradio_i2c_write(unsigned char address, const unsigned char* buf,
                      int count)
{
    return i2c_write(address >> 1, buf, count);
}

int fmradio_i2c_read(unsigned char address, unsigned char* buf, int count)
{
    return i2c_read(address >> 1, buf, count);
}
