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
* Creative Zen Vision:M interrupt based PIC driver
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

#include <stdio.h>
#include "config.h"
#include "system.h"
#include "kernel.h"
#include "button-target.h"
#include "button.h"
#include "backlight.h"
#include "powermgmt.h"
#include "i2c-dm320.h"
#include "logf.h"

#ifdef BUTTON_DEBUG
#include "lcd-target.h"
#include "lcd.h"
#include "font.h"
#endif

#ifndef ZEN_VISION
/* Creative Zen Vision:M */
/* Seen on real hardware (firmware 1.41.01): a PIC event
 * is 4 bytes: msg[0] = type (00 press, 01 release/held, 03 seen while the
 * touchpad is touched), msg[1] = (id << 4) | 0xF, msg[2..3] = FF FF. Codes
 * below are le2short(msg). The four marked OBSERVED replace the 2008 values
 * (BACK 0xDF00, CUSTOM 0xC700, PLAY 0x9700, MENU 0xCF00), which never
 * matched anything on this player. Position seen: BACK bottom-left, PLAY
 * top-right, MENU bottom-right, 0x5F00 middle-left (CUSTOM is a provisional
 * name). Everything else in this table is still the unverified 2008 value. */
#define BTN_LEFT                        0xAF00
#define BTN_RIGHT                       0xA700
/* Back to the 2008 values. The "OBSERVED" codes tried here earlier
 * (bf, 5f, 2f, 9f) were one-bit-slipped reads of df, af, 97, cf
 * (see GIO0). This table is now only reached by the legacy
 * decode after GIO0's early return, i.e. it is reference, not live code. */
#define BTN_BACK                        0xDF00
#define BTN_CUSTOM                      0xC700
#define BTN_PLAY                        0x9700
#define BTN_POWER                       0x8700
#define BTN_MENU                        0xCF00
#define BTN_HOLD                        0xCF07
#define BTN_UNHOLD                      0xD707

#define BTN_REL                         1

#define BTN_TOUCHPAD_PRESS              0x8F00
#define BTN_TOUCHPAD_SCROLL_DOWN        0x0F03
#define BTN_TOUCHPAD_CORNER_DOWN        0xD700
#define BTN_TOUCHPAD_CORNER_UP          0x9F00
#define BTN_TOUCHPAD_SCROLL_UP          0x0F04

#define HEADPHONE_PLUGIN_A              0x5707
#define HEADPHONE_PLUGIN_B              0x5F07
#define HEADPHONE_UNPLUG_A              0x3707
#define HEADPHONE_UNPLUG_B              0x3F07

#define DOCK_INSERT                     0x6707
#define DOCK_UNPLUG                     0xDF06
#define DOCK_USB_INSERT                 0x2F06
#define DOCK_USB_UNPLUG                 0x3F06
#define DOCK_POWER_INSERT               0x1707
#define DOCK_POWER_UNPLUG               0x1F07

#else
/* Creative Zen Vision */
#define BTN_LEFT                        0xCF00
#define BTN_RIGHT                       0xEF00
#define BTN_BACK                        0xBF00
#define BTN_CUSTOM                      0x0
#define BTN_PLAY                        0x2F00
#define BTN_POWER                       0x0F00
#define BTN_MENU                        0x9F00
#define BTN_HOLD                        0x9F06
#define BTN_UNHOLD                      0xAF06


/* Other values

First number is just pressing it, second is when you release it or keep it
pressed a bit longer

On/Off    = 0F00 && 0F01
Hold      = 9F06 && AF06
Volume Up = 6F00 && 6F01
Vol Down  = 7F00 && 7F01
Up        = DF00 && DF01
Right     = EF00 && EF01
Down      = FF00 && FF01
Left      = CF00 && CF01
Back      = BF00 && BF01
Menu      = 9F00 && Etcetera
Ok        = 1F00
Play      = 2F00
Next      = 4F00
Prev      = 5F00

USB       = 2F06
USB ouot  = 3F06
Headphones= AF06
Hdphns out= BF06
Charger   = 4F06 -> 9F05
Chgrout   = 5F06 -> 8F05
AV in     = 8F06
AV out    = 9F06 */

#define BTN_REL                         1

#define BTN_TOUCHPAD_PRESS              0x1F00
#define BTN_TOUCHPAD_LONG_PRESS         0x1F01
#define BTN_TOUCHPAD_CORNER_DOWN        0xFF00
#define BTN_TOUCHPAD_SCROLL_DOWN        0xFF01
#define BTN_TOUCHPAD_CORNER_UP          0xDF00
#define BTN_TOUCHPAD_SCROLL_UP          0xDF01

#define HEADPHONE_PLUGIN_A              0xAF06
#define HEADPHONE_PLUGIN_B              0x00AF06 //Dummy Value
#define HEADPHONE_UNPLUG_A              0x00BF06 //Dummy Value 
#define HEADPHONE_UNPLUG_B              0x00BF061 //Dummy Value 

