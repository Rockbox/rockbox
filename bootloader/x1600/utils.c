/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2026 Michael McAllister
 * Copyright (C) 2022 Aidan MacDonald
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This software is distributed on an "AS IS" basis, WITHOUT WARRANTY OF ANY
 * KIND, either express or implied.
 ****************************************************************************/

/* Buttons, confirmation prompts and card presence.
 * Mirrors bootloader/x1000/utils.c. */

#include "x1600bootloader.h"
#include "ingenic/gui-ingenic.h"
#include "core_alloc.h"
#include "kernel.h"
#include "storage.h"
#include "disk.h"
#include "usb.h"
#include "file.h"
#include "rb-loader.h"
#include "lcd.h"
#include "nand-ingenic.h"
#include "sfc-x1600.h"

int get_recovery_button(int timeout)
{
    int btn = get_button(timeout);
    if(btn != SYS_USB_CONNECTED)
        return btn;

    splashf(0, "USB mode\nDisconnect to continue");

    /* Like X1000 usb_mode(): no local file or NAND access after the ACK.
     * A reconnect during input draining needs its own acknowledgement. */
    do {
        if(btn == SYS_USB_CONNECTED)
            usb_acknowledge(SYS_USB_CONNECTED_ACK, usb_connection_seqnum);

        if(is_usb_connected)
            btn = get_button(TIMEOUT_BLOCK);
        else if(button_status() != BUTTON_NONE)
            btn = get_button(HZ/20);
        else
            btn = get_button(TIMEOUT_NOBLOCK);
    } while(is_usb_connected || btn != BUTTON_NONE ||
            button_status() != BUTTON_NONE);

    /* USB remounts before broadcasting disconnect. Rescan here as well in
     * case disconnect beat our ACK and hotplug events were suppressed. */
    mounted = disk_mount_all();
    return SYS_USB_DISCONNECTED;
}

/* Discard held keys and queued presses before showing a new prompt. */
void wait_btn_release(void)
{
    while(button_status() != BUTTON_NONE)
        get_recovery_button(HZ/20);
    while(get_recovery_button(TIMEOUT_NOBLOCK) != BUTTON_NONE);
}

int wait_btn_press(void)
{
    while(1) {
        int btn = get_recovery_button(TIMEOUT_BLOCK);
        if(btn == BL_UP || btn == BL_DOWN ||
           btn == BL_SELECT || btn == BL_QUIT || btn == SYS_USB_DISCONNECTED)
            return btn;
    }
}

/* Returns true if the user confirms.  Used for the two destructive actions. */
bool confirm(const char* what, const char* consequence)
{
    init_lcd();
    while(1) {
        wait_btn_release();
        lcd_clear_display();
        int line = 0;
        lcd_putsf(0, line++, "%s?", what);
        line++;
        lcd_putsf(0, line++, "%s", consequence);
        line++;
        lcd_putsf(0, line++, "%s = yes", BL_SELECT_NAME);
        lcd_putsf(0, line++, "%s = no",  BL_QUIT_NAME);
        lcd_update();

        int btn = wait_btn_press();
        if(btn == BL_SELECT) return true;
        if(btn == BL_QUIT || btn == SYS_USB_DISCONNECTED) return false;
    }
}

/* Check for a card before starting a file operation. */
bool card_available(void)
{
    if(storage_present(IF_MD(0)) && mounted)
       return true;

    init_lcd();
    do {
        wait_btn_release();
        lcd_clear_display();
        lcd_putsf(0, 0, "No SD card detected.");
        lcd_putsf(0, 2, "Recovery reads and writes");
        lcd_putsf(0, 3, "files on the card.");
        lcd_putsf(0, 4, "Insert card and select remount.");
        lcd_putsf(0, 6, "%s to continue", BL_QUIT_NAME);
        lcd_update();
    } while(wait_btn_press() != BL_QUIT);
    return false;
}

/* Load into a buflib allocation. Leave error reporting to the caller,
 * since the display may not be initialized yet. */
