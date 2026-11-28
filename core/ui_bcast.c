/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Radio: FM broadcast, medium wave and shortwave on the second receiver chip (core/bcast.c).
 * Green bar = next band, rocker = tune, "#" / "*" = seek up / down, digits = a frequency
 * (FM "981" or "1011", otherwise kHz and "#"), side 1 = the band's other step,
 * side 2 = next preset (hold: store). Showing the screen is what turns the chip on. */
#include <stdio.h>
#include <string.h>
#include "audio.h"
#include "bcast.h"
#include "ui.h"

#define BAND_Y  42
#define FREQ_Y  66
#define MODE_Y  118
#define RSSI_Y  156
#define SIG_Y   170
#define SNR_Y   198
#define SNRT_Y  212
#define MSG_Y   242
#define BAR_H   10
#define NUM_W   150             /* the big number; the unit sits to its right */
#define RSSI_FULL 75            /* dBuV at the right-hand end of the bar */
#define SNR_FULL  40            /* dB */
#define BUSY_GRACE_MS 400       /* an ordinary retune is over before "TUNING" would be worth showing */

enum { S_OFF, S_TUNING, S_STATION, S_NOSIGNAL, S_SEEK_UP, S_SEEK_DOWN, S_FAULT, S_NONE };
static const char *const state_text[] = { "OFF", "TUNING", "STATION", "NO SIGNAL", "SEEK UP", "SEEK DOWN", "NO CHIP", "" };

static char entry[6];
static int entry_n;
static uint8_t shown_state, last_port_state;
static uint32_t busy_since;
static bool side2_long;

#define BAND (&bcast_bands[bcast.band])

/* ---------------- drawing ---------------- */
static void draw_band(void)
{
    char p[8] = "";
    if (bcast.preset >= 0 && !entry_n) snprintf(p, sizeof p, "P%d", bcast.preset + 1);
    gfx_text_box(UI_MARGIN, BAND_Y, UI_WIDTH - 40, 24, &font_s,
                 !entry_n ? BAND->title : BAND->mode == BCAST_FM ? "ENTER MHz" : "ENTER kHz", ALIGN_LEFT, th->dim, th->bg);
    gfx_text_box(UI_MARGIN + UI_WIDTH - 40, BAND_Y, 40, 24, &font_s, p, ALIGN_RIGHT, th->fg, th->bg);
}

static void draw_freq(void)
{
    char text[12];
    if (!entry_n) {
        bcast_format(text, sizeof text, bcast.khz, BAND->mode);
    } else if (BAND->mode == BCAST_FM && entry_n >= 3) {        /* the point goes before the last digit */
        snprintf(text, sizeof text, "%.*s.%s_", entry_n - 1, entry, entry + entry_n - 1);
    } else {
        snprintf(text, sizeof text, "%s_", entry);
    }
    gfx_text_box(UI_MARGIN, FREQ_Y, NUM_W, 50, gfx_text_width(&font_l, text) <= NUM_W ? &font_l : &font_m, text,
                 ALIGN_LEFT, th->fg, th->bg);
    gfx_text_box(UI_MARGIN + NUM_W, FREQ_Y, UI_WIDTH - NUM_W, 50, &font_m, BAND->mode == BCAST_FM ? "MHz" : "kHz",
                 ALIGN_RIGHT, th->dim, th->bg);
}

static void draw_mode(void)
{
    char text[16];
    uint32_t step = bcast_step_khz();
    bool fm = BAND->mode == BCAST_FM;
    if (step >= 1000) snprintf(text, sizeof text, "%lu MHz", (unsigned long)(step / 1000));
    else snprintf(text, sizeof text, "%lu kHz", (unsigned long)step);
    gfx_text_box(UI_MARGIN, MODE_Y, 110, 30, &font_m, text, ALIGN_LEFT, th->fg, th->bg);
    gfx_text_box(UI_MARGIN + 110, MODE_Y, UI_WIDTH - 110, 30, &font_m, !fm ? "AM" : bcast.stereo ? "STEREO" : "MONO",
                 ALIGN_RIGHT, fm && bcast.stereo ? th->rx : th->dim, th->bg);
}

