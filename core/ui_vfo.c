/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* VFO: type a frequency in MHz ("*" is the decimal point, "#" tunes), then step it with the rocker.
 * The screen always shows what the receiver is on, so the rocker, the mode and the step also work
 * straight from a codeplug channel: the first change leaves the channel for its frequency. */
#include <stdio.h>
#include <string.h>
#include "audio.h"
#include "ui.h"
#include "util.h"

#define LABEL_Y 42
#define FREQ_Y  66
#define MODE_Y  118
#define METER_Y 160
#define METER_H 12
#define SIG_Y   178
#define HINT_Y  212
#define MSG_Y   240

static const uint32_t steps[] = { 5000, 6250, 8333, 12500, 25000, 100000, 1000000 };
static const char *const step_name[] = { "5 kHz", "6.25 kHz", "8.33 kHz", "12.5 kHz", "25 kHz", "100 kHz", "1 MHz" };
#define STEPS (int)(sizeof steps / sizeof steps[0])
static const char *const mod_name[] = { "FM", "NFM", "AM" };
static const char *const state_name[] = { "QUIET", "RECEIVING", "MONITOR", "NO TUNE" };

static char entry[11];               /* up to 4 digits, the point, 5 decimals */
static int entry_n;
static const char *msg;              /* error line; cleared by the next key */
static uint32_t next_meter;
static int shown_rssi, shown_state;

/* ---------------- drawing ---------------- */
static void fmt_hz(char *out, uint32_t hz)      /* fmt_freq, plus a fifth decimal when it is not 0 (8.33 kHz channels) */
{
    uint32_t d = hz % 100u / 10u;
    fmt_freq(out, hz);
    if (d) {
        size_t n = strlen(out);
        out[n] = (char)('0' + d);
        out[n + 1] = 0;
    }
}

static void draw_freq(void)
{
    char text[16];
    const char *label = app.direct ? "VFO" : app.chan_rec.name;
    if (entry_n) {
        snprintf(text, sizeof text, "%s_", entry);
        label = "ENTER MHz";
    } else {
        fmt_hz(text, app.chan_rec.rx_hz);
    }
    ui_line(LABEL_Y, 24, &font_s, label, ALIGN_LEFT, th->dim);
    ui_line(FREQ_Y, 50, gfx_text_width(&font_l, text) <= UI_WIDTH ? &font_l : &font_m, text, ALIGN_LEFT, th->fg);
}

static int step_index(void)
{
    for (int i = 0; i < STEPS; i++) if (steps[i] == app.step_hz) return i;
    return 3;
}

static void draw_mode(void)
{
    gfx_text_box(UI_MARGIN, MODE_Y, 70, 34, &font_m, mod_name[app.chan_rec.mod % 3], ALIGN_LEFT, th->fg, th->bg);
    gfx_text_box(UI_MARGIN + 70, MODE_Y, UI_WIDTH - 70, 34, &font_m, step_name[step_index()], ALIGN_RIGHT, th->fg, th->bg);
}

static void draw_meter(bool force)
{
    char text[16];
    int state = !app.tune_ok ? 3 : !app.rx_open ? 0 : app.monitor ? 2 : 1;
    if (!force && app.rssi == shown_rssi && state == shown_state) return;
    int w = (app.rssi + 125) * UI_WIDTH / 80;   /* -125 .. -45 dBm across the width */
    if (w < 0 || !app.tune_ok) w = 0;
    if (w > UI_WIDTH) w = UI_WIDTH;
    gfx_fill(UI_MARGIN, METER_Y, w, METER_H, app.rx_open ? th->rx : th->dim);
    gfx_fill(UI_MARGIN + w, METER_Y, UI_WIDTH - w, METER_H, th->bg);
    if (force || app.rssi != shown_rssi) {
        snprintf(text, sizeof text, "%d dBm", app.rssi);
        gfx_text_box(UI_MARGIN, SIG_Y, 100, 26, &font_s, text, ALIGN_LEFT, th->fg, th->bg);
    }
    if (force || state != shown_state)
        gfx_text_box(UI_MARGIN + 100, SIG_Y, UI_WIDTH - 100, 26, &font_s, state_name[state], ALIGN_RIGHT,
                     app.rx_open ? th->rx : th->dim, th->bg);
    shown_rssi = app.rssi;
    shown_state = state;
}

static void draw_hint(void)
{
    ui_line(HINT_Y, 24, &font_s, entry_n ? "* point     # tune" : "# step     side 1 monitor", ALIGN_LEFT, th->dim);
}

static void draw_msg(void)
{
    ui_line(MSG_Y, 26, &font_s, msg ? msg : !app.tune_ok ? "OUT OF RANGE" : "", ALIGN_LEFT, th->fg);
}

static void softkeys(void)
{
    ui_softkeys("Mode", 0, entry_n ? "Del" : "Exit", false);
}

/* ---------------- tuning ---------------- */
static void fail(const char *text)
{
    audio_play(SND_BONK);
    msg = text;
    draw_msg();
}

/* Tune, or say why not and stay where the receiver was. */
static bool go(uint32_t hz, uint8_t mod)
{
    /* the broadcast band needs the chip's other receive path, which this firmware does not drive */
    if (hz >= 88000000u && hz < 108000000u) { fail("88-108 MHz: NO RECEIVE"); return false; }
    cp_chan_t prev = app.chan_rec;
    bool was_direct = app.direct;
    if (app_tune_direct(hz, mod, 0)) return true;
    if (was_direct) app_tune_direct(prev.rx_hz, prev.mod, prev.rx_tone);
    else app_select(app.zone, app.chan);
    fail("OUT OF RANGE");
    return false;
}

