/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2008 by Maurus Cuelenaere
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

#include "audio.h"
#include "registers.h"

/* based on http://archopen.svn.sourceforge.net/viewvc/archopen/ArchOpen/trunk/libdsp/aic23.c?revision=213&view=markup */
void audiohw_init(void)
{
    /* port config */
    SPCR10 = 0;
    SPCR20 = 0x0200; /* SPCR : free running mode */
    
    RCR10 = 0x00A0;
    RCR20 = 0x00A1; /* RCR  : 32 bit receive data length */
    
    XCR10 = 0x00A0;
    XCR20 = 0x00A0; /* XCR  : 32 bit transmit data length */
    
    SRGR10 = 0;
    SRGR20 = 0x3000; /* SRGR 1 & 2 */
    
    PCR0 = 0x000E - 8; /* PCR  : FSX, FSR active low, external FS/CLK source */
}

/*
 * The DSP core (arm.c, dma.c) calls audiohw_start() and audiohw_stop().
 *
 * The body matches tsc2100.c's audiohw_start().
 */
void audiohw_start(void)
{
    /* Trigger first XEVT0 */
    SPCR20 |= 1;
}

/* Mirrors tsc2100.c: reset the McBSP transmitter so the codec stops being
 * clocked when playback stops. Called from dma.c when the DSP runs dry. */
void audiohw_stop(void)
{
    SPCR20 &= 0xFFFE;
}
