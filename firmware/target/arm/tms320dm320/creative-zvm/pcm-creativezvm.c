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
 * Audio output path on the Zen Vision:M
 * -------------------------------------
 * Codec control is ARM-side: firmware/drivers/audio/tlv320.c talks to the
 * TLV320AIC23B over I2C (address 0x1A, see the CREATIVE_ZVx branch there) and
 * puts it in 32-bit DSP format rather than 16-bit I2S.
 *
 * Sample delivery is DSP-side: the C5409 pulls PCM out of SDRAM over its own
 * DMA and clocks it to the codec through the McBSP configured by
 * target/arm/tms320dm320/dsp/aic23.c -- whose 32-bit word length matches the
 * DAIF_IWL_32 | DAIF_FOR_DSP the ARM programs. The two halves were clearly
 * written against each other; they were simply never connected.
 *
 * This file is the missing connection. It was previously a set of empty stubs
 * with "// dsp_init();" left as a note. Note that dsp_init() does not exist
 * and never did -- the real bring-up sequence is dsp_reset() / dsp_load() /
 * dsp_wake(), so uncommenting that line would not even have compiled.
 *
 * Modelled on mrobe-500 rather than sansa-connect: sansa-connect additionally
 * calls dma_request_channel(), which lives in dma-dm320.c, and that file is
 * inside #ifdef SANSA_CONNECT in firmware/SOURCES -- it is not built here.
 *
 * NOT YET VERIFIED ON HARDWARE. See the note about dsp-image.h at the bottom.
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

/* Held globally so the DSPHINT handler can hand the current buffer straight
 * back to the PCM layer. */
static const void *start;

static void sink_dma_init(void)
{
    /* ZVM-specific clocking: the codec master clock leaves the DM320 on
     * CLKOUT1A / GIO25, not CLKOUT0 / GIO16 as on the other DM320 targets.
     * This part was already correct and is kept as-is. */
#ifndef BOOTLOADER
    /* As in the original firmware: O1DIV = 1 for 32/44.1/48/96 kHz and 3
     * only for the quarter rates (8-12 kHz), with codec SRC = 0x22
     * (SR 1000, BOSR 1 = 384 fs) for 44.1 kHz. */
    IO_CLK_O1DIV = 1;
#else
    IO_CLK_O1DIV = 3;
#endif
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

    /* Main firmware: leave the SDRAM DMA selector as Creative's firmware left
     * it (0x0414 = channel 1 DSP with 8-burst, channel 3 SIF). The settings
     * the other DM320 targets use leave the DSP's first SDRAM copy stalled
     * here. The disk driver (dma-creativezvm.c) must therefore only touch
     * channels 1 and 3: it used to rewrite the whole register on every sector
     * transfer, which took channel 1 and left the DSP with no channel at all.
     * The bootloader keeps channel 2 for the DSP. */
#ifdef BOOTLOADER
    IO_SDRAM_SDDMASEL = (IO_SDRAM_SDDMASEL & 0xFC1F) | (4 << 5) | (0 << 8);
#endif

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

/* Note that size is limited to the range of a short, because of how the DSP
 * side stores it. */
#ifndef BOOTLOADER
/* the DSP's own SDRAM copy (DEMAC) never completes on this
 * player, so the ARM writes samples straight into the DSP's
 * playback buffer (data[], 0x1000 words, two halves) over the HPIB. The DSP
 * asks for each half as its serial DMA frees it.
 * The copy runs inside the FIQ (about 2048 HPIB writes per 23 ms half). */
#define ZVM_DSP_BUF_WORDS 0x1000
static const unsigned short *push_src;
static size_t push_words;
/* glitch counters for the debug page. same_half = the DSP asked for the
 * same half twice in a row (a half-buffer interrupt was missed -> a 23 ms
 * repeat); silence = the PCM layer had no data (underrun / end of stream). */
static volatile bool push_playing;
static int pcm_lock_n;   /* pcm_play_lock() nesting */

static void push_fill(unsigned short dsp_addr, unsigned int words)
{
    volatile unsigned short *d = &DSP_(dsp_addr);
    while (words)
    {
        unsigned int n;
        if (!push_words)
        {
            const void *s;
            size_t sz;
            if (!pcm_play_dma_complete_callback(PCM_DMAST_OK, &s, &sz))
            {
                while (words--) *d++ = 0;     /* stream ended: silence */
                return;
            }
            push_src = s;
            push_words = sz / 2;
            pcm_play_dma_status_callback(PCM_DMAST_STARTED);
        }
        n = MIN(words, push_words);
        words -= n;
        push_words -= n;
        while (n--) *d++ = *push_src++;
    }
}
#endif

static void sink_dma_start(const void *addr, size_t size)
{
#ifndef BOOTLOADER
    unsigned int i;
    start = addr;
    push_src = addr;
    push_words = size / 2;
    /* start on silence; the first half-buffer request brings real samples */
    for (i = 0; i < ZVM_DSP_BUF_WORDS; i++)
        DSP_(_data + i) = 0;
    DSP_(_dma0_stopped) = 0;
    push_playing = true;
    if (pcm_lock_n == 0)    /* else pcm_play_unlock() unmasks it */
        bitset16(&IO_INTC_EINT0, INTR_EINT0_IMGBUF);
    dsp_wake();
    return;
#endif

    unsigned long sdem_addr = (unsigned long)addr - CONFIG_SDRAM_START;

    start = addr;

    /* Make sure the samples are actually in SDRAM before the DSP's DMA goes
     * looking for them. */
    commit_dcache_range(addr, size);

    DSP_(_sdem_addrl) = sdem_addr & 0xffff;
    DSP_(_sdem_addrh) = sdem_addr >> 16;
    DSP_(_sdem_dsp_size) = size;
    DSP_(_dma0_stopped) = 0;

    dsp_wake();
}

static void sink_dma_stop(void)
{
#ifndef BOOTLOADER
    /* no more refills once stopped (shutdown during playback panicked:
     * the FIQ kept feeding a PCM layer that was going away) */
    push_playing = false;
    {
        int old = disable_interrupt_save(IRQ_FIQ_STATUS);
        bitclr16(&IO_INTC_EINT0, INTR_EINT0_IMGBUF);
        restore_interrupt(old);
    }
#endif
    DSP_(_dma0_stopped) = 1;
    dsp_wake();
}

/* Left empty deliberately, matching mrobe-500 and sansa-connect. Both ship
 * empty locks and both play audio, so this is the known-acceptable behaviour
 * on this platform rather than an oversight. It is still theoretically racy
 * against the DSPHINT FIQ; if buffer-swap glitches show up under load, masking
 * INTR_EINT0_IMGBUF here (with a nesting count) is the fix. */
#ifndef BOOTLOADER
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
    if (--pcm_lock_n == 0
#ifndef BOOTLOADER
        && push_playing
#endif
       )
    {
        int old = disable_interrupt_save(IRQ_FIQ_STATUS);
        bitset16(&IO_INTC_EINT0, INTR_EINT0_IMGBUF);
        restore_interrupt(old);
    }
}
#else
static void sink_lock(void)
{
}

