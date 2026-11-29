/*
 * This config file is for the N3DS hosted application
 */

/* We don't run on hardware directly */
#define CONFIG_PLATFORM (PLATFORM_HOSTED|PLATFORM_GAME_CONSOLE)
#define HAVE_FPU

/* For Rolo and boot loader */
#define MODEL_NUMBER  122
#define MODEL_NAME    "N3DS"

#define USB_NONE

#define CONFIG_CPU    N10480H

#define CPU_FREQ      268000000

/* Define this if you have adjustable CPU frequency */
/* #define HAVE_ADJUSTABLE_CPU_FREQ */

/* define this if you have a colour LCD */
#define HAVE_LCD_COLOR

/* Define this if the LCD can shut down */
#define HAVE_LCD_SHUTDOWN

/* define this if you want album art for this target */
#define HAVE_ALBUMART

/* define this to enable bitmap scaling */
#define HAVE_BMP_SCALING

/* define this to enable JPEG decoding */
#define HAVE_JPEG

/* define this if you have access to the quickscreen */
#define HAVE_QUICKSCREEN

/* define this if you would like tagcache to build on this target */
#define HAVE_TAGCACHE

/* LCD dimensions */
#define LCD_WIDTH  320
#define LCD_HEIGHT 240

#define LCD_DEPTH  16
#define LCD_PIXELFORMAT RGB565

#define LCD_OPTIMIZED_UPDATE
#define LCD_OPTIMIZED_UPDATE_RECT
#define LCD_OPTIMIZED_BLIT_YUV

/* define this to indicate your device's keypad */
#define HAVE_TOUCHSCREEN
#define HAVE_BUTTON_DATA

/* define this if you have a real-time clock */
#define CONFIG_RTC APPLICATION

/* Power management */
#define CONFIG_BATTERY_MEASURE PERCENTAGE_MEASURE
#define CONFIG_CHARGING        CHARGING_MONITOR
#define HAVE_POWEROFF_WHILE_CHARGING
#define HAVE_SW_POWEROFF

/* The number of bytes reserved for loadable codecs */
#define CODEC_SIZE 0x80000

/* The number of bytes reserved for loadable plugins */
#define PLUGIN_BUFFER_SIZE 0x80000

#define AB_REPEAT_ENABLE


/* #define HAVE_SCROLLWHEEL */
#define CONFIG_KEYPAD N3DS_PAD

#define HAVE_3DS_AUDIO
#define HAVE_TEAKLITE_CODEC
#define HAVE_HEADPHONE_DETECTION
#define HAVE_SW_TONE_CONTROLS
/* #define HAVE_SW_VOLUME_CONTROL */

/* The volume slider sets the hardware volume directly; the port reports
 * changes with SYS_VOLUME_CHANGED (button-3ds.c) */
#define PLATFORM_HAS_VOLUME_CHANGE
/* #define PCM_SW_VOLUME_UNBUFFERED */
/* #define PCM_SW_VOLUME_FRACBITS  (16) */

/* Let the console dsp do resampling by hardware */
#define HW_SAMPR_CAPS      SAMPR_CAP_ALL_48

#define HAVE_RECORDING

#define AUDIOHW_CAPS       MIC_GAIN_CAP

#define REC_SAMPR_CAPS     (SAMPR_CAP_32 | SAMPR_CAP_16 | SAMPR_CAP_11 | SAMPR_CAP_8)
#define REC_FREQ_DEFAULT   REC_FREQ_32
#define REC_SAMPR_DEFAULT  SAMPR_32

/* #define CONFIG_SAMPR_TYPES */

/* Default recording levels */
#define DEFAULT_REC_MIC_GAIN    23
#define DEFAULT_REC_LEFT_GAIN   23
#define DEFAULT_REC_RIGHT_GAIN  23

/* Define bitmask of input sources - recordable bitmask can be defined
   explicitly if different */
#define INPUT_SRC_CAPS 		SRC_CAP_MIC


/* Define this for LCD backlight available */
#define HAVE_BACKLIGHT
#define HAVE_BACKLIGHT_BRIGHTNESS

/* Main LCD backlight brightness range and defaults */
#define MIN_BRIGHTNESS_SETTING      16
#define MAX_BRIGHTNESS_SETTING      142
#define BRIGHTNESS_STEP             5
#define DEFAULT_BRIGHTNESS_SETTING  28
#define CONFIG_BACKLIGHT_FADING     BACKLIGHT_FADING_SW_SETTING

#define CONFIG_LCD LCD_COWOND2

/* Define this if a programmable hotkey is mapped */
#define HAVE_HOTKEY

/* No special storage */
#define CONFIG_STORAGE STORAGE(0, HOSTFS)
#define HAVE_STORAGE_FLUSH
