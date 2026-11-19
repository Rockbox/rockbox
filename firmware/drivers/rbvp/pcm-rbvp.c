/*
 * Rockbox virtual platform (RBVP): audio output. The device reads each buffer
 * directly from memory and interrupts when it has been consumed.
 */
#include "system.h"
#include "audiohw.h"
#include "pcm.h"
#include "pcm-internal.h"
#include "pcm_sampr.h"
#include "pcm_sink.h"

static int lock_count;

static void play_buffer(const void *addr, size_t size)
{
    commit_dcache_range(addr, size);
    AUDIO_REG(RBVP_AUDIO_BUF_ADDR) = RBVP_PHYS(addr);
    AUDIO_REG(RBVP_AUDIO_BUF_LEN) = size;   /* starts playing */
}

static void audio_irq(void)
{
    const void *addr;
    size_t size;

    AUDIO_REG(RBVP_AUDIO_STATUS) = RBVP_AUDIO_STATUS_DONE;

    if(pcm_play_dma_complete_callback(PCM_DMAST_OK, &addr, &size))
    {
        play_buffer(addr, size);
        /* Tells the PCM layer it may prepare the buffer after this one. */
        pcm_play_dma_status_callback(PCM_DMAST_STARTED);
    }
}

static void sink_init(void)
{
    system_set_irq_handler(RBVP_IRQ_AUDIO, audio_irq);
    system_enable_irq(RBVP_IRQ_AUDIO);
}

static void sink_set_freq(uint16_t freq)
{
    AUDIO_REG(RBVP_AUDIO_RATE) = hw_freq_sampr[freq];
}

static void sink_play(const void *addr, size_t size)
{
    AUDIO_REG(RBVP_AUDIO_CTRL) = RBVP_AUDIO_CTRL_EN | RBVP_AUDIO_CTRL_IRQEN;
    play_buffer(addr, size);
}

static void sink_stop(void)
{
    AUDIO_REG(RBVP_AUDIO_CTRL) = 0;
    AUDIO_REG(RBVP_AUDIO_STATUS) = RBVP_AUDIO_STATUS_DONE;
}

static void sink_lock(void)
{
    int oldlevel = disable_irq_save();
    if(++lock_count == 1)
        system_disable_irq(RBVP_IRQ_AUDIO);
    restore_irq(oldlevel);
}

static void sink_unlock(void)
{
    int oldlevel = disable_irq_save();
    if(--lock_count == 0)
        system_enable_irq(RBVP_IRQ_AUDIO);
    restore_irq(oldlevel);
}

struct pcm_sink builtin_pcm_sink = {
    .caps = {
        .samprs       = hw_freq_sampr,
        .num_samprs   = HW_NUM_FREQ,
        .default_freq = HW_FREQ_DEFAULT,
        .volume_type  = PCM_SINK_SWVOL,
    },
    .ops = {
        .init     = sink_init,
        .postinit = audiohw_postinit,
        .set_freq = sink_set_freq,
        .lock     = sink_lock,
        .unlock   = sink_unlock,
        .play     = sink_play,
        .stop     = sink_stop,
    },
};
