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

#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include "powermgmt.h"
#include "sysfs.h"
#include "power.h"
#include "debug.h"
#include "tick.h"
#include "miyoo-utils.h"

#define SARADC_IOC_MAGIC 'a'
#define IOCTL_SAR_INIT _IO(SARADC_IOC_MAGIC, 0)
#define IOCTL_SAR_SET_CHANNEL_READ_VALUE _IO(SARADC_IOC_MAGIC, 1)

typedef struct {
    int channel_value;
    int adc_value;
} sar_adc_config_read;

static const char * const miyoo354_axp_bin = "/customer/app/axp_test";

/* System handles powering off */
unsigned short battery_level_disksafe = 0;
unsigned short battery_level_shutoff = 0;

/* voltages (millivolt) of 0%, 10%, ... 100% when charging disabled */
unsigned short percent_to_volt_discharge[11] = { };

/* voltages (millivolt) of 0%, 10%, ... 100% when charging enabled */
unsigned short percent_to_volt_charge[11] = { };

// Limit with ticks
static long last_tick = 0;
static bool last_power = false;

bool _charging_state_miyoo283(void)
{
    int state = 0;

    if (!sysfs_get_int(GPIO_PATH "/gpio59/value", &state))
    {
        sysfs_set_int(GPIO_PATH "/export", 59);
        sysfs_set_string(GPIO_PATH "/gpio59/direction", "in");
        sysfs_get_int(GPIO_PATH "/gpio59/value", &state);
    }

    return state == 1 ? true : false;
}

bool _charging_state_miyoo354(void)
{
    char line[48];
    int state;

    FILE *fp = popen(miyoo354_axp_bin, "r");

    if(fp == NULL)
    {
        DEBUGF("ERROR %s: Can not open %s for reading.\n", __func__, miyoo354_axp_bin);
        return false;
    }

    if (fgets(line, sizeof(line), fp) != NULL)
    {
        if(sscanf(line, "{\"battery\":%*d, \"voltage\":%*d, \"charging\":%d}", &state) == EOF)
        {
            DEBUGF("ERROR %s: Read failed for %s.\n", __func__, miyoo354_axp_bin);
            return false;
        }
    }
    else
    {
        state = false;
    }

    fclose(fp);

    if (state == 3)
        return true;

    return false;
}

bool charging_state(void)
{
    if ((current_tick - last_tick) > HZ/2)
    {
        last_tick = current_tick;

        if (is_miyoo354)
            last_power = _charging_state_miyoo354();
        else
            last_power = _charging_state_miyoo283();
    }

    return last_power;
}

unsigned int power_input_status(void)
{
    bool present = false;

    if (is_miyoo354)
        present = _charging_state_miyoo354();
    else
        present = _charging_state_miyoo283();

    return present ? POWER_INPUT_USB_CHARGER : POWER_INPUT_NONE;
}

/* Based on https://github.com/spruceUI/sprigUI/blob/development/build/read_battery.c */
int _battery_level_miyoo283(void)
{
    int sar_fd = open("/dev/sar", O_WRONLY);
    if (sar_fd < 0)
    {
        DEBUGF("Failed to open /dev/sar\n");
        return -1;
    }

    if (ioctl(sar_fd, IOCTL_SAR_INIT, NULL) < 0)
    {
        DEBUGF("IOCTL_SAR_INIT failed\n");
        close(sar_fd);
        return -1;
    }

    sar_adc_config_read adc_cfg = {0, 0};
    if (ioctl(sar_fd, IOCTL_SAR_SET_CHANNEL_READ_VALUE, &adc_cfg) < 0)
    {
        DEBUGF("IOCTL_SAR_SET_CHANNEL_READ_VALUE failed\n");
        close(sar_fd);
        return -1;
    }

    int adc = adc_cfg.adc_value;
    int level = 0;

    if (adc >= 528)
        level = adc - 478;
    else if (adc >= 512)
        level = (int)(adc * 2.125 - 1068);
    else if (adc >= 480)
        level = (int)(adc * 0.51613 - 243.742);
    else
        level = 0;

    if (level < 0) level = 0;
    if (level > 100) level = 100;

    close(sar_fd);

    return level;
}

int _battery_level_miyoo354(void)
{
    char line[48];
    int level;

    FILE *fp = popen(miyoo354_axp_bin, "r");

    if (fp == NULL) {
        DEBUGF("ERROR %s: Can not open %s for reading.\n", __func__, miyoo354_axp_bin);
        return -1;
    }

    if (fgets(line, sizeof(line), fp) != NULL)
    {
        if(sscanf(line, "{\"battery\":%d, \"voltage\":%*d, \"charging\":%*d}", &level) == EOF)
        {
            DEBUGF("ERROR %s: Read failed for %s.\n", __func__, miyoo354_axp_bin);
            return -1;
        }
    }
    else
    {
        level = -1;
    }

    pclose(fp);

    return level;
}

int _battery_level(void)
{
    if (is_miyoo354)
        return _battery_level_miyoo354();
    else
        return _battery_level_miyoo283();
}