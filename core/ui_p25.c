/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* P25: a trunking control channel, decoded by the radio itself. The site's identity, how well it is
 * being read, and the talkgroups it has most recently granted a voice channel: talkgroup, frequency,
 * whether the grant said the call is encrypted, and how long ago.
 *
 * Opening the screen starts the monitor on the tuned frequency (tune the control channel first, as a
 * channel or in VFO); leaving it stops the monitor and gives the receiver back. */
#include <stdio.h>
#include <string.h>
#include "audio.h"
#include "p25cc.h"
#include "p25mon.h"
#include "ui.h"
#include "util.h"

#define FREQ_Y    42            /* control channel frequency and state */
#define SITE_Y    72            /* system and site */
#define RATE_Y    98            /* messages per second and the bar */
#define RULE_Y    124
#define LIST_Y    128
#define ROW_H     24
#define ROWS      6
#define REFRESH_MS 250
#define FULL_RATE 40            /* messages a second on a channel read without loss */

/* columns of the call list */
#define TG_X    UI_MARGIN
#define TG_W    58
#define HZ_X    (TG_X + TG_W)
#define HZ_W    86
#define MARK_X  (HZ_X + HZ_W)
#define MARK_W  40
#define AGE_X   (MARK_X + MARK_W)
#define AGE_W   (LCD_W - UI_MARGIN - AGE_X)

static uint32_t next_refresh;
static uint32_t shown_head[3], shown_row[ROWS];     /* what is on screen, so only lines that change are redrawn */
static int      shown_bar;
static bool     failed;                              /* the monitor could not start */

static const char *state_text(void)
{
    uint32_t quiet = p25cc.samples - p25cc.last_msg;
    if (failed) return "CANNOT TUNE";
    if (!p25mon.on) return "STOPPED";
    if (p25cc.samples < 2 * P25CC_RATE || quiet < 2 * P25CC_RATE) return "";    /* just started, or reading it */
    return (p25cc.msgs ? quiet < 10 * P25CC_RATE : p25cc.nids != 0) ? "WEAK" : "NO P25";
}

static void head_text(int line, char *out, size_t size)
{
    char f[12];
    out[0] = 0;
    if (line == 0) {
        const char *st = state_text();
        fmt_freq(f, p25mon.freq_hz);
        if (*st) snprintf(out, size, "%s  %s", f, st);
        else if (p25cc.have & P25CC_HAVE_NAC) snprintf(out, size, "%s  NAC %03X", f, p25cc.nac);
        else str_copy(out, f, size);
    } else if (line == 1) {
        if ((p25cc.have & (P25CC_HAVE_NET | P25CC_HAVE_SITE)) == (P25CC_HAVE_NET | P25CC_HAVE_SITE))
            snprintf(out, size, "%05lX-%03X  RFSS %u  SITE %u", (unsigned long)p25cc.wacn, p25cc.sysid, p25cc.rfss, p25cc.site);
        else if (p25cc.have & P25CC_HAVE_SITE) snprintf(out, size, "SYS %03X  RFSS %u  SITE %u", p25cc.sysid, p25cc.rfss, p25cc.site);
        else if (p25cc.have & P25CC_HAVE_NET) snprintf(out, size, "%05lX-%03X", (unsigned long)p25cc.wacn, p25cc.sysid);
        else if (p25mon.on) str_copy(out, "LISTENING...", size);
    } else {
        snprintf(out, size, "%u MSG/S", p25cc.rate);
    }
}

static void row_text(int row, char *tg, char *hz, const char **mark, char *age, uint16_t *mark_fg, bool *live)
{
    tg[0] = hz[0] = age[0] = 0;
    *mark = "";
    *mark_fg = th->dim;
    *live = false;
    if (row >= p25cc.n_calls) return;
    const p25cc_call_t *c = &p25cc.calls[row];
    uint32_t f = p25cc_chan_hz(c->chan), s = (p25cc.samples - c->seen) / P25CC_RATE;
    snprintf(tg, 8, "%u", c->tg);
    if (f) fmt_freq(hz, f);
    else snprintf(hz, 12, "CH %X-%u", c->chan >> 12, c->chan & 0xFFF);      /* band plan not announced yet */
    if (c->flags & P25CC_OPTS) {
        *mark = c->flags & P25CC_ENC ? "ENC" : "CLR";
        *mark_fg = c->flags & P25CC_ENC ? COL_ORANGE : th->rx;
    }
    *live = s < 2;                                  /* a call in progress is granted again about every second */
    if (*live) age[0] = 0;
    else if (s < 100) snprintf(age, 6, "%lus", (unsigned long)s);
    else if (s < 6000) snprintf(age, 6, "%lum", (unsigned long)(s / 60));
    else snprintf(age, 6, "old");
}