#define DOCK_INSERT                     0x00003 //Dummy Value
#define DOCK_UNPLUG                     0x00002 //Dummy Value
#define DOCK_USB_INSERT                 0x2F06
#define DOCK_USB_UNPLUG                 0x3F06
#define DOCK_POWER_INSERT               0x4F06
#define DOCK_POWER_UNPLUG               0x5F06
#define DOCK_AV_INSERT                  0x8F06
#define DOCK_AV_UNPLUG                  0x9F06
#endif

#define PIC_ADR                         0x07

#define MASK_TV_OUT(x)                  ((x >> 14) & 1)
#define MASK_xx1(x)                     ((x >> 9) & 3)
#define MASK_xx2(x)                     ((x >> 4) & 1)
#define MASK_xx3(x)                     ((x >> 5) & 1)
#define MASK_xx4(x)                     ((x >> 6) & 1)
#define MASK_xx5(x)                     ((x >> 13) & 1)
#define MASK_xx6(x)                     ((x >> 12) & 1)
#define MASK_xx7(x)                     ((x >> 11) & 1)

#define NONBUTTON_HEADPHONE             (1 << 0)
#define NONBUTTON_DOCK                  (1 << 1)
#define NONBUTTON_USB                   (1 << 2)
#define NONBUTTON_POWER                 (1 << 3)
#define NONBUTTON_VIDEOUT               (1 << 4)

static unsigned int btn;
#ifdef HAVE_SCROLLWHEEL
/* Scroll events are one-shot: the PIC reports a tick, never a release. Held
 * separately from btn so button_read_device() can report it exactly once --
 * OR-ing it into btn would leave the wheel stuck on forever, since nothing
 * clears it. */
static unsigned int scroll_btn;
#ifndef BOOTLOADER
/* Touch-strip speed -> list lines.
 * A slide report is 0x70 + v or 0x90 + v: the PIC counts the strip's step
 * pulses and v + 1 is the number of steps since its last report (1..32), so
 * v is the finger speed. The amounts follow the original firmware's middle
 * sensitivity: this table up to speed 8, then 5 * v - 32, at most 64. */
#define ZVM_SLIDE_DIVIDER 1     /* strip pulses per step, PIC command 0x24 */
static const unsigned char zvm_slide_table[9] =
    { 0, 0, 0, 0, 1, 2, 3, 4, 8 };
/* Every report moves amount + 1 lines in one go, so it moves at least one
 * line and a fast finger jumps. end_zone: a finger is on the top or bottom
 * zone; an amount of 0 then counts as 1. */
static int zvm_slide_lines(int v, bool end_zone)
{
    int a = (v < 9) ? zvm_slide_table[v] : 5 * v + zvm_slide_table[8] - 40;
    if (a > 64) a = 64;
    if (a == 0 && end_zone) a = 1;
    return a + 1;
}
#endif /* !BOOTLOADER */
#endif /* HAVE_SCROLLWHEEL */

#ifndef BOOTLOADER
/* Fetch the events behind one PIC interrupt into msg (zeroed by the caller).
 * The PIC makes up a slide report when it is read with its key queue empty,
 * out of the steps counted so far, so every extra read can cut one movement
 * into several reports. So read one byte at a time, stop at a slide report,
 * and only read on after a key event so none is left queued. */
static void zvm_pic_drain(unsigned char *msg)
{
    int n;
    for (n = 0; n < 4; n++)
    {
        i2c_read_isr(PIC_ADR, &msg[n], 1);
        if (msg[n] == 0x00 || msg[n] == 0xff ||
            (msg[n] >= 0x70 && msg[n] <= 0xaf))
            break;
    }
}
#endif /* !BOOTLOADER */
static bool hold_switch;
static unsigned char nonbtn;
static unsigned int pic_init_value;
static unsigned int pic_init2_value;
static unsigned int last_btn;
static long last_tick;
static int tick_diff;

#define TICK_MIN 0x33
#define TICK_MAX 0x34

/* Taken from scramble.c and modified */
static inline unsigned short le2short(unsigned char* buf)
{
   return (unsigned short)((buf[1] << 8) | buf[0]);
}

#define map_button(BtN,BtN2) case BtN: \
                                 btn ^= BtN2; \
                                 btn &= BtN2; \
                                 break; \
                             case BtN ^ BTN_REL: \
                                 btn ^= BtN2; \
                                 btn &= BtN2; \
                                 break;

#ifdef BUTTON_DEBUG
static bool sw = false;
#endif

/* counters read by button_debug_info() below */
#ifndef BOOTLOADER
/* A decoded tap is reported as a short press: this button until that tick. */
static volatile int zvm_pulse_btn;
static volatile long zvm_pulse_end;

