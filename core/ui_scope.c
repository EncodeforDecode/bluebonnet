/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Band scope: a bar graph of signal level around a centre frequency. The receiver sweeps the bins
 * two per pass (radio_probe waits for the level to settle, about 7 ms each), so nothing is heard while it
 * sweeps; side key 2 holds the sweep and listens on the marker. A sweep is measured into fresh[] and drawn
 * when it is complete, all bars at once (drawn one by one as measured, the noise made every bar change on
 * every pass and the picture crawled across the screen); a bar rises at once to a new signal and falls
 * half way to a lower reading per sweep, which keeps the noise from flickering. Each bar is its own column:
 * no full-screen redraws. */
#include <stdio.h>
#include <string.h>
#include "audio.h"
#include "console.h"
#include "radio.h"
#include "ui.h"
#include "util.h"

#define BINS    48
#define BIN_W   5                    /* a 4 px bar and a 1 px gap */
#define TOP_Y   40
#define MARK_TY 64                   /* marker frequency and level */
#define GRAPH_Y 100
#define GRAPH_H 156
#define MARK_Y  (GRAPH_Y + GRAPH_H + 3)   /* marker pointer strip under the baseline */
#define MARK_H  8
#define NONE    (-128)               /* bin not measured yet, or not tunable */
#define PAN     (BINS / 4)

static const uint32_t steps[] = { 6250, 12500, 25000, 50000, 100000 };
static const char *const span_name[] = { "300 kHz", "600 kHz", "1.2 MHz", "2.4 MHz", "4.8 MHz" };
#define STEPS (int)(sizeof steps / sizeof steps[0])
/* The antenna relay is mechanical and switches at 64 and 840 MHz: a sweep stays inside one of these. */
static const uint32_t seg[3][2] = { { 18000000u, 64000000u }, { 64000000u, 660000000u }, { 840000000u, 1300000000u } };

static int8_t level[BINS];           /* dBm per bin, as drawn */
static int8_t fresh[BINS];           /* the sweep being measured */
static uint32_t start_hz;            /* frequency of bin 0 */
static int step_i, marker, pos;
static uint8_t mod;
static bool active, held, keep;
static uint32_t next_live;
/* what the radio was on, to go back to after a hold */
static bool orig_direct;
static uint32_t orig_hz;
static uint16_t orig_tone;
static uint8_t orig_mod;

static uint32_t bin_hz(int i) { return start_hz + (uint32_t)i * steps[step_i]; }
static int seg_of(uint32_t hz) { return hz < 64000000u ? 0 : hz < 750000000u ? 1 : 2; }

/* Put the window around a frequency, pushed back inside its segment, with the marker on that frequency. */
static void place(uint32_t centre)
{
    uint32_t s = steps[step_i], lo = seg[seg_of(centre)][0], hi = seg[seg_of(centre)][1] - BINS * s;
    start_hz = centre < lo + BINS / 2 * s ? lo : centre - BINS / 2 * s;
    if (start_hz > hi) start_hz = hi;
    marker = centre <= start_hz ? 0 : (int)((centre - start_hz) / s);
    if (marker >= BINS) marker = BINS - 1;
    memset(level, NONE, sizeof level);
    memset(fresh, NONE, sizeof fresh);
    pos = 0;
}

/* ---------------- drawing ---------------- */
static void draw_bar(int i)
{
    int h = level[i] == NONE ? 0 : level[i] <= -125 ? 2 : (level[i] + 125) * 2 + 2;   /* 2 px per dB */
    if (h > GRAPH_H) h = GRAPH_H;
    gfx_fill(i * BIN_W, GRAPH_Y, BIN_W - 1, GRAPH_H - h, th->bg);
    gfx_fill(i * BIN_W, GRAPH_Y + GRAPH_H - h, BIN_W - 1, h, i == marker ? th->fg : th->rx);
}

static void draw_pointer(int i, bool on)   /* wider than a bin, so it is erased as a box before the marker moves */
{
    int cx = i * BIN_W + 1;
    if (on) ui_triangle(cx, MARK_Y + MARK_H / 2, MARK_H, 0, th->fg);
    else gfx_fill(cx - MARK_H, MARK_Y, 2 * MARK_H + 1, MARK_H, th->bg);
}

