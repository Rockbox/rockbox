/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2026 by Marcin Bukat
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

#include <SDL.h>
#include "button.h"
#include "buttonmap.h"

/* The keyboard layout of the Agptek Rocker, which has the same keys; the
 * hold switch is the simulator's own key (h) */
int key_to_button(int keyboard_button)
{
    int new_btn = BUTTON_NONE;
    switch (keyboard_button)
    {
        case SDLK_KP_4:
        case SDLK_LEFT:
            new_btn = BUTTON_LEFT;
            break;
        case SDLK_KP_6:
        case SDLK_RIGHT:
            new_btn = BUTTON_RIGHT;
            break;
        case SDLK_KP_8:
        case SDLK_UP:
            new_btn = BUTTON_UP;
            break;
        case SDLK_KP_2:
        case SDLK_DOWN:
            new_btn = BUTTON_DOWN;
            break;
        case SDLK_ESCAPE:
            new_btn = BUTTON_POWER;
            break;
        case SDLK_KP_PLUS:
        case SDLK_EQUALS:
            new_btn = BUTTON_VOLUP;
            break;
        case SDLK_KP_MINUS:
        case SDLK_MINUS:
            new_btn = BUTTON_VOLDOWN;
            break;
        case SDLK_KP_ENTER:
        case SDLK_RETURN:
        case SDLK_SPACE:
        case SDLK_INSERT:
        case SDLK_KP_5:
            new_btn = BUTTON_SELECT;
            break;
    }
    return new_btn;
}

/* Select below the screen with the arrow keys around it, the volume
 * rocker high and Power low on the right edge, the hold switch low on the
 * left edge. Select comes first: the first area a click
 * falls in wins. */
struct button_map bm[] = {
    { SDLK_RETURN,      173, 509, 22, "Select" },
    { SDLK_UP,          173, 452, 24, "Up" },
    { SDLK_DOWN,        173, 566, 24, "Down" },
    { SDLK_LEFT,        116, 509, 24, "Left" },
    { SDLK_RIGHT,       230, 509, 24, "Right" },
    { SDLK_KP_PLUS,     334, 106, 16, "Volume +" },
    { SDLK_KP_MINUS,    334, 170, 16, "Volume -" },
    { SDLK_ESCAPE,      334, 472, 14, "Power" },
    { SDLK_h,            10, 473, 16, "Hold" },
    { 0, 0, 0, 0, "None" }
};