/* Real PIC event codes (clean reads only; see GIO0). From the PIC's firmware:
 *   0x1k  key k pressed          0x2k  key k held (~0x19 scans)
 *   0x3k / 0x4k  key k released (after a short / long press)
 *   0x6f+n / 0x8f+n  touch strip moved n steps in one / the other direction
 *   0xd5  the switch on the PIC's RB7 closed while running
 *   0xc2/0xc3, 0xc4/0xc5  inputs RB5 / RB6 went active / inactive -- the two
 *         "wake the player" inputs, i.e. USB power and the charger
 *   others (0xb8 0xb9 0xc7-0xcd 0xd7-0xda): battery/charge/dock states,
 *         not decoded.
 * Key numbers -> buttons come from the shifted codes the survey mapped to
 * controls (code = id byte >> 3): 0 power switch (2008 name, never seen), 1
 * strip middle, 2 top-right (play), 3 strip top, 4 middle-right, 5
 * middle-left, 8 top-left (custom), 9 bottom-right (menu), a strip bottom,
 * b bottom-left (back). The PIC itself treats 3 and a alike and 1 specially,
 * which fits "strip top / bottom / middle". NOT yet seen clean on hardware. */
static volatile int zvm_held;        /* buttons currently down */
static volatile long zvm_held_tick;  /* last press/hold event */

/* PIC key codes (0x1k = press, 0x3k = release):
 *   top-left 18/38     top-right 12/32     middle-left 15/35
 *   middle-right 14/34 bottom-left 1b/3b   bottom-right 19/39
 *   strip centre tap 11/31   strip top tap 13/33   strip bottom tap 11/31
 *   slide down: 13, 73 11, 75, 77, 72 31   slide up: 1d, 11 91, 93, 99, 31
 *   power: short press 10 20 30 (30 on release); long hold d9, release da
 * 0x7x means the strip moved down, 0x9x up. The strip also reports zone
 * presses and a release while sliding, so the strip keys (1, 3, a, d) act on
 * release and only if no scroll happened since their press. The side keys
 * report real press and release. */
#define ZVM_STRIP_KEYS  ((1 << 0x1) | (1 << 0x3) | (1 << 0xa) | (1 << 0xd))
static void zvm_pic_event(unsigned char e)
{
    static const short keymap[16] = {
        BUTTON_POWER, BUTTON_SELECT, BUTTON_PLAY,  BUTTON_UP,
        BUTTON_RIGHT, BUTTON_LEFT,   0,            0,
        BUTTON_CUSTOM, BUTTON_MENU,  BUTTON_DOWN,  BUTTON_BACK,
        0, BUTTON_DOWN, 0, 0
    };
    static bool strip_scrolled;
    static bool strip_touching;   /* finger on the strip */
    static bool strip_held;       /* the PIC reported a hold: not a tap */
    static unsigned int end_down; /* top (3) / bottom (a) zones pressed */

    if(e >= 0x10 && e <= 0x4f)
    {
        int k = e & 0x0f, b = keymap[k];
        bool down = (e >> 4) <= 2;
        if(ZVM_STRIP_KEYS & (1 << k))
        {
            /* while sliding, the PIC also reports presses of the strip
             * zones the finger crosses (measured: 13 73 11 75 77 72 31).
             * Those used to clear strip_scrolled, so lifting the finger after
             * a slide ALSO sent a tap. Only the first touch starts a new
             * gesture now; the gesture ends when the finger lifts. */
            /* A strip zone clicks on release, and only if there was no
             * slide and no hold. */
            unsigned int end_bit = (k == 0x3 || k == 0xa) ? 1u << k : 0;
            /* Any centre-zone event ends the end-zone rule: a slide that
             * starts at one end gets no release for that zone. */
            if(k == 0x1)
                end_down = 0;
            if(down)
            {
                if((e >> 4) == 1)
                {
                    if(!strip_touching)
                    {
                        strip_scrolled = strip_held = false;
                        strip_touching = true;
                        end_down = 0;
                    }
                    end_down |= end_bit;
                }
                else
                    strip_held = true;
            }
            else
            {
                end_down &= ~end_bit;
                if(!strip_scrolled && !strip_held && b)
                {
                    zvm_pulse_btn = b;      /* a tap: short press */
                    zvm_pulse_end = current_tick + HZ / 8;
                }
                strip_touching = false;
            }
            return;
        }
        if(down)
        {
            zvm_held |= b;
            zvm_held_tick = current_tick;
        }
        else
            zvm_held &= ~b;
        return;
    }
#ifdef HAVE_SCROLLWHEEL
    if((e >= 0x70 && e <= 0x8f) || (e >= 0x90 && e <= 0xaf))
    {
        /* post the scroll straight into the button queue from this
         * interrupt, like the Sansa scroll wheels (scrollwheel-as3525.c,
         * button-e200.c). Reported through button_read_device() it was a
         * one-poll press that never reached the lists. */
        static long last_post, last_dir;
        long b = (e < 0x90) ? BUTTON_SCROLL_FWD : BUTTON_SCROLL_BACK;
        int v = (e < 0x90) ? e - 0x70 : e - 0x90;
        int lines = zvm_slide_lines(v, end_down != 0);
        long flags = 0;
        strip_scrolled = true;
        if(hold_switch)
            return;
        /* BUTTON_REPEAT also stops lists wrapping: a jump of several lines
         * stops at the end instead of landing at the other one. */
        if(lines > 1 ||
           (b == last_dir && TIME_BEFORE(current_tick, last_post + HZ / 4)))
            flags = BUTTON_REPEAT;
        last_dir = b;
        last_post = current_tick;
        /* Data bits 30:24 = lines to move (button_apply_acceleration());
         * lists move them all with one redraw and one keyclick. */
        if(!button_queue_full())
            button_queue_post(b | flags, lines << 24);
        backlight_on();
        buttonlight_on();
        reset_poweroff_timer();
        return;
    }
#endif
    switch(e)
    {
        /* 0xd9 / 0xda are the HOLD position of the power slider (mapping
         * them to "power held" made Rockbox try to shut down). */
        case 0xd9:
            hold_switch = true;
            zvm_held = 0;
            break;
        case 0xda:
            hold_switch = false;
            break;
        case 0xd5:      /* RB7 switch: no release event is sent */
            zvm_pulse_btn = BUTTON_POWER;
            zvm_pulse_end = current_tick + HZ / 8;
            break;
        case 0xc2: nonbtn |= NONBUTTON_USB;    break;
        case 0xc3: nonbtn &= ~NONBUTTON_USB;   break;
        case 0xc4: nonbtn |= NONBUTTON_POWER;  break;
        case 0xc5: nonbtn &= ~NONBUTTON_POWER; break;
    }
}
#endif