int load_rockbox(const char* filename, size_t* sizep)
{
    int handle = core_alloc_maximum(sizep, &buflib_ops_locked);
    if(handle < 0)
        return -2;

    unsigned char* loadbuffer = core_get_data(handle);
    int rc = load_firmware(loadbuffer, filename, *sizep);
    if(rc <= 0) {
        core_free(handle);
        return -3;
    }

    core_shrink(handle, loadbuffer, rc);
    *sizep = rc;
    return handle;
}

static void probe_flash(int log_fd)
{
    static uint8_t buffer[CACHEALIGN_UP(32)] CACHEALIGN_ATTR;

    /* Use parameters from maskrom */
    const uint32_t clock_freq = X1600_EXCLK_FREQ; /* a guess */
    const uint32_t dev_conf = jz_orf(SFC_DEV_CONF,
                                     CE_DL(1), HOLD_DL(1), WP_DL(1),
                                     CPHA(0), CPOL(0),
                                     TSH(0), TSETUP(0), THOLD(0),
                                     STA_TYPE_V(1BYTE), CMD_TYPE_V(8BITS),
                                     SMP_DELAY(0));
    const size_t readid_len = 4;

    /* NOTE: This assumes the NAND driver is inactive. If this is not true,
     * this will seriously mess up the NAND driver. */
    sfc_open();
    sfc_set_dev_conf(dev_conf);
    sfc_set_clock(clock_freq);

    /* Issue reset */
    sfc_exec(NANDCMD_RESET, 0, NULL, 0);
    mdelay(10);

    /* Try various read ID commands (cf. Linux's SPI NAND identify routine) */
    sfc_exec(NANDCMD_READID_OPCODE, 0, buffer, readid_len|SFC_READ);
    fdprintf(log_fd, "readID opcode  = %02x %02x %02x %02x\n",
             buffer[0], buffer[1], buffer[2], buffer[3]);

    sfc_exec(NANDCMD_READID_ADDR, 0, buffer, readid_len|SFC_READ);
    fdprintf(log_fd, "readID address = %02x %02x %02x %02x\n",
             buffer[0], buffer[1], buffer[2], buffer[3]);

    sfc_exec(NANDCMD_READID_DUMMY, 0, buffer, readid_len|SFC_READ);
    fdprintf(log_fd, "readID dummy   = %02x %02x %02x %02x\n",
             buffer[0], buffer[1], buffer[2], buffer[3]);

    /* Try reading Ingenic SFC boot block */
    sfc_exec(NANDCMD_PAGE_READ, 0, NULL, 0);
    mdelay(500);
    sfc_exec(NANDCMD_READ_CACHE_SLOW, 0, buffer, 16|SFC_READ);

    fdprintf(log_fd, "sfc params0  = %02x %02x %02x %02x\n",
             buffer[ 0], buffer[ 1], buffer[ 2], buffer[ 3]);
    fdprintf(log_fd, "sfc params1  = %02x %02x %02x %02x\n",
             buffer[ 4], buffer[ 5], buffer[ 6], buffer[ 7]);
    fdprintf(log_fd, "sfc params2  = %02x %02x %02x %02x\n",
             buffer[ 8], buffer[ 9], buffer[10], buffer[11]);
    fdprintf(log_fd, "sfc params3  = %02x %02x %02x %02x\n",
             buffer[12], buffer[13], buffer[14], buffer[15]);

    sfc_close();
}

void dump_flash_info(void)
{
    if(!card_available()) {
        splashf(3*HZ, "Fail!. No MIcroSD Card detected!");
        return;
    }

    int fd = open("/flash_info.txt", O_WRONLY|O_CREAT|O_TRUNC);
    if(fd < 0) {
        splashf(5*HZ, "Cannot create log file");
        return;
    }

    splashf(0, "Probing flash...");
    probe_flash(fd);

    close(fd);
    splashf(3*HZ, "Dumped flash info\nSee flash_info.txt");
}
