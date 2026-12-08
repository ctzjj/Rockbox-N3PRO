/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\__/  \/   \/   \/
 *
 * Native LVGL menu engine -- a rendering drop-in for the classic
 * apps/menu.c do_menu().  Item order, visibility rules, callbacks and
 * handlers are the stock ones; only the drawing is ours.  It also
 * replaces the classic option_screen() so MT_SETTING items stay native.
 *
 * This is a BLOCKING engine: it pumps the UI loop until the user acts,
 * so it must only be reached from an lvgui_run_job() context (menu.c
 * diverts do_menu() here under HAVE_LVGL_UI + lvgui_in_job()).
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This software is distributed on an "AS IS" basis, WITHOUT WARRANTY OF ANY
 * KIND, either express or implied.  See the License for the specific
 * language governing permissions and limitations under the License.
 *
 ****************************************************************************/

#include "config.h"

#ifdef HAVE_LVGL_UI

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "lvgl.h"
#include "lvgl_ui.h"
#include "ui_theme.h"
#include "ui_widgets.h"
#include "ui_backend.h"
#include "ui_stock.h"
#include "menus/eq_menu.h"

#include "system.h"
#include "settings.h"
#include "settings_list.h"
#include "menu.h"
#include "option_select.h"
#include "lang.h"
#include "gui/splash.h"
#include "sound.h"
#include "string-extra.h"
#include "root_menu.h"
#include "dir.h"
#include "file.h"
#include "tree.h"
#include "filetypes.h"
#include "touchscreen.h"
#include "netfm_stream.h"
#include "cuesheet.h"
#include "dlna/dlna_stream.h"
#include "dlna/dlna_output.h"
#include <math.h>

#define MAX_MENUS 8
#define MAX_MENU_ITEMS 64

/* ---- shared event state (UI is single threaded) ------------------------ */
static int  g_menu_row;      /* clicked row (0-based), -1 = none          */
static lv_obj_t *g_menu_scr;   /* current menu screen (rebuilt in place)    */
static bool g_menu_cancel;   /* the scrim (outside the card) was tapped   */
/* a settings change rebuilt the whole UI (theme/font size): unwind the menu
 * stack without touching the screens that shell_nav_home() removed */
static bool g_menu_abort;
/* a picker popped itself; rebuild this menu level once the pop lands */
static bool g_menu_rebuild;
/* a menu loop is waiting for input (edge-swipe back = cancel a level) */
static bool g_menu_active;
/* level direction for the next in-place rebuild: +1 descending into a
 * submenu, -1 returning to the parent, 0 = plain rebuild (no slide) */
static int  g_menu_dir;

bool lvgui_menu_cancel(void)
{
    if (!g_menu_active)
        return false;
    /* A picker/option screen is on top of the menu: this swipe means
     * "leave that screen", so let the caller pop the stack instead of
     * cancelling the menu level underneath (which left the picker open). */
    if (g_menu_scr && lv_scr_act() != g_menu_scr)
        return false;
    g_menu_cancel = true;
    return true;
}

static lv_obj_t *g_menu_list;   /* rows of the live level only */

static void menu_row_cb(lv_event_t *e)
{
    /* during a level slide the outgoing list is still on screen; its rows
     * must not answer for the new level */
    if (lv_obj_get_parent(lv_event_get_current_target(e)) != g_menu_list)
        return;
    g_menu_row = (int)(intptr_t)lv_event_get_user_data(e);
}

static void menu_scrim_cb(lv_event_t *e)
{
    (void)e;
    g_menu_cancel = true;
}

/* Home asked every session to close: leave without rebuilding a level.
 * The wait loop spins on g_menu_cancel, so that is what wakes it; the
 * abort flag is checked first at the top of the loop. */
static void menu_session_cancel(void)
{
    g_menu_abort = true;
    g_menu_cancel = true;
    g_menu_row = -1;
}

/* ---- callbacks / labels (mirror apps/menu.c) --------------------------- */

static int empty_menu_cb(int action, const struct menu_item_ex *it,
                         struct gui_synclist *l)
{
    (void)it; (void)l;
    return action;
}

static menu_callback_type menu_get_cb(const struct menu_item_ex *m)
{
    menu_callback_type cb;
    if (m->flags & (MENU_HAS_DESC | MENU_DYNAMIC_DESC))
        cb = m->callback_and_desc->menu_callback;
    else
        cb = m->menu_callback;
    return cb ? cb : empty_menu_cb;
}

static bool menu_item_visible(const struct menu_item_ex *container, int i)
{
    menu_callback_type cb;
    const struct menu_item_ex *it;
    if ((container->flags & MENU_TYPE_MASK) == MT_RETURN_ID)
    {
        cb = menu_get_cb(container);
        it = (const struct menu_item_ex *)(intptr_t)i;
    }
    else
    {
        it = container->submenus[i];
        cb = menu_get_cb(it);
    }
    return cb(ACTION_REQUEST_MENUITEM, it, NULL) != ACTION_EXIT_MENUITEM;
}

static const char *menu_item_label(const struct menu_item_ex *container, int i,
                                   char *buf, size_t bufsz)
{
    int type = container->flags & MENU_TYPE_MASK;
    const struct menu_item_ex *item;

    if (type == MT_RETURN_ID)
    {
        if (container->flags & MENU_DYNAMIC_DESC)
            return container->menu_get_name_and_icon->list_get_name(i,
                container->menu_get_name_and_icon->list_get_name_data,
                buf, bufsz);
        return P2STR((unsigned char *)container->strings[i]);
    }

    item = container->submenus[i];
    if ((item->flags & MENU_DYNAMIC_DESC) && (type != MT_SETTING_W_TEXT))
        return item->menu_get_name_and_icon->list_get_name(i,
            item->menu_get_name_and_icon->list_get_name_data, buf, bufsz);

    int itype = item->flags & MENU_TYPE_MASK;
    if (itype == MT_SETTING || itype == MT_SETTING_W_TEXT)
    {
        const struct settings_list *v = find_setting(item->variable);
        return v ? (const char *)str(v->lang_id) : "Not Done yet!";
    }
    return P2STR(item->callback_and_desc->desc);
}

static const char *menu_title(const struct menu_item_ex *menu, char *buf,
                              size_t bufsz)
{
    if (menu->flags & MENU_HAS_DESC)
        return P2STR(menu->callback_and_desc->desc);
    if (menu->flags & MENU_DYNAMIC_DESC)
        return menu->menu_get_name_and_icon->list_get_name(-1,
            menu->menu_get_name_and_icon->list_get_name_data, buf, bufsz);
    return "";
}

/* ---- build the glass sheet for one menu level --------------------------- */
/* Returns the full-screen scrim (owns the card); fills vis[] with the
 * ORIGINAL menu indices of the visible rows and *nvis with their count. */
/* stock gui/icon.h id (or one of our private negative pseudo-ids) mapped
 * to an LVGL glyph; NULL when nothing fits. Shared with the simplelist
 * hook (list.c) via lvgl_ui.h. */
/* Home-style tiles show the first character of the row label.  Copies the
 * first UTF-8 code point (1..4 bytes) of s into out. */
void lvgui_first_char(const char *s, char *out, size_t sz)
{
    out[0] = '\0';
    if (!s || !*s || sz < 2)
        return;
    unsigned char c = (unsigned char)s[0];
    int n = 1;
    if (c >= 0xf0)
        n = 4;
    else if (c >= 0xe0)
        n = 3;
    else if (c >= 0xc0)
        n = 2;
    for (int k = 1; k < n; k++)       /* truncated sequence (end of string) */
        if (!s[k])
        {
            n = k;
            break;
        }
    if ((size_t)n >= sz)
        n = (int)sz - 1;
    memcpy(out, s, n);
    out[n] = '\0';
}

/* Maps a stock icon id (or a private negative pseudo id) to a glyph and a
 * home-palette colour index (icon_grad[] in ui_shell.c: 0 amber, 1 pink,
 * 2 teal, 3 blue, 4 green, 5 aqua) so list icons match the home rows. */
const char *lvgui_menu_icon(int icon_id, int *grad)
{
    if (grad)
        *grad = 4;                       /* default: settings green */
#define GI(g) do { if (grad) *grad = (g); } while (0)
    switch (icon_id)
    {
        case Icon_Audio:            GI(0); return LV_SYMBOL_AUDIO;
        case Icon_Folder:           GI(2); return LV_SYMBOL_DRIVE;
        case Icon_Playlist:         GI(1); return LV_SYMBOL_LIST;
        case Icon_Submenu:          GI(3); return LV_SYMBOL_LIST;
        case Icon_Submenu_Entered:  GI(1); return LV_SYMBOL_LIST;
        case Icon_Wps:              GI(5); return LV_SYMBOL_IMAGE;
        case Icon_Firmware:         GI(0); return LV_SYMBOL_REFRESH;
        case Icon_Font:             GI(2); return LV_SYMBOL_FILE;
        case Icon_Language:         GI(2); return LV_SYMBOL_FILE;
        case Icon_Config:           GI(4); return LV_SYMBOL_FILE;
        case Icon_Plugin:           GI(3); return LV_SYMBOL_DRIVE;
        case Icon_Bookmark:         GI(1); return LV_SYMBOL_LIST;
        case Icon_Preset:           GI(0); return LV_SYMBOL_AUDIO;
        case Icon_Queued:           GI(1); return LV_SYMBOL_LIST;
        case Icon_Moving:           GI(1); return LV_SYMBOL_NEXT;
        case Icon_Keyboard:         GI(4); return LV_SYMBOL_SETTINGS;
        case Icon_Menu_setting:     GI(4); return LV_SYMBOL_SETTINGS;
        case Icon_General_settings_menu: GI(4); return LV_SYMBOL_SETTINGS;
        case Icon_Menu_functioncall: GI(5); return LV_SYMBOL_PLAY;
        case Icon_System_menu:      GI(3); return LV_SYMBOL_SETTINGS;
        case Icon_Playback_menu:    GI(4); return LV_SYMBOL_PLAY;
        case Icon_Display_menu:     GI(5); return LV_SYMBOL_IMAGE;
        case Icon_Remote_Display_menu: GI(5); return LV_SYMBOL_IMAGE;
        case Icon_Radio_screen:     GI(0); return LV_SYMBOL_AUDIO;
        case Icon_Voice:            GI(1); return LV_SYMBOL_VOLUME_MAX;
        case Icon_Recording:        GI(2); return LV_SYMBOL_VIDEO;
        case Icon_file_view_menu:   GI(2); return LV_SYMBOL_DRIVE;
        case Icon_EQ:               GI(0); return LV_SYMBOL_AUDIO;
        case Icon_Rockbox:          GI(4); return LV_SYMBOL_HOME;
        default:                    break;
    }
#undef GI
#define GI(g) do { if (grad) *grad = (g); } while (0)
    switch (-icon_id)                 /* private pseudo ids */
    {
        case 1:  GI(4); return LV_SYMBOL_POWER;      /* on / off            */
        case 2:  GI(2); return LV_SYMBOL_WIFI;       /* wifi / web          */
        case 3:  GI(4); return LV_SYMBOL_BLUETOOTH;  /* bluetooth           */
        case 4:  GI(2); return LV_SYMBOL_REFRESH;    /* scan                */
        case 5:  GI(5); return LV_SYMBOL_EYE_OPEN;   /* status / info       */
        case 6:  GI(1); return LV_SYMBOL_TRASH;      /* reset / forget      */
        case 7:  GI(3); return LV_SYMBOL_KEYBOARD;   /* ssh terminal        */
        case 8:  GI(0); return LV_SYMBOL_AUDIO;      /* radio / stream      */
        case 9:  GI(1); return LV_SYMBOL_CLOSE;      /* cancel / disconnect */
        case 10: GI(4); return LV_SYMBOL_PLAY;       /* connect             */
        case 11: GI(5); return LV_SYMBOL_UPLOAD;     /* dlna push           */
        case 12: GI(1); return LV_SYMBOL_LIST;       /* bookmark row        */
        default: return NULL;
    }
#undef GI
}

static lv_obj_t *menu_build(const struct menu_item_ex *menu, const char *title,
                            int *vis, int *nvis, int selected)
{
    /* A Home press may land while this level is being built: the cancel
     * flags must survive so the engine leaves through the abort branch.
     * Clearing them here used to swallow the request and the menu then
     * re-opened its screen on top of Home (Home looked like "back"). */
    if (!ui_home_pending())
    {
        g_menu_row = -1;
        g_menu_cancel = false;
    }

    int count = MENU_GET_COUNT(menu->flags);
    if (count > MAX_MENU_ITEMS)
        count = MAX_MENU_ITEMS;
    *nvis = 0;
    for (int i = 0; i < count; i++)
        if (menu_item_visible(menu, i))
            vis[(*nvis)++] = i;

    lv_obj_t *list;
    lv_obj_t *scr;
    lv_coord_t keep_y = 0;
    static lv_obj_t *last_list;
    if (g_menu_scr && lv_scr_act() == g_menu_scr)
    {
        /* coming back from a submenu: stay where the user was instead of
         * resetting the list to the top */
        /* descending starts at the top; going back (or returning from a
         * picker) stays where the user was */
        if (g_menu_dir <= 0 && last_list && lv_obj_is_valid(last_list))
            keep_y = lv_obj_get_scroll_y(last_list);
        if (g_menu_dir)
            shell_menu_screen_slide(g_menu_scr, title, &list, last_list,
                                    g_menu_dir);
        else
            shell_menu_screen_rebuild(g_menu_scr, title, &list);
        scr = g_menu_scr;
    }
    else
    {
        scr = shell_menu_screen_push(title, &list, NULL);
        g_menu_scr = scr;
    }

    lv_obj_t *selrow = NULL;
    int n = *nvis;
    for (int r = 0; r < n; r++)
    {
        int i = vis[r];
        char lbuf[128];
        const char *lab = menu_item_label(menu, i, lbuf, sizeof lbuf);
        bool sel = (i == selected);

        /* home-style tile: first character of the label, tinted by the
         * stock icon class */
        char icb[8];
        int grad = 3;
        bool chev = false;
        icb[0] = '\0';
        if ((menu->flags & MENU_TYPE_MASK) != MT_RETURN_ID)
        {
            const struct menu_item_ex *child = menu->submenus[i];
            if (child->flags & MENU_HAS_DESC)
                lvgui_menu_icon(child->callback_and_desc->icon_id, &grad);
            int ctype = child->flags & MENU_TYPE_MASK;
            chev = (ctype == MT_MENU || ctype == MT_RETURN_ID);
            lvgui_first_char(lab, icb, sizeof icb);
        }

        lv_obj_t *row = shell_menu_row_new(list,
                                           icb[0] ? icb : NULL, false,
                                           lab ? lab : "", chev, false, r,
                                           menu_row_cb,
                                           icb[0] ? grad : -1);
        if (sel)
            selrow = row;
    }
    last_list = list;
    g_menu_list = list;
    /* the fresh rows have not been laid out yet: without this the scroll
     * range is still zero and scroll_to_y clamps back to the top */
    lv_obj_update_layout(list);
    if (keep_y > 0)
        lv_obj_scroll_to_y(list, keep_y, LV_ANIM_OFF);
    lv_obj_update_layout(list);
    if (selrow)
    {
        /* only move if the highlighted row is out of view now */
        lv_area_t ra, la;
        lv_obj_get_coords(selrow, &ra);
        lv_obj_get_coords(list, &la);
        if (ra.y1 < la.y1 || ra.y2 > la.y2)
            lv_obj_scroll_to_view(selrow, LV_ANIM_OFF);
    }
    g_menu_dir = 0;
    lv_obj_invalidate(lv_scr_act());
    lv_refr_now(NULL);

    return scr;
}

/* ---- native option screen (option_screen() takeover) --------------------
 * Reached from the stock engine: option_screen() (apps/gui/option_select.c)
 * diverts here while we run as a job, so MT_SETTING items keep their full
 * stock behaviour (value<->selection mapping, apply callbacks, config save)
 * and only the list UI is replaced. */
