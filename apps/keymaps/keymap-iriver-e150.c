/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2017 Marcin Bukat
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

#include "config.h"
#include "action.h"
#include "button.h"
#include "settings.h"

/* The keys leave a screen the same way everywhere: Left goes back one
 * level, where Left has another use (WPS, radio, pitch, quick screen,
 * keyboard) Power leaves. Power in the menus and settings goes to the main
 * menu, in the main menu back to where it was called from; between the WPS
 * and the browser it switches. Held Power switches the player off. */

/* {Action Code,    Button code,    Prereq button code } */
static const struct button_mapping button_context_standard[]  = {
    { ACTION_STD_PREV,        BUTTON_UP,                         BUTTON_NONE },
    { ACTION_STD_PREVREPEAT,  BUTTON_UP|BUTTON_REPEAT,           BUTTON_NONE },
    { ACTION_STD_NEXT,        BUTTON_DOWN,                       BUTTON_NONE },
    { ACTION_STD_NEXTREPEAT,  BUTTON_DOWN|BUTTON_REPEAT,         BUTTON_NONE },
    { ACTION_STD_OK,          BUTTON_SELECT|BUTTON_REL,          BUTTON_SELECT },
    { ACTION_STD_OK,          BUTTON_RIGHT,                      BUTTON_NONE },
    { ACTION_STD_CANCEL,      BUTTON_LEFT,                       BUTTON_NONE },
    { ACTION_STD_CONTEXT,     BUTTON_SELECT|BUTTON_REPEAT,       BUTTON_SELECT },
    { ACTION_STD_MENU,        BUTTON_POWER,                      BUTTON_NONE },

    LAST_ITEM_IN_LIST
}; /* button_context_standard */

/* the track info, pitch, playlist and bookmarks are in the context menu */
static const struct button_mapping button_context_wps[]  = {
    { ACTION_WPS_PLAY,     BUTTON_SELECT|BUTTON_REL,        BUTTON_SELECT },
    { ACTION_WPS_SEEKBACK, BUTTON_LEFT|BUTTON_REPEAT, BUTTON_NONE },
    { ACTION_WPS_SEEKFWD,  BUTTON_RIGHT|BUTTON_REPEAT, BUTTON_NONE },
    { ACTION_WPS_STOPSEEK, BUTTON_LEFT|BUTTON_REL,    BUTTON_LEFT|BUTTON_REPEAT },
    { ACTION_WPS_STOPSEEK, BUTTON_RIGHT|BUTTON_REL,    BUTTON_RIGHT|BUTTON_REPEAT },
    { ACTION_WPS_SKIPNEXT, BUTTON_RIGHT|BUTTON_REL,    BUTTON_RIGHT },
    { ACTION_WPS_SKIPPREV, BUTTON_LEFT|BUTTON_REL,    BUTTON_LEFT },
    { ACTION_WPS_STOP,     BUTTON_SELECT|BUTTON_REPEAT,     BUTTON_SELECT },
    { ACTION_WPS_VOLDOWN,   BUTTON_VOLDOWN,                  BUTTON_NONE },
    { ACTION_WPS_VOLDOWN,   BUTTON_VOLDOWN|BUTTON_REPEAT,    BUTTON_NONE },
    { ACTION_WPS_VOLUP,     BUTTON_VOLUP,                   BUTTON_NONE },
    { ACTION_WPS_VOLUP,     BUTTON_VOLUP|BUTTON_REPEAT,     BUTTON_NONE },
    { ACTION_WPS_CONTEXT,       BUTTON_DOWN|BUTTON_REL,       BUTTON_DOWN },
    { ACTION_WPS_QUICKSCREEN,   BUTTON_DOWN|BUTTON_REPEAT,    BUTTON_DOWN },
    { ACTION_WPS_MENU,          BUTTON_UP|BUTTON_REL,         BUTTON_UP },
    /* Power alone (on release) goes to the browser, with another button
     * it sets the A-B markers */
    { ACTION_WPS_BROWSE,         BUTTON_POWER|BUTTON_REL,    BUTTON_POWER },
    { ACTION_WPS_ABSETA_PREVDIR, BUTTON_POWER|BUTTON_LEFT,   BUTTON_POWER },
    { ACTION_WPS_ABSETB_NEXTDIR, BUTTON_POWER|BUTTON_RIGHT,  BUTTON_POWER },
    { ACTION_WPS_ABRESET,        BUTTON_POWER|BUTTON_SELECT, BUTTON_POWER },

    LAST_ITEM_IN_LIST
}; /* button_context_wps */