#ifndef BOOTLOADER
/* A 2-byte PIC query reply arrives through THIS interrupt. On a
 * query the PIC fills its reply bytes (D2/D3), sets "reply pending" (5F.0) and
 * pulls its interrupt line; on the next master read it sends the reply first,
 * then event-queue bytes. Reading separately right after the command
 * came too early (0000), and the real reply was then decoded HERE as button/
 * status events ("1c57" was the 0x46 reply) -- a likely cause of spurious
 * power-offs. zvm_pic_query() sets zvm_q_pending; the next read's
 * first two bytes are its reply and are NOT decoded as events. */
static volatile int zvm_q_pending, zvm_q_done;
static volatile unsigned int zvm_q_val;
#endif

#ifdef BOOTLOADER
/* Keys that choose the original firmware at boot: only the six buttons around
 * the screen. Not the touch strip (keys 1, 3, 0xa, 0xd and slide reports), the
 * power switch (key 0, 0xd5), hold (0xd9, 0xda) or status events. Each byte is
 * one PIC event: 0x1k pressed, 0x2k held, 0x3k or 0x4k released, for key k.
 * A read whose first byte is below 0x10 is out of step and never counts. */
#define ZVM_BOOT_KEYS   ((1 << 0x2) | (1 << 0x4) | (1 << 0x5) | \
                         (1 << 0x8) | (1 << 0x9) | (1 << 0xb))
static bool zvm_boot_key(const unsigned char *msg)
{
    int i;
    for(i = 0; i < 4; i++)
    {
        unsigned char e = msg[i];
        if(e < 0x10 || e == 0xff)
            return false;
        if(e <= 0x4f && (ZVM_BOOT_KEYS & (1 << (e & 0x0f))))
            return true;
    }
    return false;
}
#endif

