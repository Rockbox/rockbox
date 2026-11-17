/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2017 by Marcin Bukat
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
#include "string.h"
#include "usb.h"
#include "usb_drv.h"
#include "usb_core.h"
#include "system.h"
#include "system-target.h"

#include "cmu-atj213x.h"
#include "regs/regs-cmu.h"
#include "regs/regs-udc.h"

int usb_status = USB_EXTRACTED;

/* OTGSTATUS bits 6 and 2: cable connected, as the boot ROM checks it */
#define OTGSTATUS_CONNECTED 0x44

int usb_detect(void)
{
    if((UDC_OTGSTATUS & OTGSTATUS_CONNECTED) == OTGSTATUS_CONNECTED)
    {
        return USB_INSERTED;
    }
    else
    {
        return USB_EXTRACTED;
    }
}

/* The USB block reset and set up for use as the OF's OTG driver does
 * (AOTG_UOC.DRV, enable): clocks, block and UDC reset, off the bus, all
 * pending interrupts cleared. Booted through BREC straight into Rockbox
 * nobody did before (no boot ROM ADFU). Not the OF's disable sequence
 * (PHY 0xe7 = 3, USBCLKGATE = 4, USBEIRQ = 9), which WELCOME and CHARGE.DRV
 * run before they switch the block off: with that, a cable that was in at
 * reset froze OTGSTATUS, neither the unplug nor the next plug showed. */
/* the second byte of the USBEIRQ word, write 1 to clear as the OF does */
#define UDC_USBEIRQ1    (*(volatile uint8_t *)0xb00e0401)

static void usb_block_init(void)
{
    CMU_DEVCLKEN |= (1u << 27);
    CMU_DEVRST &= ~BM_CMU_DEVRST_USB;
    CMU_DEVRST |= BM_CMU_DEVRST_USB;
    UDC_USBERST = 1;
    for(int i = 0; i < 100000 && UDC_USBERST != 0; i++)
    {
    }
    UDC_USBCS |= BM_UDC_USBCS_SOFT_CONNECT;
    UDC_USBIRQ = 0xff;
    UDC_OTGIRQ = 0xff;
    UDC_USBEIRQ = UDC_USBEIRQ;
    UDC_USBEIRQ1 = UDC_USBEIRQ1;
}

void usb_init_device(void)
{
    /* the UDC clocks stay on, usb_detect() reads the core */
    CMU_BUSCLK |= BM_CMU_BUSCLK_USBE;
    atj213x_clk_enable(BP_CMU_DEVCLKEN_USBC);
    usb_block_init();
    usb_drv_startup();
}

void usb_attach(void)
{
    usb_enable(true);
}

void usb_drv_connect(void);     /* usb-drv-atj213x.c */

void usb_enable(bool on)
{
    if(on)
    {
        usb_core_init();
        /* attach only once the core is fully set up */
        usb_drv_connect();
    }
    else
    {
        usb_core_exit();
    }
}
