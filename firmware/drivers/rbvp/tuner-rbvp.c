/*
 * Rockbox virtual platform (RBVP): FM tuner. The device has a fixed set of
 * stations and hands over RDS already decoded, so this driver pushes it. Rockbox
 * forgets RDS that is not renewed within 10 seconds, so, like a station
 * repeating its RDS, the driver pushes it again every second.
 */
#include "system.h"
#include "tuner.h"
#include "power.h"
#include "rds.h"
#include "kernel.h"
#include <string.h>

static void ctrl_set(uint32_t bits, bool on)
{
    if(on)
        RADIO_REG(RBVP_RADIO_CTRL) |= bits;
    else
        RADIO_REG(RBVP_RADIO_CTRL) &= ~bits;
}

/* The device holds one character per register. */
static void read_text(unsigned base, char *buf, int len)
{
    for(int i = 0; i < len; i++)
        buf[i] = RBVP_REG(RBVP_RADIO_BASE, base + i * 4);
    buf[len] = '\0';
}

/* Hand the tuned station's RDS to the RDS layer, if it has any. */
static void push_rds(void)
{
    char name[RBVP_RADIO_NAME_LEN + 1];
    char text[RBVP_RADIO_TEXT_LEN + 1];

    if(!(RADIO_REG(RBVP_RADIO_STATUS) & RBVP_RADIO_STATUS_RDS))
        return;

    read_text(RBVP_RADIO_NAME(0), name, RBVP_RADIO_NAME_LEN);
    read_text(RBVP_RADIO_TEXT(0), text, RBVP_RADIO_TEXT_LEN);
    rds_push_info(RDS_INFO_PS, (uintptr_t)name, strlen(name));
    rds_push_info(RDS_INFO_RT, (uintptr_t)text, strlen(text));
}

/* Runs from the kernel tick, once a second while the tuner is on. */
static void rds_tick(void)
{
    static int count;

    if(++count < HZ || !tuner_powered())
        return;

    count = 0;
    push_rds();
}

static void tune(int freq)
{
    /* Keep the tick from pushing the old station's RDS meanwhile. */
    int oldlevel = disable_irq_save();

    RADIO_REG(RBVP_RADIO_FREQ) = freq;
    rds_reset();
    push_rds();
    restore_irq(oldlevel);
}

bool tuner_power(bool status)
{
    bool old = tuner_powered();

    ctrl_set(RBVP_RADIO_CTRL_POWER, status);
    return old;
}

bool tuner_powered(void)
{
    return !!(RADIO_REG(RBVP_RADIO_CTRL) & RBVP_RADIO_CTRL_POWER);
}

void rbvp_tuner_init(void)
{
    rds_init();
    tick_add_task(rds_tick);
}

int rbvp_tuner_set(int setting, int value)
{
    switch(setting)
    {
    case RADIO_SLEEP:
        tuner_power(!value);
        break;
    case RADIO_FREQUENCY:
        tune(value);
        break;
    case RADIO_SCAN_FREQUENCY:
        tune(value);
        return rbvp_tuner_get(RADIO_TUNED);
    case RADIO_MUTE:
        ctrl_set(RBVP_RADIO_CTRL_MUTE, value);
        break;
    case RADIO_FORCE_MONO:
        ctrl_set(RBVP_RADIO_CTRL_MONO, value);
        break;
    default:
        return -1;
    }
    return 1;
}

int rbvp_tuner_get(int setting)
{
    uint32_t status = RADIO_REG(RBVP_RADIO_STATUS);

    switch(setting)
    {
    case RADIO_PRESENT:
        return 1;
    case RADIO_TUNED:
        return !!(status & RBVP_RADIO_STATUS_TUNED);
    case RADIO_STEREO:
        return !!(status & RBVP_RADIO_STATUS_STEREO);
    case RADIO_RSSI:
        return RADIO_REG(RBVP_RADIO_RSSI);
    case RADIO_RSSI_MIN:
        return 0;
    case RADIO_RSSI_MAX:
        return RBVP_RADIO_RSSI_MAX;
    default:
        return -1;
    }
}