/* live-preview state for the option screen (stock option_screen semantics:
 * every highlight change applies the value; cancel reverts; OK keeps) */
static struct opt_prev
{
    const struct settings_list *setting;
    int vtype;
    void (*function)(int);
    int cur;
} g_optp;

static void opt_preview_cb(int sel, void *ud)
{
    struct opt_prev *o = ud;
    int newval = lvgui_opt_selection_to_val(o->setting, sel);
    bool changed = (newval != o->cur);
    if (o->vtype == F_T_BOOL)
        *(bool *)o->setting->setting = (newval != 0);
    else
        *(int *)o->setting->setting = newval;
    if (o->function && (!(o->setting->flags & F_CB_ONLY_IF_CHANGED) || changed))
        o->function(newval);
    o->cur = newval;
}

bool lvgui_option_screen(const struct settings_list *setting,
                         struct viewport parent[NB_SCREENS], bool use_temp_var,
                         const unsigned char *option_title)
{
    (void)parent;
    (void)use_temp_var;      /* F_TEMPVAR screens only exist in classic UI */
    if (!setting)
        return false;

    int vtype = setting->flags & F_T_MASK;
    if (vtype != F_T_INT && vtype != F_T_UINT && vtype != F_T_BOOL)
        return false;                         /* int/bools only, like stock */

    const char *title = (setting->lang_id == -1)
                        ? setting_get_cfgvals(setting)
                        : P2STR(option_title);

    int oldvalue = (vtype == F_T_BOOL)
                   ? (*(bool *)setting->setting ? 1 : 0)
                   : *(int *)setting->setting;
    int nb_items = 0, selected = 0;
    void (*function)(int) = NULL;
    lvgui_opt_val_to_selection(setting, oldvalue, &nb_items,
                               &selected, &function);
    if (nb_items <= 0)
        return false;
    if (nb_items > 200)
        nb_items = 200;      /* keep the list sane on tiny devices */

    const char **labels = malloc(nb_items * sizeof(char *));
    if (!labels)
        return false;

    char tmp[128];
    for (int i = 0; i < nb_items; i++)
    {
        /* the formatter may return a language string instead of filling
         * tmp (e.g. playback frequency 0 -> "auto"), so keep its pointer */
        const char *txt = option_get_valuestring(setting, tmp, sizeof tmp,
                               lvgui_opt_selection_to_val(setting, i));
        labels[i] = strdup(txt ? txt : "");
    }

    g_optp.setting = setting;
    g_optp.vtype = vtype;
    g_optp.function = function;
    g_optp.cur = oldvalue;
    int sel = shell_list_pick_live(title, labels, nb_items, selected,
                                   opt_preview_cb, &g_optp);

    for (int i = 0; i < nb_items; i++)
        free((void *)labels[i]);
    free(labels);

    if (sel < 0 || sel >= nb_items)
    {
        /* cancelled: stock option_screen restores the starting value */
        if (g_optp.cur != oldvalue)
        {
            if (vtype == F_T_BOOL)
                *(bool *)setting->setting = (oldvalue != 0);
            else
                *(int *)setting->setting = oldvalue;
            if (function)
                function(oldvalue);
        }
        return false;
    }

    if (g_optp.cur != oldvalue)
        settings_save();                   /* preview already applied it */
    return false;
}

/* ---- native file picker for the theme/lang/cfg folders -------------------
 * Replaces the classic browser inside browse_folder(); selection runs the
 * stock tree "enter" logic via lvgui_ft_enter_path(). Listing, filtering
 * and sorting come from ft_load() (stock file-view settings honored). */
int lvgui_ft_enter_path(const char *path);

static bool pick_ext_match(int dirfilter, int attr)
{
    switch (dirfilter)
    {
        case SHOW_WPS:  return attr & FILE_ATTR_WPS;
        case SHOW_FONT: return attr & FILE_ATTR_FONT;
        case SHOW_SBS:  return attr & FILE_ATTR_SBS;
        case SHOW_CFG:  return attr & FILE_ATTR_CFG;
        case SHOW_LNG:  return attr & FILE_ATTR_LNG;
#if CONFIG_TUNER
        case SHOW_FMS:  return attr & FILE_ATTR_FMS;
#endif
        case SHOW_M3U:  return attr & FILE_ATTR_M3U;
        default:        return true;
    }
}

int lvgui_browse_pick(const struct browse_context *browse)
{
    static char cur[MAX_PATH];          /* jobs run one at a time */
    strlcpy(cur, browse->root ? browse->root : "/", sizeof cur);

    for (;;)
    {
        char **names = NULL, **paths = NULL, **icons = NULL;
        int n = be_dir_scan_filter(cur, browse->dirfilter,
                                   &names, &paths, &icons);
        if (n < 0)
            return GO_TO_PREVIOUS;

        const char *labels[256];
        static int kept[256];
        int k = 0, sel0 = -1;
        labels[0] = "..";
        for (int i = 0; i < n && k < 254; i++)
        {
            bool isdir = icons[i][0] == 'd';
            if (!isdir && !pick_ext_match(browse->dirfilter,
                                          filetype_get_attr(paths[i])))
                continue;
            labels[k + 1] = names[i];
            kept[k] = i;
            if (sel0 < 0 && browse->selected &&
                !strcasecmp(names[i], browse->selected))
                sel0 = k + 1;
            k++;
        }

        const char *title = browse->title ? browse->title : cur;
        int sel = shell_list_pick(title, labels, k + 1, sel0);

        char picked[MAX_PATH];
        bool picked_isdir = false;
        if (sel > 0 && sel <= k)
        {
            strlcpy(picked, paths[kept[sel - 1]], sizeof picked);
            picked_isdir = icons[kept[sel - 1]][0] == 'd';
        }
        for (int i = 0; i < n; i++)
        {
            free(names[i]);
            free(paths[i]);
            free(icons[i]);
        }
        free(names);
        free(paths);
        free(icons);

        if (sel < 0 || sel > k)
            return GO_TO_PREVIOUS;
        if (sel == 0)                        /* "..": up, exit at root */
        {
            if (!strcasecmp(cur, browse->root))
                return GO_TO_PREVIOUS;
            char *slash = strrchr(cur, '/');
            if (slash == cur)
                cur[1] = '\0';
            else if (slash)
                *slash = '\0';
            continue;
        }
        if (picked_isdir)
        {
            strlcpy(cur, picked, sizeof cur);
            continue;
        }

        lvgui_ft_enter_path(picked);         /* stock apply + splashes */
        return GO_TO_PREVIOUS;
    }
}

/* ---- the engine -------------------------------------------------------- */
int lvgui_do_menu(const struct menu_item_ex *start_menu, int *start_selected)
{
    const struct menu_item_ex *menu = start_menu;
    int selected = start_selected ? *start_selected : 0;
    int ret = 0;
    bool done = false;

    struct { const struct menu_item_ex *menu; int selected; } stk[MAX_MENUS];
    int top = 0;
    int vis[MAX_MENU_ITEMS];

    if (!start_menu)
        return GO_TO_PREVIOUS;

    g_menu_active = true;
    ui_session_open(menu_session_cancel);
    while (!done)
    {
        if (g_menu_abort)
        {
            g_menu_abort = false;
            g_menu_scr = NULL;
            ret = GO_TO_PREVIOUS;
            break;
        }
        if (g_menu_rebuild)
        {
            /* a picker popped itself: wait for the deferred pop to land so
             * the rebuild below refreshes this menu instead of pushing a
             * second copy on top of the picker */
            g_menu_rebuild = false;
            for (int i = 0; i < 40 && g_menu_scr && lv_scr_act() != g_menu_scr; i++)
                lvgui_pump();
        }
        char tbuf[80];
        const char *title = menu_title(menu, tbuf, sizeof tbuf);
        int nvis = 0;
        menu_build(menu, title, vis, &nvis, selected);

        while (g_menu_row < 0 && !g_menu_cancel)
            lvgui_pump();

        /* Home tore our screen down: leave through the abort branch
         * instead of treating the wakeup as "cancel one level" */
        if (g_menu_abort)
            continue;

        int row = g_menu_row;
        bool cancel = g_menu_cancel;
        int orig = (row >= 0 && row < nvis) ? vis[row] : -1;

        if (cancel)
        {
            /* keep the screen: the parent level is rebuilt in place so the
             * user never sees Home flash between the two levels */
        }
        /* else: KEEP our screen on the stack — the item action pushes its
         * successor on top of us, so backing out reveals this menu again
         * instead of flashing the parent (home) for one frame. */

        if (cancel || orig < 0)
        {
            /* ACTION_STD_CANCEL */
            menu_callback_type cbm = menu_get_cb(menu);
            cbm(ACTION_EXIT_MENUITEM, menu, NULL);
            if (menu->flags & MENU_EXITAFTERTHISMENU)
                done = true;
            else if (top > 0)
            {
                top--;
                menu = stk[top].menu;
                selected = stk[top].selected;
                g_menu_dir = -1;
            }
            else
            {
                ret = GO_TO_PREVIOUS;
                done = true;
            }
            continue;
        }

        if ((menu->flags & MENU_TYPE_MASK) == MT_RETURN_ID)
        {
            ret = orig;                  /* string list: index is the result */
            done = true;
            continue;
        }

        const struct menu_item_ex *item = menu->submenus[orig];
        int itype = item->flags & MENU_TYPE_MASK;

        menu_callback_type cb = menu_get_cb(item);
        if (cb(ACTION_ENTER_MENUITEM, item, NULL) == ACTION_EXIT_MENUITEM)
            continue;                    /* item aborted entry */

        switch (itype)
        {
        case MT_MENU:
            if (top < MAX_MENUS)
            {
                stk[top].menu = menu;
                stk[top].selected = orig;
                top++;
                menu = item;
                selected = 0;
                g_menu_dir = 1;
            }
            break;

        case MT_RETURN_ID:
            if (top < MAX_MENUS)
            {
                stk[top].menu = menu;
                stk[top].selected = orig;
                top++;
                menu = item;
                selected = 0;
                g_menu_dir = 1;
            }
            break;

        case MT_SETTING:
        case MT_SETTING_W_TEXT:
            /* stock engine renders the setting screen; its option_screen()
             * hook keeps the UI native while we run as a job */
            do_setting_from_menu(item, NULL);
            cb(ACTION_EXIT_MENUITEM, item, NULL);
            break;

        case MT_RETURN_VALUE:
            ret = item->value;
            done = true;
            break;

        case MT_FUNCTION_CALL_W_PARAM:
        case MT_FUNCTION_CALL:
        {
            int rv;
            if (itype == MT_FUNCTION_CALL_W_PARAM)
                rv = item->function_param->function_w_param(
                                                    item->function_param->param);
            else
                rv = item->function->function();
            cb(ACTION_EXIT_MENUITEM, item, NULL);

            if ((item->flags & MENU_FUNC_CHECK_RETVAL) && rv != 0)
            {
                ret = rv;
                done = true;
            }
            else if ((menu->flags & MENU_EXITAFTERTHISMENU) &&
                     !(item->flags & MENU_EXITAFTERTHISMENU))
                done = true;
            break;
        }

        default:
            break;
        }
    }

    g_menu_active = false;
    ui_session_close(menu_session_cancel);
    if (g_menu_scr)
    {
        if (lv_scr_act() == g_menu_scr)
            shell_nav_pop_now();
        g_menu_scr = NULL;
    }

    if (start_selected)
        *start_selected = selected;
    return ret;
}

/* ---- native colour picker (apps/gui/color_picker.c set_color) ---------- */
static void c_pick_cancel(void)
{
    g_menu_cancel = true;
}

