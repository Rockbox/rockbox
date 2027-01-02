/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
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

#include "file.h"
#include "sysfs.h"
#include "debug.h"
#include "miyoo-utils.h"
#include "filesystem-unix.h"

MI_AO_GetVolume_t MI_AO_GetVolume;
MI_AO_SetVolume_t MI_AO_SetVolume;

static const char * const sys_vol_path = ROCKBOX_DIR"/sys_volume";

bool is_miyoo354;

bool os_file_exists(const char *ospath);

void miyoo_init(void)
{
    /* Set model */
    is_miyoo354 = os_file_exists("/customer/app/axp_test");

    /* Setup volume funcions */
    void *libmi_ao = dlopen("/config/lib/libmi_ao.so", RTLD_LAZY);

    if(!libmi_ao)
    {
        DEBUGF("Failed to load libmi_ao.so: %s\n", dlerror());
        return;
    }

    MI_AO_GetVolume = (MI_AO_GetVolume_t)dlsym(libmi_ao, "MI_AO_GetVolume");
    MI_AO_SetVolume = (MI_AO_SetVolume_t)dlsym(libmi_ao, "MI_AO_SetVolume");

    if(!MI_AO_GetVolume || !MI_AO_SetVolume)
    {
        DEBUGF("Failed to find symbols\n");
        return;
    }

    /* Store system volume in a file to restore it when rockbox exits */
    signed int sys_vol;
    MI_AO_GetVolume(0, &sys_vol);

    if (sys_vol > 10)
        sys_vol = -35;

    if (sys_vol < -60)
        sys_vol = -60;

    int fd;
    fd = open(sys_vol_path, O_CREAT|O_WRONLY|O_TRUNC, 0666);

    fdprintf(fd, "%d", sys_vol);
    close(fd);

    /* Set system volume to max so it only changes in rockbox */
    MI_AO_SetVolume(0, 0);
}

void reset_system_volume(void)
{
    signed int sys_vol = 0;
    sysfs_get_int(sys_vol_path, &sys_vol);

    MI_AO_SetVolume(0, sys_vol);
}