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

/*
 * This config file is for the Creative Zen Vision:M
 */

#define CONFIG_SDRAM_START 0x00900000

#define CREATIVE_ZVM 1

#define MODEL_NAME   "Creative Zen Vision:M"

/* This makes it part of the Creative Zen Vision family :) */
#define CREATIVE_ZVx 1

/* For Rolo and boot loader */
#define MODEL_NUMBER 26

/* define this if you use an ATA controller */
#define CONFIG_STORAGE STORAGE(0, ATA)

/*define this if the ATA controller and method of USB access support LBA48 */
#define HAVE_LBA48




/* define this if you have a colour LCD */
#define HAVE_LCD_COLOR

/* define this if you have access to the quickscreen */
#define HAVE_QUICKSCREEN

/* define this if you would like tagcache to build on this target */
#define HAVE_TAGCACHE

/* define this if the target has volume keys which can be used in the lists */
//#define HAVE_VOLUME_IN_LIST

/* LCD dimensions */
#define CONFIG_LCD LCD_CREATIVEZVM

/* choose the lcd orientation. both work */
#define CONFIG_ORIENTATION SCREEN_PORTRAIT

#define LCD_WIDTH  320
#define LCD_HEIGHT 240
/* sqrt(320^2 + 240^2) / 2.5 = 160.0 */
#define LCD_DPI 160

#define LCD_DEPTH  16   /* 65k colours */
#define LCD_PIXELFORMAT RGB565 /* rgb565 */

/* Define this if your LCD can be enabled/disabled */
/* Disabled until properly working
#define HAVE_LCD_ENABLE */

#define CONFIG_KEYPAD CREATIVEZVM_PAD
#define HAVE_HEADPHONE_DETECTION
//#define HAVE_TOUCHPAD

/* The touchpad reports discrete scroll events via the PIC. Treating them as a
 * scrollwheel gets list acceleration in apps/action.c and the PLA_SCROLL_*
 * plugin keymaps, instead of stepping one line per event. */
#define HAVE_SCROLLWHEEL
/* lists use the step the strip driver posts (pic-creativezvm.c) */
#define HAVE_WHEEL_ACCELERATION
/* buzzer behind the PIC (piezo-creativezvm.c) */
#define HAVE_HARDWARE_CLICK
#define WHEEL_ACCEL_START 540
#define WHEEL_ACCELERATION 1

/* Define this to enable morse code input */
#define HAVE_MORSE_INPUT




/* define this if you have a real-time clock */
#define CONFIG_RTC RTC_E8564 /* driver: creative-zvm/rtc-creativezvm.c */

/* define this if you have a disk storage, i.e. something
   that needs spinups and can cause skips when shaked */
#define HAVE_DISK_STORAGE

/* Define this for LCD backlight available. on/off via PIC
 * commands 0x17/0x16 (backlight-creativezvm.c), gives the backlight timeout.
 * */
#define HAVE_BACKLIGHT
/* PIC 0x17/0x16 = the KEY backlight, own timeout setting */
#define HAVE_BUTTON_LIGHT

/* brightness = DM320 PWM0 duty (backlight-creativezvm.c) */
#define HAVE_BACKLIGHT_BRIGHTNESS

/* Main LCD backlight brightness range and defaults */
#define MIN_BRIGHTNESS_SETTING          1
#define MAX_BRIGHTNESS_SETTING          10
#define DEFAULT_BRIGHTNESS_SETTING      5  /* = Creative's 50 % (the boot
                                            * level) */
//#define DEFAULT_DIMNESS_SETTING         22 /* OF "most dim" */

/* Define this if you have a software controlled poweroff. Without it Rockbox
 * never powers off on a long press of the power switch. power_off() asks the
 * PIC to shut the player down (PIC command 0x1a). */
#define HAVE_SW_POWEROFF

/* The number of bytes reserved for loadable codecs */
#define CODEC_SIZE 0x100000

/* The number of bytes reserved for loadable plugins */
#define PLUGIN_BUFFER_SIZE 0x100000