void GIO0(void)
{
    /* Mask GIO0 interrupt */
    IO_INTC_IRQ1 = INTR_IRQ1_EXT0;

    unsigned char msg[4] = { 0, 0, 0, 0 };
    /* was i2c_read(), which takes i2c_mtx -- real on-hardware
     * cause of a crash the FIRST time a button press ever triggered this
     * ISR in this project (see i2c-dm320.c for the full writeup): Rockbox's
     * mutex_lock() asserts thread context and panics when called from an
     * ISR ("Incorrect CPU mode in mutex_lock (0x12!=0x1f)", confirmed on
     * screen). GIO0 is an interrupt handler; it must use the lock-free
     * variant. */
#ifdef BOOTLOADER
    i2c_read_isr(PIC_ADR, msg, sizeof(msg));
#else
    if(zvm_q_pending && !zvm_q_done)    /* a query reply is 2 bytes */
        i2c_read_isr(PIC_ADR, msg, sizeof(msg));
    else
        zvm_pic_drain(msg);
    if(zvm_q_pending && !zvm_q_done)
    {
        int i;
        zvm_q_val = msg[0] | (msg[1] << 8);     /* low byte first, as Creative
                                                 * */
        zvm_q_done = 1;
        for(i = 2; i < 4; i++)                  /* bytes after the reply =
                                                 * events */
            if(msg[i] != 0x00 && msg[i] != 0xff && msg[i] >= 0x10)
                zvm_pic_event(msg[i]);
        return;
    }
#endif
    /* From a key survey on real hardware:
     * one tap of any control produces TWO events 0.1-0.2 s apart. The second
     * carries the code of the 2008 table below (LEFT af, RIGHT a7, BACK df,
     * MENU cf, pad top 9f, pad middle 8f, pad bottom d7). The FIRST is often
     * the same byte shifted left by one bit with a 1 shifted in (af->5f,
     * df->bf, cf->9f, 9f->3f, 8f->1f) -- a one-bit slip in our I2C read that
     * is not understood yet -- and a slipped code can equal another control's
     * real code (9f, af, 8f), so first events must not be decoded. No
     * release event (type 01) was seen for the touch areas.
     * The top-left and top-right buttons read 00 8f / 01 8f and 00 2f / 01 2f:
     * [INFER] CUSTOM (c7) and PLAY (97) slipped in both reads, the second
     * being their release (type 01).
     * So: ignore the first event of a pair, decode the second, and report it
     * as a short press (button_read_device() below). Long presses and touchpad
     * slides are NOT handled yet. The bootloader only needs "was a button
     * pressed during the countdown", see zvm_boot_key(). */
#ifdef BOOTLOADER
    last_btn = le2short(msg);
    if(zvm_boot_key(msg))
        btn = BUTTON_SELECT;
    return;
#else
    /* From the PIC's own firmware (its I2C handler and key scanner): an
     * event is ONE byte, and
     * each byte the master reads pops one event from a 16-entry queue (0 when
     * empty). The PIC is a hardware I2C slave that stretches the clock while
     * its interrupt handler loads the next byte; our master does not wait,
     * so until now every read arrived shifted by 3 (sometimes 4) bit times:
     * observed id byte = (code << 3) | 7. That is the whole "2008 table"
     * (87 8f 97 9f a7 af c7 cf d7 df = codes 10 11 12 13 14 15 18 19 1a 1b)
     * and the "one-bit slip" (shift 4 instead of 3).
     * With the read timing fixed (see i2c-dm320.c) the first
     * byte is the real code, which is >= 0x10 for everything the PIC sends,
     * while the shifted reads always start 00/01/03/06/07. So the two regimes
     * can be told apart per event and both are handled. */
    if(msg[0] == 0x00 && msg[1] == 0x00)
        return;     /* empty queue (seen as "0000") */
    if(msg[0] >= 0x10)
    {
        int i;
        last_btn = le2short(msg);
        for(i = 0; i < 4; i++)
            if(msg[i] != 0x00 && msg[i] != 0xff)
                zvm_pic_event(msg[i]);
        return;
    }
    {
        static long pair_tick;
        static bool pair_open;
        int b = 0;
        last_btn = le2short(msg);

        /* Status events (2008 table: low byte 06/07 = dock, USB, charger,
         * headphones, hold switch). NONE of these has been seen on
         * real hardware yet -- they are the 2008 codes taken on trust, and
         * only exact matches are used (a slipped read is simply missed),
         * except for the hold switch, where a missed "unhold" would leave
         * every button dead: its slipped forms are accepted too. They are
         * handled before, and do not disturb, the press pairing below. */
        if(msg[0] == 0x06 || msg[0] == 0x07)
        {
            switch(last_btn)
            {
                case BTN_HOLD:   case 0x9F07: hold_switch = true;  break;
                case BTN_UNHOLD: case 0xAF07: hold_switch = false; break;
                case HEADPHONE_PLUGIN_A:
                case HEADPHONE_PLUGIN_B: nonbtn |= NONBUTTON_HEADPHONE;  break;
                case HEADPHONE_UNPLUG_A:
                case HEADPHONE_UNPLUG_B: nonbtn &= ~NONBUTTON_HEADPHONE; break;
                case DOCK_INSERT:        nonbtn |= NONBUTTON_DOCK;       break;
                case DOCK_UNPLUG:
                    nonbtn &= ~(NONBUTTON_DOCK | NONBUTTON_USB
                                | NONBUTTON_POWER);
                    break;
                case DOCK_USB_INSERT:    nonbtn |= NONBUTTON_USB;        break;
                case DOCK_USB_UNPLUG:    nonbtn &= ~NONBUTTON_USB;       break;
                case DOCK_POWER_INSERT:  nonbtn |= NONBUTTON_POWER;      break;
                case DOCK_POWER_UNPLUG:  nonbtn &= ~NONBUTTON_POWER;     break;
            }
            return;
        }

        if(!pair_open || TIME_AFTER(current_tick, pair_tick + HZ / 2))
        {
            pair_open = true;       /* first event of a pair: remember, ignore
                                     * */
            pair_tick = current_tick;
            return;
        }
        pair_open = false;
        if(msg[0] == 0x00)
        {
            switch(msg[1])
            {
                case 0xaf: b = BUTTON_LEFT;   break;   /* middle-left */
                case 0xa7: b = BUTTON_RIGHT;  break;   /* middle-right */
                case 0xdf: b = BUTTON_BACK;   break;   /* bottom-left */
                case 0xcf: b = BUTTON_MENU;   break;   /* bottom-right */
                case 0x9f: b = BUTTON_UP;     break;   /* touchpad top */
                case 0x8f: b = BUTTON_SELECT; break;   /* touchpad middle /
                                                        * press */
                case 0xd7: b = BUTTON_DOWN;   break;   /* touchpad bottom */
                case 0xc7: b = BUTTON_CUSTOM; break;   /* 2008 value, not seen
                                                        * unslipped */
                case 0x97: b = BUTTON_PLAY;   break;   /* 2008 value, not seen
                                                        * unslipped */
                case 0x87: b = BUTTON_POWER;  break;   /* 2008 value, never
                                                        * seen */
            }
        }
        else if(msg[0] == 0x01)
        {
            switch(msg[1])
            {
                case 0x8f: case 0xc7: b = BUTTON_CUSTOM; break; /* top-left */
                case 0x2f: case 0x97: b = BUTTON_PLAY;   break;   /* top-right
                                                                   * */
            }
        }
        if(b)
        {
            /* A real key press means the hold switch cannot be on: recover
             * from a lost "unhold" event instead of staying dead. */
            hold_switch = false;
            zvm_pulse_btn = b;
            zvm_pulse_end = current_tick + HZ / 8;
        }
        return;
    }
#endif
    tick_diff = current_tick - last_tick;
    last_tick = current_tick;
    unsigned short btn_press = le2short(msg);
    if(tick_diff >= TICK_MIN && tick_diff <= TICK_MAX)
    {
        /* Ignore this, as it is a hold event */
        return;
    }
    last_btn = btn_press;
    switch(btn_press)
    {
        map_button(BTN_LEFT,                 BUTTON_LEFT);
        map_button(BTN_RIGHT,                BUTTON_RIGHT);
        map_button(BTN_BACK,                 BUTTON_BACK);
        map_button(BTN_CUSTOM,               BUTTON_CUSTOM);
        map_button(BTN_MENU,                 BUTTON_MENU);
        map_button(BTN_PLAY,                 BUTTON_PLAY);
        map_button(BTN_POWER,                BUTTON_POWER);
        map_button(BTN_TOUCHPAD_PRESS,       BUTTON_SELECT);
        map_button(BTN_TOUCHPAD_CORNER_DOWN, BUTTON_DOWN);
        map_button(BTN_TOUCHPAD_CORNER_UP,   BUTTON_UP);
    #ifndef ZEN_VISION
    /* These don't seem to work for some reason on the Zen Vision.. */
    case BTN_TOUCHPAD_SCROLL_DOWN:
#ifdef HAVE_SCROLLWHEEL
        scroll_btn = BUTTON_SCROLL_FWD;
#else
        btn = BUTTON_DOWN;
#endif
        break;
    case BTN_TOUCHPAD_SCROLL_UP:
#ifdef HAVE_SCROLLWHEEL
        scroll_btn = BUTTON_SCROLL_BACK;
#else
        btn = BUTTON_UP;
#endif
        break;
    #endif
    case BTN_HOLD:
        hold_switch = true;
        break;
    case BTN_UNHOLD:
        hold_switch = false;
        break;
    #ifndef ZEN_VISION
    /* These don't seem to work for some reason.. */
    case HEADPHONE_PLUGIN_A:
    case HEADPHONE_PLUGIN_B:
        nonbtn |= NONBUTTON_HEADPHONE;
        break;
    case HEADPHONE_UNPLUG_A:
    case HEADPHONE_UNPLUG_B:
        nonbtn &= ~NONBUTTON_HEADPHONE;
        break;
    #endif
    case DOCK_INSERT:
        nonbtn |= NONBUTTON_DOCK;
        break;
    case DOCK_UNPLUG:
        nonbtn &= ~(NONBUTTON_DOCK | NONBUTTON_USB | NONBUTTON_POWER);
        break;
    case DOCK_USB_INSERT:
        nonbtn |= NONBUTTON_USB;
        break;
    case DOCK_USB_UNPLUG:
        nonbtn &= ~NONBUTTON_USB;
        break;
    case DOCK_POWER_INSERT:
        nonbtn |= NONBUTTON_POWER;
        break;
    case DOCK_POWER_UNPLUG:
        nonbtn &= ~NONBUTTON_POWER;
        break;
    }
#ifdef BUTTON_DEBUG
#ifdef BOOTLOADER
    lcd_set_foreground((sw ? LCD_RGBPACK(255,0,0) : LCD_RGBPACK(0,255,0) ));
#endif
    lcd_putsxyf(LCD_WIDTH-SYSFONT_WIDTH*10, LCD_HEIGHT-SYSFONT_HEIGHT*10, "%x",
             (unsigned int)((msg[3] << 24) |
                            (msg[2] << 16) | (msg[1] << 8) | msg[0]));
    lcd_putsxy(LCD_WIDTH-SYSFONT_WIDTH*10, LCD_HEIGHT-SYSFONT_HEIGHT*7, "%x",
             btn);
#ifdef BOOTLOADER
    lcd_set_foreground(LCD_BLACK);
#endif
    lcd_update();
    sw = !sw;
#endif
    logf("PIC: 0x%x", (unsigned int)((msg[3] << 24) |
                            (msg[2] << 16) | (msg[1] << 8) | msg[0]));
}

