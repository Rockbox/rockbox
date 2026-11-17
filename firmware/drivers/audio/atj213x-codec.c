/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Driver for internal Actions ATJ213x audio codec
 *
 * Copyright (c) 2017 Marcin Bukat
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
#include "audio.h"
#include "audiohw.h"
#include "system.h"
#include "cmu-atj213x.h"
#include "regs/regs-dac.h"
#ifdef HAVE_RECORDING
#include "regs/regs-adc.h"
#endif

/* HAVC set by audiohw_set_volume(): the postinit runs in the audio thread,
 * maybe after the settings applied the volume */
static int havc = 8;

static void audiohw_mute(bool mute)
{
    if (mute)
    {
        DAC_ANALOG &= ~BF_DAC_ANALOG_PBM(1);
    }
    else
    {
        DAC_ANALOG |= BF_DAC_ANALOG_PBM(1);
    }
}

/* public functions */
static int vol_tenthdb2hw(int tdb)
{
    /* HAVC 0..31: 0 is -55.8dB, 31 is 0dB, 1.8dB steps. tdb runs -558..0;
     * (558 - tdb) turned vol+ into quieter and wrapped below -28dB */
    if (tdb < -558)
    {
        tdb = -558;
    }
    if (tdb > 0)
    {
        tdb = 0;
    }
    return (tdb + 558) / 18;
}

void audiohw_preinit(void)
{
    /* ungate clock to DAC block */
    atj213x_clk_enable(BP_CMU_DEVCLKEN_DAC);
}

void audiohw_postinit(void)
{
    /* bit8 - DAC FIFO Empty DRQ Enable
     * bit6:5 - DAC Empty Condition stereo almost empty
     * bit0 - DAC FIFO reset
     */
    DAC_FIFOCTL = 0x141;

    /* Enable DAC and set defaults */
    DAC_CTL = 0x90b1;

    /* Enable analog part, keep the volume */
    DAC_ANALOG = (0x847 & ~BM_DAC_ANALOG_HAVC) | BF_DAC_ANALOG_HAVC(havc);

    audiohw_mute(false);
}

void audiohw_close(void)
{
    /* stub */
}

/* mono volume control */
void audiohw_set_volume(int vol)
{
    havc = vol_tenthdb2hw(vol);
    DAC_ANALOG = (DAC_ANALOG & ~BM_DAC_ANALOG_HAVC) | BF_DAC_ANALOG_HAVC(havc);
}

#ifdef HAVE_RECORDING
/* ADC_CTL fields (ATJ2135 programming guide 24.2.1, regs-adc.h has none).
 * The guide has bit 28 reserved, the E150 OF (ADA.DRV) sets it while the
 * ADC is open; without it the mic records only knocks. */
#define ADC_CTL_EN28            (1 << 28)
#define ADC_CTL_ADCINGC         (3 << 23)   /* ADC input gain -6..+3 dB */
#define ADC_CTL_ADCINGC_POS     23
#define ADC_CTL_ADCINS          (3 << 21)   /* ADC input select */
#define ADC_CTL_ADCINS_POS      21
#define ADCINS_MIC              0
#define ADCINS_FM               1
#define ADC_CTL_FMRE            (1 << 12)
#define ADC_CTL_FMLE            (1 << 11)
#define ADC_CTL_MIGC            (7 << 8)    /* mic gain x22..x57 */
#define ADC_CTL_MIGC_POS        8
#define ADC_CTL_MIRE            (1 << 7)
#define ADC_CTL_MILE            (1 << 6)
#define ADC_CTL_ADRE            (1 << 5)
#define ADC_CTL_ADLE            (1 << 4)

/* the FM inputs stay with audiohw_set_monitor() */
#define ADC_CTL_ON_MASK         (ADC_CTL_EN28 | ADC_CTL_MIRE | ADC_CTL_MILE | \
                                 ADC_CTL_ADRE | ADC_CTL_ADLE)

/* ADC_FIFOCTL fields */
#define ADC_FIFOCTL_FFIP        (1 << 8)    /* full irq pending, w1c */
#define ADC_FIFOCTL_FFIE        (1 << 7)    /* full irq enable */
#define ADC_FIFOCTL_FIFU_13     (3 << 4)    /* full at 13/16 */
#define ADC_FIFOCTL_APBE        (1 << 2)
#define ADC_FIFOCTL_FIRT        (1 << 0)    /* 0 holds the FIFO in reset */

