/*
 * Rockbox virtual platform (RBVP): the codec and the audio input routing.
 * Radio audio goes straight to the output, so routing it only switches the
 * radio's output on or off.
 */
#include "config.h"
#include "system.h"
#include "audio.h"
#include "audiohw.h"
#include "pcm_sw_volume.h"

void audiohw_preinit(void)
{
}

void audiohw_postinit(void)
{
}

void audiohw_close(void)
{
}

void audiohw_set_frequency(int fsel)
{
    (void)fsel;
}

void audiohw_set_volume(int vol_l, int vol_r)
{
    /* Volume is in tenths of a dB. At or below the minimum is mute. */
    int sw_volume_l = vol_l <= RBVP_VOLUME_MIN ? PCM_MUTE_LEVEL : vol_l;
    int sw_volume_r = vol_r <= RBVP_VOLUME_MIN ? PCM_MUTE_LEVEL : vol_r;

    pcm_set_master_volume(sw_volume_l, sw_volume_r);
    /* The radio has one volume for both channels. */
    RADIO_REG(RBVP_RADIO_VOLUME) = MAX(vol_l, vol_r);
}

#if INPUT_SRC_CAPS != 0
int audio_channels = 2;
int audio_output_source = AUDIO_SRC_PLAYBACK;

/* Only recording uses this, and this target cannot record. */
void audio_set_output_source(int source)
{
    if((unsigned)source >= AUDIO_NUM_SOURCES)
        source = AUDIO_SRC_PLAYBACK;

    audio_output_source = source;
}
#endif

#if CONFIG_TUNER
void audio_input_mux(int source, unsigned flags)
{
    bool radio = source == AUDIO_SRC_FMRADIO &&
                 !(flags & SRCF_FMRADIO_PAUSED);

    if(radio)
        RADIO_REG(RBVP_RADIO_CTRL) |= RBVP_RADIO_CTRL_OUTPUT;
    else
        RADIO_REG(RBVP_RADIO_CTRL) &= ~RBVP_RADIO_CTRL_OUTPUT;
}
#endif