#ifndef BOOTLOADER
/* The protocol of Creative's own query routine: with the PIC's interrupt
 * masked, write the command, wait for the
 * PIC to raise its line (IRQ1 EXT0 pending = reply ready), and only then read
 * the reply and clear the pending bit; if the line never comes, send the
 * command again. NEVER read without it: the old version gave up after ~50
 * yields and read anyway, which pops bytes off the PIC's EVENT queue, and it
 * left the pending bit set, so the GIO0 handler then read the reply bytes as
 * key/power events (garbage readout, then the player switched off).
 * Returns true if a reply was read. */
static bool send_command_to_pic(const unsigned char in, unsigned char* out,
                                const unsigned int length)
{
    bool ok = false;
    int tries;

    IO_INTC_EINT1 &= ~INTR_EINT1_EXT0;          /* mask the PIC interrupt */
    for(tries = 0; tries < 3 && !ok; tries++)
    {
        long end;
        IO_INTC_IRQ1 = INTR_IRQ1_EXT0;          /* drop anything stale */
        i2c_write(PIC_ADR, &in, 1);
        end = current_tick + HZ / 2;
        while(!(IO_INTC_IRQ1 & INTR_IRQ1_EXT0)
              && TIME_BEFORE(current_tick, end))
            sleep(1);
        if(IO_INTC_IRQ1 & INTR_IRQ1_EXT0)
        {
            i2c_read(PIC_ADR, out, length);
            IO_INTC_IRQ1 = INTR_IRQ1_EXT0;      /* Creative clears after the
                                                 * read */
            ok = true;
        }
    }
    IO_INTC_EINT1 |= INTR_EINT1_EXT0;
    return ok;
}
#endif /* !BOOTLOADER */

