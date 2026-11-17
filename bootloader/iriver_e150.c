/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2015 by Marcin Bukat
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

/* iriver E150 bootloader. It stands in for WELCOME.BIN in the firmware
 * image BREC loads; BREC calls it before it loads the OF. The keys are
 * checked first (crt0.S), the original WELCOME comes along and runs only
 * before the OF:
 *   - Vol- held: back to BREC, the OF boots as without us (crt0.S)
 *   - Vol+ and Vol- held: back to BREC with an error, it falls back to the
 *     boot ROM's ADFU mode (recovery: atjflash, adfuload) (crt0.S)
 *   - started by the USB cable (cable in, power button not held): USB
 *     storage with both drives, power off when the cable goes
 *   - Vol+ held: Rockbox from the SD card, else from the internal NAND
 * A Rockbox that is not found on the chosen drive is tried on the other one.
 * The OF can not be started from here any more: by then the hardware is set
 * up for Rockbox, it is reached with Vol- at power on. Loaded by adfuload
 * there is no WELCOME, Vol- returns to the caller. */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "config.h"
#include "inttypes.h"
#include "cpu.h"
#include "system.h"
#include "lcd.h"
#include "../kernel-internal.h"
#include "storage.h"
#include "disk.h"
#include "font.h"
#include "backlight.h"
#include "backlight-target.h"
#include "button.h"
#include "power.h"
#include "powermgmt.h"
#include "file.h"
#include "file_internal.h"
#include "usb.h"
#include "core_alloc.h"
#include "common.h"
#include "rb-loader.h"
#include "loader_strerror.h"
#include "multiboot.h"
#include "rbpaths.h"
#include "version.h"
#include "pmu-atj213x.h"

/* the drives, in the CONFIG_STORAGE order of config/irivere150.h */
#define DRIVE_NAND  0
#define DRIVE_SD    1

/* Rockbox is loaded where it is linked; the bootloader runs in the last MiB
 * (boot.lds) */
#define RB_LOAD_ADDR    ((unsigned char *)0xc0000000)
#define RB_MAX_SIZE     ((MEMORYSIZE - 1) * 0x100000)

/* sdlib.c: why the card did not initialise */
extern int sd_init_rc;

static void show_centered(int y, const char *msg)
{
    lcd_putsxy((LCD_WIDTH - SYSFONT_WIDTH * strlen(msg)) / 2, y, msg);
}

/* the message and, on USB power, what the charger does with the battery
 * (the PMU charges on its own, atj213x_charge_on_usb_power()). The PMU
 * reports charging only a few seconds after the charger is switched on,
 * meanwhile the battery voltage tells nothing: the battery line starts
 * with the first report, it is full once charging ended. */
static void show_status(const char *msg)
{
    static bool charging_seen;

    reset_screen();
    show_centered((LCD_HEIGHT - SYSFONT_HEIGHT) / 2 - SYSFONT_HEIGHT, msg);

    bool charging = charging_state();
    if (charging)
    {
        charging_seen = true;
    }
    if (charging_seen)
    {
        char bat[32];
        int mv = _battery_voltage();
        snprintf(bat, sizeof(bat), "%s  %d.%02d V",
                 charging ? "Charging" : "Battery full",
                 mv / 1000, (mv % 1000) / 10);
        show_centered((LCD_HEIGHT - SYSFONT_HEIGHT) / 2 + SYSFONT_HEIGHT, bat);
    }
    lcd_update();
}

/* the first mounted volume of a drive, -1 if it has none (an unmounted
 * volume belongs to drive -1) */
static int drive_volume(int drive)
{
    for (int volume = 0; volume < NUM_VOLUMES; volume++)
    {
        if (volume_drive(volume) == drive)
        {
            return volume;
        }
    }
    return -1;
}

/* host writes are flushed, interrupts and the hardware the next code sets up
 * itself are off */
static void prepare_start(void)
{
    storage_flush();
    disable_irq();
    commit_discard_idcache();
}