static const struct button_mapping button_context_settings[] = {
    { ACTION_SETTINGS_INC,      BUTTON_VOLUP,                BUTTON_NONE },
    { ACTION_SETTINGS_INCREPEAT,BUTTON_VOLUP|BUTTON_REPEAT,  BUTTON_NONE },
    { ACTION_SETTINGS_DEC,      BUTTON_VOLDOWN,               BUTTON_NONE },
    { ACTION_SETTINGS_DECREPEAT,BUTTON_VOLDOWN|BUTTON_REPEAT, BUTTON_NONE },
    LAST_ITEM_IN_LIST__NEXTLIST(CONTEXT_STD),
}; /* button_context_settings */

#ifdef HAVE_RECORDING
/* up/down select, vol+/- change, select starts/pauses, held select starts
 * a new file, left leaves */
static const struct button_mapping button_context_recscreen[] = {
    { ACTION_REC_PAUSE,         BUTTON_SELECT|BUTTON_REL,     BUTTON_SELECT },
    { ACTION_REC_NEWFILE,       BUTTON_SELECT|BUTTON_REPEAT,  BUTTON_SELECT },
    LAST_ITEM_IN_LIST__NEXTLIST(CONTEXT_SETTINGS),
}; /* button_context_recscreen */
#endif

#if CONFIG_TUNER
/* Left/Right step, hold to seek; Select presets, hold for the menu;
 * Up pause, hold to leave with the radio on; Down preset/scan mode;
 * Power stops the radio */
static const struct button_mapping button_context_radio[]  = {
    { ACTION_STD_PREV,          BUTTON_LEFT,                  BUTTON_NONE },
    { ACTION_STD_PREVREPEAT,    BUTTON_LEFT|BUTTON_REPEAT,    BUTTON_NONE },
    { ACTION_STD_NEXT,          BUTTON_RIGHT,                 BUTTON_NONE },
    { ACTION_STD_NEXTREPEAT,    BUTTON_RIGHT|BUTTON_REPEAT,   BUTTON_NONE },
    { ACTION_FM_PRESET,         BUTTON_SELECT|BUTTON_REL,     BUTTON_SELECT },
    { ACTION_FM_MENU,           BUTTON_SELECT|BUTTON_REPEAT,  BUTTON_SELECT },
    { ACTION_NONE,              BUTTON_SELECT,                BUTTON_NONE },
    { ACTION_FM_PLAY,           BUTTON_UP|BUTTON_REL,         BUTTON_UP },
    { ACTION_FM_EXIT,           BUTTON_UP|BUTTON_REPEAT,      BUTTON_UP },
    { ACTION_NONE,              BUTTON_UP,                    BUTTON_NONE },
    { ACTION_FM_MODE,           BUTTON_DOWN|BUTTON_REL,       BUTTON_DOWN },
    { ACTION_NONE,              BUTTON_DOWN,                  BUTTON_NONE },
    { ACTION_NONE,              BUTTON_DOWN|BUTTON_REPEAT,    BUTTON_NONE },
    { ACTION_FM_STOP,           BUTTON_POWER|BUTTON_REL,      BUTTON_POWER },
    { ACTION_NONE,              BUTTON_POWER,                 BUTTON_NONE },
    { ACTION_SETTINGS_INC,      BUTTON_VOLUP,                 BUTTON_NONE },
    { ACTION_SETTINGS_INCREPEAT,BUTTON_VOLUP|BUTTON_REPEAT,   BUTTON_NONE },
    { ACTION_SETTINGS_DEC,      BUTTON_VOLDOWN,               BUTTON_NONE },
    { ACTION_SETTINGS_DECREPEAT,BUTTON_VOLDOWN|BUTTON_REPEAT, BUTTON_NONE },

    LAST_ITEM_IN_LIST__NEXTLIST(CONTEXT_SETTINGS)
}; /* button_context_radio */
#endif