static void draw_level(void)
{
    char text[12] = "--";
    if (level[marker] != NONE) snprintf(text, sizeof text, "%d dBm", level[marker]);
    gfx_text_box(130, MARK_TY, LCD_W - UI_MARGIN - 130, 32, &font_m, text, ALIGN_RIGHT, th->fg, th->bg);
}

static void draw_marker_text(void)
{
    char f[12];
    fmt_freq(f, bin_hz(marker));
    gfx_text_box(UI_MARGIN, MARK_TY, 120, 32, &font_m, f, ALIGN_LEFT, th->fg, th->bg);
    draw_level();
}

static void draw_top(void)
{
    char f[12], text[24];
    fmt_freq(f, bin_hz(BINS / 2));
    snprintf(text, sizeof text, "C %s", f);
    gfx_text_box(UI_MARGIN, TOP_Y, 110, 24, &font_s, text, ALIGN_LEFT, th->dim, th->bg);
    snprintf(text, sizeof text, "SPAN %s", span_name[step_i]);
    gfx_text_box(UI_MARGIN + 110, TOP_Y, UI_WIDTH - 110, 24, &font_s, text, ALIGN_RIGHT, th->dim, th->bg);
}

static void draw_graph(void)
{
    for (int i = 0; i < BINS; i++) draw_bar(i);
    gfx_fill(0, MARK_Y, LCD_W, MARK_H, th->bg);
    draw_pointer(marker, true);
}

static void softkeys(void)
{
    ui_softkeys("Tune", held ? "HOLD" : 0, "Exit", false);
}

/* A whole sweep has been measured: every bar at once. */
static void commit(void)
{
    for (int i = 0; i < BINS; i++) {
        int now = fresh[i], old = level[i];
        if (now == NONE) continue;
        int v = old == NONE || now >= old ? now : old - (old - now + 1) / 2;
        if (v == old) continue;
        level[i] = (int8_t)v;
        draw_bar(i);
    }
    draw_level();
}

static void set_bin(int i, int dbm)
{
    int8_t v = (int8_t)(dbm < -127 ? NONE : dbm > 0 ? 0 : dbm);
    if (v == level[i]) return;
    level[i] = v;
    draw_bar(i);
    if (i == marker) draw_level();
}

/* ---------------- marker, span, hold ---------------- */
static void listen(void)             /* hold: the marker becomes the direct frequency so the squelch works as usual */
{
    app_tune_direct(bin_hz(marker), mod, 0);
}

static void restore(void)            /* back to what was selected before the hold */
{
    if (orig_direct) app_tune_direct(orig_hz, orig_mod, orig_tone);
    else app_select(app.zone, app.chan);
}

static void move_marker(int dir)
{
    int old = marker;
    if (marker + dir < 0 || marker + dir >= BINS) {      /* at the edge: slide the window a quarter span */
        uint32_t s = steps[step_i], lo = seg[seg_of(start_hz)][0], hi = seg[seg_of(start_hz)][1] - BINS * s, to;
        if (dir > 0) to = start_hz + PAN * s > hi ? hi : start_hz + PAN * s;
        else to = start_hz < lo + PAN * s ? lo : start_hz - PAN * s;
        if (to == start_hz) { audio_play(SND_BONK); return; }
        int shift = (int)(((int32_t)to - (int32_t)start_hz) / (int32_t)s);
        int8_t was[BINS];
        memcpy(was, level, sizeof was);
        for (int i = 0; i < BINS; i++) level[i] = i + shift >= 0 && i + shift < BINS ? was[i + shift] : NONE;
        memset(fresh, NONE, sizeof fresh);
        pos = 0;
        start_hz = to;
        marker = marker - shift + dir;
        draw_top();
        draw_graph();
    } else {
        draw_pointer(old, false);
        marker += dir;
        draw_bar(old);
        draw_bar(marker);
        draw_pointer(marker, true);
    }
    audio_play(SND_SCROLL);
    draw_marker_text();
    if (held) listen();
}

static void zoom(int dir)            /* around the marker */
{
    if (step_i + dir < 0 || step_i + dir >= STEPS) { audio_play(SND_BONK); return; }
    audio_play(SND_KEY);
    uint32_t centre = bin_hz(marker);
    step_i += dir;
    place(centre);
    draw_top();
    draw_marker_text();
    draw_graph();
}

