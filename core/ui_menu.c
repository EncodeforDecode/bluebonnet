/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Settings menu: one row per setting with its value on the right. The green bar steps the selected
 * setting to its next value (or runs it); keys 1-9 jump to a row, 0 to the tenth. */
#include <stdio.h>
#include "audio.h"
#include "tx.h"
#include "ui.h"
#include "util.h"

enum { M_SQUELCH, M_LIGHT, M_BRIGHT, M_THEME, M_TONES, M_HANG, M_WATCH, M_WATCH_CH, M_WX, M_ENC, M_LEVEL, M_TX, M_TOT, M_BUSY, M_LOCK, M_ABOUT, M_COUNT };
static const char *const names[M_COUNT] = { "Squelch", "Display off", "Brightness", "Theme", "Key tones", "Scan hold",
                                            "Dual watch", "Watch ch", "WX alert", "Encrypted", "Voice level", "Transmit", "TX time-out", "Busy lock", "Key lock", "About" };
static const uint8_t hang_secs[] = { 1, 2, 3, 5, 10 };
#define HANGS (int)(sizeof hang_secs)

static ui_list_t list;
static bool open;                    /* the framework re-enters a screen to repaint it: keep the selection then */

static void label(int index, char *buf, int size)
{
    str_copy(buf, names[index], (size_t)size);
}

static void value(int index, char *buf, int size)
{
    cp_zone_t z;
    cp_chan_t c;
    const char *text = "";
    buf[0] = 0;
    switch (index) {
    case M_SQUELCH:
        if (app.squelch == SQL_PER_CHANNEL) text = "CHAN";
        else if (!app.squelch) text = "OPEN";
        else snprintf(buf, (size_t)size, "%d", app.squelch);
        break;
    case M_LIGHT:
        if (!app_light_secs[app.light % APP_LIGHT_STEPS]) text = "ALWAYS ON";
        else snprintf(buf, (size_t)size, "%d s", app_light_secs[app.light % APP_LIGHT_STEPS]);
        break;
    case M_BRIGHT:   snprintf(buf, (size_t)size, "%d", app.bright % 5 + 1); break;
    case M_THEME:    text = app.night ? "NIGHT" : "DAY"; break;
    case M_TONES:    text = app.muted ? "OFF" : "ON"; break;
    case M_HANG:     snprintf(buf, (size_t)size, "%d s", app.scan_hang); break;
    case M_WATCH:    text = app.watch_on ? "ON" : "OFF"; break;
    case M_WATCH_CH: text = cp_zone(app.watch_zone, &z) && cp_chan(&z, app.watch_chan, &c) ? c.name : "NONE"; break;
    case M_WX:       text = app.wx_alert ? "ON" : "OFF"; break;
    case M_ENC:      text = app.show_enc ? "SHOW" : "IGNORE"; break;
    case M_LEVEL:    text = app.voice_raw ? "RAW" : app.voice_soft ? "EVEN" : "LOUD"; break;
    case M_TX:       text = app.tx_enable ? "ON" : "OFF"; break;
    case M_TOT:      snprintf(buf, (size_t)size, "%d s", tx_tot_secs[app.tx_tot % TX_TOT_STEPS]); break;
    case M_BUSY:     text = app.busy_lock ? "ON" : "OFF"; break;
    default: break;
    }
    if (text[0]) str_copy(buf, text, (size_t)size);
}

static void retune(void)             /* a new squelch setting only reaches the receiver on a tune */
{
    if (app.direct) app_tune_direct(app.chan_rec.rx_hz, app.chan_rec.mod, app.chan_rec.rx_tone);
    else app_select(app.zone, app.chan);
}

