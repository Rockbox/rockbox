/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Audio path routing for the Creative Zen Vision:M.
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
 * Declaring INPUT_SRC_CAPS obliges the target to say how audio is routed:
 * apps/ references audio_input_mux() and audio_set_output_source() from
 * plugin.o, playback.c and the radio screen, and every target with input
 * sources supplies them in an audio-<target>.c. This one was missing, so the
 * build compiled cleanly and then failed at link.
 *
 * On this player the routing is entirely inside the TLV320: the TEA5761UK's
 * analog output feeds the codec (port wiki: "TLV320 / Audio <= TEA5761UK"), so
 * listening to the radio just means enabling the codec's analog bypass.
 * audiohw_set_monitor() in drivers/audio/tlv320.c already does exactly that --
 * it sets AAP_DAC | AAP_BYPASS | AAP_MICM and powers up the LINE input,
 * keeping the DAC live so UI and voice prompts still mix over the radio.
 *
 * Structure follows audio-rk27xx.c, which has the same shape: a single
 * monitor-vs-playback decision.
 */

#include "config.h"
#include "system.h"
#include "audiohw.h"
#include "audio.h"

#if (INPUT_SRC_CAPS != 0)
static int input_source = AUDIO_SRC_PLAYBACK;
static unsigned input_flags = 0;
static int output_source = AUDIO_SRC_PLAYBACK;

static void select_audio_path(void)
{
    /* Anything other than playback means an analog source (here: only FM), so
     * open the codec's bypass. */
    audiohw_set_monitor(input_source != AUDIO_SRC_PLAYBACK);
}

void audio_input_mux(int source, unsigned flags)
{
    input_source = source;
    input_flags = flags;
    select_audio_path();
}

void audio_set_output_source(int source)
{
    output_source = source;
    select_audio_path();
}
#endif /* INPUT_SRC_CAPS != 0 */
