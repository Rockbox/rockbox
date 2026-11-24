/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2008 by Maurus Cuelenaere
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
#include "kernel.h"
#include "usb.h"
#include "usb_drv.h"
#include "usb_core.h"
#include "isp1583.h"

#define printf

bool usb_drv_connected(void)
{
    return button_usb_connected();
}

int usb_detect(void)
{
    if(usb_drv_connected())
        return USB_INSERTED;
    else
        return USB_EXTRACTED;
}

void usb_init_device(void)
{
    /* GIO7 is the ISP1583's interrupt line. It is not armed here: the
     * controller is only set up in usb_drv_init() (isp1583.c), and arming the
     * interrupt before that hangs the player, so it is armed there, after the
     * controller reset.
 */
    return;
}

void usb_enable(bool on)
{
    if(on)
        usb_core_init();
    else
         usb_core_exit();
}

void usb_attach(void)
{
    usb_enable(true);
}

/* service every pending ISP event. Called from GIO7 and also from a tick task
 * every 10 ms, because the ISP's INT is level/active-low while GIO7 only sees
 * edges (INT already low when armed would give no interrupt at all). */

static void zvm_usb_service(void)
{
    unsigned int n = 0;
    unsigned long ints;
    while ((ints = ISP1583_GEN_INT_READ & ISP1583_INIT_INTEN_READ) && n < 32)
    {
        usb_drv_int();
        n++;
    }
}

static void zvm_usb_tick(void)
{
    if (ISP1583_GEN_INT_READ & ISP1583_INIT_INTEN_READ)
    {
        zvm_usb_service();
    }
}

void zvm_usb_poll_start(void)
{
    tick_add_task(zvm_usb_tick);
    zvm_usb_service();          /* anything already pending */
}

void zvm_usb_poll_stop(void)
{
    tick_remove_task(zvm_usb_tick);
}

void IRAM_ATTR GIO7(void)
{
#ifndef BOOTLOADER
    zvm_usb_service();
    IO_INTC_IRQ1 = INTR_IRQ1_EXT7;
    return;
#endif
#ifdef DEBUG
    //printf("GIO7 interrupt... [%d]", current_tick);
#endif
#ifndef BOOTLOADER   /* the bootloader build has no USB driver to call */
    usb_drv_int();
#endif
    IO_INTC_IRQ1 = INTR_IRQ1_EXT7;
}