/* 0: airband, 1: the narrow-band land mobile bands, 2: everything else */
static int band_of(uint32_t hz)
{
    if (hz >= 118000000u && hz < 137000000u) return 0;
    if ((hz >= 137000000u && hz < 174000000u) || (hz >= 400000000u && hz < 520000000u)) return 1;
    return 2;
}

static void confirm(void)
{
    static const uint8_t band_mod[] = { MOD_AM, MOD_NFM, MOD_FM };
    static const uint32_t band_step[] = { 25000, 12500, 25000 };
    uint32_t mhz = 0, frac = 0, scale = 100000;
    const char *p = entry;
    for (; *p && *p != '.'; p++) mhz = mhz * 10 + (uint32_t)(*p - '0');
    if (*p == '.') for (p++; *p; p++, scale /= 10) frac += (uint32_t)(*p - '0') * scale;
    entry_n = 0;
    entry[0] = 0;
    softkeys();
    draw_hint();
    if (mhz >= 4000) {               /* would not fit in 32 bits of Hz */
        draw_freq();
        fail("OUT OF RANGE");
        return;
    }
    uint32_t hz = mhz * 1000000u + frac;
    int band = band_of(hz);
    /* a mode or step chosen by hand survives a new entry in the same band */
    bool keep = app.direct && band == band_of(app.chan_rec.rx_hz);
    if (go(hz, keep ? app.chan_rec.mod : band_mod[band])) {
        if (!keep) app.step_hz = band_step[band];
        audio_play(SND_CONFIRM);
    }
    if (!(app_changed & CH_CHANNEL)) draw_freq();   /* refused before tuning: put the frequency back */
}

/* One step up or down, landing on the step's raster. 8.33 kHz is a third of 25 kHz, so it is
 * counted in thirds to stay on the airband channels instead of drifting 1 Hz per step. */
static void step(int dir)
{
    uint32_t hz = app.chan_rec.rx_hz, s = app.step_hz ? app.step_hz : 12500;
    if (s == 8333) hz = (((hz * 3u + 12500u) / 25000u + (uint32_t)dir) * 25000u + 1u) / 3u;
    else hz = dir > 0 ? (hz / s + 1) * s : ((hz + s - 1) / s - 1) * s;
    if (go(hz, app.chan_rec.mod)) audio_play(SND_SCROLL);
}

/* ---------------- screen ---------------- */
static void enter(void)
{
    draw_freq();
    draw_mode();
    gfx_fill(UI_MARGIN, METER_Y + METER_H, UI_WIDTH, 2, th->dim);   /* the meter's track */
    draw_meter(true);
    draw_hint();
    draw_msg();
    softkeys();
}

static void leave(void)
{
    entry_n = 0;
    entry[0] = 0;
    msg = 0;
}

static void update(uint32_t what)
{
    if (!(what & CH_CHANNEL)) return;
    if (!entry_n) draw_freq();
    draw_mode();
    draw_msg();
}

static void tick(void)                          /* live level, a few times a second */
{
    if ((int32_t)(hal_millis() - next_meter) < 0) return;
    next_meter = hal_millis() + 150;
    draw_meter(false);
}

static void type(char c)
{
    char *point = strchr(entry, '.');
    bool ok = c == '.' ? entry_n && !point : point ? entry + entry_n - point <= 5 : entry_n < 4;
    if (!ok) { audio_play(SND_BONK); return; }
    audio_play(SND_KEY);
    entry[entry_n++] = c;
    entry[entry_n] = 0;
    draw_freq();
    if (entry_n == 1) { softkeys(); draw_hint(); }
}

static void key(hal_key_t key, key_ev_t ev)
{
    if (key == K_SIDE1) {                       /* momentary monitor */
        if (ev == EV_PRESS) app_set_monitor(true);
        if (ev == EV_RELEASE) app_set_monitor(false);
        return;
    }
    if (ev == EV_PRESS && msg) { msg = 0; draw_msg(); }
    if ((key == K_UP || key == K_DOWN) && (ev == EV_PRESS || ev == EV_REPEAT)) {
        if (entry_n) audio_play(SND_BONK);
        else step(key == K_UP ? 1 : -1);
        return;
    }
    if (key == K_RED && entry_n && (ev == EV_PRESS || ev == EV_REPEAT)) {   /* holding it clears the entry but never exits */
        audio_play(SND_KEY);
        entry[--entry_n] = 0;
        draw_freq();
        if (!entry_n) { softkeys(); draw_hint(); }
        return;
    }
    if (ev != EV_PRESS) return;
    if (key >= K_0 && key <= K_9) type((char)('0' + key - K_0));
    else if (key == K_STAR) type('.');
    else if (key == K_HASH && entry_n) confirm();
    else if (key == K_HASH || key == K_SIDE2) {
        audio_play(SND_SELECT);
        app.step_hz = steps[(step_index() + 1) % STEPS];
        draw_mode();
    } else if (key == K_GREEN) {
        if (go(app.chan_rec.rx_hz, (uint8_t)((app.chan_rec.mod + 1) % 3))) audio_play(SND_SELECT);
    } else if (key == K_RED || key == K_TOP) {
        audio_play(SND_SELECT);
        ui_home();
    }
}

const screen_t scr_vfo = { "VFO", enter, key, update, tick, leave };