static const struct button_mapping button_context_list[]  = {
#ifdef HAVE_VOLUME_IN_LIST
    { ACTION_LIST_VOLUP,                BUTTON_VOLUP,                     BUTTON_NONE },
    { ACTION_LIST_VOLUP,                BUTTON_VOLUP|BUTTON_REPEAT,       BUTTON_NONE },
    { ACTION_LIST_VOLDOWN,              BUTTON_VOLDOWN,                   BUTTON_NONE },
    { ACTION_LIST_VOLDOWN,              BUTTON_VOLDOWN|BUTTON_REPEAT,     BUTTON_NONE },
#endif
    LAST_ITEM_IN_LIST__NEXTLIST(CONTEXT_STD)
}; /* button_context_list */

/* the browser, the playlist viewer and the simple lists: Power goes to the
 * WPS (the WPS Power goes back to the browser), Left at the top of the
 * browser to the main menu */
static const struct button_mapping button_context_tree[]  = {
    { ACTION_TREE_WPS,    BUTTON_POWER,                 BUTTON_NONE },

    LAST_ITEM_IN_LIST__NEXTLIST(CONTEXT_LIST),
}; /* button_context_tree */

static const struct button_mapping button_context_yesno[]  = {
    { ACTION_YESNO_ACCEPT,          BUTTON_SELECT,              BUTTON_NONE },

    LAST_ITEM_IN_LIST__NEXTLIST(CONTEXT_STD),
}; /* button_context_settings_yesno */

/* the arrows change the four settings, Select or Power leave */
static const struct button_mapping button_context_quickscreen[]  = {
    { ACTION_QS_TOP,     BUTTON_UP,                     BUTTON_NONE },
    { ACTION_QS_TOP,     BUTTON_UP|BUTTON_REPEAT,       BUTTON_NONE },
    { ACTION_QS_DOWN,    BUTTON_DOWN,                   BUTTON_NONE },
    { ACTION_QS_DOWN,    BUTTON_DOWN|BUTTON_REPEAT,     BUTTON_NONE },
    { ACTION_QS_LEFT,    BUTTON_LEFT,                   BUTTON_NONE },
    { ACTION_QS_LEFT,    BUTTON_LEFT|BUTTON_REPEAT,     BUTTON_NONE },
    { ACTION_QS_RIGHT,   BUTTON_RIGHT,                  BUTTON_NONE },
    { ACTION_QS_RIGHT,   BUTTON_RIGHT|BUTTON_REPEAT,    BUTTON_NONE },
    { ACTION_QS_VOLUP,   BUTTON_VOLUP,                  BUTTON_NONE },
    { ACTION_QS_VOLUP,   BUTTON_VOLUP|BUTTON_REPEAT,    BUTTON_NONE },
    { ACTION_QS_VOLDOWN, BUTTON_VOLDOWN,                BUTTON_NONE },
    { ACTION_QS_VOLDOWN, BUTTON_VOLDOWN|BUTTON_REPEAT,  BUTTON_NONE },
    { ACTION_STD_CANCEL, BUTTON_SELECT|BUTTON_REL,      BUTTON_SELECT },
    { ACTION_STD_CANCEL, BUTTON_POWER,                  BUTTON_NONE },

    LAST_ITEM_IN_LIST
}; /* button_context_quickscreen */

static const struct button_mapping button_context_pitchscreen[]  = {
    { ACTION_PS_INC_SMALL,      BUTTON_VOLUP,                BUTTON_NONE },
    { ACTION_PS_INC_BIG,        BUTTON_VOLUP|BUTTON_REPEAT,  BUTTON_NONE },
    { ACTION_PS_DEC_SMALL,      BUTTON_VOLDOWN,               BUTTON_NONE },
    { ACTION_PS_DEC_BIG,        BUTTON_VOLDOWN|BUTTON_REPEAT, BUTTON_NONE },
    { ACTION_PS_NUDGE_LEFT,     BUTTON_LEFT,               BUTTON_NONE },
    { ACTION_PS_NUDGE_LEFTOFF,  BUTTON_LEFT|BUTTON_REL,    BUTTON_NONE },
    { ACTION_PS_NUDGE_RIGHT,    BUTTON_RIGHT,              BUTTON_NONE },
    { ACTION_PS_NUDGE_RIGHTOFF, BUTTON_RIGHT|BUTTON_REL,   BUTTON_NONE },
    { ACTION_PS_TOGGLE_MODE,    BUTTON_DOWN,               BUTTON_NONE },
    { ACTION_PS_RESET,          BUTTON_SELECT,             BUTTON_NONE },
    { ACTION_PS_EXIT,           BUTTON_POWER,              BUTTON_NONE },
    { ACTION_PS_EXIT,           BUTTON_UP,                 BUTTON_NONE },
    { ACTION_PS_SLOWER,         BUTTON_LEFT|BUTTON_REPEAT, BUTTON_NONE },
    { ACTION_PS_FASTER,         BUTTON_RIGHT|BUTTON_REPEAT,BUTTON_NONE },
    
    LAST_ITEM_IN_LIST__NEXTLIST(CONTEXT_STD),
}; /* button_context_pitchscreen */