bool lvgui_set_color(char *title, unsigned *color, unsigned banned)
{
    static const uint32_t palette[] = {
        0x000000, 0x404040, 0x808080, 0xc0c0c0, 0xffffff,
        0x800000, 0xff0000, 0xff8080, 0xffc0c0,
        0x804000, 0xff8000, 0xffbf00, 0xffe080,
        0x808000, 0xffff00, 0xffff80, 0xf0f0a0,
        0x008000, 0x00ff00, 0x80ff80, 0x008040, 0x00c85a,
        0x008080, 0x00ffff, 0x80ffff,
        0x000080, 0x0000ff, 0x8080ff, 0x4080ff, 0x80a0ff,
        0x400080, 0x8000ff, 0xc0a0ff,
        0x800080, 0xff00ff, 0xff80ff, 0x800040, 0xff4080,
        0x663300, 0xa0522d, 0xd2a679,
    };
    const int ncol = (int)sizeof(palette) / sizeof(palette[0]);
    const int perrow = 7;
    int c_pick;

    c_pick = -1;
    g_menu_row = -1;
    g_menu_cancel = false;
    ui_session_open(c_pick_cancel);

    lv_obj_t *scr = lv_layer_top();
    lv_obj_t *scrim = lv_obj_create(scr);
    lv_obj_set_size(scrim, 360, 480);
    lv_obj_set_pos(scrim, 0, 0);
    lv_obj_add_flag(scrim, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(scrim, th->scrim, 0);
    lv_obj_set_style_bg_opa(scrim, th->scrim_opa, 0);
    lv_obj_set_style_border_width(scrim, 0, 0);
    lv_obj_set_style_radius(scrim, 0, 0);
    lv_obj_set_style_pad_all(scrim, 0, 0);
    lv_obj_add_event_cb(scrim, menu_scrim_cb, LV_EVENT_CLICKED, NULL);
    /* reuse the menu-cancel flag: a tap outside the card cancels */
    g_menu_cancel = false;

    lv_obj_t *card = lv_obj_create(scrim);
    lv_obj_set_size(card, 348, 366);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(card, th->menu_bg, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, th->radius_big, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 12, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *t = lv_label_create(card);
    lv_label_set_text(t, title ? title : "");
    lv_obj_set_style_text_color(t, th->fg_text, 0);
    lv_obj_set_style_text_font(t, th->font_cjk, 0);
    lv_obj_align(t, LV_ALIGN_TOP_LEFT, 4, 2);

    int rows = (ncol + perrow - 1) / perrow;
    for (int i = 0; i < ncol; i++)
    {
        if (banned != (unsigned)-1 && palette[i] == banned)
            continue;
        lv_obj_t *sw = lv_obj_create(card);
        lv_obj_set_size(sw, 40, 40);
        lv_obj_set_pos(sw, 4 + (i % perrow) * 47, 34 + (i / perrow) * 47);
        lv_obj_set_style_bg_color(sw, lv_color_hex(palette[i]), 0);
        lv_obj_set_style_bg_opa(sw, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(sw, 10, 0);
        lv_obj_set_style_border_width(sw, 2, 0);
        lv_obj_set_style_border_color(sw,
            (palette[i] == *color) ? th->accent : th->border_white, 0);
        lv_obj_set_style_border_opa(sw,
            (palette[i] == *color) ? LV_OPA_COVER : LV_OPA_40, 0);
        lv_obj_clear_flag(sw, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(sw, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(sw, menu_row_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);
    }

    while (!g_menu_cancel && g_menu_row < 0)
        lvgui_pump();

    ui_session_close(c_pick_cancel);
    lv_obj_del(scrim);
    lvgui_pump();

    c_pick = g_menu_row;
    if (c_pick < 0)
        return false;               /* cancelled: colour unchanged */
    *color = (unsigned)palette[c_pick];
    return false;                   /* true would mean USB connected */
}

/* ---- native touchscreen calibration (apps/screens.c calibrate) --------- */
static int  g_cal_hit;
static int  g_cal_x, g_cal_y;
static bool g_cal_cancel;

static void cal_point_cb(lv_event_t *e)
{
    (void)e;
    lv_indev_t *ind = lv_indev_get_act();
    lv_point_t p;
    if (!ind)
        return;
    lv_indev_get_point(ind, &p);
    g_cal_x = p.x;
    g_cal_y = p.y;
    g_cal_hit = 1;
}

static void cal_cancel_cb(lv_event_t *e)
{
    (void)e;
    g_cal_cancel = true;
}

static void cal_session_cancel(void)
{
    g_cal_cancel = true;
}

/* Fills *cal with 3 raw-vs-target sample pairs, same targets as the
 * classic get_sample() loop.  Returns 0 ok, -1 cancelled. */
int lvgui_calibrate_sample(struct touchscreen_calibration *cal,
                           const short points[3][2])
{
    lv_obj_t *scr = lv_layer_top();
    lv_obj_t *ov = lv_obj_create(scr);
    lv_obj_set_size(ov, 360, 480);
    lv_obj_set_pos(ov, 0, 0);
    lv_obj_add_flag(ov, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(ov, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(ov, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(ov, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(ov, 0, 0);
    lv_obj_set_style_radius(ov, 0, 0);
    lv_obj_set_style_pad_all(ov, 0, 0);
    lv_obj_add_event_cb(ov, cal_point_cb, LV_EVENT_PRESSED, NULL);

    lv_obj_t *hint = lv_label_create(ov);
    lv_label_set_text(hint, str(LANG_N3_CALIBRATE_HINT));
    lv_obj_set_style_text_color(hint, lv_color_hex(0x909090), 0);
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 8);

    lv_obj_t *cancel = lv_label_create(ov);
    lv_label_set_text(cancel, str(LANG_CANCEL));
    lv_obj_set_style_text_color(cancel, lv_color_hex(0x909090), 0);
    lv_obj_align(cancel, LV_ALIGN_BOTTOM_MID, 0, -12);
    lv_obj_add_flag(cancel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(cancel, cal_cancel_cb, LV_EVENT_CLICKED, NULL);

    int ret = 0;
    for (int i = 0; i < 3 && ret == 0; i++)
    {
        lv_obj_t *cross = lv_label_create(ov);
        lv_label_set_text(cross, "+");
        lv_obj_set_style_text_color(cross, lv_color_hex(0xffffff), 0);
        lv_obj_set_style_text_font(cross, th->font_big, 0);
        lv_obj_set_pos(cross, points[i][0] - 14, points[i][1] - 17);
        lv_obj_update_layout(cross);

        g_cal_hit = 0;
        g_cal_cancel = false;
        ui_session_open(cal_session_cancel);
        while (!g_cal_hit && !g_cal_cancel)
            lvgui_pump();
        ui_session_close(cal_session_cancel);

        lv_obj_del(cross);
        if (g_cal_cancel)
        {
            ret = -1;
            break;
        }
        cal->x[i][0] = g_cal_x;
        cal->y[i][0] = g_cal_y;
        cal->x[i][1] = points[i][0];
        cal->y[i][1] = points[i][1];
    }

    lv_obj_del(ov);
    lvgui_pump();
    return ret;
}

/* ---- native parametric EQ (eq_menu_graphical stand-in) ----------------- */
/* HiBy PEQ layout: the response curve on top, the pre-amp, a strip of band
 * tabs that scrolls sideways (the dot under a tab marks a band that is
 * switched on) and the parameter sliders of the band that was tapped last.
 * Every change goes to the DSP at once and redraws the curve.
 *
 * The EQ is the stock biquad band set; every band is always on (Rockbox
 * has no per-band switch).
 * The side-edge "back" gesture stays on.  Its sliders and band strip run
 * right up to the screen edges, so the input layer does not read a swipe
 * as "back" while it was dragging a knob or scrolling the strip
 * (lvgl_port_input.c); a swipe that starts on free ground, the header's
 * back key and Home all leave the editor. */
#define EQ_PLOT_X      36      /* curve area, log axis 20 Hz .. 22040 Hz */
#define EQ_PLOT_W     316
#define EQ_PLOT_Y      52      /* top of the plot: +range dB (EQ_RANGE)  */
#define EQ_PLOT_H     120
#define EQ_CURVE_N     81
#define EQ_FMIN       20.0
#define EQ_FMAX    22040.0
#define EQ_ROW_Y       274     /* first parameter row (slider 31 px lower) */
#define EQ_ROW_STEP    50

enum { EQ_P_FREQ, EQ_P_Q, EQ_P_GAIN };

static bool g_eq_done;
static bool g_eq_abort;
static bool g_eq_ask_reset;
static bool g_eq_ask_save;
static int g_eq_band;
static int g_eq_tab_band = -1;        /* band whose tab was last centred */
static lv_obj_t *g_eq_line;
static lv_obj_t *g_eq_mark;
static lv_point_t g_eq_pts[EQ_CURVE_N];
static double g_eq_sr = 44100.0;       /* the rate the DSP runs at now */
static double g_eq_db[EQ_CURVE_N];     /* the response, not clamped */
static lv_obj_t *g_eq_db_lbl[5];       /* the dB axis labels */
static int g_eq_range;                 /* half of the axis, in dB */
static lv_obj_t *g_eq_tab_row;
static lv_obj_t *g_eq_tabs[EQ_NUM_BANDS];
static lv_obj_t *g_eq_tab_lbl[EQ_NUM_BANDS];
static lv_obj_t *g_eq_labels[3];
static lv_obj_t *g_eq_sliders[3];
static lv_obj_t *g_eq_pre_sl, *g_eq_pre_val;
static lv_obj_t *g_eq_sw, *g_eq_type_val;
static lv_obj_t *g_eq_sheet;

static void eq_params_refresh(bool sliders);

static double eq_band_db(const struct eq_band_setting *b, double f)
{
    double sr = g_eq_sr;
    double w0 = 2.0 * M_PI * b->cutoff / sr;
    double A = pow(10.0, b->gain / 400.0);
    double q = b->q ? b->q / 10.0 : 0.1;     /* stock: "setting->q ?: 1" */
    double alpha, a0, a1, a2, b0, b1, b2, sq;

    if (b->type == EQ_FILTER_LOW_SHELF)
    {
        alpha = sin(w0) / (2 * q);  /* the stock DSP uses Q here too */
        sq = sqrt(A);
        b0 = A * ((A + 1) - (A - 1) * cos(w0) + 2 * sq * alpha);
        b1 = 2 * A * ((A - 1) - (A + 1) * cos(w0));
        b2 = A * ((A + 1) - (A - 1) * cos(w0) - 2 * sq * alpha);
        a0 = (A + 1) + (A - 1) * cos(w0) + 2 * sq * alpha;
        a1 = -2 * ((A - 1) + (A + 1) * cos(w0));
        a2 = (A + 1) + (A - 1) * cos(w0) - 2 * sq * alpha;
    }
    else if (b->type == EQ_FILTER_HIGH_SHELF)   /* high shelf */
    {
        alpha = sin(w0) / (2 * q);  /* the stock DSP uses Q here too */
        sq = sqrt(A);
        b0 = A * ((A + 1) + (A - 1) * cos(w0) + 2 * sq * alpha);
        b1 = -2 * A * ((A - 1) + (A + 1) * cos(w0));
        b2 = A * ((A + 1) + (A - 1) * cos(w0) - 2 * sq * alpha);
        a0 = (A + 1) - (A - 1) * cos(w0) + 2 * sq * alpha;
        a1 = 2 * ((A - 1) - (A + 1) * cos(w0));
        a2 = (A + 1) - (A - 1) * cos(w0) - 2 * sq * alpha;
    }
    else                                /* peaking */
    {
        alpha = sin(w0) / (2 * q);
        b0 = 1 + alpha * A;
        b1 = -2 * cos(w0);
        b2 = 1 - alpha * A;
        a0 = 1 + alpha / A;
        a1 = -2 * cos(w0);
        a2 = 1 - alpha / A;
    }
    {
        double w = 2.0 * M_PI * f / sr;
        double c1 = cos(w), c2 = cos(2 * w), s1 = sin(w), s2 = sin(2 * w);
        double nb0 = b0 / a0, nb1 = b1 / a0, nb2 = b2 / a0;
        double na1 = a1 / a0, na2 = a2 / a0;
        /* |H(e^jw)| = |N| / |D| for
         * H(z) = (b0 + b1 z^-1 + b2 z^-2) / (1 + a1 z^-1 + a2 z^-2) */
        double nre = nb0 + nb1 * c1 + nb2 * c2;
        double nim = -(nb1 * s1 + nb2 * s2);
        double dre = 1.0 + na1 * c1 + na2 * c2;
        double dim = -(na1 * s1 + na2 * s2);
        double nmag = sqrt(nre * nre + nim * nim);
        double dmag = sqrt(dre * dre + dim * dim);
        return 20.0 * log10((nmag / (dmag > 1e-12 ? dmag : 1e-12)) + 1e-12);
    }
}

/* The whole equaliser's response: the pre-cut (a PGA gain in front of the
 * filters, stored as a positive number of tenths of a dB) plus the bands */
static double eq_db_at(double f)
{
    double db = -(double)global_settings.eq_precut / 10.0;

    for (int i = 0; i < EQ_NUM_BANDS; i++)
        db += eq_band_db(&global_settings.eq_band_settings[i], f);
    return db;
}

/* the log axis of the curve and of the frequency slider is the same */
static int eq_f_to_pos(int hz)
{
    return (int)(1000.0 * log(hz / EQ_FMIN) / log(EQ_FMAX / EQ_FMIN) + 0.5);
}

static int eq_pos_to_f(int pos)
{
    int hz = (int)(EQ_FMIN * pow(EQ_FMAX / EQ_FMIN, pos / 1000.0) + 0.5);

    if (hz < EQ_CUTOFF_MIN)
        hz = EQ_CUTOFF_MIN;
    if (hz > EQ_CUTOFF_MAX)
        hz = EQ_CUTOFF_MAX;
    return hz;
}

static lv_coord_t eq_f_to_x(int hz)
{
    return EQ_PLOT_X + (lv_coord_t)(EQ_PLOT_W *
                    log((double)hz / EQ_FMIN) / log(EQ_FMAX / EQ_FMIN) + 0.5);
}

/* Half of the dB axis.  It starts at the stock per-band gain range
 * (EQ_GAIN_MAX is in tenths of a dB) and grows in half-steps when overlapping
 * bands push the summed response beyond it, so the curve is never cut off. */
#define EQ_RANGE_STEP (EQ_GAIN_MAX / 20)
#define EQ_RANGE_MAX  ((EQ_NUM_BANDS + 1) * EQ_GAIN_MAX / 10)   /* + pre-cut */

static void eq_axis_refresh(int range)
{
    char t[8];

    if (range == g_eq_range)
        return;
    g_eq_range = range;
    for (int g = 0; g < 5; g++)
    {
        int v = range - g * (range / 2);          /* +range .. 0 .. -range */

        if (v > 0)
            snprintf(t, sizeof t, "+%d", v);
        else if (v < 0)
            snprintf(t, sizeof t, "-%d", -v);
        else
            snprintf(t, sizeof t, "0");
        lv_label_set_text(g_eq_db_lbl[g], t);
    }
}

/* dB -> pixel row on the plot */
static lv_coord_t eq_db_y(double db, int range)
{
    if (db > range)
        db = range;
    if (db < -range)
        db = -range;
    return EQ_PLOT_Y + EQ_PLOT_H / 2
           - (lv_coord_t)(db * EQ_PLOT_H / (2.0 * range)
                          + (db > 0 ? 0.5 : -0.5));
}

static void eq_curve_redraw(void)
{
    /* the backend computes its coefficients for the DSP output rate
     * (44.1k / 48k / 96k ...): draw the curve for that same rate */
    int sr = eq_dsp_output_rate();
    int range = 2 * EQ_RANGE_STEP;
    double top = 0;

    if (sr > 0)
        g_eq_sr = sr;

    for (int p = 0; p < EQ_CURVE_N; p++)
    {
        double f = EQ_FMIN * pow(EQ_FMAX / EQ_FMIN, (double)p / (EQ_CURVE_N - 1));
        double a;

        g_eq_db[p] = eq_db_at(f);
        a = g_eq_db[p] < 0 ? -g_eq_db[p] : g_eq_db[p];
        if (a > top)
            top = a;
    }
    while (range < top && range < EQ_RANGE_MAX)
        range += EQ_RANGE_STEP;
    eq_axis_refresh(range);

    for (int p = 0; p < EQ_CURVE_N; p++)
    {
        g_eq_pts[p].x = EQ_PLOT_X + p * EQ_PLOT_W / (EQ_CURVE_N - 1);
        g_eq_pts[p].y = eq_db_y(g_eq_db[p], range);
    }
    lv_line_set_points(g_eq_line, g_eq_pts, EQ_CURVE_N);

    /* the selected band's own frequency on the curve */
    {
        int fc = global_settings.eq_band_settings[g_eq_band].cutoff;

        lv_obj_set_pos(g_eq_mark, eq_f_to_x(fc) - 6,
                       eq_db_y(eq_db_at(fc), range) - 6);
    }
    lv_obj_invalidate(g_eq_line);
    lv_obj_invalidate(g_eq_mark);
    lv_refr_now(NULL);          /* partial flushes don't always reach the panel */
}

static const char *eq_fmt_freq(int hz, char *buf, size_t sz)
{
    if (hz >= 1000)
        snprintf(buf, sz, "%d.%dkHz", hz / 1000, (hz % 1000) / 100);
    else
        snprintf(buf, sz, "%dHz", hz);
    return buf;
}

static void eq_fmt_db(char *buf, size_t sz, int v)
{
    int a = v < 0 ? -v : v;

    snprintf(buf, sz, "%c%d.%d dB", v < 0 ? '-' : '+', a / 10, a % 10);
}

static const char *eq_type_name(int t)
{
    /* stock wording follows the language file:
     * 低架滤波器 / 带通滤波器 / 高架滤波器 */
    return t == EQ_FILTER_LOW_SHELF  ? (const char *)str(LANG_EQUALIZER_BAND_LOW_SHELF) :
           t == EQ_FILTER_HIGH_SHELF ? (const char *)str(LANG_EQUALIZER_BAND_HIGH_SHELF) :
                                       (const char *)str(LANG_EQUALIZER_BAND_PEAK);
}

/* ---- small controls ---------------------------------------------------- */

/* pill switch: the state lives in USER_1, the knob is child 0 */
static bool eq_switch_on(lv_obj_t *sw)
{
    return lv_obj_has_flag(sw, LV_OBJ_FLAG_USER_1);
}

static void eq_switch_paint(lv_obj_t *sw)
{
    bool on = eq_switch_on(sw);

    lv_obj_set_style_bg_color(sw, on ? th->accent : th->fg_text, 0);
    lv_obj_set_style_bg_opa(sw, on ? LV_OPA_COVER : LV_OPA_40, 0);
    lv_obj_set_x(lv_obj_get_child(sw, 0), on ? 22 : 2);
}

static void eq_switch_set(lv_obj_t *sw, bool on)
{
    if (on)
        lv_obj_add_flag(sw, LV_OBJ_FLAG_USER_1);
    else
        lv_obj_clear_flag(sw, LV_OBJ_FLAG_USER_1);
    eq_switch_paint(sw);
}

static lv_obj_t *eq_switch_new(lv_obj_t *parent, int x, int y,
                               lv_event_cb_t cb)
{
    lv_obj_t *sw = lv_obj_create(parent);
    lv_obj_t *k;

    lv_obj_set_size(sw, 44, 26);
    lv_obj_set_pos(sw, x, y);
    lv_obj_set_style_radius(sw, 13, 0);
    lv_obj_set_style_border_width(sw, 0, 0);
    lv_obj_set_style_pad_all(sw, 0, 0);
    shell_style_shadow_off(sw);
    lv_obj_clear_flag(sw, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(sw, cb, LV_EVENT_CLICKED, NULL);

    k = lv_obj_create(sw);
    lv_obj_set_size(k, 22, 22);
    lv_obj_set_pos(k, 2, 2);
    lv_obj_set_style_radius(k, 11, 0);
    lv_obj_set_style_bg_color(k, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(k, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(k, 0, 0);
    lv_obj_set_style_pad_all(k, 0, 0);
    shell_style_shadow_off(k);
    lv_obj_clear_flag(k, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    return sw;
}

/* Thin track under a much larger pill knob.  An LVGL 8 slider only takes a
 * press on its knob, so the knob is what has to be easy to hit: 18x22 px
 * plus a 14 px ring around it. */
static lv_obj_t *eq_slider_new(lv_obj_t *parent, int x, int y, int w,
                               int min, int max, lv_event_cb_t cb, void *ud)
{
    lv_obj_t *sl = lv_slider_create(parent);

    lv_obj_set_size(sl, w, 8);
    lv_obj_set_pos(sl, x, y);
    lv_slider_set_range(sl, min, max);
    lv_slider_set_value(sl, min, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(sl, th->fg_text, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sl, LV_OPA_30, LV_PART_MAIN);
    lv_obj_set_style_radius(sl, 4, LV_PART_MAIN);
    lv_obj_set_style_bg_color(sl, th->accent, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(sl, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(sl, 4, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sl, th->accent, LV_PART_KNOB);
    lv_obj_set_style_bg_opa(sl, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_border_width(sl, 0, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(sl, 0, LV_PART_KNOB);
    lv_obj_set_style_pad_all(sl, 0, LV_PART_KNOB);
    lv_obj_set_style_pad_left(sl, 5, LV_PART_KNOB);
    lv_obj_set_style_pad_right(sl, 5, LV_PART_KNOB);
    lv_obj_set_style_pad_top(sl, 7, LV_PART_KNOB);
    lv_obj_set_style_pad_bottom(sl, 7, LV_PART_KNOB);
    lv_obj_set_style_radius(sl, 9, LV_PART_KNOB);
    lv_obj_set_ext_click_area(sl, 14);
    lv_obj_clear_flag(sl, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(sl, cb, LV_EVENT_VALUE_CHANGED, ud);
    return sl;
}

static void eq_line_new(lv_obj_t *parent, int x, int y, int w, int h,
                        lv_opa_t opa)
{
    lv_obj_t *ln = lv_obj_create(parent);

    lv_obj_set_size(ln, w, h);
    lv_obj_set_pos(ln, x, y);
    lv_obj_set_style_bg_color(ln, th->fg_text, 0);
    lv_obj_set_style_bg_opa(ln, opa, 0);
    lv_obj_set_style_border_width(ln, 0, 0);
    lv_obj_set_style_pad_all(ln, 0, 0);
    shell_style_shadow_off(ln);
    lv_obj_clear_flag(ln, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
}

/* ---- the panel follows the selected band ------------------------------- */

static void eq_params_refresh(bool sliders)
{
    struct eq_band_setting *b = &global_settings.eq_band_settings[g_eq_band];
    char v[32], t[64];

    for (int j = 0; j < EQ_NUM_BANDS; j++)
    {
        bool sel = (j == g_eq_band);

        lv_obj_set_style_bg_opa(g_eq_tabs[j], sel ? LV_OPA_50 : LV_OPA_TRANSP, 0);
        lv_obj_set_style_text_color(g_eq_tab_lbl[j],
                                    sel ? th->fg_text : th->fg_dim, 0);
    }
    /* keep the tapped tab in view (only when the band really changes) */
    if (g_eq_tab_band != g_eq_band)
    {
        g_eq_tab_band = g_eq_band;
        lv_obj_scroll_to_view(g_eq_tabs[g_eq_band], LV_ANIM_ON);
    }

    if (sliders)
    {
        /* not while the user drags: the knob stays under the finger */
        lv_slider_set_value(g_eq_sliders[EQ_P_FREQ], eq_f_to_pos(b->cutoff),
                            LV_ANIM_OFF);
        lv_slider_set_value(g_eq_sliders[EQ_P_Q], b->q, LV_ANIM_OFF);
        lv_slider_set_value(g_eq_sliders[EQ_P_GAIN], b->gain, LV_ANIM_OFF);
    }
    snprintf(t, sizeof t, "%s: %s", (const char *)str(LANG_ID3_FREQUENCY),
             eq_fmt_freq(b->cutoff, v, sizeof v));
    lv_label_set_text(g_eq_labels[EQ_P_FREQ], t);
    snprintf(t, sizeof t, "%s: %d.%d",
             (const char *)str(LANG_EQUALIZER_BAND_Q), b->q / 10, b->q % 10);
    lv_label_set_text(g_eq_labels[EQ_P_Q], t);
    eq_fmt_db(v, sizeof v, b->gain);
    snprintf(t, sizeof t, "%s: %s", (const char *)str(LANG_GAIN), v);
    lv_label_set_text(g_eq_labels[EQ_P_GAIN], t);
    snprintf(t, sizeof t, "%s: %s", (const char *)str(LANG_N3_TYPE),
             eq_type_name(b->type));
    lv_label_set_text(g_eq_type_val, t);
    eq_curve_redraw();
}

/* the strip moved under the finger: the swipe was its scroll, not "back" */
static void eq_strip_scroll_cb(lv_event_t *e)
{
    (void)e;
    lvgui_note_control_drag();
}

static void eq_tab_cb(lv_event_t *e)
{
    int i = (int)(long)lv_event_get_user_data(e);

    if (i < 0 || i >= EQ_NUM_BANDS || i == g_eq_band)
        return;
    g_eq_band = i;
    eq_params_refresh(true);
}

static void eq_param_cb(lv_event_t *e)
{
    int which = (int)(long)lv_event_get_user_data(e);
    struct eq_band_setting *b = &global_settings.eq_band_settings[g_eq_band];
    int v = lv_slider_get_value(lv_event_get_target(e));

    lvgui_note_control_drag();    /* the knob was dragged: not "back" */
    if (which == EQ_P_FREQ)
        b->cutoff = eq_pos_to_f(v);
    else if (which == EQ_P_Q)
        b->q = v;
    else
        b->gain = v;
    be_eq_apply_band(g_eq_band);           /* live: stock pushes the band's coefs */
    eq_params_refresh(false);
}

static void eq_pre_cb(lv_event_t *e)
{
    const struct int_setting *ps = eq_get_precut_setting();
    char b[32];

    lvgui_note_control_drag();    /* the knob was dragged: not "back" */
    global_settings.eq_precut = lv_slider_get_value(lv_event_get_target(e));
    eq_apply_precut();
    if (ps->formatter)
        ps->formatter(b, sizeof b, global_settings.eq_precut, "dB");
    else
        snprintf(b, sizeof b, "%d", global_settings.eq_precut);
    /* the stock formatter prints a leading blank for an unset cut */
    lv_label_set_text(g_eq_pre_val, b[0] == ' ' ? b + 1 : b);
    eq_curve_redraw();              /* the pre-cut moves the curve */
}

static void eq_master_cb(lv_event_t *e)
{
    (void)e;
    eq_switch_set(g_eq_sw, !eq_switch_on(g_eq_sw));
    global_settings.eq_enabled = eq_switch_on(g_eq_sw);
    eq_enabled_option_callback(global_settings.eq_enabled);
}

/* the stock save asks for a preset name (a blocking keyboard): it runs
 * from the pump loop, not from inside the click handler */
static void eq_save_cb(lv_event_t *e)
{
    (void)e;
    g_eq_ask_save = true;
}

static void eq_back_cb(lv_event_t *e)
{
    (void)e;
    g_eq_done = true;
}

/* the confirm dialog blocks, so it runs from the pump loop, not from here */
static void eq_reset_cb(lv_event_t *e)
{
    (void)e;
    g_eq_ask_reset = true;
}

/* ---- type picker: a non-blocking sheet drawn inside the EQ screen --------- */

static void eq_sheet_close(void)
{
    if (g_eq_sheet)
    {
        lv_obj_del(g_eq_sheet);
        g_eq_sheet = NULL;
        lv_obj_invalidate(lv_layer_top());
        lv_refr_now(NULL);
    }
}

static void eq_sheet_scrim_cb(lv_event_t *e)
{
    (void)e;
    eq_sheet_close();
}

static void eq_sheet_row_cb(lv_event_t *e)
{
    int sel = (int)(long)lv_event_get_user_data(e);
    struct eq_band_setting *b = &global_settings.eq_band_settings[g_eq_band];

    b->type = sel == 0 ? EQ_FILTER_LOW_SHELF :
              sel == 2 ? EQ_FILTER_HIGH_SHELF : EQ_FILTER_PEAK;
    eq_sheet_close();
    be_eq_apply_band(g_eq_band);           /* stock: band coef push only */
    eq_params_refresh(true);
}

static void eq_type_open_cb(lv_event_t *e)
{
    static const char *names[3];
    struct eq_band_setting *b = &global_settings.eq_band_settings[g_eq_band];
    int cur = b->type == EQ_FILTER_LOW_SHELF ? 0 :
              b->type == EQ_FILTER_HIGH_SHELF ? 2 : 1;
    const int SH = 54 + 3 * 52 + 56;

    (void)e;
    if (g_eq_sheet)
        return;
    names[0] = (const char *)str(LANG_EQUALIZER_BAND_LOW_SHELF);
    names[1] = (const char *)str(LANG_EQUALIZER_BAND_PEAK);
    names[2] = (const char *)str(LANG_EQUALIZER_BAND_HIGH_SHELF);

    lv_obj_t *scrim = lv_obj_create(lv_layer_top());
    lv_obj_set_size(scrim, 360, 480);
    lv_obj_set_pos(scrim, 0, 0);
    lv_obj_add_flag(scrim, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(scrim, th->scrim, 0);
    lv_obj_set_style_bg_opa(scrim, th->scrim_opa, 0);
    lv_obj_set_style_border_width(scrim, 0, 0);
    lv_obj_set_style_radius(scrim, 0, 0);
    lv_obj_set_style_pad_all(scrim, 0, 0);
    lv_obj_add_event_cb(scrim, eq_sheet_scrim_cb, LV_EVENT_CLICKED, NULL);
    g_eq_sheet = scrim;

    lv_obj_t *sh = lv_obj_create(scrim);
    lv_obj_set_size(sh, 360, SH);
    lv_obj_set_pos(sh, 0, 480 - SH);
    lv_obj_set_style_radius(sh, th->radius_big, 0);
    lv_obj_set_style_bg_color(sh, th->glass_bg, 0);
    lv_obj_set_style_bg_grad_color(sh, lv_color_darken(th->glass_bg, 16), 0);
    lv_obj_set_style_bg_grad_dir(sh, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(sh, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(sh, th->border_white, 0);
    lv_obj_set_style_border_opa(sh, th->card_border_opa, 0);
    lv_obj_set_style_border_width(sh, 1, 0);
    lv_obj_set_style_pad_all(sh, 0, 0);
    lv_obj_set_style_shadow_width(sh, 0, 0);
    lv_obj_clear_flag(sh, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(sh, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *t = lv_label_create(sh);
    lv_label_set_text(t, str(LANG_N3_TYPE));
    lv_obj_set_style_text_font(t, th->font_title, 0);
    lv_obj_set_style_text_color(t, th->fg_text, 0);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 14);

    for (int i = 0; i < 3; i++)
    {
        bool sel = (i == cur);
        lv_obj_t *row = lv_btn_create(sh);
        lv_obj_set_size(row, 336, 44);
        lv_obj_set_pos(row, 12, 52 + i * 52);
        lv_obj_set_style_radius(row, 12, 0);
        lv_obj_set_style_bg_color(row, sel ? th->accent_blue : th->glass_bg, 0);
        lv_obj_set_style_bg_opa(row, sel ? LV_OPA_COVER : th->menu_row_opa, 0);
        lv_obj_set_style_border_color(row, th->border_white, 0);
        lv_obj_set_style_border_opa(row, th->card_border_opa, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_style_pad_left(row, 16, 0);
        lv_obj_add_event_cb(row, eq_sheet_row_cb, LV_EVENT_CLICKED,
                            (void *)(long)i);
        lv_obj_t *l = lv_label_create(row);
        lv_label_set_text(l, names[i]);
        lv_obj_set_style_text_font(l, th->font_cjk, 0);
        lv_obj_set_style_text_color(l, sel ? th->fg_inverse : th->fg_text, 0);
        lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
        if (sel)
        {
            lv_obj_t *ck = lv_label_create(row);
            lv_label_set_text(ck, LV_SYMBOL_OK);
            lv_obj_set_style_text_font(ck, th->font_symbol, 0);
            lv_obj_set_style_text_color(ck, th->fg_inverse, 0);
            lv_obj_align(ck, LV_ALIGN_RIGHT_MID, -14, 0);
        }
    }

    lv_obj_t *cx = lv_btn_create(sh);
    lv_obj_set_size(cx, 336, 44);
    lv_obj_set_pos(cx, 12, SH - 52);
    lv_obj_set_style_radius(cx, 12, 0);
    lv_obj_set_style_bg_color(cx, th->btn_secondary, 0);
    lv_obj_set_style_bg_opa(cx, th->btn_secondary_opa, 0);
    lv_obj_set_style_border_width(cx, 0, 0);
    lv_obj_set_style_shadow_width(cx, 0, 0);
    lv_obj_add_event_cb(cx, eq_sheet_scrim_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(cx);
    lv_label_set_text(cl, str(LANG_CANCEL));
    lv_obj_set_style_text_font(cl, th->font_cjk, 0);
    lv_obj_set_style_text_color(cl, th->fg_text, 0);
    lv_obj_center(cl);

    lv_obj_invalidate(lv_layer_top());
    lv_refr_now(NULL);
}

/* ---- the editor -------------------------------------------------------- */

static void eq_session_cancel(void)
{
    g_eq_abort = true;
    g_menu_cancel = true;
}

bool lvgui_eq_graphical(void)
{
    const struct int_setting *ps = eq_get_precut_setting();
    char b[32];

    g_eq_done = false;
    g_eq_abort = false;
    g_eq_ask_reset = false;
    g_eq_ask_save = false;
    g_eq_band = 0;
    g_eq_tab_band = -1;
    g_eq_range = 0;                    /* new axis labels this time */
    g_eq_sheet = NULL;

    lv_obj_t *panel = lv_obj_create(lv_layer_top());
    lv_obj_set_size(panel, 360, 480);
    lv_obj_set_pos(panel, 0, 0);
    lv_obj_add_flag(panel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(panel, th->glass_bg, 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(panel, 0, 0);
    lv_obj_set_style_radius(panel, 0, 0);
    lv_obj_set_style_pad_all(panel, 0, 0);

    /* header: back, title, reset, the EQ's own on/off switch */
    lv_obj_t *t = lv_label_create(panel);
    lv_label_set_text(t, str(LANG_EQUALIZER_GRAPHICAL));
    lv_obj_set_style_text_font(t, th->font_title, 0);
    lv_obj_set_style_text_color(t, th->fg_text, 0);
    lv_obj_set_width(t, 200);
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(t, 80, 3);

    ui_round_btn(panel, 8, 6, 32, LV_SYMBOL_LEFT, true, false,
                 eq_back_cb, NULL);
    ui_round_btn(panel, 254, 6, 32, LV_SYMBOL_REFRESH, true, false,
                 eq_reset_cb, NULL);
    g_eq_sw = eq_switch_new(panel, 304, 9, eq_master_cb);
    eq_switch_set(g_eq_sw, global_settings.eq_enabled);

    /* the curve's grid: dB lines, a line per decade, their labels */
    static const int gfx[3] = {100, 1000, 10000};
    static const char *const glx[3] = {"100", "1k", "10k"};

    for (int g = 0; g < 5; g++)
    {
        int y = EQ_PLOT_Y + g * (EQ_PLOT_H / 4);

        eq_line_new(panel, EQ_PLOT_X, y, EQ_PLOT_W, 1,
                    g == 2 ? LV_OPA_30 : LV_OPA_10);
        lv_obj_t *lb = lv_label_create(panel);
        lv_label_set_text(lb, "");      /* written by eq_axis_refresh */
        g_eq_db_lbl[g] = lb;
        lv_obj_set_style_text_font(lb, th->font_symbol, 0);
        lv_obj_set_style_text_color(lb, th->fg_text, 0);
        lv_obj_set_style_text_opa(lb, LV_OPA_60, 0);
        lv_obj_set_width(lb, 32);
        lv_obj_set_style_text_align(lb, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_pos(lb, 0, y - 8);
    }
    for (int g = 0; g < 3; g++)
    {
        int x = eq_f_to_x(gfx[g]);

        eq_line_new(panel, x, EQ_PLOT_Y, 1, EQ_PLOT_H, LV_OPA_10);
        lv_obj_t *lb = lv_label_create(panel);
        lv_label_set_text(lb, glx[g]);
        lv_obj_set_style_text_font(lb, th->font_symbol, 0);
        lv_obj_set_style_text_color(lb, th->fg_text, 0);
        lv_obj_set_style_text_opa(lb, LV_OPA_60, 0);
        lv_obj_set_width(lb, 40);
        lv_obj_set_style_text_align(lb, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(lb, x - 20, EQ_PLOT_Y + EQ_PLOT_H + 4);
    }

    /* the response curve, and a dot on it at the selected band */
    g_eq_line = lv_line_create(panel);
    lv_obj_set_style_line_color(g_eq_line, th->accent, 0);
    lv_obj_set_style_line_width(g_eq_line, 3, 0);
    lv_obj_set_style_line_rounded(g_eq_line, true, 0);
    lv_obj_set_pos(g_eq_line, 0, 0);
    lv_obj_clear_flag(g_eq_line, LV_OBJ_FLAG_CLICKABLE);

    g_eq_mark = lv_obj_create(panel);
    lv_obj_set_size(g_eq_mark, 12, 12);
    lv_obj_set_style_radius(g_eq_mark, 6, 0);
    lv_obj_set_style_bg_color(g_eq_mark, th->accent_blue, 0);
    lv_obj_set_style_bg_opa(g_eq_mark, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(g_eq_mark, 0, 0);
    lv_obj_set_style_pad_all(g_eq_mark, 0, 0);
    shell_style_shadow_off(g_eq_mark);
    lv_obj_clear_flag(g_eq_mark, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    /* pre-amp (the stock pre-cut): 0 .. -24 dB */
    lv_obj_t *l = lv_label_create(panel);
    lv_label_set_text(l, str(LANG_EQUALIZER_PRECUT));
    /* fixed-size captions: the rows are laid out for them, whatever the
     * UI font size setting is */
    lv_obj_set_style_text_font(l, th->font_small, 0);
    lv_obj_set_style_text_color(l, th->fg_text, 0);
    lv_obj_set_pos(l, 12, 196);

    g_eq_pre_val = lv_label_create(panel);
    lv_obj_set_style_text_font(g_eq_pre_val, th->font_small, 0);
    lv_obj_set_style_text_color(g_eq_pre_val, th->fg_text, 0);
    lv_obj_set_width(g_eq_pre_val, 92);
    lv_obj_set_style_text_align(g_eq_pre_val, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(g_eq_pre_val, 256, 196);

    g_eq_pre_sl = eq_slider_new(panel, 112, 206, 138, ps->min, ps->max,
                                eq_pre_cb, NULL);
    lv_slider_set_value(g_eq_pre_sl, global_settings.eq_precut, LV_ANIM_OFF);
    if (ps->formatter)
        ps->formatter(b, sizeof b, global_settings.eq_precut, "dB");
    else
        snprintf(b, sizeof b, "%d", global_settings.eq_precut);
    lv_label_set_text(g_eq_pre_val, b[0] == ' ' ? b + 1 : b);

    /* the band strip: scrolls sideways, tap a tab to edit that band */
    g_eq_tab_row = lv_obj_create(panel);
    lv_obj_set_size(g_eq_tab_row, 360, 40);
    lv_obj_set_pos(g_eq_tab_row, 0, 232);
    lv_obj_set_style_bg_opa(g_eq_tab_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(g_eq_tab_row, 0, 0);
    lv_obj_set_style_pad_all(g_eq_tab_row, 0, 0);
    lv_obj_set_scroll_dir(g_eq_tab_row, LV_DIR_HOR);
    lv_obj_add_event_cb(g_eq_tab_row, eq_strip_scroll_cb, LV_EVENT_SCROLL,
                        NULL);
    lv_obj_set_scrollbar_mode(g_eq_tab_row, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(g_eq_tab_row, LV_OBJ_FLAG_SCROLL_ELASTIC);
    shell_style_shadow_off(g_eq_tab_row);

    for (int i = 0; i < EQ_NUM_BANDS; i++)
    {
        char name[16];

        lv_obj_t *tab = lv_obj_create(g_eq_tab_row);
        lv_obj_set_size(tab, 72, 36);
        lv_obj_set_pos(tab, 6 + i * 78, 2);
        lv_obj_set_style_radius(tab, 10, 0);
        lv_obj_set_style_bg_color(tab, th->accent_blue, 0);
        lv_obj_set_style_bg_opa(tab, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(tab, 0, 0);
        lv_obj_set_style_pad_all(tab, 0, 0);
        shell_style_shadow_off(tab);
        lv_obj_clear_flag(tab, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(tab, eq_tab_cb, LV_EVENT_CLICKED, (void *)(long)i);
        g_eq_tabs[i] = tab;

        lv_obj_t *tl = lv_label_create(tab);
        snprintf(name, sizeof name, "Band%d", i);
        lv_label_set_text(tl, name);
        lv_obj_set_style_text_font(tl, th->font_cn, 0);
        lv_obj_set_style_text_color(tl, th->fg_dim, 0);
        lv_obj_set_width(tl, 72);
        lv_obj_set_style_text_align(tl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(tl, 0, 3);
        g_eq_tab_lbl[i] = tl;

    }

    /* the selected band's parameters */
    for (int k = 0; k < 3; k++)
    {
        lv_obj_t *lb = lv_label_create(panel);

        lv_obj_set_style_text_font(lb, th->font_small, 0);
        lv_obj_set_style_text_color(lb, th->fg_text, 0);
        lv_obj_set_pos(lb, 12, EQ_ROW_Y + k * EQ_ROW_STEP);
        g_eq_labels[k] = lb;
    }
    g_eq_sliders[EQ_P_FREQ] = eq_slider_new(panel, 12, EQ_ROW_Y + 31, 336,
                                            0, 1000, eq_param_cb,
                                            (void *)(long)EQ_P_FREQ);
    g_eq_sliders[EQ_P_Q] = eq_slider_new(panel, 12,
                                         EQ_ROW_Y + EQ_ROW_STEP + 31, 336,
                                         EQ_Q_MIN, EQ_Q_MAX, eq_param_cb,
                                         (void *)(long)EQ_P_Q);
    g_eq_sliders[EQ_P_GAIN] = eq_slider_new(panel, 12,
                                            EQ_ROW_Y + 2 * EQ_ROW_STEP + 31, 336,
                                            EQ_GAIN_MIN, EQ_GAIN_MAX, eq_param_cb,
                                            (void *)(long)EQ_P_GAIN);

    /* filter type and the band's on/off switch */
    lv_obj_t *chip = lv_obj_create(panel);
    lv_obj_set_size(chip, 196, 34);
    lv_obj_set_pos(chip, 12, 430);
    lv_obj_set_style_bg_color(chip, th->accent, 0);
    lv_obj_set_style_bg_opa(chip, LV_OPA_30, 0);
    lv_obj_set_style_radius(chip, th->radius, 0);
    lv_obj_set_style_border_width(chip, 0, 0);
    lv_obj_set_style_pad_all(chip, 0, 0);
    shell_style_shadow_off(chip);
    lv_obj_clear_flag(chip, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(chip, eq_type_open_cb, LV_EVENT_CLICKED, NULL);

    g_eq_type_val = lv_label_create(chip);
    lv_obj_set_style_text_font(g_eq_type_val, th->font_cjk, 0);
    lv_obj_set_style_text_color(g_eq_type_val, th->fg_text, 0);
    lv_label_set_long_mode(g_eq_type_val, LV_LABEL_LONG_DOT);
    lv_obj_set_width(g_eq_type_val, 156);
    lv_obj_set_pos(g_eq_type_val, 12, 4);

    lv_obj_t *ar = lv_label_create(chip);
    lv_label_set_text(ar, LV_SYMBOL_DOWN);
    lv_obj_set_style_text_font(ar, th->font_symbol, 0);
    lv_obj_set_style_text_color(ar, th->fg_text, 0);
    lv_obj_align(ar, LV_ALIGN_RIGHT_MID, -10, 0);

    /* save: Rockbox's own EQ preset (the stock save asks for a name) */
    lv_obj_t *save = lv_btn_create(panel);
    lv_obj_set_size(save, 124, 34);
    lv_obj_set_pos(save, 224, 430);
    lv_obj_set_style_radius(save, th->radius, 0);
    lv_obj_set_style_bg_color(save, th->accent_blue, 0);
    lv_obj_set_style_bg_opa(save, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(save, 0, 0);
    lv_obj_set_style_pad_all(save, 0, 0);
    lv_obj_add_event_cb(save, eq_save_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *sl = lv_label_create(save);
    lv_label_set_text(sl, str(LANG_EQUALIZER_SAVE));
    lv_obj_set_style_text_font(sl, th->font_small, 0);
    lv_obj_set_style_text_color(sl, lv_color_white(), 0);
    lv_obj_center(sl);

    eq_params_refresh(true);
    lv_obj_invalidate(panel);
    lv_refr_now(NULL);

    ui_session_open(eq_session_cancel);
    while (!g_eq_done)
    {
        lvgui_pump();
        if (g_menu_cancel)
        {
            /* the back gesture (or Home, which sets g_eq_abort too) */
            g_menu_cancel = false;
            if (g_eq_sheet && !g_eq_abort)
            {
                /* one level, like everywhere else: the sheet only */
                eq_sheet_close();
                continue;
            }
            break;
        }
        if (g_eq_ask_reset)
        {
            g_eq_ask_reset = false;
            if (shell_yesno_run((const char *)str(LANG_N3_CONFIRM_EQ_RESET)) == 0)
            {
                eq_reset_to_defaults();
                be_eq_apply();
                eq_params_refresh(true);
            }
        }
        if (g_eq_ask_save)
        {
            g_eq_ask_save = false;
            eq_save_preset_ex();
        }
    }
    ui_session_close(eq_session_cancel);
    eq_sheet_close();

    /* every change was applied live; Home / lock just skip the file */
    if (!g_eq_abort)
        settings_save();
    g_eq_abort = false;
    /* the back gesture ended this editor, not the menu underneath it */
    g_menu_cancel = false;
    lv_obj_del(panel);
    lvgui_pump();
    return false;
}

/* ---- Bluetooth menu as a native do_menu tree -------------------------- */
static int bt_open_output(void) { return bt_lvgl_output(); }
static int bt_open_input(void)  { return bt_lvgl_input(); }
static int bt_do_reset(void)    { return bt_lvgl_reset(); }

MENUITEM_FUNCTION(bt_out_item, 0, ID2P(LANG_BT_AUDIO_OUT),
                  bt_open_output, NULL, Icon_Submenu);
MENUITEM_FUNCTION(bt_in_item, 0, ID2P(LANG_BT_AUDIO_IN),
                  bt_open_input, NULL, Icon_Submenu);
MENUITEM_FUNCTION(bt_rst_item, 0, ID2P(LANG_BT_RESET),
                  bt_do_reset, NULL, Icon_Submenu);

MAKE_MENU(bt_lvgl_menu, ID2P(LANG_BLUETOOTH), NULL, Icon_Submenu,
          &bt_out_item, &bt_in_item, &bt_rst_item);

int lvgui_bt_menu(void)
{
    return do_menu(&bt_lvgl_menu, NULL, NULL, false);
}

/* ---- native date/time editor (screens.c set_time_screen stand-in) ------- */
static bool g_stm_done, g_stm_ok;

static void stm_session_cancel(void)
{
    g_stm_done = true;
    g_stm_ok = false;
}
static struct tm g_stm;
static lv_obj_t *g_stm_labels[6];

static void stm_scrim_cb(lv_event_t *e)
{
    (void)e;
    g_stm_done = true;
    g_stm_ok = false;
}

static int stm_get(int i)
{
    switch (i)
    {
        case 0: return g_stm.tm_hour;
        case 1: return g_stm.tm_min;
        case 2: return g_stm.tm_sec;
        case 3: return g_stm.tm_year;
        case 4: return g_stm.tm_mon;
        default: return g_stm.tm_mday;
    }
}

static void stm_set(int i, int v)
{
    switch (i)
    {
        case 0: g_stm.tm_hour = v; break;
        case 1: g_stm.tm_min = v; break;
        case 2: g_stm.tm_sec = v; break;
        case 3: g_stm.tm_year = v; break;
        case 4: g_stm.tm_mon = v; break;
        default: g_stm.tm_mday = v; break;
    }
}

static int stm_days(void)
{
    static const int d[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int y = g_stm.tm_year + 1900, m = g_stm.tm_mon;
    if (m == 1 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0))
        return 29;
    return d[m];
}

static void stm_label_refresh(int i)
{
    char b[16];
    if (!g_stm_labels[i])
        return;
    if (i == 3)
        snprintf(b, sizeof b, "%04d", g_stm.tm_year + 1900);
    else if (i == 4)
        snprintf(b, sizeof b, "%02d", g_stm.tm_mon + 1);
    else
        snprintf(b, sizeof b, "%02d", stm_get(i));
    lv_label_set_text(g_stm_labels[i], b);
}

static void stm_step_cb(lv_event_t *e)
{
    long code = (long)(intptr_t)lv_event_get_user_data(e);
    int i = (int)(code >> 1);
    int dir = (code & 1) ? 1 : -1;
    int mn = (i == 5) ? 1 : (i == 3 ? 1 : 0);
    int mx = (i == 0) ? 23 : (i == 1 || i == 2) ? 59 :
             (i == 3) ? 200 : (i == 4) ? 11 : stm_days();

    int v = stm_get(i) + dir;
    if (v < mn)
        v = mn;
    if (v > mx)
        v = mx;
    stm_set(i, v);
    if (g_stm.tm_mday > stm_days())
        g_stm.tm_mday = stm_days();
    for (int k = 0; k < 6; k++)
        stm_label_refresh(k);
}

static void stm_btn_cb(lv_event_t *e)
{
    g_stm_ok = (intptr_t)lv_event_get_user_data(e) != 0;
    g_stm_done = true;
}

bool lvgui_set_time_screen(const char *title, struct tm *tm, bool set_date)
{
    static const int caps[6] = {
        'H', 'M', 'S', 'Y', 0, 'D'
    };
    (void)caps;

    g_stm = *tm;
    g_stm_done = false;
    g_stm_ok = false;

    lv_obj_t *scr = lv_layer_top();
    lv_obj_t *scrim = lv_obj_create(scr);
    lv_obj_set_size(scrim, 360, 480);
    lv_obj_set_pos(scrim, 0, 0);
    lv_obj_add_flag(scrim, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(scrim, th->scrim, 0);
    lv_obj_set_style_bg_opa(scrim, th->scrim_opa, 0);
    lv_obj_set_style_border_width(scrim, 0, 0);
    lv_obj_set_style_radius(scrim, 0, 0);
    lv_obj_set_style_pad_all(scrim, 0, 0);
    lv_obj_add_event_cb(scrim, stm_scrim_cb, LV_EVENT_CLICKED, NULL);

    const int CW = 340, CH = set_date ? 258 : 178;
    int cx = (360 - CW) / 2, cy = (480 - CH) / 2;
    shell_soft_shadow(scrim, cx, cy, CW, CH, th->radius, 6);
    lv_obj_t *card = shell_glass_new(scrim);
    lv_obj_set_size(card, CW, CH);
    lv_obj_set_pos(card, cx, cy);
    lv_obj_set_style_bg_color(card, th->glass_bg, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, th->border_white, 0);
    lv_obj_set_style_border_opa(card, th->card_border_opa, 0);
    lv_obj_set_style_radius(card, th->radius, 0);

    lv_obj_t *t = lv_label_create(card);
    lv_label_set_text(t, title ? title : "");
    lv_obj_set_style_text_color(t, th->fg_text, 0);
    lv_obj_set_style_text_font(t, th->font_cjk, 0);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 10);

    /* two rows of [-] value [+] steppers: time then (optionally) date */
    for (int row = 0; row < 2; row++)
    {
        if (row == 1 && !set_date)
            break;
        int y = 52 + row * 62;
        for (int c = 0; c < 3; c++)
        {
            int i = row * 3 + c;
            int gx = 16 + c * 104;

            lv_obj_t *b = lv_btn_create(card);
            lv_obj_set_size(b, 30, 30);
            lv_obj_set_pos(b, gx, y);
            lv_obj_set_style_bg_color(b, th->btn_secondary, 0);
            lv_obj_set_style_bg_opa(b, th->btn_secondary_opa, 0);
            lv_obj_set_style_radius(b, 10, 0);
            lv_obj_add_event_cb(b, stm_step_cb, LV_EVENT_CLICKED,
                                (void *)(long)(i * 2));

            lv_obj_t *bl = lv_label_create(b);
            lv_label_set_text(bl, LV_SYMBOL_MINUS);
            lv_obj_set_style_text_color(bl, th->fg_text, 0);
            lv_obj_set_style_text_font(bl, th->font_symbol, 0);
            lv_obj_center(bl);

            lv_obj_t *v = lv_label_create(card);
            lv_obj_set_style_text_font(v, th->font_symbol, 0);
            lv_obj_set_style_text_color(v, th->fg_text, 0);
            lv_obj_set_width(v, 40);
            lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_pos(v, gx + 32, y + 7);
            g_stm_labels[i] = v;
            stm_label_refresh(i);

            b = lv_btn_create(card);
            lv_obj_set_size(b, 30, 30);
            lv_obj_set_pos(b, gx + 74, y);
            lv_obj_set_style_bg_color(b, th->btn_secondary, 0);
            lv_obj_set_style_bg_opa(b, th->btn_secondary_opa, 0);
            lv_obj_set_style_radius(b, 10, 0);
            lv_obj_add_event_cb(b, stm_step_cb, LV_EVENT_CLICKED,
                                (void *)(long)(i * 2 + 1));

            bl = lv_label_create(b);
            lv_label_set_text(bl, LV_SYMBOL_PLUS);
            lv_obj_set_style_text_color(bl, th->fg_text, 0);
            lv_obj_set_style_text_font(bl, th->font_symbol, 0);
            lv_obj_center(bl);
        }
    }

    /* OK / cancel buttons */
    lv_obj_t *ok = lv_btn_create(card);
    lv_obj_set_size(ok, 144, 38);
    lv_obj_set_pos(ok, 16, CH - 52);
    lv_obj_set_style_bg_color(ok, th->accent_blue, 0);
    lv_obj_set_style_radius(ok, 12, 0);
    lv_obj_add_event_cb(ok, stm_btn_cb, LV_EVENT_CLICKED, (void *)1);
    lv_obj_t *okl = lv_label_create(ok);
    lv_label_set_text(okl, str(LANG_SET_BOOL_YES));
    lv_obj_set_style_text_color(okl, lv_color_white(), 0);
    lv_obj_set_style_text_font(okl, th->font_cjk, 0);
    lv_obj_center(okl);

    lv_obj_t *no = lv_btn_create(card);
    lv_obj_set_size(no, 144, 38);
    lv_obj_set_pos(no, CW - 160, CH - 52);
    lv_obj_set_style_bg_color(no, th->btn_secondary, 0);
    lv_obj_set_style_bg_opa(no, th->btn_secondary_opa, 0);
    lv_obj_set_style_radius(no, 12, 0);
    lv_obj_add_event_cb(no, stm_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *nol = lv_label_create(no);
    lv_label_set_text(nol, str(LANG_CANCEL));
    lv_obj_set_style_text_color(nol, th->fg_text, 0);
    lv_obj_set_style_text_font(nol, th->font_cjk, 0);
    lv_obj_center(nol);

    ui_session_open(stm_session_cancel);
    while (!g_stm_done && !g_menu_cancel)
        lvgui_pump();
    ui_session_close(stm_session_cancel);
    if (g_menu_cancel)
    {
        g_menu_cancel = false;
        g_stm_done = true;
        g_stm_ok = false;
    }

    if (g_stm_ok)
        *tm = g_stm;
    else
        tm->tm_year = -1;                      /* stock cancel contract */

    lv_obj_del(scrim);
    lvgui_pump();
    return false;
}

/* ---- native UI font-size picker (theme_menu 字体, persisted setting) ----- */
/* ---- native main-menu (root menu) editor -------------------------------- */
static const char *g_rm_keys[24];
static unsigned char g_rm_en[24];
static lv_obj_t *g_rm_marks[24];
static int g_rm_n;
static bool g_rm_done;

static void rm_row_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= g_rm_n)
        return;
    g_rm_en[i] = !g_rm_en[i];
    lv_label_set_text(g_rm_marks[i], g_rm_en[i] ? LV_SYMBOL_OK : "");
}

static void rm_apply_cb(lv_event_t *e)
{
    (void)e;
    const char *sel[24];
    int k = 0;
    for (int i = 0; i < g_rm_n; i++)
        if (g_rm_en[i])
            sel[k++] = g_rm_keys[i];
    if (k == 0)
        return;
    be_root_apply(sel, k);
    settings_save();
    shell_home_rebuild();               /* apply immediately: no reboot */
    shell_toast(300, str(LANG_N3_APPLIED), LV_SYMBOL_OK);
    g_rm_done = true;
    shell_nav_pop();
}

static void rm_close_cb(lv_event_t *e)
{
    (void)e;
    g_rm_done = true;
}

int lvgui_root_menu_edit(void)
{
    const char *labels[24];
    g_rm_done = false;
    g_rm_n = be_root_items(g_rm_keys, labels, g_rm_en, 24);
    if (g_rm_n <= 0)
        return 0;

    lv_obj_t *list;
    lv_obj_t *scr = shell_menu_screen_push(str(LANG_MAIN_MENU), &list,
                                           rm_close_cb);
    for (int i = 0; i < g_rm_n; i++)
    {
        lv_obj_t *row = shell_menu_row_new(list, NULL, false, labels[i],
                                           false, false, i, rm_row_cb, -1);
        lv_obj_t *m = lv_label_create(row);
        lv_label_set_text(m, g_rm_en[i] ? LV_SYMBOL_OK : "");
        lv_obj_set_style_text_font(m, th->font_symbol, 0);
        lv_obj_set_style_text_color(m,
            g_rm_en[i] ? th->accent_blue : th->fg_dim, 0);
        lv_obj_align(m, LV_ALIGN_RIGHT_MID, -14, 0);
        g_rm_marks[i] = m;
    }
    /* keep the last row clear of the floating apply button */
    lv_obj_set_style_pad_bottom(list, 64, 0);
    lv_obj_update_layout(list);
    lv_obj_t *btn = lv_btn_create(scr);
    lv_obj_set_size(btn, 340, 48);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, 0, -8);
    lv_obj_set_style_bg_color(btn, th->accent_blue, 0);
    lv_obj_set_style_radius(btn, 16, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, rm_apply_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl = lv_label_create(btn);
    lv_label_set_text(bl, str(LANG_N3_APPLY));
    lv_obj_set_style_text_color(bl, th->fg_inverse, 0);
    lv_obj_center(bl);

    lv_obj_invalidate(lv_scr_act());
    lv_refr_now(NULL);
    ui_wait(&g_rm_done);
    return 0;
}

int lvgui_font_pick(void)
{
    static char bufs[3][24];
    static const char *lbl[3];
    int cur = global_settings.ui_font_size;

    if (cur < 0 || cur > 2)
        cur = 1;
    snprintf(bufs[0], sizeof bufs[0], "%s", str(LANG_N3_SMALL));
    snprintf(bufs[1], sizeof bufs[1], "%s", str(LANG_NORMAL));
    snprintf(bufs[2], sizeof bufs[2], "%s", str(LANG_N3_LARGE));
    for (int i = 0; i < 3; i++)
        lbl[i] = bufs[i];

    int sel = shell_list_pick(str(LANG_N3_FONT_SIZE), lbl, 3, cur);
    if (sel >= 0 && sel != cur)
    {
        global_settings.ui_font_size = sel;
        settings_save();
        /* fonts come from the theme: apply at once and start over on Home */
        ui_theme_init();
        shell_theme_refresh();
        shell_home_rebuild();
        shell_nav_pop();           /* come back to this menu, not to Home */
        g_menu_rebuild = true;
    }
    return GO_TO_PREVIOUS;
}

/* ---- native UI theme picker (theme_menu 主题, persisted setting) --------- */
int lvgui_theme_pick(void)
{
    static char bufs[2][24];
    static const char *lbl[2];
    int cur = global_settings.ui_dark_mode ? 1 : 0;

    snprintf(bufs[0], sizeof bufs[0], "%s", str(LANG_N3_LIGHT));
    snprintf(bufs[1], sizeof bufs[1], "%s", str(LANG_N3_DARK));
    lbl[0] = bufs[0];
    lbl[1] = bufs[1];

    int sel = shell_list_pick(str(LANG_N3_UI_THEME), lbl, 2, cur);
    if (sel >= 0 && sel != cur)
    {
        global_settings.ui_dark_mode = (sel == 1);
        settings_save();
        /* live switch: refill the palette and rebuild the UI (no reboot) */
        ui_theme_init();
        shell_theme_refresh();
        shell_home_rebuild();
        shell_nav_pop();           /* come back to this menu, not to Home */
        g_menu_rebuild = true;
    }
    return GO_TO_PREVIOUS;
}

/* ---- native backdrop picker (theme_menu 背景, persisted setting) --------- */
int lvgui_backdrop_pick(void)
{
    static char bufs[8][24];
    static const char *lbl[8];
    static const int ids[8] = {
        LANG_N3_BD_THEME, LANG_N3_BD_AURORA, LANG_N3_BD_SUNSET,
        LANG_N3_BD_FOREST, LANG_N3_BD_MIDNIGHT, LANG_N3_BD_DUNE,
        LANG_N3_BD_GRAPHITE, LANG_N3_BD_BLACK,
    };
    int cur = global_settings.ui_backdrop;

    if (cur < 0 || cur > 7)
        cur = 0;
    for (int i = 0; i < 8; i++)
    {
        snprintf(bufs[i], sizeof bufs[i], "%s", str(ids[i]));
        lbl[i] = bufs[i];
    }

    int sel = shell_list_pick(str(LANG_N3_BACKDROP), lbl, 8, cur);
    if (sel >= 0 && sel != cur)
    {
        global_settings.ui_backdrop = sel;
        settings_save();
        /* regenerate the wallpaper and rebuild Home in place */
        shell_theme_refresh();
        shell_home_rebuild();
        shell_nav_pop();           /* come back to this menu, not to Home */
        g_menu_rebuild = true;
    }
    return GO_TO_PREVIOUS;
}

/* ---- network-source player screens (netfm / bt-rx / dlna) ---------------
 * Redesigned playback UI for the three stream sources: hero card (icon,
 * source name, live state pill), info card, optional progress/buffer bar
 * and a stop button. Back gesture leaves the source running (stock
 * semantics); the stop button requests teardown by the stock caller. */
struct netsrc_data {
    char main[96];              /* station / track / peer               */
    char state[48];             /* live state text                      */
    bool active;                /* playing / connected -> accent colour */
    char lab[4][28];
    char val[4][40];
    int pct;                    /* 0..100, -1 = no bar                  */
    char bar_r[28];             /* text right of the bar                */
    const unsigned char *art;   /* cover bytes (RAM), NULL = none       */
    size_t art_len;
    unsigned art_gen;
    long dur_ms;
};

struct netsrc_view {
    const char *title;
    const char *icon;           /* LV_SYMBOL_* */
    const char *stop;           /* stop button caption */
    const char *bar_lab;        /* NULL = no bar, "" = bar without label */
    int period_ms;
    void (*fetch)(struct netsrc_data *d);
    int (*step)(int dir);       /* prev/next station, NULL = none */
    int icon_kind;              /* 0 = LV_SYMBOL icon, 1 = drawn radio */
};

static struct {
    const struct netsrc_view *v;
    struct netsrc_data d;
    lv_obj_t *scr;
    lv_obj_t *main_l, *state_l, *info_l, *bar, *bar_r_l, *bar_l_l;
    long dur_ms;
    lv_obj_t *tile, *art_img, *art_box;
    lv_img_dsc_t *art_dsc_p;
    lvui_art_t *art_dsc;
    unsigned art_gen;
    char infobuf[128];
    lv_timer_t *tm;
    bool done;
    int stop_req;
} g_ns;

static void ns_apply(void);

/* volume side capsule (same interaction as the local player) */
static lv_obj_t *g_ns_vol_ovl;
static lv_obj_t *g_ns_vol_val;

static void ns_vol_update(void)
{
    int v = global_status.volume;
    int lo = sound_min(SOUND_VOLUME), hi = sound_max(SOUND_VOLUME);
    int pct = hi > lo ? (v - lo) * 100 / (hi - lo) : 0;
    ui_volume_label(g_ns_vol_val, pct);
}

static void ns_vol_slider_cb(lv_event_t *e)
{
    int v = lv_slider_get_value(lv_event_get_target(e));
    sound_set(SOUND_VOLUME, v);
    global_status.volume = v;
    ns_vol_update();
}

static void ns_vol_scrim_cb(lv_event_t *e)
{
    (void)e;
    if (g_ns_vol_ovl)
        lv_obj_del(g_ns_vol_ovl);
    g_ns_vol_ovl = NULL;
    g_ns_vol_val = NULL;
}

static void ns_vol_toggle(void)
{
    if (g_ns_vol_ovl)
    {
        ns_vol_scrim_cb(NULL);
        return;
    }
    if (!g_ns.scr)
        return;

    lv_obj_t *ovl = lv_obj_create(g_ns.scr);
    lv_obj_set_size(ovl, 360, 480);
    lv_obj_set_pos(ovl, 0, 0);
    lv_obj_set_style_bg_opa(ovl, th->scrim_opa, 0);
    lv_obj_set_style_bg_color(ovl, th->scrim, 0);
    lv_obj_set_style_radius(ovl, 0, 0);
    lv_obj_set_style_border_width(ovl, 0, 0);
    shell_style_shadow_off(ovl);
    lv_obj_add_event_cb(ovl, ns_vol_scrim_cb, LV_EVENT_CLICKED, NULL);
    g_ns_vol_ovl = ovl;

    lv_obj_t *cap = ui_volume_capsule(ovl, 360 - 44 - 30, 132,
                                      ns_vol_slider_cb, NULL,
                                      &g_ns_vol_val);
    (void)cap;
}

static void ns_vol_btn_cb(lv_event_t *e)
{
    (void)e;
    ns_vol_toggle();
}

static void ns_step_cb(lv_event_t *e)
{
    int dir = (int)(intptr_t)lv_event_get_user_data(e);
    if (g_ns.v && g_ns.v->step && g_ns.v->step(dir) >= 0)
        ns_apply();
}

static void ns_bar_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *ind;
    lv_point_t p;
    lv_area_t a;
    int w, pct, ms;

    if (!g_ns.bar || !g_ns.v || g_ns.v->icon_kind != 2 || g_ns.dur_ms <= 0)
        return;
    if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING &&
        code != LV_EVENT_RELEASED)
        return;
    ind = lv_indev_get_act();
    if (!ind)
        return;
    lv_indev_get_point(ind, &p);
    lv_obj_get_coords(g_ns.bar, &a);
    w = lv_area_get_width(&a);
    if (w <= 0)
        return;
    pct = (p.x - a.x1) * 100 / w;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    lv_bar_set_value(g_ns.bar, pct, LV_ANIM_OFF);
    ms = (int)(g_ns.dur_ms * pct / 100);
    if (code == LV_EVENT_RELEASED)
        be_dlna_seek(ms);
}

static void ns_apply(void)
{
    const struct netsrc_view *v = g_ns.v;
    struct netsrc_data *d = &g_ns.d;
    if (!v)
        return;
    v->fetch(d);
    {
        /* Follow the shared decoded cover (whichever consumer decoded it);
         * the compressed bytes may already be gone by the time we look.
         * The lock keeps the download thread from freeing them mid-decode. */
        int pw = 0, ph = 0;
        unsigned pg = 0;
        const void *px;

        dlna_output_art_lock();
        px = be_dlna_art_pixels(&pw, &ph, &pg);

        if (g_ns.tile && pg != g_ns.art_gen)
        {
            lv_img_dsc_t *dsc;
            bool ok = false;

            g_ns.art_gen = pg;
            if (g_ns.art_img)
            {
                lv_obj_del(g_ns.art_img);
                g_ns.art_img = NULL;
            }
            if (g_ns.art_box)
            {
                lv_obj_del(g_ns.art_box);
                g_ns.art_box = NULL;
            }
            if (g_ns.art_dsc_p)
            {
                free(g_ns.art_dsc_p);
                g_ns.art_dsc_p = NULL;
            }

            /* only pixels decoded from THIS generation count */
            if (pg == d->art_gen && px && pw > 0)
                ok = true;
            else if (d->art && d->art_len &&
                     be_dlna_art_decode(d->art, d->art_len, d->art_gen))
            {
                px = be_dlna_art_pixels(&pw, &ph, &pg);
                g_ns.art_gen = pg;
                ok = (px != NULL && pw > 0);
            }

            dsc = calloc(1, sizeof *dsc);
            if (ok && dsc)
            {
                dsc->header.always_zero = 0;
                dsc->header.w = (lv_coord_t)pw;
                dsc->header.h = (lv_coord_t)ph;
                dsc->header.cf = LV_IMG_CF_TRUE_COLOR;
                dsc->data_size = (uint32_t)pw * (uint32_t)ph * 2;
                dsc->data = (const uint8_t *)px;
                g_ns.art_dsc_p = dsc;

                g_ns.art_box = lv_obj_create(g_ns.scr);
                lv_obj_set_size(g_ns.art_box, 240, 240);
                lv_obj_set_pos(g_ns.art_box, 60, 62);
                lv_obj_set_style_radius(g_ns.art_box, 18, 0);
                lv_obj_set_style_bg_opa(g_ns.art_box, LV_OPA_TRANSP, 0);
                lv_obj_set_style_border_width(g_ns.art_box, 0, 0);
                lv_obj_set_style_pad_all(g_ns.art_box, 0, 0);
                lv_obj_set_style_clip_corner(g_ns.art_box, true, 0);
                shell_style_shadow_off(g_ns.art_box);
                lv_obj_clear_flag(g_ns.art_box, LV_OBJ_FLAG_SCROLLABLE);

                g_ns.art_img = lv_img_create(g_ns.art_box);
                lv_img_set_src(g_ns.art_img, dsc);
                lv_obj_center(g_ns.art_img);
                lv_obj_clear_flag(g_ns.art_img, LV_OBJ_FLAG_CLICKABLE);
            }
            else
            {
                ok = false;
                free(dsc);
            }

            if (ok)
            {
                lv_obj_add_flag(g_ns.tile, LV_OBJ_FLAG_HIDDEN);
                lv_obj_set_pos(g_ns.main_l, 15, 308);
                lv_obj_add_flag(g_ns.state_l, LV_OBJ_FLAG_HIDDEN);
                if (g_ns.info_l)
                    lv_obj_add_flag(g_ns.info_l, LV_OBJ_FLAG_HIDDEN);
            }
            else
            {
                lv_obj_clear_flag(g_ns.tile, LV_OBJ_FLAG_HIDDEN);
                lv_obj_set_pos(g_ns.main_l, 15, 218);
                lv_obj_clear_flag(g_ns.state_l, LV_OBJ_FLAG_HIDDEN);
                if (g_ns.info_l)
                    lv_obj_clear_flag(g_ns.info_l, LV_OBJ_FLAG_HIDDEN);
            }
        }
    }
    dlna_output_art_unlock();
    lv_label_set_text(g_ns.main_l, d->main[0] ? d->main : "-");
    lv_obj_set_style_text_color(g_ns.state_l,
        d->active ? th->accent : th->fg_dim, 0);
    lv_label_set_text(g_ns.state_l, d->state);
    {
        int n = 0;
        g_ns.infobuf[0] = '\0';
        for (int i = 0; i < 4; i++)
        {
            if (!d->val[i][0])
                continue;
            if (n)
                strlcat(g_ns.infobuf, " · ", sizeof g_ns.infobuf);
            strlcat(g_ns.infobuf, d->val[i], sizeof g_ns.infobuf);
            n++;
        }
    }
    if (g_ns.info_l)
        lv_label_set_text(g_ns.info_l, g_ns.infobuf);
    if (g_ns.bar)
        lv_bar_set_value(g_ns.bar, d->pct < 0 ? 0 : d->pct, LV_ANIM_OFF);
    g_ns.dur_ms = d->dur_ms;
    if (g_ns.bar_l_l && g_ns.v && g_ns.v->icon_kind == 2 && g_ns.dur_ms > 0)
    {
        unsigned int ms = (unsigned int)(g_ns.dur_ms *
                                         (d->pct < 0 ? 0 : d->pct) / 100);
        char eb[16];
        snprintf(eb, sizeof eb, "%u:%02u", ms / 60000, (ms / 1000) % 60);
        lv_label_set_text(g_ns.bar_l_l, eb);
    }
    if (g_ns.bar_r_l)
        lv_label_set_text(g_ns.bar_r_l, d->pct < 0 ? "" : d->bar_r);
}

static void ns_timer_cb(lv_timer_t *t)
{
    (void)t;
    /* the netfm screen (the only source with a step callback) must close
     * when the stream is stopped elsewhere, e.g. from the control centre */
    if (!g_ns.done && g_ns.v && g_ns.v->step && !be_media_is_radio())
    {
        g_ns.done = true;
        shell_nav_pop();
        return;
    }
    ns_apply();
}

static void ns_stop_cb(lv_event_t *e)
{
    (void)e;
    if (g_ns.v && g_ns.v->icon_kind == 2)
        be_dlna_stop();
    g_ns.stop_req = 1;
    g_ns.done = true;
    shell_nav_pop();            /* deferred: event-cb safe */
}

static void ns_close_cb(lv_event_t *e)
{
    (void)e;
    if (!g_ns.done)
    {
        g_ns.stop_req = 0;
        g_ns.done = true;
    }
}

/* small round transport button, same style as the local player */
static lv_obj_t *ns_gbtn(lv_obj_t *parent, lv_coord_t x, const char *sym,
                         bool accent, lv_event_cb_t cb, void *ud)
{
    return ui_round_btn(parent, x, 8, 48, sym, false, accent, cb, ud);
}

static int lvgui_netsrc_screen(const struct netsrc_view *v)
{
    g_ns.done = false;
    g_ns.stop_req = 0;
    g_ns.v = v;
    memset(&g_ns.d, 0, sizeof g_ns.d);
    g_ns.d.pct = -1;
    g_ns.main_l = g_ns.state_l = g_ns.info_l = NULL;
    g_ns.bar = g_ns.bar_r_l = g_ns.bar_l_l = NULL;
    g_ns.dur_ms = 0;
    g_ns.tile = g_ns.art_img = g_ns.art_box = NULL;
    g_ns.art_dsc_p = NULL;
    g_ns.art_dsc = NULL;
    g_ns.art_gen = 0;

    v->fetch(&g_ns.d);          /* first fill: decides the row count */

    lv_obj_t *scr = shell_screen_new();
    shell_statusbar_build(scr);
    shell_header(scr, v->title);
    lv_obj_add_event_cb(scr, ns_close_cb, LV_EVENT_DELETE, NULL);
    g_ns.scr = scr;

    /* integral player layout: one continuous screen, no cards */
    shell_soft_shadow(scr, 124, 92, 112, 112, 56, 8);
    lv_obj_t *tile = lv_obj_create(scr);
    lv_obj_set_size(tile, 112, 112);
    lv_obj_set_pos(tile, 124, 92);
    lv_obj_set_style_radius(tile, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(tile, th->accent_blue, 0);
    lv_obj_set_style_pad_all(tile, 0, 0);   /* default theme pad shifts
                                               absolutely-positioned art by
                                               ~17px right+down without it */
    shell_style_shadow_off(tile);
    lv_obj_clear_flag(tile, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    g_ns.tile = tile;
    if (v->icon_kind == 1)
    {
        /* skeuomorphic portable radio, centred on the tile (pad 0):
         * antenna w/ ball tip, shaded cabinet, silver speaker with cone,
         * grille dots and a tuning dial with a pointer. */
        static const lv_point_t ant[] = { {40, 33}, {58, 9} };
        lv_obj_t *antl = lv_line_create(tile);
        lv_line_set_points(antl, ant, 2);
        lv_obj_set_style_line_color(antl, lv_color_hex(0xdde6f2), 0);
        lv_obj_set_style_line_width(antl, 3, 0);
        lv_obj_set_style_line_rounded(antl, true, 0);

        lv_obj_t *tip = lv_obj_create(tile);
        lv_obj_set_size(tip, 6, 6);
        lv_obj_set_pos(tip, 55, 6);
        lv_obj_set_style_radius(tip, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(tip, lv_color_hex(0xdde6f2), 0);
        lv_obj_set_style_bg_opa(tip, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(tip, 0, 0);
        shell_style_shadow_off(tip);
        lv_obj_clear_flag(tip, LV_OBJ_FLAG_SCROLLABLE |
                               LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *body = lv_obj_create(tile);
        lv_obj_set_size(body, 78, 52);
        lv_obj_set_pos(body, 17, 31);
        lv_obj_set_style_radius(body, 12, 0);
        lv_obj_set_style_bg_color(body, lv_color_hex(0x49566c), 0);
        lv_obj_set_style_bg_grad_color(body, lv_color_hex(0x1f2735), 0);
        lv_obj_set_style_bg_grad_dir(body, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(body, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(body, lv_color_hex(0x9fb0ca), 0);
        lv_obj_set_style_border_width(body, 1, 0);
        lv_obj_set_style_pad_all(body, 0, 0);
        shell_style_shadow_off(body);
        lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLLABLE |
                                LV_OBJ_FLAG_CLICKABLE);

        /* speaker: silver ring + dark cone + centre dot */
        lv_obj_t *ring = lv_obj_create(body);
        lv_obj_set_size(ring, 30, 30);
        lv_obj_set_pos(ring, 13, 11);
        lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(ring, lv_color_hex(0xd7dfea), 0);
        lv_obj_set_style_bg_grad_color(ring, lv_color_hex(0x7e8ea6), 0);
        lv_obj_set_style_bg_grad_dir(ring, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(ring, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(ring, lv_color_hex(0xf2f6fb), 0);
        lv_obj_set_style_border_width(ring, 1, 0);
        lv_obj_set_style_pad_all(ring, 0, 0);
        shell_style_shadow_off(ring);
        lv_obj_clear_flag(ring, LV_OBJ_FLAG_SCROLLABLE |
                                LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *cone = lv_obj_create(ring);
        lv_obj_set_size(cone, 20, 20);
        lv_obj_align(cone, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_radius(cone, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(cone, lv_color_hex(0x232c3c), 0);
        lv_obj_set_style_bg_opa(cone, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(cone, 0, 0);
        shell_style_shadow_off(cone);
        lv_obj_clear_flag(cone, LV_OBJ_FLAG_SCROLLABLE |
                                LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *cd = lv_obj_create(cone);
        lv_obj_set_size(cd, 6, 6);
        lv_obj_align(cd, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_radius(cd, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(cd, lv_color_hex(0x8494ab), 0);
        lv_obj_set_style_bg_opa(cd, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(cd, 0, 0);
        shell_style_shadow_off(cd);
        lv_obj_clear_flag(cd, LV_OBJ_FLAG_SCROLLABLE |
                               LV_OBJ_FLAG_CLICKABLE);

        /* grille dots between speaker and dial */
        for (int g = 0; g < 3; g++)
        {
            lv_obj_t *gd = lv_obj_create(body);
            lv_obj_set_size(gd, 3, 3);
            lv_obj_set_pos(gd, 47, 18 + g * 8);
            lv_obj_set_style_radius(gd, 1, 0);
            lv_obj_set_style_bg_color(gd, lv_color_hex(0xaebdd2), 0);
            lv_obj_set_style_bg_opa(gd, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(gd, 0, 0);
            shell_style_shadow_off(gd);
            lv_obj_clear_flag(gd, LV_OBJ_FLAG_SCROLLABLE |
                                   LV_OBJ_FLAG_CLICKABLE);
        }

        /* tuning dial with pointer */
        lv_obj_t *dial = lv_obj_create(body);
        lv_obj_set_size(dial, 14, 14);
        lv_obj_set_pos(dial, 55, 19);
        lv_obj_set_style_radius(dial, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dial, lv_color_hex(0x2a3446), 0);
        lv_obj_set_style_bg_opa(dial, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(dial, lv_color_hex(0xe8eef7), 0);
        lv_obj_set_style_border_width(dial, 2, 0);
        lv_obj_set_style_pad_all(dial, 0, 0);
        shell_style_shadow_off(dial);
        lv_obj_clear_flag(dial, LV_OBJ_FLAG_SCROLLABLE |
                                LV_OBJ_FLAG_CLICKABLE);

        static const lv_point_t ptr[] = { {62, 33}, {66, 37} };
        lv_obj_t *ptl = lv_line_create(body);
        lv_line_set_points(ptl, ptr, 2);
        lv_obj_set_style_line_color(ptl, lv_color_hex(0xdde6f2), 0);
        lv_obj_set_style_line_width(ptl, 2, 0);
        lv_obj_set_style_line_rounded(ptl, true, 0);
    }
    else if (v->icon_kind == 2)
    {
        /* official-style DLNA mark: pre-rendered anti-aliased bitmap */
        LV_IMG_DECLARE(ui_icon_dlna);
        lv_obj_t *im = lv_img_create(tile);
        lv_img_set_src(im, &ui_icon_dlna);
        lv_obj_set_style_img_recolor(im, th->fg_ink, 0);
        lv_obj_set_style_img_recolor_opa(im, LV_OPA_COVER, 0);
        lv_obj_center(im);
        lv_img_set_zoom(im, 298);      /* 48 px -> ~56 px on the disc */
    }
    else
    {
        lv_obj_t *il = lv_label_create(tile);
        lv_label_set_text(il, v->icon ? v->icon : "");
        lv_obj_set_style_text_font(il, th->font_big, 0);
        lv_obj_set_style_text_color(il, th->fg_ink, 0);
        lv_obj_center(il);
    }

    g_ns.main_l = lv_label_create(scr);
    lv_obj_set_style_text_font(g_ns.main_l, th->font_cjk, 0);
    lv_obj_set_style_text_color(g_ns.main_l, th->fg_text, 0);
    lv_obj_set_style_text_align(g_ns.main_l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(g_ns.main_l, LV_LABEL_LONG_WRAP);
    lv_obj_set_size(g_ns.main_l, 330, 44);
    lv_obj_set_pos(g_ns.main_l, 15, 218);

    g_ns.state_l = lv_label_create(scr);
    lv_obj_set_style_text_font(g_ns.state_l, th->font_cjk, 0);
    lv_obj_set_style_text_align(g_ns.state_l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_size(g_ns.state_l, 330, 20);
    lv_obj_set_pos(g_ns.state_l, 15, 270);

    g_ns.info_l = lv_label_create(scr);
    lv_obj_set_style_text_font(g_ns.info_l, th->font_cjk, 0);
    lv_obj_set_style_text_color(g_ns.info_l, th->fg_dim, 0);
    lv_obj_set_style_text_align(g_ns.info_l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(g_ns.info_l, LV_LABEL_LONG_DOT);
    lv_obj_set_size(g_ns.info_l, 330, 20);
    lv_obj_set_pos(g_ns.info_l, 15, 296);

    if (v->bar_lab)
    {
        g_ns.bar = ui_progress_bar(scr, 30, 344, 300, 8, UI_BAR_BUFFER);
        lv_bar_set_range(g_ns.bar, 0, 100);
        lv_obj_add_flag(g_ns.bar, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(g_ns.bar, ns_bar_cb, LV_EVENT_ALL, NULL);

        if (*v->bar_lab)
        {
            lv_obj_t *bl = lv_label_create(scr);
            lv_label_set_text(bl, v->bar_lab);
            lv_obj_set_style_text_font(bl, th->font_cjk, 0);
            lv_obj_set_style_text_color(bl, th->fg_dim, 0);
            lv_obj_set_pos(bl, 30, 358);
        }

        g_ns.bar_l_l = lv_label_create(scr);
        lv_obj_set_style_text_font(g_ns.bar_l_l, th->font_cjk, 0);
        lv_obj_set_style_text_color(g_ns.bar_l_l, th->fg_dim, 0);
        lv_obj_set_pos(g_ns.bar_l_l, 16, 358);
        lv_label_set_text(g_ns.bar_l_l, "0:00");

        g_ns.bar_r_l = lv_label_create(scr);
        lv_obj_set_style_text_font(g_ns.bar_r_l, th->font_cjk, 0);
        lv_obj_set_style_text_color(g_ns.bar_r_l, th->fg_dim, 0);
        lv_obj_align(g_ns.bar_r_l, LV_ALIGN_TOP_RIGHT, -16, 358);
    }

    /* transport row: one full-width pill button group, evenly spread */
    {
        lv_obj_t *grp = ui_btn_group(scr, 10, 396, 340, 64);

        int n = v->step ? 4 : 2;
        int gap = (340 - n * 48) / (n + 1);
        int x = gap;
        if (v->step)
        {
            ns_gbtn(grp, x, LV_SYMBOL_PREV, false, ns_step_cb,
                    (void *)(intptr_t)-1);
            x += 48 + gap;
        }
        ns_gbtn(grp, x, LV_SYMBOL_STOP, false, ns_stop_cb, NULL);
        x += 48 + gap;
        if (v->step)
        {
            ns_gbtn(grp, x, LV_SYMBOL_NEXT, false, ns_step_cb,
                    (void *)(intptr_t)1);
            x += 48 + gap;
        }
        ns_gbtn(grp, x, LV_SYMBOL_VOLUME_MAX, false, ns_vol_btn_cb, NULL);
    }

    shell_nav_push(scr);

    ns_apply();
    g_ns.tm = lv_timer_create(ns_timer_cb,
                              v->period_ms >= 200 ? v->period_ms : 200,
                              NULL);
    lv_obj_invalidate(scr);
    lv_refr_now(NULL);

    bool ui_closed = ui_wait((volatile bool *)&g_ns.done);
    lv_timer_del(g_ns.tm);
    g_ns.v = NULL;
    if (g_ns.art_dsc)
    {
        lvui_art_free(g_ns.art_dsc);
        g_ns.art_dsc = NULL;
    }
    if (g_ns.art_dsc_p)
    {
        free(g_ns.art_dsc_p);
        g_ns.art_dsc_p = NULL;
    }
    g_ns.art_img = g_ns.tile = g_ns.art_box = NULL;
    g_ns.art_gen = 0;
    /* Home already tore the stack down / is about to: do not run another
     * timer cycle here, the job must unwind so the teardown can finish
     * outside it (the screen below must not be re-opened on the way). */
    if (ui_closed)
        lvgui_pump();           /* let the deferred nav pop run */
    return g_ns.stop_req;
}

/* ---- netfm (network radio) ---------------------------------------------- */
static void ns_fetch_netfm(struct netsrc_data *d)
{
    struct netfm_stream_status st;
    be_netfm_get_status(&st);

    switch (st.state)
    {
        case NETFM_STREAM_CONNECTING:   strlcpy(d->state, str(LANG_NETFM_ST_CONNECTING), sizeof d->state); break;
        case NETFM_STREAM_BUFFERING:    strlcpy(d->state, str(LANG_NETFM_ST_BUFFERING), sizeof d->state); break;
        case NETFM_STREAM_PLAYING:      strlcpy(d->state, str(LANG_NETFM_ST_PLAYING), sizeof d->state); break;
        case NETFM_STREAM_DISCONNECTED: strlcpy(d->state, str(LANG_NETFM_ST_DISCONNECTED), sizeof d->state); break;
        case NETFM_STREAM_ERROR:        strlcpy(d->state, str(LANG_NETFM_ST_ERROR), sizeof d->state); break;
        default:                        strlcpy(d->state, str(LANG_NETFM_ST_STOPPED), sizeof d->state); break;
    }
    d->active = (st.state == NETFM_STREAM_PLAYING);
    snprintf(d->main, sizeof d->main, "%.95s", st.name);
    snprintf(d->lab[0], sizeof d->lab[0], "%s", str(LANG_NETFM_FORMAT));
    snprintf(d->val[0], sizeof d->val[0], "%.11s", st.format);
    snprintf(d->lab[1], sizeof d->lab[1], "%s", str(LANG_NETFM_BITRATE));
    snprintf(d->val[1], sizeof d->val[1], "%d kbps", st.bitrate);
    snprintf(d->lab[2], sizeof d->lab[2], "%s", str(LANG_BT_RX_RATE));
    snprintf(d->val[2], sizeof d->val[2], "%d Hz", st.sample_rate);
    d->lab[3][0] = '\0';
    d->pct = st.buffer_percent;
    snprintf(d->bar_r, sizeof d->bar_r, "%d%%", st.buffer_percent);
}

int lvgui_netfm_play(struct netfm_stream_status *init)
{
    (void)init;
    struct netsrc_view v = { str(LANG_NETFM), NULL,
                             str(LANG_NETFM_STOP), str(LANG_NETFM_BUFFER),
                             1000, ns_fetch_netfm, be_netfm_step, 1 };
    return lvgui_netsrc_screen(&v);
}

/* ---- bluetooth receive ---------------------------------------------------*/
static void ns_fetch_bt(struct netsrc_data *d)
{
    char peer[64];

    be_bt_rx_peer(peer, sizeof peer);
    strlcpy(d->state, be_bt_rx_state_name(), sizeof d->state);
    d->active = be_bt_rx_connected();
    snprintf(d->main, sizeof d->main, "%.95s", peer[0] ? peer : d->state);
    snprintf(d->lab[0], sizeof d->lab[0], "%s", str(LANG_BT_CODEC));
    snprintf(d->val[0], sizeof d->val[0], "%.31s", be_bt_codec());
    snprintf(d->lab[1], sizeof d->lab[1], "%s", str(LANG_BT_RX_RATE));
    {
        int rate = be_bt_rx_rate();
        snprintf(d->val[1], sizeof d->val[1],
                 rate > 0 ? "%d Hz" : "-", rate);
    }
    d->lab[2][0] = '\0';
    d->lab[3][0] = '\0';
    d->pct = -1;
}

int lvgui_bt_rx_view(void)
{
    struct netsrc_view v = { str(LANG_BT_RX), LV_SYMBOL_BLUETOOTH,
                             str(LANG_BT_DISCONNECT), NULL,
                             1000, ns_fetch_bt };
    return lvgui_netsrc_screen(&v);
}

/* ---- DLNA renderer --------------------------------------------------------*/
static void ns_fetch_dlna(struct netsrc_data *d)
{
    struct dlna_stream_status st;
    be_dlna_get_status(&st);
    d->art = dlna_output_art_data(&d->art_len, &d->art_gen);

    switch (st.state)
    {
        case DLNA_STREAM_CONNECTING:   strlcpy(d->state, str(LANG_NETFM_ST_CONNECTING), sizeof d->state); break;
        case DLNA_STREAM_BUFFERING:    strlcpy(d->state, str(LANG_NETFM_ST_BUFFERING), sizeof d->state); break;
        case DLNA_STREAM_PLAYING:      strlcpy(d->state, str(LANG_NETFM_ST_PLAYING), sizeof d->state); break;
        case DLNA_STREAM_DISCONNECTED: strlcpy(d->state, str(LANG_NETFM_ST_DISCONNECTED), sizeof d->state); break;
        case DLNA_STREAM_ERROR:        strlcpy(d->state, str(LANG_NETFM_ST_ERROR), sizeof d->state); break;
        default:                       strlcpy(d->state, str(LANG_DLNA_IDLE), sizeof d->state); break;
    }
    d->active = (st.state == DLNA_STREAM_PLAYING);
    snprintf(d->main, sizeof d->main, "%.95s", st.name);
    snprintf(d->lab[0], sizeof d->lab[0], "%s", str(LANG_DLNA_FORMAT));
    snprintf(d->val[0], sizeof d->val[0], "%.11s", st.format);
    snprintf(d->lab[1], sizeof d->lab[1], "%s", str(LANG_DLNA_BITRATE));
    snprintf(d->val[1], sizeof d->val[1], "%d kbps", st.bitrate);
    snprintf(d->lab[2], sizeof d->lab[2], "%s", str(LANG_BT_RX_RATE));
    snprintf(d->val[2], sizeof d->val[2], "%d Hz", st.sample_rate);
    d->lab[3][0] = '\0';
    {
        long pos_ms = 0, dur_ms = 0;
        be_dlna_time(&pos_ms, &dur_ms);
        st.position_ms = pos_ms;
        st.duration_ms = dur_ms;
        d->dur_ms = dur_ms;
    }
    if (st.duration_ms > 0)
    {
        unsigned int ms = (unsigned int)st.position_ms;
        unsigned int dur = (unsigned int)st.duration_ms;
        d->pct = (int)(ms * 100 / dur);
        snprintf(d->bar_r, sizeof d->bar_r, "%u:%02u",
                 dur / 60000, (dur / 1000) % 60);
    }
    else
    {
        d->pct = 0;
        unsigned int ms = (unsigned int)st.position_ms;
        snprintf(d->bar_r, sizeof d->bar_r, "%u:%02u",
                 ms / 60000, (ms / 1000) % 60);
    }
}

int lvgui_dlna_view(void)
{
    struct netsrc_view v = { str(LANG_DLNA), LV_SYMBOL_WIFI,
                             str(LANG_NETFM_STOP), "",
                             500, ns_fetch_dlna, NULL, 2 };
    return lvgui_netsrc_screen(&v);
}

/* ---- native text page (hw/debug/legal/document screens) ----------------- */
static lv_obj_t *g_txt_label;
static bool g_txt_done;
static char g_txt_buf[4096];
static void (*g_txt_fill)(char *buf, size_t sz, void *ud);
static void *g_txt_ud;

static void txt_close_cb(lv_event_t *e)
{
    (void)e;
    g_txt_done = true;
}

static void txt_refresh(void)
{
    if (!g_txt_label || !g_txt_fill)
        return;
    g_txt_buf[0] = 0;
    g_txt_fill(g_txt_buf, sizeof g_txt_buf, g_txt_ud);
    lv_label_set_text(g_txt_label, g_txt_buf);
}

static void txt_timer_cb(lv_timer_t *t)
{
    (void)t;
    txt_refresh();
}

void lvgui_text_page(const char *title, int period_ms,
                     void (*fill)(char *buf, size_t sz, void *ud), void *ud)
{
    g_txt_done = false;
    g_txt_fill = fill;
    g_txt_ud = ud;
    g_txt_buf[0] = 0;

    lv_obj_t *scr = shell_screen_new();
    shell_statusbar_build(scr);
    shell_header(scr, title);
    lv_obj_add_event_cb(scr, txt_close_cb, LV_EVENT_DELETE, NULL);

    lv_obj_t *cont = lv_obj_create(scr);
    lv_obj_set_size(cont, 360, 480 - 74);
    lv_obj_set_pos(cont, 0, 74);
    lv_obj_set_style_bg_opa(cont, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(cont, 0, 0);
    lv_obj_set_style_pad_all(cont, 8, 0);
    lv_obj_set_scroll_dir(cont, LV_DIR_VER);
    lv_obj_set_style_bg_color(cont, th->glass_bg, 0);
    lv_obj_set_style_bg_opa(cont, th->card_opa, 0);
    lv_obj_set_style_radius(cont, th->radius, 0);
    lv_obj_set_style_border_color(cont, th->border_white, 0);
    lv_obj_set_style_border_opa(cont, th->card_border_opa, 0);
    lv_obj_set_style_border_width(cont, 1, 0);
    shell_style_shadow_off(cont);

    g_txt_label = lv_label_create(cont);
    lv_obj_set_width(g_txt_label, 328);
    lv_label_set_long_mode(g_txt_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(g_txt_label, th->fg_text, 0);
    lv_obj_set_style_text_font(g_txt_label, th->font_cjk, 0);

    txt_refresh();
    shell_nav_push(scr);
    lv_timer_t *tm = NULL;
    if (period_ms > 0)
        tm = lv_timer_create(txt_timer_cb, period_ms, NULL);
    lv_obj_invalidate(scr);
    lv_refr_now(NULL);

    ui_wait(&g_txt_done);
    if (tm)
        lv_timer_del(tm);
    g_txt_label = NULL;
    g_txt_fill = NULL;
    lvgui_pump();                       /* run the deferred nav pop */
}

/* ---- credits / legal: the stock text files in a native page ------------- */
static void page_static_fill(char *buf, size_t sz, void *ud)
{
    strlcpy(buf, (const char *)ud, sz);
}

static int page_from_files(const char *title, const char *const *paths, int n)
{
    for (int i = 0; i < n; i++)
    {
        int len = be_read_text(paths[i], g_txt_buf, sizeof g_txt_buf - 1);
        if (len > 0)
        {
            g_txt_buf[len] = 0;
            lvgui_text_page(title, 0, page_static_fill, g_txt_buf);
            return 0;
        }
    }
    lvgui_text_page(title, 0, page_static_fill, str(LANG_N3_NO_TEXT));
    return 0;
}

int lvgui_credits_page(void)
{
    static const char *const files[] =
    {
        ROCKBOX_DIR "/docs/CREDITS",
        ROCKBOX_DIR "/CREDITS",
    };
    return page_from_files(str(LANG_CREDITS), files, 2);
}

int lvgui_legal_page(void)
{
    static const char *const files[] =
    {
        ROCKBOX_DIR "/docs/COPYING.txt",
        ROCKBOX_DIR "/docs/LICENSES.txt",
        ROCKBOX_DIR "/COPYING",
    };
    return page_from_files(str(LANG_N3_LICENSE), files, 3);
}

/* ---- cuesheet track picker (replaces the classic synclist) -------------- */
int lvgui_cuesheet_pick(struct cuesheet *cue, const char *title)
{
    static const char *labels[256];
    static char bufs[256][112];
    int n = cue->track_count;
    if (n > 256)
        n = 256;
    for (int i = 0; i < n; i++)
    {
        unsigned long off = cue->tracks[i].offset;
        snprintf(bufs[i], sizeof bufs[i], "%d. %s   %lu:%02lu", i + 1,
                 cue->tracks[i].title, off / 60000, (off / 1000) % 60);
        labels[i] = bufs[i];
    }
    if (n <= 0)
        return -1;
    return shell_list_pick(title, labels, n, 0);
}

#endif /* HAVE_LVGL_UI */
