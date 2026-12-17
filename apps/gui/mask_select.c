/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 * Copyright (C) 2026 William Wilgus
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
#include <string.h>
#include "lang.h"
#include "language.h"
#include "list.h"
#include "plugin.h" /* global_settings */
#include "mask_select.h"
#include "talk.h"
#include "splash.h"

struct mask_list
{
    const struct s_mask_items *items;
    bool *items_enabled;
    int count;
};

/* simplelist uses this callback to change the state of the items */
static int item_action_callback(int action, struct gui_synclist *list)
{
    struct mask_list *data = list->data;
    int index = list->selected_item;

    if (action == ACTION_STD_OK && index < data->count)
    {
        data->items_enabled[index] = !data->items_enabled[index];

        if (global_settings.talk_menu)
            talk_id(data->items_enabled[index] ? LANG_ON : LANG_OFF, false);

        return ACTION_REDRAW; /* don't exit on selection of mask item, keep looping.. */
    }
    return action;
}

static const char *item_get_name(int selected_item, void *user_data, char *buffer, size_t buffer_len)
{
    struct mask_list *data = user_data;
    buffer[0] = '\0';
    char *fmt, *name;

    if (selected_item >= data->count)
    {
        fmt = "[%s]";
        name = (selected_item == data->count ? str(LANG_SAVE) : str(LANG_CANCEL_0));
    }
    else
    {
        fmt = "%s";
        name = P2STR((const unsigned char *)data->items[selected_item].name);
        /* state of selection needs icons so if icons are disabled use text*/
        if (!global_settings.show_icons)
        {
            if (data->items_enabled[selected_item])
                fmt = "+%s";
            else
                fmt = "  %s";
        }
    }

    snprintf(buffer, buffer_len, fmt, name);
    return buffer;
}

static enum themable_icons item_get_icon(int selected_item, void *user_data)
{
    struct mask_list *data = user_data;

    if (selected_item < data->count && data->items_enabled[selected_item])
        return Icon_Submenu;
    return Icon_NOICON;
}

static int item_get_talk(int selected_item, void *user_data)
{
    struct mask_list *data = user_data;

    if (global_settings.talk_menu)
    {
        if (selected_item >= data->count)
        {
            if (selected_item == data->count)
                talk_id(LANG_SAVE, true);
            else if (selected_item > data->count)
                talk_id(LANG_CANCEL_0, true);
            return 0;
        }

        const char *name = data->items[selected_item].name;
        long id = P2ID((const unsigned char *)name);

        if (id >= 0)
            talk_id(id, true);
        else
            talk_spell(name, true);

        talk_id(VOICE_PAUSE, true);
        talk_id(data->items_enabled[selected_item] ? LANG_ON : LANG_OFF, true);
    }

    return 0;
}

/* supply your original mask, the page header (ie. User do this..), mask items
    and count, they will be selected automatically if the mask includes
    them. If user selects new items and chooses to save settings
    new mask returned otherwise, original is returned
*/
int mask_select(int mask, const unsigned char *headermsg, struct s_mask_items *mask_items, size_t items)
{
    struct simplelist_info info;
    /* each items selection state. */
    bool enabled[items];
    /*Are arrays declared like this a gcc-ism?; C99+ has it..*/
    struct mask_list data = {.items = mask_items, .items_enabled = enabled, .count = items};

    /* mark the currently selected items in the list */
    for (size_t i = 0;i < items;i++)
        enabled[i] = ((mask_items[i].bit_value & mask)!= 0);

    simplelist_info_init(&info, P2STR(headermsg), items + 2, &data); /* +2 for save and cancel */
    info.get_name        = item_get_name;
    info.action_callback = item_action_callback;
    info.get_icon        = item_get_icon;
    info.get_talk        = item_get_talk;
    simplelist_show_list(&info);

    if (info.selection > (int)items)
    {
        splash(HZ/2, ID2P(LANG_CANCEL));
        return mask;
    }

    /* Calculate the new mask */
    int ret = 0;
    for (size_t i = 0; i < items; i++)
    {
        if (enabled[i])
            ret |= mask_items[i].bit_value;
    }
    return ret;
}
