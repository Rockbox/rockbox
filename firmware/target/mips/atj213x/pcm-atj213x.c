/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2016 Marcin Bukat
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

#include "system.h"
#include "kernel.h"
#include "audio.h"
#include "string.h"
#include "panic.h"
#include "audiohw.h"
#include "sound.h"
#include "pcm-internal.h"
#include "pcm_sink.h"
#include "dma-atj213x.h"

#include "regs/regs-dac.h"
#include "regs/regs-cmu.h"
#ifdef HAVE_RECORDING
#include "regs/regs-adc.h"
#include "regs/regs-intc.h"
#include "intc-atj213x.h"
#endif

static void playback_cb(void);

static int locked = 0;

/* Mask the DMA interrupt */
static void sink_lock(void)
{
    if (++locked == 1)
    {
        int old = disable_irq_save();
        /* mask Transfer complete IRQ */
        dma_tcirq_disable(DMA_CH_PLAYBACK);
        restore_irq(old);
    }
}

/* Unmask the DMA interrupt if enabled */
static void sink_unlock(void)
{
    if(--locked == 0)
    {
        int old = disable_irq_save();
        /* unmask Transfer complete IRQ */
        dma_tcirq_enable(DMA_CH_PLAYBACK);
        restore_irq(old);
    }
}

static void sink_dma_stop(void)
{
    dma_stop(DMA_CH_PLAYBACK);
    locked = 1;
}

struct dst_t {
    int16_t reserved_l;
    int16_t l;
    int16_t reserved_r;
    int16_t r;
};

/* Rockbox uses packed S16 samples while ATJ DAC fifo expects S32 samples
 * (well actually it discards 16 least significant bits).
 * So we use hack here to convert rockbox samples and  samples suitable
 * for DMA transfer to ATJ DAC fifo. Ultimately support for S32 samples
 * should be added to rockbox.
 */
static void samples_convert(struct dst_t *dst, uint32_t *src, size_t size)
{
    uint32_t *end = (uint32_t *)((char *)src + size);
    while (src < end)
    {
        /* little endian frame: left in the low half */
        dst->l = *src;
        dst->r = *src >> 16;
        dst++;
        src++;
    }
}

/* Two converted chunks: while one plays the next is ready, so the completion
 * interrupt only restarts the DMA. Converting after the end of a chunk let
 * the DAC FIFO (a few samples) run dry at every chunk boundary. */
#define PLAY_FRAMES     (256*2)
static struct dst_t samples[2][PLAY_FRAMES] CACHEALIGN_ATTR;
static size_t samples_cnt[2];       /* bytes, 0 = nothing converted */
static int play_idx;                /* buffer the DMA plays */
static struct dma_hwinfo_t play_hwinfo;

/* convert the next chunk from the mixer into buffer idx */
static void play_prepare(int idx, const void *addr, size_t size)
{
    if (size > PLAY_FRAMES * 4)
    {
        size = PLAY_FRAMES * 4;
    }
    samples_convert(samples[idx], (uint32_t *)addr, size);
    samples_cnt[idx] = size * 2;
    commit_dcache_range(samples[idx], size * 2);
}

static void play_kick(int idx)
{
    play_idx = idx;
    play_hwinfo.src = PHYSADDR((uint32_t)samples[idx]);
    play_hwinfo.cnt = samples_cnt[idx];
    samples_cnt[idx] = 0;
    dma_continue(DMA_CH_PLAYBACK);
}

/* the chunk after the one now playing; the data is copied already, so the
 * mixer may have its buffer back */
static void play_fetch_next(void)
{
    const void *start;
    size_t size;

    if (pcm_play_dma_complete_callback(PCM_DMAST_OK, &start, &size))
    {
        play_prepare(play_idx ^ 1, start, size);
    }
}

static void pcm_play_dma_run(const void *addr, size_t size)
{
    play_hwinfo.mode = BF_DMAC_DMA_MODE_DBURLEN_V(SINGLE)   |
                       BF_DMAC_DMA_MODE_RELO(0)             |
                       BF_DMAC_DMA_MODE_DDSP(0)             |
                       BF_DMAC_DMA_MODE_DCOL(0)             |
                       BF_DMAC_DMA_MODE_DDIR(0)             |
                       BF_DMAC_DMA_MODE_DFXA_V(FIXED)       |
                       BF_DMAC_DMA_MODE_DTRG_V(DAC)         |
                       BF_DMAC_DMA_MODE_DTRANWID_V(WIDTH32) |
                       BF_DMAC_DMA_MODE_DFXS(0)             |
                       BF_DMAC_DMA_MODE_SBURLEN_V(SINGLE)   |
                       BF_DMAC_DMA_MODE_SDSP(0)             |
                       BF_DMAC_DMA_MODE_SCOL(0)             |
                       BF_DMAC_DMA_MODE_SDIR_V(INCREASE)    |
                       BF_DMAC_DMA_MODE_SFXA_V(NOT_FIXED)   |
                       BF_DMAC_DMA_MODE_STRG_V(SDRAM)       |
                       BF_DMAC_DMA_MODE_STRANWID_V(WIDTH32) |
                       BF_DMAC_DMA_MODE_SFXS(0);
    play_hwinfo.dst = PHYSADDR((uint32_t)&DAC_DAT);

    samples_cnt[0] = samples_cnt[1] = 0;
    play_prepare(0, addr, size);
    dma_setup(DMA_CH_PLAYBACK, &play_hwinfo, playback_cb);
    play_kick(0);
    play_fetch_next();
}

void playback_cb(void)
{
    int next = play_idx ^ 1;

    if (!samples_cnt[next])
    {
        return;                 /* the mixer had nothing more */
    }

    play_kick(next);
    pcm_play_dma_status_callback(PCM_DMAST_STARTED);
    play_fetch_next();
}