/* Started by the cable: wait for the host, export the drives, power off
 * when the cable goes. The power button leaves to the normal boot (a
 * charger never enumerates). */
static void usb_mode(void)
{
    usb_init();
    usb_start_monitoring();

    while (1)
    {
        show_status("Waiting for USB");
        int button = button_get_w_tmo(HZ/2);
        if (button == SYS_USB_CONNECTED)
        {
            break;
        }
        if (button == BUTTON_POWER || usb_detect() != USB_INSERTED)
        {
            return;
        }
    }

    usb_acknowledge(SYS_USB_CONNECTED_ACK, button_get_data());
    do
    {
        show_status("Bootloader USB mode");
    } while (button_get_w_tmo(HZ/2) != SYS_USB_DISCONNECTED);

    reset_screen();
    show_centered((LCD_HEIGHT - SYSFONT_HEIGHT) / 2, "USB disconnected");
    lcd_update();
    storage_flush();
    sleep(HZ);
    power_off();
}

/* returns only if Rockbox is not on this drive */
static int boot_rockbox(int drive)
{
    char path[MAX_PATH];
    int volume = drive_volume(drive);
    if (volume < 0)
    {
        return EFILE_NOT_FOUND;
    }

    snprintf(path, sizeof(path), "/<%d>" BOOTDIR "/" BOOTFILE, volume);
    printf("Loading %s", path);
    int rc = load_firmware(RB_LOAD_ADDR, path, RB_MAX_SIZE);
    if (rc <= EFILE_EMPTY)
    {
        printf("%s", loader_strerror(rc));
        return rc;
    }

    /* Rockbox takes its files from the volume it came from */
    write_bootdata(RB_LOAD_ADDR, rc, volume);
    printf("Starting Rockbox...");
    prepare_start();

    /* as adfuload starts it: from the uncached alias, crt0 relocates */
    void (*entry)(void) = (void *)(((uintptr_t)RB_LOAD_ADDR & 0x1fffffff) |
                                   0xa0000000);
    entry();
    return 0;
}

void main(void)
{
    system_init();
    /* holds the battery power, before anything else */
    power_init();
    kernel_init();
    core_allocator_init();
    lcd_init();
    font_init();
    lcd_setfont(FONT_SYSFIXED);
    button_init();
    backlight_hw_init();
    enable_irq();

    /* sampled before anything slow: the power button is still held when the
     * player was switched on by it */
    int buttons = button_read_device();
    /* the cable is only told after the USB block is set up, and not always
     * at the first read after its reset: a single read missed it now and
     * then and booted with the cable in */
    usb_init_device();
    bool usb_power = false;
    long usb_tmo = current_tick + HZ/5;
    do
    {
        if (usb_detect() == USB_INSERTED)
        {
            usb_power = true;
            break;
        }
    } while (TIME_BEFORE(current_tick, usb_tmo));
    bool usb_power_on = usb_power && !(buttons & BUTTON_POWER);

    /* the PMU charges by itself once enabled; Rockbox and the OF take it
     * over */
    atj213x_charge_on_usb_power(usb_power);

    reset_screen();
    printf("Rockbox boot loader");
    printf("Version: %s", rbversion);

    /* a failure leaves the drives found so far, USB mode can still help */
    int rc = storage_init();
    if (rc)
    {
        verbose = true;
        printf("Storage init: %d", rc);
    }
    if (sd_init_rc)
    {
        printf("SD card: none (%d)", sd_init_rc);
    }
    filesystem_init();
    if (disk_mount_all() <= 0)
    {
        verbose = true;
        printf("No partition found");
    }

    if (usb_power_on)
    {
        usb_mode();
        reset_screen();
    }

    int first = (buttons & BUTTON_VOLUP) ? DRIVE_SD : DRIVE_NAND;
    boot_rockbox(first);
    boot_rockbox(first == DRIVE_SD ? DRIVE_NAND : DRIVE_SD);

    verbose = true;
    printf("No Rockbox found");
    printf("Hold Vol- at power on for the OF");
    lcd_update();
    sleep(5*HZ);
    power_off();
}
