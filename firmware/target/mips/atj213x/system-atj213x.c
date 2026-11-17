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

#include "panic.h"
#include "button.h"
#include "backlight-target.h"
#include "font.h"
#include "lcd.h"
#include "mips.h"
#include "system.h"
#include "backtrace.h"

#include "wdt-atj213x.h"
#include "gpio-atj213x.h"
#include "tmr-atj213x.h"
#include "pmu-atj213x.h"

#include "regs/regs-cmu.h"
#include "regs/regs-intc.h"
#include "regs/regs-sdr.h"

static const char * const irqname[] =
{
    "IRQ31","IRQ30","IRQ29","IRQ28","IRQ27","INT_YUV","IRQ25","INT_NAND",
    "IRQ23","INT_DAC","INT_ADC","IRQ20","IRQ19","INT_IIC1","INT_IIC2","IRQ16",
    "IRQ15","INT_EXT","INT_KEY","INT_DMA","INT_RTC","INT_T0","INT_T1","INT_WD",
    "INT_PCNT","IRQ6","INT_DSP","INT_USB","INT_MHA","INT_SD","UIRQ1","INT_MCA",
};

extern void (* const irqvector[])(void);

/* the handler of the interrupts no driver has taken. irq_handler() comes
 * here with nothing pending too: a level source that dropped before INTC_PD
 * was read, the UDC does this after its flags are acked. What is pending by
 * the time it is read again may be a source that came up since, one with a
 * handler (the DMA during USB transfers): that is served by the next
 * interrupt, only a source without a handler is fatal. */
static void UIRQ(void)
{
    unsigned int pending = INTC_PD & INTC_MSK;
    if (pending == 0)
    {
        return;
    }
    unsigned int irq = __builtin_clz(pending);
    if (irqvector[irq] != UIRQ)
    {
        return;
    }
    panicf("Unhandled IRQ: %s", irqname[irq]);
}

#define default_interrupt(name) \
  extern __attribute__((weak,alias("UIRQ"))) void name (void)

default_interrupt(INT_MCA);
default_interrupt(INT_SD);
default_interrupt(INT_MHA);
default_interrupt(INT_USB);
default_interrupt(INT_DSP);
default_interrupt(INT_PCNT);
default_interrupt(INT_WD);
default_interrupt(INT_T1);
default_interrupt(INT_T0);
default_interrupt(INT_RTC);
default_interrupt(INT_DMA);
default_interrupt(INT_KEY);
default_interrupt(INT_EXT);
default_interrupt(INT_IIC2);
default_interrupt(INT_IIC1);
default_interrupt(INT_ADC);
default_interrupt(INT_DAC);
default_interrupt(INT_NAND);
default_interrupt(INT_YUV);

/* TRICK ALERT !!!!
 * The table is organized in reversed order so
 * clz on INTC_PD returns the index in this table
 */
void (* const irqvector[])(void) __attribute__((used)) =
{
    UIRQ, UIRQ, UIRQ, UIRQ, UIRQ, INT_YUV, UIRQ, INT_NAND,
    UIRQ, INT_DAC, INT_ADC, UIRQ, UIRQ, INT_IIC1, INT_IIC2, UIRQ,
    UIRQ, INT_EXT, INT_KEY, INT_DMA, INT_RTC, INT_T0, INT_T1, INT_WD,
    INT_PCNT, UIRQ, INT_DSP, INT_USB, INT_MHA, INT_SD, UIRQ, INT_MCA,
    UIRQ
};

void system_init(void)
{
    atj213x_wdt_disable();
    atj213x_gpio_mux_init();
}

void system_reboot(void)
{
    atj213x_wdt_enable();

    while(1)
    {
    }
}

/* a button state that stays the same for 100ms: interrupts are off here,
 * single reads of the key ADC are not trustworthy */
static bool exception_button_steady(bool pressed)
{
    for (int ms = 0; ms < 100; ms++)
    {
        if ((button_read_device() != 0) != pressed)
        {
            return false;
        }
        udelay(1000);
    }
    return true;
}

void system_exception_wait(void)
{
    /* panicf() draws but the backlight may have timed out (USB mode) */
    backlight_hw_on();
    /* wait until button release (if a button is pressed) */
    while (!exception_button_steady(false))
    {
    }
    /* then wait until next button press */
    while (!exception_button_steady(true))
    {
    }
}

static const char *exc_reg_names[] = {
    "c0status", "at", "v0", "v1",
    "a0", "a1", "a2", "a3",
    "t0", "t1", "t2", "t3",
    "t4", "t5", "t6", "t7",
    "s0", "s1", "s2", "s3",
    "s4", "s5", "s6", "s7",
    "t8", "t9", "hi", "lo",
    "gp", "sp", "fp", "ra"
};