static int rec_mic_gain = DEFAULT_REC_MIC_GAIN;
static int rec_line_gain = DEFAULT_REC_LEFT_GAIN;
static bool rec_from_mic;

static void set_adc_ctl(uint32_t mask, uint32_t val)
{
    ADC_CTL = (ADC_CTL & ~mask) | (val & mask);
}

/* ADC input gain: the mic has its own preamp and records at 0 dB */
static void apply_rec_gain(void)
{
    set_adc_ctl(ADC_CTL_MIGC, rec_mic_gain << ADC_CTL_MIGC_POS);
    set_adc_ctl(ADC_CTL_ADCINGC,
                (rec_from_mic ? 2 : rec_line_gain) << ADC_CTL_ADCINGC_POS);
}

/* AUDIO_SRC_* to the ADC input */
void audiohw_set_recsrc(int source)
{
    int sel;
    switch (source)
    {
#if INPUT_SRC_CAPS & SRC_CAP_FMRADIO
        case AUDIO_SRC_FMRADIO:
            sel = ADCINS_FM;
            break;
#endif
        case AUDIO_SRC_LINEIN:
            /* the E150 has the line-in jack on the FM inputs, the OF
             * records it from there too (A_CODEC.DRV turns its line-in
             * source into the FM input); the ADC line input is unused */
            sel = ADCINS_FM;
            break;
        case AUDIO_SRC_MIC:
        default:
            sel = ADCINS_MIC;
            break;
    }
    rec_from_mic = sel == ADCINS_MIC;
    set_adc_ctl(ADC_CTL_ADCINS, sel << ADC_CTL_ADCINS_POS);
    apply_rec_gain();
}

void audiohw_enable_recording(bool source_mic)
{
    atj213x_clk_enable(BP_CMU_DEVCLKEN_ADC);

    uint32_t on = ADC_CTL_EN28 | ADC_CTL_ADLE | ADC_CTL_ADRE;
    if (source_mic)
    {
        on |= ADC_CTL_MILE | ADC_CTL_MIRE;
    }
    else
    {
        /* FM and line-in */
        ADC_CTL |= ADC_CTL_FMLE | ADC_CTL_FMRE;
    }
    set_adc_ctl(ADC_CTL_ON_MASK, on);
    apply_rec_gain();
}

void audiohw_disable_recording(void)
{
    audiohw_enable_recording_fifo(false);
    set_adc_ctl(ADC_CTL_ON_MASK, 0);
}

/* raw setting values, see atj213x-codec.h; one ADC gain for both channels */
void audiohw_set_recvol(int left, int right, int type)
{
    (void)right;
    if (type == AUDIO_GAIN_MIC)
    {
        rec_mic_gain = left;
    }
    else
    {
        rec_line_gain = left;
    }
    apply_rec_gain();
}

/* ADC FIFO with its full interrupt (at 13/16), the pcm driver drains it.
 * The DMA request comes at the same level: the DMA did not keep up, the
 * FIFO overflowed and ~2% of the samples were lost. The OF lets the DSP
 * read the FIFO. */
void audiohw_enable_recording_fifo(bool enable)
{
    /* may come before audiohw_enable_recording(): the block needs its
     * clock for the write to stick */
    atj213x_clk_enable(BP_CMU_DEVCLKEN_ADC);
    if (enable)
    {
        ADC_FIFOCTL = ADC_FIFOCTL_FIRT | ADC_FIFOCTL_APBE |
                      ADC_FIFOCTL_FIFU_13 | ADC_FIFOCTL_FFIE |
                      ADC_FIFOCTL_FFIP;
    }
    else
    {
        ADC_FIFOCTL = 0;
    }
}
#endif /* HAVE_RECORDING */

#if defined(HAVE_RECORDING) || defined(HAVE_FMRADIO_IN)
/* FM inputs into the analog mixer, for listening to the radio */
void audiohw_set_monitor(bool enable)
{
    if (enable)
    {
        ADC_CTL |= (1 << 12) | (1 << 11);   /* FMRE, FMLE */
        DAC_ANALOG |= BF_DAC_ANALOG_FIMM(1);
    }
    else
    {
        DAC_ANALOG &= ~BF_DAC_ANALOG_FIMM(1);
        ADC_CTL &= ~((1 << 12) | (1 << 11));
    }
}
#endif
