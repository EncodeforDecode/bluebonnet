/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Zone list. */
#include "audio.h"
#include "ui.h"
#include "util.h"

static ui_list_t list;

static void label(int index, char *buf, int size)
{
    cp_zone_t z;
    str_copy(buf, cp_zone(index, &z) ? z.name : "", (size_t)size);
}

static void enter(void)
{
    list.count = cp_header()->n_zones;
    list.sel = app.direct ? 0 : app.zone;
    list.top = 0;
    list.label = label;
    list.value = 0;
    ui_list_draw(&list);
    ui_softkeys("Sel", 0, "Exit", false);
}

static void key(hal_key_t key, key_ev_t ev)
{
    if (ui_list_key(&list, key, ev)) return;
    if (ev != EV_PRESS) return;
    if (key == K_GREEN) {
        audio_play(SND_CONFIRM);
        app_set_scan(false);
        app_select(list.sel, 0);
        ui_home();
    } else if (key == K_RED || key == K_TOP) {
        audio_play(SND_SELECT);
        ui_home();
    }
}

const screen_t scr_zones = { "ZONE", enter, key, 0, 0, 0 };