/* TEA5761UK FM tuner on the I2C bus. drivers/tuner/tea5760uk.c already detects
 * the TEA5761UK by chip id alongside the TEA5760UK, so no new tuner driver is
 * needed -- only the transport in fmradio-i2c-creativezvm.c. */
#define CONFIG_TUNER TEA5760

/* The tuner's analog output is wired into the TLV320, so FM is an audio input
 * source (port wiki: "TLV320 / Audio <= TEA5761UK"). Required, not optional:
 * radio.c calls audio_set_input_source(AUDIO_SRC_FMRADIO, ...)
 * unconditionally, and AUDIO_SRC_FMRADIO only exists when that source is
 * declared here.
 *
 * Declare the capability, not HAVE_FMRADIO_IN itself: config_caps.h derives
 * HAVE_FMRADIO_IN *and* the HAVE_FMRADIO_IN_() macro that injects the
 * enumerator from this bitmask. Defining HAVE_FMRADIO_IN by hand sets the flag
 * but leaves that macro empty, so the enumerator still never appears.
 *
 * FM only: there is no line-in or mic jack on this player. A single bit also
 * keeps HAVE_MULTI_INPUT_SRC out of the build. This does not imply recording
 * -- ipodnano2g has SRC_CAP_FMRADIO with HAVE_RECORDING absent, same as here.
 * */
#define INPUT_SRC_CAPS SRC_CAP_FMRADIO

/* Define this if you have the TLV320 audio codec -> controlled by the DSP */
#define HAVE_TLV320

#define CONFIG_I2C I2C_DM320

/* TLV320 has no tone controls, so we use the software ones */
#define HAVE_SW_TONE_CONTROLS

/*#define HW_SAMPR_CAPS (SAMPR_CAP_88 | SAMPR_CAP_44 | SAMPR_CAP_22 | \
    SAMPR_CAP_11)*/

#define BATTERY_CAPACITY_DEFAULT 1250 /* default battery capacity */
#define BATTERY_CAPACITY_MIN 500        /* min. capacity selectable */
#define BATTERY_CAPACITY_MAX 2500        /* max. capacity selectable */
#define BATTERY_CAPACITY_INC 100         /* capacity increment */

/* typical current draw for Rockbox's remaining-time estimate (without it
 * battery_time() is -1, shown as "0h -1m"). Estimated from the maker's
 * figures (about 14 h of audio on 1250 mAh, so about 90 mA); the backlight
 * share is a guess. Not calibrated with a full discharge run. */
#define CURRENT_NORMAL     90
#define CURRENT_BACKLIGHT  80


#define CONFIG_BATTERY_MEASURE VOLTAGE_MEASURE

/* Hardware controlled charging with monitoring.
 * enabled. Monitoring = "external power reported by the PIC"
 * (power-creativezvm.c); Rockbox neither controls charging nor measures the
 * battery on this port yet. */
#define CONFIG_CHARGING CHARGING_MONITOR

/* Define this if you have a TI TMS320DM320 */
#define CONFIG_CPU DM320

/* define this if the hardware can be powered off while charging */
#define HAVE_POWEROFF_WHILE_CHARGING

/* The size of the flash ROM */
#define FLASH_SIZE 0x400000

/* Define this to the CPU frequency */
#define CPU_FREQ 16934400

/* Define this if you have ATA power-off control */
#define HAVE_ATA_POWER_OFF

/* Define this if you have adjustable CPU frequency */
/* #define HAVE_ADJUSTABLE_CPU_FREQ */

#define BOOTFILE_EXT "zvm"
#define BOOTFILE "rockbox." BOOTFILE_EXT
#define BOOTDIR "/.rockbox"

#define CONFIG_USBOTG USBOTG_ISP1583
#define HAVE_USBSTACK
//#define HAVE_BOOTLOADER_USB_MODE
#define USB_VENDOR_ID 0x041e
#define USB_PRODUCT_ID 0x4133
#define USB_NUM_ENDPOINTS 7

/*DEBUGGING!*/
/*
#define THREAD_EXTRA_CHECKS 1
#define DEBUG 1
#define debug(msg) printf(msg)
#define BUTTON_DEBUG
*/

/* Define this if a programmable hotkey is mapped */
#define HAVE_HOTKEY

