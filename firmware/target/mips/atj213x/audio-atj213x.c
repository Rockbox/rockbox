/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2026 by Marcin Bukat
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
#include "config.h"
#include "system.h"
#include "audio.h"
#include "audiohw.h"

/* The codec ADC records mic, line-in or FM (ADC_CTL input select). The FM
 * inputs also reach the headphones through the analog mixer; the mic and
 * line-in can not be listened to while recording. */

#if (INPUT_SRC_CAPS != 0)
void audio_input_mux(int source, unsigned flags)
{
    static int last_source = AUDIO_SRC_PLAYBACK;
#ifdef HAVE_RECORDING
    static unsigned last_flags = 0;

    if (source == last_source && flags == last_flags)
    {
        return;
    }
    last_flags = flags;
#else
    (void)flags;
    if (source == last_source)
    {
        return;
    }
#endif

    switch (source)
    {
        default:
            source = AUDIO_SRC_PLAYBACK;
        /* fallthrough */
        case AUDIO_SRC_PLAYBACK:
#if defined(HAVE_RECORDING) || defined(HAVE_FMRADIO_IN)
            audiohw_set_monitor(false);
#endif
#ifdef HAVE_RECORDING
            audiohw_disable_recording();
#endif
            break;

#if defined(HAVE_RECORDING) && (INPUT_SRC_CAPS & SRC_CAP_MIC)
        case AUDIO_SRC_MIC:
            audiohw_set_monitor(false);
            audiohw_set_recsrc(AUDIO_SRC_MIC);
            audiohw_enable_recording(true);
            break;
#endif

#if defined(HAVE_RECORDING) && (INPUT_SRC_CAPS & SRC_CAP_LINEIN)
        case AUDIO_SRC_LINEIN:
            audiohw_set_monitor(false);
            audiohw_set_recsrc(AUDIO_SRC_LINEIN);
            audiohw_enable_recording(false);
            break;
#endif

#if (INPUT_SRC_CAPS & SRC_CAP_FMRADIO)
        case AUDIO_SRC_FMRADIO:
            /* the radio stays audible while it is recorded */
            audiohw_set_monitor(true);
#ifdef HAVE_RECORDING
            if (flags & SRCF_RECORDING)
            {
                audiohw_set_recsrc(AUDIO_SRC_FMRADIO);
                audiohw_enable_recording(false);
            }
            else
            {
                audiohw_disable_recording();
            }
#endif
            break;
#endif
    }

    last_source = source;
}

/* no digital loopback: monitoring goes through the analog mixer */
void audio_set_output_source(int source)
{
    (void)source;
}
#endif /* INPUT_SRC_CAPS != 0 */