/* the arrows move in the picker (up from its top row into the text line,
 * left/right there move the cursor), Select enters, held Select is done,
 * Vol- deletes, Vol+ flips the page, Power aborts */
static const struct button_mapping button_context_keyboard[]  = {
    { ACTION_KBD_LEFT,         BUTTON_LEFT,                     BUTTON_NONE },
    { ACTION_KBD_LEFT,         BUTTON_LEFT|BUTTON_REPEAT,       BUTTON_NONE },
    { ACTION_KBD_RIGHT,        BUTTON_RIGHT,                    BUTTON_NONE },
    { ACTION_KBD_RIGHT,        BUTTON_RIGHT|BUTTON_REPEAT,      BUTTON_NONE },
    { ACTION_KBD_UP,           BUTTON_UP,                       BUTTON_NONE },
    { ACTION_KBD_UP,           BUTTON_UP|BUTTON_REPEAT,         BUTTON_NONE },
    { ACTION_KBD_DOWN,         BUTTON_DOWN,                     BUTTON_NONE },
    { ACTION_KBD_DOWN,         BUTTON_DOWN|BUTTON_REPEAT,       BUTTON_NONE },
    { ACTION_KBD_SELECT,       BUTTON_SELECT|BUTTON_REL,        BUTTON_SELECT },
    { ACTION_KBD_DONE,         BUTTON_SELECT|BUTTON_REPEAT,     BUTTON_SELECT },
    { ACTION_KBD_BACKSPACE,    BUTTON_VOLDOWN,                  BUTTON_NONE },
    { ACTION_KBD_BACKSPACE,    BUTTON_VOLDOWN|BUTTON_REPEAT,    BUTTON_NONE },
    { ACTION_KBD_PAGE_FLIP,    BUTTON_VOLUP,                    BUTTON_NONE },
    { ACTION_KBD_ABORT,        BUTTON_POWER,                    BUTTON_NONE },

    LAST_ITEM_IN_LIST
}; /* button_context_keyboard */

/* get_context_mapping returns a pointer to one of the above defined arrays depending on the context */
const struct button_mapping* get_context_mapping(int context)
{
    switch (context)
    {
        case CONTEXT_STD:
            return button_context_standard;
            
        case CONTEXT_WPS:
            return button_context_wps;

        case CONTEXT_LIST:
        case CONTEXT_MAINMENU:
        case CONTEXT_BOOKMARKSCREEN:
            return button_context_list;

        case CONTEXT_TREE:
            return button_context_tree;

        case CONTEXT_SETTINGS:
        case CONTEXT_SETTINGS_EQ:
        case CONTEXT_SETTINGS_TIME:
        case CONTEXT_SETTINGS_COLOURCHOOSER:
#ifdef HAVE_RECORDING
        case CONTEXT_SETTINGS_RECTRIGGER:
#endif
            return button_context_settings;

#if CONFIG_TUNER
        case CONTEXT_FM:
            return button_context_radio;
#endif

#ifdef HAVE_RECORDING
        case CONTEXT_RECSCREEN:
            return button_context_recscreen;
#endif

        case CONTEXT_YESNOSCREEN:
            return button_context_yesno;

        case CONTEXT_QUICKSCREEN:
            return button_context_quickscreen;

        case CONTEXT_PITCHSCREEN:
            return button_context_pitchscreen;

        case CONTEXT_KEYBOARD:
            return button_context_keyboard;

        default:
            return button_context_standard;
    } 
    return button_context_standard;
}

