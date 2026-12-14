/*
 * Rockbox virtual platform (RBVP): the configuration shared by the MIPS, ARM
 * and ColdFire QEMU machines. rbvpmips.h, rbvparm.h and rbvpcf.h set the
 * model, then include this file.
 */
#define RBVP

/* CPU */
#define CONFIG_CPU      RBVP_CPU
#define HAVE_SEMAPHORE_OBJECTS
#define CPU_FREQ        200000000

/* Buffers for plugins and codecs; small RAM builds (--ram 2/4/8) use the
   sizes of the real players with that much memory */
#if MEMORYSIZE <= 2
/* As the 2 MiB Sansas (Clip v1, c200v2), whose codec buffer is in IRAM:
 * here it comes out of the 2 MiB, which still leaves room for the core and
 * an audio buffer. Only small plugins fit. */
#define PLUGIN_BUFFER_SIZE  0x14000  /* 80 KiB */
#define CODEC_SIZE          0x48000  /* 288 KiB */
#elif MEMORYSIZE <= 8
#define PLUGIN_BUFFER_SIZE  0x80000  /* 512 KiB */
#define CODEC_SIZE          0x80000  /* 512 KiB */
#else
#define PLUGIN_BUFFER_SIZE  0x200000 /* 2 MiB */
#define CODEC_SIZE          0x100000 /* 1 MiB */
#endif

/* LCD */
#define CONFIG_LCD      LCD_RBVP
/* Fixed per build: tools/configure --lcdwidth --lcdheight --lcdformat, which
 * write these to autoconf.h. QEMU's machine options must match. */
#ifndef LCD_WIDTH
#define LCD_WIDTH       320
#endif
#ifndef LCD_HEIGHT
#define LCD_HEIGHT      240
#endif
#ifndef RBVP_LCD_PIXELFORMAT
#define RBVP_LCD_PIXELFORMAT RGB565
#define RBVP_LCD_DEPTH  16
#endif
#define LCD_PIXELFORMAT RBVP_LCD_PIXELFORMAT
#define LCD_DEPTH       RBVP_LCD_DEPTH
#define LCD_DPI         160
#if LCD_DEPTH >= 16
#define HAVE_LCD_COLOR
#else
/* The colours of a screen dump and the grey library, matching the device. */
#define LCD_DARKCOLOR       0x000000
#define LCD_BRIGHTCOLOR     0xffffff
#define LCD_BL_DARKCOLOR    0x000000
#define LCD_BL_BRIGHTCOLOR  0xffffff
#endif
#define HAVE_LCD_BITMAP

/* Backlight: on or off, the LCD shows black while it is off */
#define HAVE_BACKLIGHT

/* Audio: fixed output through the RBVP audio device */
#define HAVE_RBVP_CODEC
#define HAVE_SW_VOLUME_CONTROL
#define HAVE_SW_TONE_CONTROLS
#define HW_SAMPR_CAPS   SAMPR_CAP_44
#define CONFIG_CODEC    SWCODEC

/* FM radio. Its audio goes to the output directly, so it cannot be recorded. */
/* RTC */
#define CONFIG_RTC      RTC_RBVP

/* a tuner from 4 MB up, as on the iriver E150 */
#if MEMORYSIZE >= 4
#define CONFIG_TUNER    RBVP_TUNER
#define INPUT_SRC_CAPS  SRC_CAP_FMRADIO
#define HAVE_RADIO_RSSI
#define HAVE_RDS_CAP
#define CONFIG_RDS      RDS_CFG_PUSH
#endif

/* Keys */
#define CONFIG_KEYPAD   AGPTEK_ROCKER_PAD
#define HAS_BUTTON_HOLD

/* Storage: linear sectors, exposed through the NAND storage API */
#define CONFIG_STORAGE  STORAGE(0, NAND)
#define CONFIG_NAND     0 /* no flash translation layer */
#define HAVE_FLASH_STORAGE
#define HAVE_FAT16SUPPORT
#define NUM_DRIVES      1

/* Power: the host sets the battery voltage and connects a charger. Power off
 * goes through the system block. */
#define CONFIG_BATTERY_MEASURE VOLTAGE_MEASURE
#define CONFIG_CHARGING CHARGING_MONITOR
#define BATTERY_CAPACITY_DEFAULT 1000
#define BATTERY_CAPACITY_MIN     1000
#define BATTERY_CAPACITY_MAX     1000
#define BATTERY_CAPACITY_INC     0
#define BATTERY_TYPES_COUNT      1
/* Typical draw, so Rockbox can estimate the time left: about 33 hours. */
#define CURRENT_NORMAL           30
#define HAVE_SW_POWEROFF

/* USB: a device controller that QEMU exports over USB/IP. ColdFire has none,
 * because Rockbox's USB stack does no byte-order conversion. */
#ifdef RBVP_COLDFIRE
#define USB_NONE
#else
#define CONFIG_USBOTG   USBOTG_RBVP
#define HAVE_USBSTACK
#define HAVE_USB_POWER
/* pid.codes test PID, for a device that is never sold */
#define USB_VENDOR_ID   0x1209
#define USB_PRODUCT_ID  0x0001
#endif

/* Rockbox capabilities */
#if LCD_DEPTH > 1
#define HAVE_ALBUMART
#define HAVE_BMP_SCALING
#define HAVE_JPEG
#endif
#define HAVE_TAGCACHE
#define HAVE_QUICKSCREEN
#define HAVE_HOTKEY
#define AB_REPEAT_ENABLE
