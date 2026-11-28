/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* RECENT: the activity log, newest first. Channel on the left; caller ID (if one was decoded) and
 * how long ago on the right. Green tunes to the selected entry. */
#include <stdio.h>
#include "audio.h"
#include "recent.h"
#include "ui.h"
#include "util.h"

#define REFRESH_MS 500

static ui_list_t list;
static uint16_t seen_serial;
static uint32_t next_refresh;
static uint32_t shown[UI_LIST_ROWS];            /* what each row shows now, so only rows that change are redrawn */
static bool empty;

static void value(int index, char *buf, int size);

static void label(int index, char *buf, int size)
{
    const recent_t *e = recent_get(index);
    char v[16];
    str_copy(buf, e ? e->name : "", (size_t)size);
    /* The list clips a long name hard against the value; cut it at a letter with a gap instead. */
    value(index, v, sizeof v);
    int room = LCD_W - UI_MARGIN - (gfx_text_width(&font_s, v) + 12) - 8;
    for (int n = 0; buf[n]; n++) if (!buf[n + 1] && gfx_text_width(&font_m, buf) > room) { buf[n] = 0; n = -1; }
}

static void value(int index, char *buf, int size)
{
    const recent_t *e = recent_get(index);
    char age[8];
    buf[0] = 0;
    if (!e) return;
    uint32_t s = recent_age_s(e);
    if (e->flags & RECENT_LIVE) snprintf(age, sizeof age, "now");
    else if (s < 60) snprintf(age, sizeof age, "%us", (unsigned)s);
    else if (s < 3600) snprintf(age, sizeof age, "%um", (unsigned)(s / 60));
    else if (s < 360000) snprintf(age, sizeof age, "%uh", (unsigned)(s / 3600));
    else snprintf(age, sizeof age, "old");
    if (e->flags & RECENT_ID) snprintf(buf, (size_t)size, "%04X %s", e->unit_id, age);
    else str_copy(buf, age, (size_t)size);
}

static uint32_t row_sig(int index)
{
    char text[28];
    uint32_t sig = (uint32_t)index * 2u + (index == list.sel);
    label(index, text, sizeof text);
    sig = crc32_update(sig, text, sizeof text);
    value(index, text, sizeof text);
    return crc32_update(sig, text, sizeof text);
}

static void remember(void)
{
    for (int r = 0; r < UI_LIST_ROWS; r++) shown[r] = row_sig(list.top + r);
}

static void draw_all(void)
{
    list.count = recent_count();
    empty = !list.count;
    if (empty) {
        ui_clear_body();
        ui_line(130, 34, &font_m, "NO ACTIVITY YET", ALIGN_CENTER, th->dim);
        ui_softkeys("", "", "Exit", false);
    } else {
        ui_list_draw(&list);
        ui_softkeys("Tune", 0, "Exit", false);
    }
    remember();
}

static void enter(void)
{
    list.sel = list.top = 0;
    list.label = label;
    list.value = value;
    seen_serial = recent_serial();
    next_refresh = hal_millis() + REFRESH_MS;
    draw_all();
}

static void tick(void)
{
    if ((int32_t)(hal_millis() - next_refresh) < 0) return;
    next_refresh = hal_millis() + REFRESH_MS;
    uint16_t added = (uint16_t)(recent_serial() - seen_serial);
    seen_serial = recent_serial();
    if (added) {
        /* New entries push the rest down: the selection stays on the entry it was on, so green
         * never tunes to something that slid under the thumb. At the top it follows the newest. */
        if (list.sel) list.sel += added;
        if (list.count && list.top) list.top += added;
        if (empty || !recent_count()) { list.sel = list.top = 0; draw_all(); return; }
        list.count = recent_count();
        if (list.sel >= list.count) list.sel = list.count - 1;
        if (list.top > list.sel) list.top = list.sel;
    }
    for (int r = 0; r < UI_LIST_ROWS; r++) {
        uint32_t sig = row_sig(list.top + r);
        if (sig == shown[r]) continue;
        shown[r] = sig;
        ui_list_draw_row(&list, list.top + r);
    }
}

static void key(hal_key_t key, key_ev_t ev)
{
    if (ui_list_key(&list, key, ev)) { remember(); return; }
    if (ev != EV_PRESS) return;
    if (key == K_GREEN) {
        const recent_t *e = recent_get(list.sel);
        cp_zone_t z;
        cp_chan_t c;
        if (!e) { audio_play(SND_BONK); return; }
        audio_play(SND_CONFIRM);
        app_set_scan(false);
        /* The codeplug may have been replaced since: use the entry's place in it only if the same
         * frequency is still there, otherwise tune the frequency itself. */
        if (e->zone != RECENT_DIRECT && cp_zone(e->zone, &z) && cp_chan(&z, e->chan, &c) && c.rx_hz == e->hz)
            app_select(e->zone, e->chan);
        else
            app_tune_direct(e->hz, (e->flags >> RECENT_MOD_SHIFT) & 3, 0);
        ui_home();
    } else if (key == K_RED || key == K_TOP) {
        audio_play(SND_SELECT);
        ui_home();
    }
}

const screen_t scr_recent = { "RECENT", enter, key, 0, tick, 0 };
