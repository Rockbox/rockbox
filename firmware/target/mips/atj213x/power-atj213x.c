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
 
#include "kernel.h"
#include "panic.h"
#include "power.h"
#include "usb_core.h"
#include "regs/regs-pmu.h"
#include "regs/regs-udc.h"

/* OTGSTATUS bit 2: VBUS, a charger without data lines too */
#define OTGSTATUS_VBUS  0x04

unsigned int power_input_status(void)
{
    /* VBUS as the USB block sees it, as the OF's charger driver takes it
     * at start (CHARGE.DRV usb_init). The PMU's DC5V bit (PMU_LRADC) is not
     * fresh at power on: it read 1 without a cable until a cable came and
     * went. The UDC clocks stay on from usb_init_device(). */
    return (UDC_OTGSTATUS & OTGSTATUS_VBUS) ? POWER_INPUT_MAIN_CHARGER : POWER_INPUT_NONE;
}

