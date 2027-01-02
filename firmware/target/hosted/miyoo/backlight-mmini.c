/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2013 by Lorenzo Miori
 * Copyright (C) 2026 Hairo R. Carela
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

#include <dlfcn.h>

#include "sysfs.h"
#include "debug.h"
#include "backlight.h"
#include "backlight-target.h"

static bool backlight_on_status = true; /* Is on or off? */

InitKeyShm_t InitKeyShm;
SetKeyShm_t SetKeyShm;
KeyShmInfo shminfo;

/* Based on https://github.com/spruceUI/spruceSource/blob/main/miyoomini/set_monitor.c */
bool backlight_hw_init(void)
{
    void *libshmvar = dlopen("/customer/lib/libshmvar.so", RTLD_LAZY);

    if(!libshmvar)
    {
        DEBUGF("Failed to load libshmvar.so: %s\n", dlerror());
        return false;
    }

    InitKeyShm = (InitKeyShm_t)dlsym(libshmvar, "InitKeyShm");
    SetKeyShm = (SetKeyShm_t)dlsym(libshmvar, "SetKeyShm");

    if(!InitKeyShm || !SetKeyShm)
    {
        DEBUGF("Failed to find symbols\n");
        return false;
    }

    InitKeyShm(&shminfo);
    return true;
}

void backlight_hw_on(void)
{
    if (!backlight_on_status)
    {
        if (!sysfs_set_int(PWM_PATH "/pwm0/enable", 0))
        {
            sysfs_set_int(PWM_PATH "/export", 0);
            sysfs_set_int(PWM_PATH "/pwm0/enable", 0);
        }

        sysfs_set_int(PWM_PATH "/pwm0/enable", 1);

        backlight_hw_brightness(backlight_brightness);
    }

    backlight_on_status = true;
}

void backlight_hw_off(void)
{
    sysfs_set_int(GPIO_PATH "/export", 4);
    sysfs_set_string(GPIO_PATH "/gpio4/direction", "out");
    sysfs_set_int(GPIO_PATH "/gpio4/value", 0);
    sysfs_set_int(GPIO_PATH "/unexport", 4);

    backlight_on_status = false;
}

void backlight_hw_brightness(int brightness)
{
    if (brightness > MAX_BRIGHTNESS_SETTING)
        brightness = MAX_BRIGHTNESS_SETTING;

    if (brightness < 0)
        brightness = MIN_BRIGHTNESS_SETTING;

    /* Set on sharedmem */
    SetKeyShm(&shminfo, 1, brightness);

    /* Set on PWM */
    int pwm_brightness = brightness == 0 ? 10 : brightness * 10;
    sysfs_set_int(PWM_PATH "/pwm0/duty_cycle", pwm_brightness);
}