bool headphones_inserted(void)
{
    return (bool)(nonbtn & NONBUTTON_HEADPHONE);
}

void button_init_device(void)
{
    /* Enable GIO0 interrupt */
    IO_INTC_EINT1 |= INTR_EINT1_EXT0;
    btn=nonbtn=pic_init_value=pic_init2_value=last_btn=hold_switch=0;
#ifdef HAVE_SCROLLWHEEL
    scroll_btn = 0;
#endif
#ifndef BOOTLOADER
    /* Initialize PIC. Not in the bootloader: the PIC handles power on this
     * player, and what commands 1 and 2 do to it is not known (2008 code,
     * "init"), so the bootloader sends nothing to the PIC; it only reads the
     * events the PIC raises by itself. */
    /* From the PIC's firmware: commands are one byte written to the PIC,
     * answered by TWO bytes read back. 0x01 = "host is up": returns the
     * status byte (bit 0 = RB6 input, bit 1 = RB5 input, ...) and sets the
     * flag that makes the PIC queue events at all. 0x02 returns the wake
     * reason. Both are harmless queries. Read exactly the two reply bytes,
     * because every further byte would pop a key event off the PIC's queue. */
#ifndef BOOTLOADER
    send_command_to_pic(1, (unsigned char *)&pic_init_value, 2);
    send_command_to_pic(2, (unsigned char *)&pic_init2_value, 2);
#ifdef HAVE_SCROLLWHEEL
    {
        /* PIC command 0x24 + one byte, in one write: the strip's pulses
         * per step. No reply. */
        const unsigned char cmd[2] = { 0x24, ZVM_SLIDE_DIVIDER };
        IO_INTC_EINT1 &= ~INTR_EINT1_EXT0;
        i2c_write(PIC_ADR, cmd, 2);
        IO_INTC_EINT1 |= INTR_EINT1_EXT0;
    }
#endif
    /* Power that is already connected at boot is not detected here: the
     * reply to command 1 is a battery measurement, not the PIC's power
     * status, so its bits must not be read as power inputs. A cable that
     * is already in is seen after the next replug. */
#else
    send_command_to_pic(1, (unsigned char *)&pic_init_value,
                        sizeof(pic_init_value));
    send_command_to_pic(2, (unsigned char *)&pic_init2_value,
                        sizeof(pic_init2_value));
#endif
#endif
}

#ifndef BOOTLOADER
/* PIC command 0x1a: the PIC's own state machine goes to "shut down" (rails
 * off, then standby waiting for the power switch). 0x1b is the reboot
 * variant. */
/* one-byte PIC command (no reply) with the PIC's event
 * interrupt masked, so it cannot collide with the GIO0 ISR's I2C reads.
 * Used by backlight-creativezvm.c. */
void pic_send_byte(unsigned char cmd)
{
    IO_INTC_EINT1 &= ~INTR_EINT1_EXT0;
    i2c_write(PIC_ADR, &cmd, 1);
    IO_INTC_EINT1 |= INTR_EINT1_EXT0;
}

