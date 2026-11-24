/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2008 by Catalin Patulea
 * Copyright (C) 2009 by Karl Kurbjun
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

#ifndef ARM_H
#define ARM_H

/* The ARM writes PCM into data[]; the DSP's own SDRAM copy never completes on
 * this player. -dZVM_NO_ARM_PUSH restores the original DEMAC path. */
#if defined(CREATIVE_ZVM) && !defined(ZVM_NO_ARM_PUSH) \
    && !defined(ZVM_ARM_PUSH)
#define ZVM_ARM_PUSH
#endif
#include "registers.h"

extern volatile struct ipc_message status;

void debugf(const char *fmt, ...);

void int_arm(void);
void zvm_pulse(void);

#endif