static void sink_unlock(void)
{
}
#endif

/* Only used when debugging */
static char buffer[80];

void DSPHINT(void) __attribute__ ((section(".icode")));
void DSPHINT(void)
{
    unsigned int i;
    size_t size;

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
#ifndef BOOTLOADER
        if (push_playing)
        {
            unsigned short half = dsp_message.payload.refill.topbottom;
            push_fill(_data + half, ZVM_DSP_BUF_WORDS / 2);
        }
        return;   /* the DSP does not wait for a reply */
#endif
        /* Buffer empty. Try to get more. */
        if (pcm_play_dma_complete_callback(PCM_DMAST_OK, &start, &size))
        {
            unsigned long sdem_addr =
                (unsigned long)start - CONFIG_SDRAM_START;

            /* Flush any pending cache writes */
            commit_dcache_range(start, size);

            DSP_(_sdem_addrl) = sdem_addr & 0xffff;
            DSP_(_sdem_addrh) = sdem_addr >> 16;
            DSP_(_sdem_dsp_size) = size;

            pcm_play_dma_status_callback(PCM_DMAST_STARTED);
        }

        break;

    default:
        DEBUGF("DSP: unknown msg 0x%04x", dsp_message.msg);
        break;
    }

    /* Re-activate the channel */
    dsp_wake();
}

/*
 * REMAINING DEPENDENCY: dsp/dsp-image.h
 *
 * dsp_load() above loads a pre-built C5409 image that is checked into the tree
 * as a generated blob. Only one variant is checked in, and dsp/Makefile picks
 * the codec driver at build time:
 *
 *     ifeq ($(findstring -DCREATIVE_ZV,$(TARGET)), -DCREATIVE_ZV)
 *     OBJS += aic23.obj
 *     else
 *     OBJS += tsc2100.obj
 *     endif
 *
 * The in-tree image is used by mrobe-500 and sansa-connect, so it is almost
 * certainly the tsc2100 build -- i.e. it configures the DSP's McBSP for the
 * wrong codec. Expect silence or noise until dsp-image.h is regenerated with
 * aic23.obj, which needs TI's proprietary C5000 tools (cl500 / lnk500) as the
 * Makefile's CC/LD; GCC cannot target the C54x.
 *
 * So: this file is necessary but not sufficient. Wiring first, image second.
 */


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