/* 2-byte PIC query, value assembled like Creative's driver does (LDRH of
 * the two reply bytes: first byte = low). Thread context only. Used for the
 * battery queries 0x40/0x41/0x42/0x45/0x46. */
unsigned int zvm_pic_query(unsigned char cmd)
{
    /* send the command, then take the reply from the GIO0 interrupt (see
     * zvm_q_pending). Thread context only. */
    long end;
    zvm_q_done = 0;
    zvm_q_pending = 1;
    IO_INTC_EINT1 &= ~INTR_EINT1_EXT0;          /* no ISR read during the
                                                 * write */
    i2c_write(PIC_ADR, &cmd, 1);
    IO_INTC_EINT1 |= INTR_EINT1_EXT0;
    end = current_tick + HZ / 2;
    while(!zvm_q_done && TIME_BEFORE(current_tick, end))
        sleep(1);
    zvm_q_pending = 0;
    return zvm_q_done ? zvm_q_val : 0xffffffff; /* ffffffff = no reply */
}

void pic_power_off(void)
{
    static const unsigned char cmd = 0x1a;
    i2c_write(PIC_ADR, &cmd, 1);
}
#endif

int button_read_device(void)
{
    if(hold_switch)
        return 0;

#ifndef BOOTLOADER
    /* Taps decoded in GIO0() (see there): pressed for ~1/8 s, then released.
     * */
    {
        int b = 0;
        if(zvm_pulse_btn && TIME_BEFORE(current_tick, zvm_pulse_end))
            b = zvm_pulse_btn;
        else
            zvm_pulse_btn = 0;
        /* Clean-read regime: real down/up state. A lost release event must
         * not leave a key stuck: drop it 3 s after the last press/hold event
         * (so holds longer than that are cut short for now). */
        if(zvm_held && TIME_AFTER(current_tick, zvm_held_tick + 10 * HZ))
            zvm_held = 0;
        b |= zvm_held;
#ifdef HAVE_SCROLLWHEEL
        b |= scroll_btn;
        scroll_btn = 0;
#endif
        return b;
    }
#endif

#ifdef HAVE_SCROLLWHEEL
    {
        /* Consume the pending scroll tick. Read-and-clear so one PIC event
         * produces exactly one scroll button, matching Rockbox's expectation
         * that scrollwheel buttons never send a release. A tick arriving from
         * the GIO0 interrupt between these two lines is simply dropped, which
         * is harmless -- worst case one lost line of scrolling. */
        unsigned int scroll = scroll_btn;
        scroll_btn = 0;
        return btn | scroll;
    }
#else
    return btn;
#endif
}

bool button_hold(void)
{
    return hold_switch;
}

bool button_usb_connected(void)
{
#ifndef BOOTLOADER
    return (bool)(nonbtn & NONBUTTON_USB);
#else
    /* The bootloader does not start USB: an untested USB start-up must not
     * be able to take a normal boot down just because a cable is plugged
     * in. */
    return false;
#endif
}

/* Charger / USB power as last reported by the PIC (see the status events in
 * GIO0). False until the PIC reports an insertion, so a charger that was
 * already plugged in at boot is NOT detected. */
bool pic_external_power(void)
{
    return (nonbtn & (NONBUTTON_POWER | NONBUTTON_USB)) != 0;
}

#ifndef BOOTLOADER
int pic_dbg_num_items(void)
{
    return 13;
}

const char* pic_dbg_item(int selected_item, void *data,
                         char *buffer, size_t buffer_len)
{
    (void)data;
    switch(selected_item)
    {
        case 0:
            snprintf(buffer, buffer_len, "Init value 1: 0x%04x", pic_init_value);
            return buffer;
        case 1:
            snprintf(buffer, buffer_len, "Init value 2: 0x%04x", pic_init2_value);
            return buffer;
        case 2:
            snprintf(buffer, buffer_len, "Last button value: 0x%04x Raw value: 0x%04x", last_btn, btn);
            return buffer;
        case 3:
            snprintf(buffer, buffer_len, "Last button differs in ticks: 0x%04x", tick_diff);
            return buffer;
        case 4:
            snprintf(buffer, buffer_len, "Dock values: 0x%04x", nonbtn);
            return buffer;
        #define B(n,w,b)    case n: \
                                    snprintf(buffer, buffer_len, "%s: 0x%04x", w, b); \
                                    return buffer;
        B(5,  "MASK_TV_OUT", MASK_TV_OUT(pic_init_value));
        B(6,  "MASK_xx1",    MASK_xx1(pic_init_value));
        B(7,  "MASK_xx2",    MASK_xx2(pic_init_value));
        B(8,  "MASK_xx3",    MASK_xx3(pic_init_value));
        B(9,  "MASK_xx4",    MASK_xx4(pic_init_value));
        B(10, "MASK_xx5",    MASK_xx5(pic_init_value));
        B(11, "MASK_xx6",    MASK_xx6(pic_init_value));
        B(12, "MASK_xx7",    MASK_xx7(pic_init_value));
        #undef B
    }
    return NULL;
}
#endif