static void draw_row(int row, bool force)
{
    char tg[8], hz[12], age[6];
    const char *mark;
    uint16_t mark_fg;
    bool live;
    int y = LIST_Y + row * ROW_H;
    row_text(row, tg, hz, &mark, age, &mark_fg, &live);
    uint32_t sig = crc32_update((uint32_t)live, tg, sizeof tg);
    sig = crc32_update(sig, hz, sizeof hz);
    sig = crc32_update(sig, age, sizeof age);
    sig = crc32_update(sig, mark, strlen(mark));
    if (!force && sig == shown_row[row]) return;
    shown_row[row] = sig;
    uint16_t fg = live ? th->fg : th->dim;
    gfx_fill(0, y, UI_MARGIN, ROW_H, th->bg);
    gfx_text_box(TG_X, y, TG_W, ROW_H, &font_s, tg, ALIGN_LEFT, fg, th->bg);
    gfx_text_box(HZ_X, y, HZ_W, ROW_H, &font_s, hz, ALIGN_LEFT, fg, th->bg);
    gfx_text_box(MARK_X, y, MARK_W, ROW_H, &font_s, mark, ALIGN_LEFT, mark_fg, th->bg);
    gfx_text_box(AGE_X, y, AGE_W, ROW_H, &font_s, age, ALIGN_RIGHT, th->dim, th->bg);
    gfx_fill(LCD_W - UI_MARGIN, y, UI_MARGIN, ROW_H, th->bg);
}

static void draw(bool force)
{
    static const uint8_t y[3] = { FREQ_Y, SITE_Y, RATE_Y }, h[3] = { 30, 26, 24 };
    char text[40];
    for (int i = 0; i < 3; i++) {
        memset(text, 0, sizeof text);
        head_text(i, text, sizeof text);
        uint32_t sig = crc32_update((uint32_t)i, text, sizeof text);
        if (!force && sig == shown_head[i]) continue;
        shown_head[i] = sig;
        if (i == 0) {
            const font_t *f = gfx_text_width(&font_m, text) <= UI_WIDTH ? &font_m : &font_s;
            ui_line(y[i], h[i], f, text, ALIGN_CENTER, th->fg);
        } else if (i == 1) {
            ui_line(y[i], h[i], &font_s, text, ALIGN_CENTER, th->dim);
        } else {                                    /* the rate, with its bar to the right */
            gfx_fill(0, y[i], UI_MARGIN, h[i], th->bg);
            gfx_text_box(UI_MARGIN, y[i], 96, h[i], &font_s, text, ALIGN_LEFT, th->fg, th->bg);
        }
    }
    /* how much of the channel is being read: verified messages against what a control channel carries */
    int full = LCD_W - UI_MARGIN - 112, bar = p25mon.on ? p25cc.rate * full / FULL_RATE : 0;
    if (bar > full) bar = full;
    if (force || bar != shown_bar) {
        shown_bar = bar;
        gfx_fill(106, RATE_Y, 6, 24, th->bg);
        gfx_fill(112, RATE_Y, full + UI_MARGIN, 7, th->bg);
        gfx_fill(112, RATE_Y + 7, bar, 10, th->rx);
        gfx_fill(112 + bar, RATE_Y + 7, full - bar, 10, th->sel_bg);
        gfx_fill(112 + full, RATE_Y + 7, UI_MARGIN, 10, th->bg);
        gfx_fill(112, RATE_Y + 17, full + UI_MARGIN, 7, th->bg);
    }
    if (force) gfx_fill(UI_MARGIN, RULE_Y, UI_WIDTH, 2, th->dim);
    for (int r = 0; r < ROWS; r++) draw_row(r, force);
}

static void enter(void)
{
    /* A theme change shows the same screen again: that is a repaint, not a reason to start over. */
    failed = false;
    if (!p25mon.on) failed = !p25mon_start(app.chan_rec.rx_hz);
    draw(true);
    ui_softkeys("Reset", "", "Exit", false);
    next_refresh = hal_millis() + REFRESH_MS;
}

static void tick(void)
{
    if ((int32_t)(hal_millis() - next_refresh) < 0) return;
    next_refresh = hal_millis() + REFRESH_MS;
    draw(false);
}

static void leave(void) { p25mon_stop(); }

static void key(hal_key_t key, key_ev_t ev)
{
    if (ev != EV_PRESS) return;
    if (key == K_GREEN) {                           /* forget everything and listen afresh */
        audio_play(SND_SELECT);
        failed = !p25mon_start(p25mon.freq_hz ? p25mon.freq_hz : app.chan_rec.rx_hz);
        draw(false);
    } else if (key == K_RED || key == K_TOP) {
        audio_play(SND_SELECT);
        ui_home();
    }
}

const screen_t scr_p25 = { "P25", enter, key, 0, tick, leave };