static void sink_dma_start(const void *addr, size_t size)
{
    /* Stop any DMA in progress */
    sink_dma_stop();

    /* Initiate DMA transfer */
    pcm_play_dma_run(addr, size);
}

static void set_codec_freq(unsigned int freq)
{
    /* DACPLL, DACCLK */
    static const unsigned int pcm_freq_params[HW_NUM_FREQ][2] = 
    {
        [HW_FREQ_96] = {0, 0},
        [HW_FREQ_48] = {0, 1},
        [HW_FREQ_44] = {1, 1},
        [HW_FREQ_32] = {0, 2},
        [HW_FREQ_24] = {0, 3},
        [HW_FREQ_22] = {1, 3},
        [HW_FREQ_16] = {0, 4},
        [HW_FREQ_12] = {0, 5},
        [HW_FREQ_11] = {1, 5},
        [HW_FREQ_8]  = {0, 6}
    };

    /* one audio PLL feeds DAC and ADC, both fields must agree; recording
     * runs at the playback rate */
    CMU_AUDIOPLL = BF_CMU_AUDIOPLL_APEN(1) |
#ifdef HAVE_RECORDING
                   BF_CMU_AUDIOPLL_ADCPLL(pcm_freq_params[freq][0]) |
                   BF_CMU_AUDIOPLL_ADCCLK(pcm_freq_params[freq][1]) |
#endif
                   BF_CMU_AUDIOPLL_DACPLL(pcm_freq_params[freq][0]) |
                   BF_CMU_AUDIOPLL_DACCLK(pcm_freq_params[freq][1]);
}

static void sink_dma_init(void)
{
    audiohw_preinit();
}

static void sink_set_freq(uint16_t freq)
{
    set_codec_freq(freq);
}

struct pcm_sink builtin_pcm_sink = {
    .caps = {
        .samprs       = hw_freq_sampr,
        .num_samprs   = HW_NUM_FREQ,
        .default_freq = HW_FREQ_DEFAULT,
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

/****************************************************************************
 ** Recording
 **/
#ifdef HAVE_RECORDING

/* The ADC FIFO holds 16 words, one per sample with the 24 bit sample in
 * bits 31:8, left and right alternating. Its full interrupt (at 13/16, set
 * up by audiohw_enable_recording_fifo()) drains it into rockbox's buffer;
 * the DMA, requested at the same level, let it overflow. */
#define ADC_FIFOCTL_FEF     (1 << 9)    /* FIFO empty */
#define ADC_FIFOCTL_FFIP    (1 << 8)    /* full irq pending, w1c */

static int16_t *rec_addr;           /* rockbox buffer write position */
static size_t rec_left;             /* bytes left in the rockbox buffer */
static volatile bool rec_running;
static int rec_locked;
static bool rec_in_irq;             /* buffer callbacks from INT_ADC */
static bool rec_boosted;

/* The FIFO holds ~180us. A clock change cost ~0.7ms of it at every boost
 * and unboost and recordings dropped samples around every disk write:
 * stay boosted while recording. cpu_boost() is for threads only, a stop
 * from the buffer callback in INT_ADC leaves the unboost to close or the
 * next start. */
static void rec_boost(bool on)
{
    if (on != rec_boosted)
    {
        rec_boosted = on;
        cpu_boost(on);
    }
}

static void rec_irq_enable(bool on)
{
    if (on)
    {
        atj213x_intc_unmask(BP_INTC_MSK_ADC);
    }
    else
    {
        atj213x_intc_mask(BP_INTC_MSK_ADC);
    }
}

void INT_ADC(void)
{
    while (!(ADC_FIFOCTL & ADC_FIFOCTL_FEF))
    {
        uint32_t w = ADC_DAT;
        if (!rec_running)
        {
            continue;
        }
        *rec_addr++ = w >> 16;
        rec_left -= sizeof(int16_t);
        if (rec_left == 0)
        {
            void *addr;
            size_t size;
            rec_in_irq = true;
            bool more = pcm_rec_dma_complete_callback(PCM_DMAST_OK,
                                                      &addr, &size);
            rec_in_irq = false;
            if (more)
            {
                rec_addr = addr;
                rec_left = size;
                pcm_rec_dma_status_callback(PCM_DMAST_STARTED);
            }
            else
            {
                rec_running = false;
            }
        }
    }
    ADC_FIFOCTL |= ADC_FIFOCTL_FFIP;
    if (!rec_running)
    {
        rec_irq_enable(false);
    }
}

void pcm_rec_lock(void)
{
    if (++rec_locked == 1)
    {
        rec_irq_enable(false);
    }
}

void pcm_rec_unlock(void)
{
    if (--rec_locked == 0 && rec_running)
    {
        rec_irq_enable(true);
    }
}

void pcm_rec_dma_init(void)
{
}

static void rec_fifo_stop(void)
{
    rec_running = false;
    rec_irq_enable(false);
    audiohw_enable_recording_fifo(false);
}

void pcm_rec_dma_stop(void)
{
    rec_fifo_stop();
    if (!rec_in_irq)
    {
        rec_boost(false);
    }
}

void pcm_rec_dma_close(void)
{
    pcm_rec_dma_stop();
    rec_boost(false);
}

void pcm_rec_dma_start(void *addr, size_t size)
{
    rec_fifo_stop();
    rec_boost(true);

    rec_addr = addr;
    rec_left = size & ~3;
    rec_running = true;

    /* out of reset, empty */
    audiohw_enable_recording_fifo(true);
    if (rec_locked == 0)
    {
        rec_irq_enable(true);
    }
}

const void * pcm_rec_dma_get_peak_buffer(void)
{
    return rec_addr;
}

#endif /* HAVE_RECORDING */
