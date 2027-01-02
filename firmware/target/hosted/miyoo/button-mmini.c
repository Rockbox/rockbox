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
 ***************************************************************************/

#include <SDL.h>
#include <linux/input.h>

#include "button.h"
#include "button-target.h"
#include "../sdl/system-sdl.h"

#include "misc.h"
#include "debug.h"
#include "miyoo-utils.h"

int button_map(int keycode)
{
    switch (keycode)
    {
        case KEY_ENTER:
            return BUTTON_START;

        case KEY_RIGHTCTRL:
            return BUTTON_SELECT;

        case KEY_ESC:
        case KEY_POWER:
            return BUTTON_POWER;

        case KEY_SPACE:
            return BUTTON_A;

        case KEY_LEFTCTRL:
            return BUTTON_B;

        case KEY_LEFTSHIFT:
            return BUTTON_X;

        case KEY_LEFTALT:
            return BUTTON_Y;

        case KEY_E:
            return BUTTON_L;

        case KEY_TAB:
            return BUTTON_L2;

        case KEY_T:
            return BUTTON_R;

        case KEY_BACKSPACE:
            return BUTTON_R2;

        case KEY_UP:
            return BUTTON_UP;

        case KEY_DOWN:
            return BUTTON_DOWN;

        case KEY_LEFT:
            return BUTTON_LEFT;

        case KEY_RIGHT:
            return BUTTON_RIGHT;

        case KEY_VOLUMEUP:
            return BUTTON_VOLUP;

        case KEY_VOLUMEDOWN:
            return BUTTON_VOLDOWN;

        default:
            return BUTTON_NONE;
    }
}

/* Required by system-sdl, only here handle quit events */
void gui_message_loop(void)
{
    SDL_Event event;

    while (SDL_WaitEvent(&event))
    {
        if (event.type == SDL_QUIT)
        {
            sdl_sys_quit();
        }
        else if (event.type == SDL_USEREVENT)
        {
            break;
        }
    }
}