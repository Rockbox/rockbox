/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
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
#include "i2c-atj213x.h"
#if CONFIG_TUNER
#include "fmradio_i2c.h"
#endif

/* The FM tuner is the only device on the bus: controller instance 0 */
#define E150_I2C_IFACE 0

void i2c_init(void)
{
    atj213x_i2c_init(E150_I2C_IFACE);
    /* about 230kHz at PCLK 11.25MHz, the OF runs at 350kHz */
    atj213x_i2c_set_speed(E150_I2C_IFACE, 300000);
}

#if CONFIG_TUNER
void fmradio_i2c_init(void)
{
}

int fmradio_i2c_write(unsigned char address, const unsigned char* buf,
                      int count)
{
    return atj213x_i2c_write(E150_I2C_IFACE, address, -1, count,
                             (unsigned char *)buf);
}

int fmradio_i2c_read(unsigned char address, unsigned char* buf, int count)
{
    return atj213x_i2c_read(E150_I2C_IFACE, address, -1, count, buf);
}
#endif /* CONFIG_TUNER */
