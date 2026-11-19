/*
 * Rockbox virtual platform (RBVP): keys. Rockbox polls them from the tick.
 */
#include "system.h"
#include "button.h"

void button_init_device(void)
{
}

bool button_hold(void)
{
    return !!(KEYS_REG(RBVP_KEYS_STATE) & RBVP_KEY_LOCK);
}

int button_read_device(void)
{
    uint32_t state = KEYS_REG(RBVP_KEYS_STATE);

    if(state & RBVP_KEY_LOCK)
        return BUTTON_NONE;

    return state & BUTTON_MAIN;
}
