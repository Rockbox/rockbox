/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2014 by Marcin Bukat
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
 
#include "kernel.h"
#include "panic.h"
#include "gpio-atj213x.h"
#include "regs/regs-gpio.h"

static int gpio_muxsel_owner = GPIO_MUXSEL_FREE;
/* the owner can take the lock again (SD holds it over a whole transfer and
 * each command takes it too): released when the count is back to 0 */
static int gpio_muxsel_depth;
/* modules waiting for the lock. A module that finds the lock free while
 * another one waits lets that one go first: the SD thread releases and
 * takes it again between transfers without ever yielding, the LCD starved
 * (lock timeout with the lock free) */
static unsigned gpio_muxsel_waiting;
/* The pins stay as their last owner set them: put back to the LCD function
 * after every access (as the OF does, CARD.DRV card_release_multipin), the
 * SD controller between transfers saw the LCD's signals and transfers from
 * the card stalled until their timeout and a card init now and then
 * (pauses of seconds in playback from SD, E150). system_init() starts them
 * in the LCD function (atj213x_gpio_mux_init). */

/* MFCTL0 with the pins of a module given to it */
static uint32_t mux_value(int module, uint32_t mfctl0)
{
    switch (module)
    {
        case GPIO_MUXSEL_LCM:
            /* taken from WELCOME.BIN */
            mfctl0 &= 0xfe3f3f00; /* ~((7<<22) | (3<<14) | 0xff) */
            mfctl0 |= 0x00808092; /* (1<<23) | (1<<15) | (1<<7) | (1<<4) | (1<<1) */
            break;                /* RGB_RS, WD9, WD0, CEB3 - RGB_CE, RGB_WD[17:10], RGB_WD[8:1] */

        case GPIO_MUXSEL_SD:
            /* taken from CARD.DRV */
            mfctl0 &= 0xff3ffffc; /* ~((3<<22) | 0x03) */
            mfctl0 |= 0x01300004; /* (1<<24) | (1<<21) | (1<<20) | (1<<2) */
            break;                /* SD_CMD, CEB6 - SDCLK, SD_D[7:0] */

        case GPIO_MUXSEL_NAND:
            /* taken from BROM dump */
            mfctl0 &= 0xfe3ff300; /* ~((7<<22) | (3<<10) | 0xff) */
            mfctl0 |= 0x00400449; /* (1<<22) | (1<<10) | (1<<6) | (1<<3) | 1 */
            break;                /* NAND_CLE, NAND_RB, NAND_ALE, CEB1 - NAND_CEB1, NAND_D[7:0], NAND_D[15:8] */

        default:
            panicf("Wrong gpio muxsel argument");
    }
    return mfctl0;
}

/* Put the pins in a module's setting without taking the lock, for the
 * owner of the lock: the next muxsel() of the owner sets them back */
void atj213x_gpio_mux_apply(int module)
{
    GPIO_MFCTL1 = (1<<31);
    GPIO_MFCTL0 = mux_value(module, GPIO_MFCTL0);
    udelay(10);
}

void atj213x_gpio_mux_init(void)
{
    GPIO_MFCTL1 = (1<<31);
    GPIO_MFCTL0 = mux_value(GPIO_MUXSEL_LCM, GPIO_MFCTL0);
    udelay(10);
}

void atj213x_gpio_muxsel(int module)
{
    /* the lock first: while waiting for it the owner changes MFCTL0 */
    atj213x_gpio_mux_lock(module);

    uint32_t mfctl0 = mux_value(module, GPIO_MFCTL0);

    /* enable multifunction mux */
    GPIO_MFCTL1 = (1<<31);

    /* write multifunction mux selection */
    GPIO_MFCTL0 = mfctl0;
    udelay(10);
}

