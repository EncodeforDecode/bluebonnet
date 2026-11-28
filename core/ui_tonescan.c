/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* TONE SCAN: shows the CTCSS / DCS tone heard on the tuned frequency, and can retune with it. */
#include <stdio.h>
#include <string.h>
#include "audio.h"
#include "tonescan.h"
#include "ui.h"
#include "util.h"

#define FREQ_Y   48
#define BIG_Y    104
#define DETAIL_Y 164
#define LEVEL_Y  196

/* What is on screen now, so tick() repaints only when something changed. */
static uint16_t shown_tone;
static uint8_t  shown_hits;
static bool     shown_carrier, shown_found;
static int      shown_rssi;
static uint32_t next_level;

static void draw_freq(void)
{
    static const char *const mod[] = { "FM", "NFM", "AM" };
    char f[12], line[24];
    fmt_freq(f, app.chan_rec.rx_hz);
    snprintf(line, sizeof line, "%s  %s", f, mod[app.chan_rec.mod % 3]);
    ui_line(FREQ_Y, 32, &font_m, app.tune_ok ? line : "OUT OF RANGE", ALIGN_CENTER, th->dim);
}

static void draw_level(void)
{
    char line[24];
    shown_rssi = app.rssi;
    next_level = hal_millis() + 500;            /* the level jitters: twice a second is plenty */
    if (tonescan.carrier) snprintf(line, sizeof line, "SIGNAL %d dBm", app.rssi);
    else strcpy(line, tonescan_found() ? "SIGNAL GONE" : "");
    ui_line(LEVEL_Y, 26, &font_s, line, ALIGN_CENTER, th->dim);
}

static void draw_result(bool all)
{
    char big[24], detail[28];
    const font_t *f = &font_m;
    uint16_t fg = th->dim;
    bool found = tonescan_found();

    detail[0] = 0;
    if (found) {
        tonescan_format(big, sizeof big, tonescan.tone);
        snprintf(detail, sizeof detail, "CONFIRMED x%d", tonescan.hits);
        f = &font_l;
        fg = th->fg;
    } else if (!tonescan.carrier) {
        strcpy(big, "WAITING FOR SIGNAL");
    } else {
        strcpy(big, "LISTENING...");
        if (tonescan.tone) {                    /* heard once: shown small, with a question mark, until confirmed */
            char t[12];
            tonescan_format(t, sizeof t, tonescan.tone);
            snprintf(detail, sizeof detail, "%s ?", t);
        }
    }
    if (gfx_text_width(f, big) > UI_WIDTH) f = &font_s;
    ui_line(BIG_Y, 50, f, big, ALIGN_CENTER, fg);
    ui_line(DETAIL_Y, 26, &font_s, detail, ALIGN_CENTER, found ? th->rx : th->dim);
    if (all || found != shown_found) ui_softkeys(found ? "Use" : "", "", "Exit", false);
    shown_tone = tonescan.tone;
    shown_hits = tonescan.hits;
    shown_carrier = tonescan.carrier;
    shown_found = found;
    draw_level();
    next_level = hal_millis() + 100;            /* the level reading lags a new carrier by a poll or two */
}

static void restart(void)
{
    tonescan_start();
    draw_freq();
    draw_result(true);
}

static void enter(void)
{
    app_set_scan(false);                        /* the frequency has to hold still */
    /* A theme change shows the same screen again: that is a repaint, not a reason to forget the result. */
    if (tonescan.running && tonescan.freq_hz == app.chan_rec.rx_hz) { draw_freq(); draw_result(true); }
    else restart();
}

static void tick(void)
{
    if (tonescan.tone != shown_tone || tonescan.hits != shown_hits || tonescan.carrier != shown_carrier) draw_result(false);
    else if (tonescan.carrier && app.rssi != shown_rssi && (int32_t)(hal_millis() - next_level) >= 0) draw_level();
}

static void update(uint32_t what)
{
    if (what & CH_CHANNEL) restart();           /* retuned from the console: start over on the new frequency */
}

static void leave(void) { tonescan_stop(); }

static void key(hal_key_t key, key_ev_t ev)
{
    if (ev != EV_PRESS) return;
    if (key == K_GREEN) {
        char t[12], text[24];
        uint16_t tone = tonescan.tone;
        if (!tonescan_found()) { audio_play(SND_BONK); return; }
        tonescan_stop();                        /* first: stopping restores the old tone squelch, the retune then sets the new one */
        app_tune_direct(app.chan_rec.rx_hz, app.chan_rec.mod, tone);
        tonescan_format(t, sizeof t, tone);
        snprintf(text, sizeof text, "TONE %s", t);
        audio_play(SND_CONFIRM);
        ui_home();
        app_notice(text, 3000);
    } else if (key == K_RED || key == K_TOP) {
        audio_play(SND_SELECT);
        ui_home();
    }
}

const screen_t scr_tonescan = { "TONE SCAN", enter, key, update, tick, leave };
