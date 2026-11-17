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
#ifndef _ATJ213X_CODEC_H_
#define _ATJ213X_CODEC_H_

#ifdef HAVE_RECORDING
#define AUDIOHW_CAPS    (MONO_VOL_CAP | MIC_GAIN_CAP | LIN_GAIN_CAP)
#else
#define AUDIOHW_CAPS    (MONO_VOL_CAP)
#endif

/* 31 steps of -1.8 dB which gives -55.8 to 0 dB range */
AUDIOHW_SETTING(VOLUME,     "dB", 1,  18,   -558,    0, -270)

#ifdef HAVE_RECORDING
/* raw register values: mic preamp x22..x57 (26.8..35.1 dB, shown as
 * ~1.2 dB steps), ADC input gain -6..+3 dB in 3 dB steps, one for both
 * channels */
AUDIOHW_SETTING(MIC_GAIN,   "dB", 1,   1,   0,  7,  5, 268 + (val) * 12)
AUDIOHW_SETTING(LEFT_GAIN,  "dB", 1,   1,   0,  3,  2, (val) * 30 - 60)
AUDIOHW_SETTING(RIGHT_GAIN, "dB", 1,   1,   0,  3,  2, (val) * 30 - 60)

void audiohw_set_recsrc(int source);
void audiohw_enable_recording_fifo(bool enable);
#endif

#endif /* _ATJ213X_CODEC_H_ */
