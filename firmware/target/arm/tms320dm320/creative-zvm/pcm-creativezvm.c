/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2007 by Karl Kurbjun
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
 * Audio output on the Zen Vision:M. The ARM sets up the TLV320AIC23B codec
 * over I2C (drivers/audio/tlv320.c) and the DSP (C5409) clocks the samples
 * to it through its McBSP (dsp/aic23.c), in 32-bit DSP format. This file
 * starts the DSP and feeds it the samples: see the comment above eng_fill().
 */

#include "system.h"
#include "kernel.h"
#include "logf.h"
#include "audio.h"
#include "sound.h"
#include "file.h"
#include "dm320.h"
#include "audiohw.h"
#include "dsp-target.h"
#include "dsp/ipc.h"
#include "pcm-internal.h"
#include "pcm_sink.h"
#include <string.h>

static void sink_dma_init(void)
{
    /* ZVM-specific clocking: the codec master clock leaves the DM320 on
     * CLKOUT1A / GIO25, not CLKOUT0 / GIO16 as on the other DM320 targets.
     * This part was already correct and is kept as-is. */
    /* As in the original firmware: O1DIV = 1 for 32/44.1/48/96 kHz and 3
     * only for the quarter rates (8-12 kHz), with codec SRC = 0x22
     * (SR 1000, BOSR 1 = 384 fs) for 44.1 kHz. */
    IO_CLK_O1DIV = 1;
    /* Set GIO25 to CLKOUT1A */
    IO_GIO_FSEL2 |= 3;
    sleep(5);

    audiohw_init();
    audiohw_set_frequency(HW_FREQ_DEFAULT);

    /* DSPHINT is how the DSP asks the ARM for more samples. Route it and make
     * it a FIQ so a refill cannot be delayed behind ordinary IRQ work. */
    IO_INTC_IRQ0 = INTR_IRQ0_IMGBUF;
    bitset16(&IO_INTC_EINT0, INTR_EINT0_IMGBUF);
    bitset16(&IO_INTC_FISEL0, INTR_EINT0_IMGBUF);

    /* Enable the HPIB (the ARM<->DSP mailbox) and the DSP itself */
    bitset16(&IO_CLK_MOD0, (CLK_MOD0_HPIB | CLK_MOD0_DSP));
    /* the DSP's SDRAM<->DSP-memory DMA (the "DEMAC", DSP I/O
     * 0x8000-0x8007) reaches SDRAM as the IMAGE BUFFER master: Sansa
     * Connect's crt0-board.S gives "IMGBUF" an SDRAM priority slot for
     * exactly this, and the DSP's own int_arm() notes that the image-buffer
     * clock in CLK_MOD1 is ORed with its CP_CLKC bit. Creative's OS sets
     * CLK_MOD1 |= 0x07C0 (SEQ, DCT, IMGBUF, IMX, VLCD) around its DSP work
     * (disassembly of creativeos.jrm, 0x930df0). This port only ever had
     * CPBUS (+VENC/OSD) on, so the image-buffer clock was off and the DSP's
     * first SDRAM copy waited forever. m:robe happens to enable
     * IMGBUF in its LCD code. Turn it on for good. */
    bitset16(&IO_CLK_MOD1, CLK_MOD1_IMGBUF);

    /* Leave the SDRAM DMA selector as Creative's firmware left it (0x0414 =
     * channel 1 DSP with 8-burst, channel 3 SIF). The settings the other
     * DM320 targets use leave the DSP's first SDRAM copy stalled here. The
     * disk driver (dma-creativezvm.c) must therefore only touch channels 1
     * and 3. */
    IO_DSPC_HPIB_CONTROL = 1 << 10 | 1 << 9 | 1 << 8 | 1 << 7
                           | 1 << 3 | 1 << 0;

    /* The DSP clock divider left by Creative's
     * boot code is IO_CLK_DIV2 = 0x001f, i.e. DSP div = 1 -- the DSP runs at
     * the full PLL rate (PLLA/PLLB = 0x80c0 = 27 MHz x 13 = 351 MHz), roughly
     * three times what the C5409 is rated for. m:robe sets DSP div 3 (99 MHz)
     * and Sansa Connect PLLA/3 (99 MHz). It ran its ROM and idle loop, but
     * its first SDRAM copy never completes. Set DSP div = 4
     * (high byte = div - 1), keep the MS divider (low byte). Done before the
     * DSP is reset and loaded. */
    IO_CLK_DIV2 = (IO_CLK_DIV2 & 0x00FF) | (3 << 8);
    dsp_reset();
    dsp_load(dsp_image);

    /* Start halted; pcm_play_dma_start() releases it. */
    DSP_(_dma0_stopped) = 1;
    dsp_wake();
}

static void sink_set_freq(uint16_t freq)
{
    audiohw_set_frequency(freq);
}

/* The DSP's DEMAC never completes a copy on this player, so the DSP reads the
 * samples with the original firmware's SDRAM transfer engine instead
 * (dsp/dma.c, engine_pull()). Its playback buffer (data[], 0x1000 words) has
 * two halves; as its serial DMA frees one, the DSP asks for it (MSG_REFILL),
 * the FIQ copies the next samples into an SDRAM buffer of its own (the PCM
 * chunks have any size and alignment) and the DSP pulls that buffer. */
