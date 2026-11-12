/***************************************************************************
*             __________               __   ___.
*   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
*   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
*   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
*   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
*                     \/            \/     \/    \/            \/
*
* Copyright (C) 2014 Michael Sparmann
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
#include <inttypes.h>

#include "config.h"
#include "usb.h"
#include "usb_drv.h"
#ifdef HAVE_USBSTACK
#include "usb_core.h"
#endif

#include "s5l87xx.h"
#include "clocking-s5l8702.h"
#include "usb-designware.h"

#if defined(HAVE_USB_CHARGER_DETECTION) && defined(IPOD_NANO4G)
#include "pmu-target.h"
#include "usb-s5l8702.h"

static bool usb_clocks_on;
static unsigned int usb_attach_generation;
static int charger_ma;
/* HPRT bits 11:10 before and after the last settling delay */
static int charger_line_before = -1, charger_line_after;

/* Invalidated immediately on cable edges, before the USB thread handles them. */
static void usb_charger_cable_changed(void)
{
    usb_attach_generation++;
    charger_ma = 0;
}

void usb_dw_target_detect_charger(void)
{
    unsigned int generation = usb_attach_generation;
    unsigned char status, sysctrl;
    uint32_t before, hprt;
    bool valid = false;
    int flags;

    charger_ma = 0;
    if (!usb_clocks_on || usb_detect() != USB_INSERTED)
        return;

    before = DWC_HPRT;
    /* Apple's firmware samples the data lines after a 100 ms settling interval. The
     * controller remains soft-disconnected, without its device pull-up. */
    sleep(MAX(1, HZ / 10));
    hprt = DWC_HPRT;
    charger_line_before = (before >> 10) & 3;
    charger_line_after = (hprt >> 10) & 3;

    if (pmu_read_multiple(D1759_REG_STATUSA, 1, &status) == 0 &&
        pmu_read_multiple(D1759_REG_SYSCTRL, 1, &sysctrl) == 0)
    {
        /* Apple's firmware uses input-OK (STATUSA bit 6) while input is suspended,
         * otherwise VBUS (bit 3). Do not promote on a failed PMU read. */
        valid = (status & ((sysctrl & 8) ? 0x40 : 0x08)) &&
                (OPHYSTAT & 0x20) && (DWC_DCTL & SDIS);
    }

    flags = disable_irq_save();
    if (generation != usb_attach_generation || usb_detect() != USB_INSERTED)
        valid = false;
    if (valid && ((hprt >> 10) & 3) == 3)
        charger_ma = 500;
    restore_irq(flags);
}

int usb_drv_charger_current(void)
{
    return usb_clocks_on && usb_detect() == USB_INSERTED ? charger_ma : 0;
}

bool usb_s5l_charger_lines(int *before, int *after)
{
    *before = charger_line_before;
    *after = charger_line_after;
    return charger_line_before >= 0;
}
#endif

const struct usb_dw_config usb_dw_config =
{
    .phytype = DWC_PHYTYPE_UTMI_16,

    /* Available FIFO memory: 0x820 words */
    .rx_fifosz   = 0x360,
    .nptx_fifosz = 0x40,   /* 1 dedicated FIFO for IN0 */
    .ptx_fifosz  = 0x180,  /* 3 dedicated FIFOs for IN1,IN3,IN5 */

#ifdef USB_DW_ARCH_SLAVE
    .disable_double_buffering = false,
#else
    .ahb_burst_len = HBSTLEN_INCR8,
    .ahb_threshold = 8,
#endif
};

void usb_dw_target_enable_clocks()
{
    clockgate_enable(CLOCKGATE_USBOTG, true);
    clockgate_enable(CLOCKGATE_USBPHY, true);

#if (CONFIG_CPU == S5L8720)
    /* S5L8720 BootROM DFU PHY bring-up at 0x20009ec8. */
    OPHYPWR = 0;
    udelay(10);
    ORSTCON = 1;
    udelay(10);
    ORSTCON = 0;
    udelay(10);
    OPHYUNK1 = 6;
    OPHYCLK = (*(REG32_PTR_T)0x3d100008 & 1) ? 1 : 0;
    udelay(400);
    for (int i = 0; i < 10000 && !(OPHYSTAT & 0x20); i++)
        udelay(10);
#else
    OPHYPWR = 0;  /* PHY: Power up */
    udelay(10);
    OPHYUNK1 = 1;
    OPHYUNK2 = 0xe3f;
    ORSTCON = 1;  /* PHY: Assert Software Reset */
    udelay(10);
    ORSTCON = 0;  /* PHY: Deassert Software Reset */
    udelay(10);
    OPHYUNK3 = 0x600;
    OPHYCLK = USB_DW_CLOCK;
    udelay(400);
#endif
#ifdef HAVE_USB_CHARGER_DETECTION
    usb_clocks_on = true;
#endif
}

void usb_dw_target_disable_clocks()
{
#ifdef HAVE_USB_CHARGER_DETECTION
    usb_clocks_on = false;
    charger_ma = 0;
#endif
#if (CONFIG_CPU == S5L8702)
    OPHYPWR = 0xf;  /* PHY: Power down */
    udelay(10);
    ORSTCON = 7;  /* PHY: Assert Software Reset */
    udelay(10);
#elif (CONFIG_CPU == S5L8720)
    /* S5L8720 BootROM shutdown at 0x20009e98. */
    OPHYPWR = 0xff;  /* PHY: Power down */
    udelay(10);
    ORSTCON = 0xff;  /* PHY: Assert Software Reset */
    udelay(10);
    OPHYUNK1 = 4;
#endif

    clockgate_enable(CLOCKGATE_USBOTG, false);
    clockgate_enable(CLOCKGATE_USBPHY, false);
}

void usb_dw_target_enable_irq()
{
    VICINTENABLE(IRQ_USB_FUNC >> 5) = 1 << (IRQ_USB_FUNC & 0x1f);
}

void usb_dw_target_disable_irq()
{
    VICINTENCLEAR(IRQ_USB_FUNC >> 5) = 1 << (IRQ_USB_FUNC & 0x1f);
}

void usb_dw_target_clear_irq()
{
}

/* RB API */
static int usb_status = USB_EXTRACTED;

void usb_enable(bool on)
{
#ifdef HAVE_USBSTACK
    if (on) usb_core_init();
    else usb_core_exit();
#else
    (void)on;
#endif
}

int usb_detect(void)
{
    return usb_status;
}

void usb_insert_int(void)
{
    usb_status = USB_INSERTED;
#ifdef HAVE_USB_CHARGER_DETECTION
    usb_charger_cable_changed();
#endif
#ifdef USB_STATUS_BY_EVENT
    usb_status_event(USB_INSERTED);
#endif
}

void usb_remove_int(void)
{
    usb_status = USB_EXTRACTED;
#ifdef HAVE_USB_CHARGER_DETECTION
    usb_charger_cable_changed();
#endif
#ifdef USB_STATUS_BY_EVENT
    usb_status_event(USB_EXTRACTED);
#endif
}

void usb_init_device(void)
{
    /* Power up the core clocks to allow writing
       to some registers needed to power it down */
    usb_dw_target_disable_irq();
    usb_dw_target_enable_clocks();

    usb_drv_exit();
}