static void bar(int y, int value, int full)
{
    int w = value * UI_WIDTH / full;
    if (w < 0) w = 0;
    if (w > UI_WIDTH) w = UI_WIDTH;
    gfx_fill(UI_MARGIN, y, w, BAR_H, bcast.valid ? th->rx : th->dim);
    gfx_fill(UI_MARGIN + w, y, UI_WIDTH - w, BAR_H, th->bg);
}

static void draw_signal(void)
{
    char text[16];
    bar(RSSI_Y, bcast.rssi, RSSI_FULL);
    snprintf(text, sizeof text, "%d dBuV", bcast.rssi);
    gfx_text_box(UI_MARGIN, SIG_Y, 96, 24, &font_s, text, ALIGN_LEFT, th->fg, th->bg);
    bar(SNR_Y, bcast.snr, SNR_FULL);
    snprintf(text, sizeof text, "SNR %d dB", bcast.snr);
    ui_line(SNRT_Y, 24, &font_s, text, ALIGN_LEFT, th->fg);
}

/* What the state box should say now. A retune is "busy" for under a tenth of a second, so the box
 * keeps what it showed until the chip has been busy long enough to mean something (power-up). */
static uint8_t state_now(void)
{
    uint32_t now = hal_millis();
    if (bcast.state != last_port_state) {
        if (bcast.state == BCAST_BUSY) busy_since = now;
        last_port_state = bcast.state;
    }
    switch (bcast.state) {
    case BCAST_OFF:     return S_OFF;
    case BCAST_FAULT:   return S_FAULT;
    case BCAST_SEEKING: return bcast.seek_dir < 0 ? S_SEEK_DOWN : S_SEEK_UP;
    case BCAST_BUSY:    return now - busy_since < BUSY_GRACE_MS && shown_state != S_NONE ? shown_state : S_TUNING;
    default:            return bcast.valid ? S_STATION : S_NOSIGNAL;
    }
}

static void draw_state(bool force)
{
    uint8_t s = state_now();
    if (!force && s == shown_state) return;
    shown_state = s;
    gfx_text_box(UI_MARGIN + 96, SIG_Y, UI_WIDTH - 96, 24, &font_s, state_text[s], ALIGN_RIGHT,
                 s == S_STATION ? th->rx : s == S_NOSIGNAL || s == S_TUNING ? th->dim : th->fg, th->bg);
}

static void draw_msg(void)
{
    const char *text = "# * seek     0-9 frequency";
    uint16_t col = th->dim;
    if (bcast.state == BCAST_FAULT) { text = hal_bcast_fault(); col = th->fg; }
    else if (entry_n) text = BAND->mode == BCAST_FM ? "# tune     98 = 98.0 MHz" : "# tune";
    else if (bcast.note[0]) { text = bcast.note; col = th->fg; }
    ui_line(MSG_Y, 26, &font_s, text, ALIGN_LEFT, col);
}

static void softkeys(void)
{
    ui_softkeys("Band", 0, entry_n ? "Del" : "Exit", false);
}

/* ---------------- frequency entry ---------------- */
static void entry_redraw(void)
{
    draw_band();
    draw_freq();
    draw_msg();
    softkeys();
}

static void entry_clear(void)
{
    entry_n = 0;
    entry[0] = 0;
}

static void confirm(void)
{
    char typed[sizeof entry];
    strcpy(typed, entry);
    entry_clear();
    if (bcast_enter(typed)) {
        audio_play(SND_CONFIRM);
    } else {
        audio_play(SND_BONK);
        bcast_note("OUT OF RANGE");
    }
    entry_redraw();
}