#define ZVM_DSP_BUF_WORDS 0x1000
static const unsigned short *fill_src;
static size_t fill_words;
static volatile bool fill_playing;
static int pcm_lock_n;   /* pcm_play_lock() nesting */
static unsigned short eng_buf[2][ZVM_DSP_BUF_WORDS / 2]
    __attribute__((aligned(32)));

static void eng_fill(unsigned short *d, unsigned int words)
{
    while (words)
    {
        unsigned int n;
        if (!fill_words)
        {
            const void *s;
            size_t sz;
            if (!pcm_play_dma_complete_callback(PCM_DMAST_OK, &s, &sz))
            {
                memset(d, 0, words * 2);     /* stream ended: silence */
                return;
            }
            fill_src = s;
            fill_words = sz / 2;
            pcm_play_dma_status_callback(PCM_DMAST_STARTED);
        }
        n = MIN(words, fill_words);
        memcpy(d, fill_src, n * 2);
        d += n;
        fill_src += n;
        words -= n;
        fill_words -= n;
    }
}

static void eng_refill(unsigned short half)
{
    unsigned short *buf = eng_buf[half ? 1 : 0];
    unsigned long off;

    eng_fill(buf, ZVM_DSP_BUF_WORDS / 2);
    commit_dcache_range(buf, sizeof(eng_buf[0]));
    off = ((unsigned long)buf - CONFIG_SDRAM_START) >> 1;
    DSP_(_eng_addrh) = off >> 16;
    DSP_(_eng_addrl) = off & 0xffff;
    DSP_(_eng_half) = half;
    DSP_(_eng_req) = 1;
    dsp_wake();
}

static void sink_dma_start(const void *addr, size_t size)
{
    unsigned int i;
    fill_src = addr;
    fill_words = size / 2;
    /* start on silence; the first half-buffer request brings real samples */
    for (i = 0; i < ZVM_DSP_BUF_WORDS; i++)
        DSP_(_data + i) = 0;
    DSP_(_dma0_stopped) = 0;
    fill_playing = true;
    if (pcm_lock_n == 0)    /* else pcm_play_unlock() unmasks it */
        bitset16(&IO_INTC_EINT0, INTR_EINT0_IMGBUF);
    dsp_wake();
}

static void sink_dma_stop(void)
{
    /* no more refills once stopped (shutdown during playback panicked:
     * the FIQ kept feeding a PCM layer that was going away) */
    fill_playing = false;
    {
        int old = disable_interrupt_save(IRQ_FIQ_STATUS);
        bitclr16(&IO_INTC_EINT0, INTR_EINT0_IMGBUF);
        restore_interrupt(old);
    }
    DSP_(_dma0_stopped) = 1;
    dsp_wake();
}

/* The DSPHINT FIQ hands out a new buffer every ~23 ms, so mask it while the
 * PCM core swaps buffers (otherwise a track skip can panic). */
static void sink_lock(void)
{
    if (pcm_lock_n++ == 0)
    {
        int old = disable_interrupt_save(IRQ_FIQ_STATUS);
        bitclr16(&IO_INTC_EINT0, INTR_EINT0_IMGBUF);
        restore_interrupt(old);
    }
}

static void sink_unlock(void)
{
    if (--pcm_lock_n == 0 && fill_playing)
    {
        int old = disable_interrupt_save(IRQ_FIQ_STATUS);
        bitset16(&IO_INTC_EINT0, INTR_EINT0_IMGBUF);
        restore_interrupt(old);
    }
}

/* Only used when debugging */
static char buffer[80];

void DSPHINT(void) __attribute__ ((section(".icode")));
void DSPHINT(void)
{
    unsigned int i;

    IO_INTC_FIQ0 = INTR_IRQ0_IMGBUF;

    switch (dsp_message.msg)
    {
    case MSG_DEBUGF:
        /* DSP stores one character per word. */
        for (i = 0; i < sizeof(buffer); i++)
        {
            buffer[i] = dsp_message.payload.debugf.buffer[i];
        }

        DEBUGF("DSP: %s", buffer);
        break;

    case MSG_REFILL:
        if (fill_playing)
            eng_refill(dsp_message.payload.refill.topbottom);
        return;   /* the DSP does not wait for a reply */

    default:
        DEBUGF("DSP: unknown msg 0x%04x", dsp_message.msg);
        break;
    }

    /* Re-activate the channel */
    dsp_wake();
}

struct pcm_sink builtin_pcm_sink = {
    .caps = {
        .samprs       = hw_freq_sampr,
        .num_samprs   = HW_NUM_FREQ,
        .default_freq = HW_FREQ_DEFAULT,
        .volume_type  = PCM_NATIVE_VOLUME_TYPE,
    },
    .ops = {
        .init     = sink_dma_init,
        .postinit = audiohw_postinit,
        .set_freq = sink_set_freq,
        .lock     = sink_lock,
        .unlock   = sink_unlock,
        .play     = sink_dma_start,
        .stop     = sink_dma_stop,
    },
};
