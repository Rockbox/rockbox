/*
 * Rockbox virtual platform (RBVP): buttons use the AGPTEK_ROCKER_PAD names, so
 * the existing keymap and plugin key definitions apply. The values match
 * RBVP_KEY_* in rbvp-regs.h.
 */
#ifndef _BUTTON_TARGET_H_
#define _BUTTON_TARGET_H_

#include <stdbool.h>
#include "config.h"

#define BUTTON_LEFT                 0x00000001
#define BUTTON_RIGHT                0x00000002
#define BUTTON_UP                   0x00000004
#define BUTTON_DOWN                 0x00000008
#define BUTTON_SELECT               0x00000010
#define BUTTON_VOLDOWN              0x00000020
#define BUTTON_VOLUP                0x00000040
#define BUTTON_POWER                0x00000080

#define BUTTON_MAIN                 0x000000ff

/* Software power-off */
#define POWEROFF_BUTTON BUTTON_POWER
#define POWEROFF_COUNT 25

#endif /* _BUTTON_TARGET_H_ */