static void type(char c)
{
    bool fm = BAND->mode == BCAST_FM;
    if (entry_n >= (fm ? 4 : 5) || (!entry_n && c == '0')) { audio_play(SND_BONK); return; }
    audio_play(SND_KEY);
    entry[entry_n++] = c;
    entry[entry_n] = 0;
    /* an FM frequency is complete after "885" or "1011": no need to press "#" */
    if (fm && (entry_n == 4 || (entry_n == 3 && entry[0] != '1'))) { confirm(); return; }
    if (entry_n == 1) entry_redraw();
    else draw_freq();
}

/* ---------------- screen ---------------- */
static void enter(void)
{
    bcast_start();
    shown_state = S_NONE;
    last_port_state = 0xFF;
    draw_band();
    draw_freq();
    draw_mode();
    gfx_fill(UI_MARGIN, RSSI_Y + BAR_H, UI_WIDTH, 2, th->dim);      /* the meters' tracks */
    gfx_fill(UI_MARGIN, SNR_Y + BAR_H, UI_WIDTH, 2, th->dim);
    draw_signal();
    draw_state(true);
    draw_msg();
    softkeys();
    bcast_changed = 0;
}

static void leave(void)
{
    entry_clear();
    bcast_stop();
}

static void tick(void)
{
    uint32_t what = bcast_changed;
    bcast_changed = 0;
    if (what & BC_BAND) { draw_band(); draw_mode(); }
    if (what & BC_FREQ) {
        if (!entry_n) draw_freq();
        if (!(what & BC_BAND)) draw_band();             /* the preset mark */
    }
    if (what & BC_SIGNAL) {
        draw_signal();
        if (!(what & BC_BAND)) draw_mode();             /* stereo / mono */
    }
    if (what & (BC_NOTE | BC_STATE)) draw_msg();
    draw_state(false);
}

static void key(hal_key_t key, key_ev_t ev)
{
    if (key == K_SIDE2) {                       /* tap = next preset, hold = store this frequency */
        if (ev == EV_PRESS) side2_long = false;
        if (ev == EV_LONG) {
            side2_long = true;
            entry_clear();
            bcast_preset_store();
            audio_play(SND_CONFIRM);
            entry_redraw();
        }
        if (ev == EV_RELEASE && !side2_long) {
            entry_clear();
            audio_play(bcast_preset_next() ? SND_SELECT : SND_BONK);
            entry_redraw();
        }
        return;
    }
    if (bcast.seek_dir) {                       /* any key ends a seek where it has got to, and does nothing else */
        if (ev == EV_PRESS) { audio_play(SND_KEY); bcast_seek_stop(); }
        return;
    }
    if ((key == K_UP || key == K_DOWN) && (ev == EV_PRESS || ev == EV_REPEAT)) {
        if (entry_n) { audio_play(SND_BONK); return; }
        audio_play(SND_SCROLL);
        bcast_step(key == K_UP ? 1 : -1);
        return;
    }
    if (key == K_RED && entry_n && (ev == EV_PRESS || ev == EV_REPEAT)) {   /* holding it clears the entry but never exits */
        audio_play(SND_KEY);
        entry[--entry_n] = 0;
        if (entry_n) draw_freq(); else entry_redraw();
        return;
    }
    if (ev != EV_PRESS) return;
    if (key >= K_0 && key <= K_9) {
        type((char)('0' + key - K_0));
    } else if (key == K_HASH) {
        if (entry_n) confirm();
        else { audio_play(SND_SELECT); bcast_seek(1); }
    } else if (key == K_STAR) {
        if (entry_n) audio_play(SND_BONK);
        else { audio_play(SND_SELECT); bcast_seek(-1); }
    } else if (key == K_GREEN) {
        audio_play(SND_SELECT);
        entry_clear();
        bcast_set_band(bcast.band + 1);
        entry_redraw();
    } else if (key == K_SIDE1) {
        audio_play(bcast_toggle_step() ? SND_SELECT : SND_BONK);
    } else if (key == K_RED || key == K_TOP) {
        audio_play(SND_SELECT);
        ui_home();
    }
}

const screen_t scr_bcast = { "RADIO", enter, key, 0, tick, leave };