static void set_hold(bool on)
{
    held = on;
    if (on) {
        listen();
    } else {
        app_set_monitor(false);
        restore();
        pos = 0;
    }
    softkeys();
}

/* ---------------- screen ---------------- */
static void enter(void)
{
    if (!active) {                   /* not a repaint of the running scope */
        active = true;
        held = keep = false;
        app_set_scan(false);         /* the scan would retune under the sweep */
        app_set_monitor(false);
        orig_direct = app.direct;
        orig_hz = app.chan_rec.rx_hz;
        orig_mod = mod = app.chan_rec.mod;
        orig_tone = app.chan_rec.rx_tone;
        step_i = mod == MOD_NFM ? 1 : 2;         /* one channel per bin: 12.5 kHz narrow, 25 kHz otherwise */
        place(orig_hz);
    }
    draw_top();
    draw_marker_text();
    gfx_fill(0, GRAPH_Y + GRAPH_H, LCD_W, 1, th->dim);
    draw_graph();
    softkeys();
}

static void leave(void)
{
    active = false;
    app_set_monitor(false);
    if (keep) return;                /* tuned to the marker: stay there */
    if (held) restore();
    else radio_retune();
}

static void update(uint32_t what)
{
    /* Something else (console, codeplug reload) changed the selection: that is now what to go back to. */
    if ((what & CH_CHANNEL) && !held) {
        orig_direct = app.direct;
        orig_hz = app.chan_rec.rx_hz;
        orig_mod = app.chan_rec.mod;
        orig_tone = app.chan_rec.rx_tone;
    }
}

static void tick(void)
{
    if (held) {                      /* the marker's bar follows the live level */
        if ((int32_t)(hal_millis() - next_live) < 0) return;
        next_live = hal_millis() + 200;
        set_bin(marker, app.rssi);
        return;
    }
    /* Two bins per pass, about 30 ms. They are half a span apart and swap order every pass, so
     * radio_poll (which reads whatever is tuned between passes) never sees one signal twice in a
     * row and cannot open the squelch on a bin. */
    int a = pos, b = pos + BINS / 2;
    if (pos & 1) { a = b; b = pos; }
    int dbm = radio_probe(bin_hz(a), mod);
    fresh[a] = (int8_t)(dbm < -127 ? NONE : dbm > 0 ? 0 : dbm);
    dbm = radio_probe(bin_hz(b), mod);
    fresh[b] = (int8_t)(dbm < -127 ? NONE : dbm > 0 ? 0 : dbm);
    pos = (pos + 1) % (BINS / 2);
    if (!pos) commit();
}

static void key(hal_key_t key, key_ev_t ev)
{
    if (key == K_SIDE1 && held) {               /* momentary monitor while listening */
        if (ev == EV_PRESS) app_set_monitor(true);
        if (ev == EV_RELEASE) app_set_monitor(false);
        return;
    }
    if ((key == K_UP || key == K_DOWN) && (ev == EV_PRESS || ev == EV_REPEAT)) {
        move_marker(key == K_UP ? 1 : -1);
        return;
    }
    if (ev != EV_PRESS) return;
    switch (key) {
    case K_STAR:  zoom(-1); break;
    case K_HASH:  zoom(1); break;
    case K_SIDE2: audio_play(SND_SELECT); set_hold(!held); break;
    case K_GREEN:
        if (held || app_tune_direct(bin_hz(marker), mod, 0)) {
            keep = true;
            audio_play(SND_CONFIRM);
            ui_home();
        } else {
            audio_play(SND_BONK);
            restore();
        }
        break;
    case K_RED:
    case K_TOP:
        audio_play(SND_SELECT);
        ui_home();
        break;
    default: break;
    }
}

/* Console "scope": the sweep as it stands: where it starts, its step, the marker, and every bin's level in
 * dBm ("-" for one not measured yet). */
void ui_scope_print(void)
{
    console_printf("ok scope active=%d held=%d start=%lu step=%lu marker=%d settle=%u levels=", active, held, (unsigned long)start_hz,
                   (unsigned long)steps[step_i], marker, radio_probe_settle_ms);
    for (int i = 0; i < BINS; i++) {
        if (level[i] == NONE) console_printf(i ? ",-" : "-");
        else console_printf(i ? ",%d" : "%d", level[i]);
    }
    console_printf("\r\n");
}

const screen_t scr_scope = { "SCOPE", enter, key, update, tick, leave };