void system_exception(unsigned int cause,
                      unsigned int epc,
                      unsigned int *ef)
{
    unsigned line = 1;


    atj213x_gpio_mux_reset();

    lcd_set_backdrop(NULL);
    lcd_set_drawmode(DRMODE_SOLID);
    lcd_set_foreground(LCD_BLACK);
    lcd_set_background(LCD_WHITE);
    lcd_setfont(FONT_SYSFIXED);
    lcd_set_viewport(NULL);
    lcd_clear_display();
    backlight_hw_on();

    lcd_putsf(1, line++, "Exception!");
    lcd_putsf(1, line++, "pc:%08x cause:%08x", epc, cause);

    for (int i=0; i<32; i+=2)
    {
        lcd_putsf(1, line++, "%s:%08x %s:%08x", exc_reg_names[i], ef[i], exc_reg_names[i+1], ef[i+1]);
    }

    /* backtrace using the MIPS unwinder, starting at the faulting pc */
    struct mips_bt_context ctx;
    ctx.pc = (void *)epc;
    ctx.sp = (void *)ef[29];
    ctx.depth = 0;
    ctx.valid = (1 << MIPSBT_RA);
    ctx.reg[MIPSBT_RA] = ef[31];
    lcd_putsf(1, line++, "");
    rb_backtrace_ctx(&ctx, &line);

    lcd_update();
    system_exception_wait(); /* if this returns, try to reboot */
    system_reboot();
    while (1)
    {
        /* halt */
    }

}

int system_memory_guard(int newmode)
{
    (void)newmode;
    return 0;
}

#ifdef HAVE_ADJUSTABLE_CPU_FREQ

/* bus clock enables in CMU_BUSCLK (KEY, ALM, SIR, USB), a frequency change
 * must not clear them */
#define BUSCLK_ENABLES (BM_CMU_BUSCLK_KEYE | BM_CMU_BUSCLK_ALME | \
                        BM_CMU_BUSCLK_SIRE | BM_CMU_BUSCLK_USBE)
/* New CCLK/SCLK/PCLK dividers, the way SYSCFG.EXE does it (FUN_80006774):
 * interrupts off, the core clock off the PLL (CORECLKS 1, 24MHz crystal)
 * while the dividers change, then back on the PLL (CORECLKS 2). Changing
 * the dividers of the clock the CPU runs from in one write could glitch it.
 *
 * The waits are short fixed spins: the PLL keeps running, nothing has to
 * lock. udelay() is calibrated for the old frequency and ran up to 7x long
 * on the crystal, ~3ms with interrupts off at every unboost: the playback
 * DMA missed its restart and the audio dropped out while boosting
 * toggled. */
static void clk_spin(int n)
{
    for (volatile int i = 0; i < n; i++)
    {
    }
}

static void busclk_set_dividers(uint32_t div)
{
    int oldlevel = disable_irq_save();
    uint32_t keep = CMU_BUSCLK & BUSCLK_ENABLES;

    CMU_BUSCLK = (CMU_BUSCLK & ~BM_CMU_BUSCLK_CORECLKS) | BF_CMU_BUSCLK_CORECLKS(1);
    clk_spin(1000);             /* ~85us at 24MHz */
    CMU_BUSCLK = keep | div | BF_CMU_BUSCLK_CORECLKS(1);
    CMU_BUSCLK = keep | div | BF_CMU_BUSCLK_CORECLKS(2);
    clk_spin(1000);             /* 11-45us at 180/45MHz */

    restore_irq(oldlevel);
}

void set_cpu_frequency(long frequency)
{
    if (cpu_frequency == frequency)
    {
        return;
    }

    if (frequency == CPUFREQ_MAX)
    {
        /* COREPLL:CCLK:SCLK:PCLK = 180:180:90:11.25
         * sdram refresh 700
         */

        /* value taken from SYSCFG.EXE disassembly */
        atj213x_vdd_set(VDD_1800MV);

        busclk_set_dividers((7<<8)|(1<<4)|(0<<2));
        SDR_RFSH = 700;
    }
    else
    {
        /* COREPLL:CCLK:SCLK:PCLK = 180:45:45:11.25
         * sdram refresh 350
         */
        SDR_RFSH = 350;
        busclk_set_dividers((3<<8)|(0<<4)|(3<<2));

        /* value taken from SYSCFG.EXE disassembly */
        atj213x_vdd_set(VDD_1600MV);
    }

    cpu_frequency = frequency;
}
#endif

void udelay(unsigned int usec)
{
    unsigned cycles_per_usec = (cpu_frequency + 999999) / 1000000;
    unsigned i = (usec * cycles_per_usec)/2;
    asm volatile (
                  ".set noreorder    \n"
                  "1:                \n"
                  "bne  %0, $0, 1b   \n"
                  "addiu %0, %0, -1  \n"
                  ".set reorder      \n"
                  : : "r" (i)
                 );
}