void atj213x_gpio_mux_lock(int module)
{
    /* By time, not by count: 512 yields with nothing else to run take far
     * less than an SD transfer holds the mux. The longest legitimate hold
     * is a failing SD transfer (sdlib.c sd_xfer): select retries (4 x
     * 110ms), the wait for the transfer state (1s), the data phase (500ms +
     * 100ms per 64kB, sd-drv-atj213x.c), the stop and deselect commands
     * (110ms each), about 2.5s: stay well above that. */
    unsigned long tmo = current_tick + 5*HZ;

    /* With interrupts off (panic or exception screen) the owner never runs
     * again and the tick does not advance: take the mux over. */
    int level = disable_irq_save();
    if (!(level & ST0_IE))
    {
        gpio_muxsel_owner = module;
        gpio_muxsel_depth = 1;
        return;
    }
    if (gpio_muxsel_owner == module)
    {
        gpio_muxsel_depth++;
        restore_irq(level);
        return;
    }
    restore_irq(level);

    unsigned me = 1u << module;
    bool waited = false;
    while (!TIME_AFTER(current_tick, tmo))
    {
        int irq_save = disable_irq_save();
        if (gpio_muxsel_owner == GPIO_MUXSEL_FREE &&
            (waited || !(gpio_muxsel_waiting & ~me)))
        {
            gpio_muxsel_owner = module;
            gpio_muxsel_depth = 1;
            gpio_muxsel_waiting &= ~me;
            restore_irq(irq_save);
            return;
        }
        gpio_muxsel_waiting |= me;
        waited = true;
        restore_irq(irq_save);
        yield();
    }

    /* a thread kept off the CPU for the whole time (busy waits elsewhere)
     * must look once more before giving up */
    int irq_save = disable_irq_save();
    if (gpio_muxsel_owner == GPIO_MUXSEL_FREE)
    {
        gpio_muxsel_owner = module;
        gpio_muxsel_depth = 1;
        gpio_muxsel_waiting &= ~me;
        restore_irq(irq_save);
        return;
    }
    restore_irq(irq_save);

    gpio_muxsel_waiting &= ~me;
    int owner_save = gpio_muxsel_owner;
    gpio_muxsel_owner = GPIO_MUXSEL_FREE;
    gpio_muxsel_depth = 0;
    panicf("atj213x_gpio_mux_lock(%d) timeout, owner: %d",
           module, owner_save);
}

void atj213x_gpio_mux_unlock(int module)
{
    int owner_save;

    if (gpio_muxsel_owner != module)
    {
        owner_save = gpio_muxsel_owner;
        gpio_muxsel_owner = GPIO_MUXSEL_FREE;
        gpio_muxsel_depth = 0;
        panicf("atj213x_gpio_mux_unlock(%d) not lock owner: %d",
               module, owner_save);
    }
    int level = disable_irq_save();
    if (--gpio_muxsel_depth <= 0)
    {
        gpio_muxsel_depth = 0;
        gpio_muxsel_owner = GPIO_MUXSEL_FREE;
    }
    restore_irq(level);
}

void atj213x_gpio_mux_reset(void)
{
    gpio_muxsel_owner = GPIO_MUXSEL_FREE;
    gpio_muxsel_depth = 0;
    gpio_muxsel_waiting = 0;
}

static inline void check_gpio_port_valid(unsigned port)
{
    if (port > GPIO_PORTB)
    {
        panicf("atj213x_gpio_setup() invalid port");
    }
}

void atj213x_gpio_setup(unsigned port, unsigned pin, bool in)
{
    check_gpio_port_valid(port);

    volatile uint32_t  *inen=(port == GPIO_PORTA) ? &GPIO_AINEN : &GPIO_BINEN;
    volatile uint32_t *outen=(port == GPIO_PORTA) ? &GPIO_AOUTEN : &GPIO_BOUTEN;

    if (in)
    {
        *outen &= ~(1<<pin);
        *inen |= (1<<pin);
    }
    else
    {
        *inen &= ~(1<<pin);
        *outen |= (1<<pin);
    }
}

void atj213x_gpio_set(unsigned port, unsigned pin, bool val)
{
    check_gpio_port_valid(port);

    volatile uint32_t *dat=(port == GPIO_PORTA) ? &GPIO_ADAT : &GPIO_BDAT;

    if (val)
    {
        *dat |= (1<<pin);
    }
    else
    {
        *dat &= ~(1<<pin);
    }
}

bool atj213x_gpio_get(unsigned port, unsigned pin)
{
    check_gpio_port_valid(port);

    volatile uint32_t *dat=(port == GPIO_PORTA) ? &GPIO_ADAT : &GPIO_BDAT;
    return (*dat & (1<<pin)) ? true : false;
}