static void change(int item)
{
    int i;
    sound_id_t snd = SND_SELECT;
    switch (item) {
    case M_SQUELCH:                  /* CHAN, 1 .. 9, OPEN */
        app.squelch = app.squelch == SQL_PER_CHANNEL ? 1 : app.squelch == 0 ? SQL_PER_CHANNEL : app.squelch == 9 ? 0
                    : (uint8_t)(app.squelch + 1);
        retune();
        break;
    case M_LIGHT:  app.light = (uint8_t)((app.light + 1) % APP_LIGHT_STEPS); break;
    case M_BRIGHT: app.bright = (uint8_t)((app.bright + 1) % 5); app_changed |= CH_THEME; break;
    case M_THEME:  app.night = !app.night; app_changed |= CH_THEME; break;
    case M_TONES:
        app.muted = !app.muted;
        audio_set_muted(app.muted);
        app_changed |= CH_STATUS;
        break;
    case M_HANG:
        for (i = 0; i < HANGS && hang_secs[i] != app.scan_hang; i++) {}
        app.scan_hang = hang_secs[(i + 1) % HANGS];   /* an unlisted value restarts at 1 s */
        break;
    case M_WATCH:  app.watch_on = !app.watch_on; app_changed |= CH_STATUS; break;
    case M_WATCH_CH:
        if (app.direct) { audio_play(SND_BONK); return; }   /* a direct frequency is not a channel */
        app.watch_zone = (uint16_t)app.zone;
        app.watch_chan = (uint16_t)app.chan;
        snd = SND_CONFIRM;
        break;
    case M_WX:     app.wx_alert = !app.wx_alert; break;
    case M_ENC:    app.show_enc = !app.show_enc; break;
    case M_LEVEL:                                  /* LOUD -> EVEN -> RAW */
        if (app.voice_raw) app.voice_raw = app.voice_soft = false;
        else if (app.voice_soft) { app.voice_soft = false; app.voice_raw = true; }
        else app.voice_soft = true;
        break;
    case M_TX:     app.tx_enable = !app.tx_enable; app_changed |= CH_STATUS; break;
    case M_TOT: {                                  /* 30, 60, 120, 180 s in that order */
        static const uint8_t next[TX_TOT_STEPS] = { 2, 0, 3, 1 };
        app.tx_tot = next[app.tx_tot % TX_TOT_STEPS];
        break;
    }
    case M_BUSY:   app.busy_lock = !app.busy_lock; break;
    case M_LOCK:
        app.locked = true;
        audio_play(SND_CONFIRM);
        ui_home();
        app_notice("KEYS LOCKED", 1500);
        return;
    case M_ABOUT:
        audio_play(SND_SELECT);
        ui_show(&scr_info);
        return;
    default: return;
    }
    audio_play(snd);
    app_settings_changed();
    ui_list_draw_row(&list, item);   /* a theme or brightness change repaints the whole screen anyway */
}

static void jump(int item)
{
    int old = list.sel, top = list.top;
    if (item >= list.count) { audio_play(SND_BONK); return; }
    audio_play(SND_KEY);
    list.sel = item;
    if (item < list.top) list.top = item;
    if (item >= list.top + UI_LIST_ROWS) list.top = item - UI_LIST_ROWS + 1;
    if (top != list.top) ui_list_draw(&list);
    else { ui_list_draw_row(&list, old); ui_list_draw_row(&list, item); }
}

static void enter(void)
{
    if (!open) list.sel = list.top = 0;
    open = true;
    list.count = M_COUNT;
    list.label = label;
    list.value = value;
    ui_list_draw(&list);
    ui_softkeys("Set", 0, "Exit", false);
}

static void leave(void) { open = false; }

static void key(hal_key_t key, key_ev_t ev)
{
    if (ui_list_key(&list, key, ev)) return;
    if (ev != EV_PRESS) return;
    if (key == K_GREEN) change(list.sel);
    else if (key == K_RED || key == K_TOP) { audio_play(SND_SELECT); ui_home(); }
    else if (key >= K_1 && key <= K_9) jump(key - K_1);
    else if (key == K_0) jump(9);
}

const screen_t scr_menu = { "MENU", enter, key, 0, 0, leave };
