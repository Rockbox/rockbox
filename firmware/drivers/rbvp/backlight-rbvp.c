/*
 * Rockbox virtual platform (RBVP): backlight. The LCD shows black while it is
 * off. There is no brightness control.
 */
#include "system.h"
#include "backlight-target.h"

#define BACKLIGHT_REG(off)  RBVP_REG(RBVP_BACKLIGHT_BASE, off)

bool backlight_hw_init(void)
{
    backlight_hw_on();
    return true;
}

void backlight_hw_on(void)
{
    BACKLIGHT_REG(RBVP_BACKLIGHT_CTRL) = RBVP_BACKLIGHT_CTRL_ON;
}

void backlight_hw_off(void)
{
    BACKLIGHT_REG(RBVP_BACKLIGHT_CTRL) = 0;
}
