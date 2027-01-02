/*
 * This config file is for the RockBox as application on the Miyoo Mini series handhelds.
 */

/* We don't run on hardware directly */
#ifndef SIMULATOR
#define CONFIG_PLATFORM (PLATFORM_HOSTED)
#define PIVOT_ROOT "/mnt/SDCARD/"
#endif

#define HAVE_FPU

/* For Rolo and boot loader */
#define MODEL_NUMBER 130

#define MODEL_NAME   "Miyoo Mini"

#ifndef SIMULATOR
#define USB_NONE
#endif

/* define this if you have a colour LCD */
#define HAVE_LCD_COLOR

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
#define LCD_WIDTH  640
#define LCD_HEIGHT 480
#define LCD_DEPTH  32
#define LCD_PIXELFORMAT XRGB8888

/* LCD is installed upside down */
#define HAVE_LCD_FLIP_NO_INPUT

/* define this to indicate your device's keypad */
#define HAVE_BUTTON_DATA
#define HAVE_VOLUME_IN_LIST

/* define this if you have a real-time clock */
#define CONFIG_RTC RTC_HOSTED

/* The number of bytes reserved for loadable codecs */
#define CODEC_SIZE 0x400000

/* The number of bytes reserved for loadable plugins */
#define PLUGIN_BUFFER_SIZE 0x600000

#define AB_REPEAT_ENABLE

/* Battery stuff */
/* TODO: Check if voltage is possible on the MMv1-v4 */
#define CONFIG_BATTERY_MEASURE PERCENTAGE_MEASURE
#define CONFIG_CHARGING CHARGING_SIMPLE
#define HAVE_POWEROFF_WHILE_CHARGING
#define HAVE_SW_POWEROFF

/* TODO: Check other models */
#define BATTERY_CAPACITY_DEFAULT 3000 /* default battery capacity */
#define BATTERY_CAPACITY_MIN 3000  /* min. capacity selectable */
#define BATTERY_CAPACITY_MAX 3000 /* max. capacity selectable */
#define BATTERY_CAPACITY_INC 0   /* capacity increment */

/* Define this for LCD backlight available */
#define HAVE_BACKLIGHT
#define HAVE_BACKLIGHT_BRIGHTNESS
#define CONFIG_BACKLIGHT_FADING BACKLIGHT_FADING_SW_SETTING

/* Main LCD backlight brightness range and defaults */
#define MIN_BRIGHTNESS_SETTING      0
#define MAX_BRIGHTNESS_SETTING      10
#define BRIGHTNESS_STEP             1
#define DEFAULT_BRIGHTNESS_SETTING  5

#define CONFIG_KEYPAD MIYOO_MINI_PAD

/* GPIO and PWM */
#define GPIO_PATH "/sys/class/gpio"
#define PWM_PATH "/sys/class/pwm/pwmchip0"

/* Use SDL audio/pcm in a SDL app build */
#define HAVE_SDL
#define HAVE_SDL_AUDIO
#define HAVE_SW_TONE_CONTROLS

#define CONFIG_LCD LCD_SDL

/* Define this if a programmable hotkey is mapped */
#define HAVE_HOTKEY

/* No special storage */
#define CONFIG_STORAGE STORAGE(0, HOSTFS)
#define HAVE_STORAGE_FLUSH